#include <lwip/sockets.h>   // V6.0.25: non-blocking select
#ifndef ZONE_SLAVE_H
#define ZONE_SLAVE_H
// ============================================================================
// STLink V5.2 — SLAVE OF A BOSE ZONE (multiroom), based on a real network capture between two Bose speakers.
//   1. The master sends POST :8090/setZone (senderIsMaster="true")  -> zoneSlaveStart(masterIp)
//   2. Slave: GET master:8090/now_playing; TCP master:40002 (control), TCP :40003 (audio), UDP :40005 (clock)
//   3. Control: [len BE][protobuf over f1 class, f3 type, f6 body, f7 seq, f8 name]
//        slave -> Capabilities, SuspendState, ServerState, ZoneState
//        master -> SetClockMasterMsg, SetURL(id), TransportControl(play, start time)  => the slave
//        answers with the same message (class 3, same seq, f2=1) and ServerState; pings every 2 s.
//   4. Audio: the slave requests 8 KB at a time (AcceptAudioDataRequest); AcceptAudioData arrives with a block
//      XOR 0xAB of records [00 00 b0 5e][len BE][30 B header][body: 176 B + Vorbis packet
//      (length at body+116)]. The first 3 packets are the Vorbis headers.
//   5. The packets are re-wrapped as Ogg pages and decoded with tremor (ov_read) -> DAC.
//   6. POST :8090/removeZoneSlave from the master -> playback stops and it is confirmed with the same removeZoneSlave.
// Sync: v1 plays with a fixed cushion (not yet aligned to the master's clock; kept for the record).
// ============================================================================
#include "stlink_state.h"
#include "audio_engine.h"
#include <WiFi.h>
#include <WiFiUdp.h>
#include <WebServer.h>
#include <HTTPClient.h>
#include "ivorbisfile.h"
#include <vector>

struct ZoneSlave {
  volatile bool active = false;       // a zone (as slave) is in progress
  volatile bool stopReq = false;
  String masterIp, masterMac;
  int zoneId = 0;
  int ctrlPort = 40002, dataPort = 40003, clockPort = 40005;
  String masterNowPlaying = "";        // master's XML (for the slave's /nowPlaying)
  volatile uint32_t packets = 0, bytesIn = 0;
  volatile int64_t clockOffsetUs = 0;  // master clock - local clock
  volatile int64_t startAtMasterUs = 0;
  TaskHandle_t task = NULL;
  TaskHandle_t decTask = NULL;
};
static ZoneSlave zs;

// ---------------------------------------------------------------- V5.3: sync with the master's clock
// Capture between two Bose speakers: TransportControl f4 = instant (master clock, µs) at which media position 0
// played. Each audio record carries its position in µs (header+10, BE64; only if header+2 != 0xffffffff…).
// => the packet with position T plays at master clock f4 + T. A Bose slave reported time_offset == that ±20 ms.
#include <Preferences.h>
static const int ZS_DMA_FRAMES = 16 * 512 + 512;     // full DMA (16x512) + feeder block
static volatile uint32_t zsSerial = 0x5354424bU;     // Ogg serial: changes with each new Vorbis header (another song)
static volatile int64_t zsAnchorUs[8];               // media position (µs) of the 1st audio packet of each serial
static volatile bool zsAnchorOk[8];
static volatile int zsCodec = 8;                     // 8 Vorbis (Spotify), 2 MP3 (radio) — (moved here in V5.5.61)
static volatile int zsMasterAdjMs = 0;              // V5.5.61: -140 if the master is an STLink
static volatile int zsTrimMs = 0;                   // fine trim (+ = play later), /zone?ajuste=ms
static volatile bool zsClockOk = false;
static volatile int64_t zsBestRttUs = 0;
static volatile int64_t zsAudMediaUs = -1, zsAudLocalUs = 0;  // which media position plays at which local instant
static volatile bool zsPlaying = false;              // already playing aligned (to report ServerState 4)
static volatile float zsErrMs = 0;                   // smoothed error (+ = we are late)
static volatile uint32_t zsDrops = 0, zsDups = 0, zsResyncs = 0;
static volatile uint64_t zsDecFrames = 0, zsOggConsumed = 0;
static volatile bool zsStopped = false;   // V5.5.62: STOP arrived (cut): do not write old audio until PLAY/SetURL
static volatile bool zsCutSeen = false;  // V5.5.61: STOP/PAUSE arrived since the last SetURL (cut, not a natural end)
static volatile bool zsFlush = false;     // V5.3.3: new stream (SetURL): the decoder exits and everything is emptied
static volatile uint32_t zsPktOpen = 0;    // packets since the last flush (the decoder starts on the 4th)
static volatile bool zsDecDead = false;    // the Vorbis did not open: do not relaunch until the next stream
static void zsLoadTrim();
static bool zsTrimLoaded = false;
// V5.3.4: the BASE compensation is in the code (+90 ms, found by ear against a real Bose);
// the slider on stlink.local is only the FINE trim around 0 (-100..+100). That way, with another Link, you can see whether the
// base works for everyone and only the fine trim is touched. Total applied = base + fine. NVS "stzone"/"fino".
static const int ZS_BASE_MS = 90;
void zoneSetTrimMs(int ms) {
  if (!zsTrimLoaded) { zsLoadTrim(); zsTrimLoaded = true; }
  if (ms < -400) ms = -400; if (ms > 400) ms = 400;   // V5.5.61: ±400 (was ±100) to calibrate with an STLink master
  if (ms == zsTrimMs) return;
  zsTrimMs = ms;
  Preferences p; p.begin("stzone", false); p.putInt("fino", ms); p.end();
  sysLog("ZONE", "fine trim" + String(ms) + " ms (total" + String(ZS_BASE_MS + ms) + " ms)");
}
static void zsLoadTrim() { Preferences p; p.begin("stzone", true); zsTrimMs = p.getInt("fino", 0); p.end(); }
int zoneTrimDefaultMs() { return 0; }

// ---------------------------------------------------------------- minimal protobuf
static void pbVarint(String& o, uint64_t v) { do { uint8_t b = v & 0x7f; v >>= 7; if (v) b |= 0x80; o += (char)b; } while (v); }
static void pbFieldV(String& o, int fn, uint64_t v) { pbVarint(o, (fn << 3) | 0); pbVarint(o, v); }
static void pbFieldB(String& o, int fn, const String& b) { pbVarint(o, (fn << 3) | 2); pbVarint(o, b.length()); o += b; }
static String binStr(const uint8_t* p, size_t n) { String o; o.reserve(n + 1); for (size_t k = 0; k < n; k++) o += (char)p[k]; return o; }
static String hexToBin(const char* h) { String o; for (int i = 0; h[i] && h[i + 1]; i += 2) { char t[3] = {h[i], h[i + 1], 0}; o += (char)strtol(t, nullptr, 16); } return o; }
static bool pbRead(const uint8_t* b, size_t n, size_t& i, int& fn, int& wt, uint64_t& v, const uint8_t*& p, size_t& plen) {
  if (i >= n) return false;
  uint64_t k = 0; int sh = 0;
  while (i < n) { uint8_t c = b[i++]; k |= (uint64_t)(c & 0x7f) << sh; sh += 7; if (!(c & 0x80)) break; }
  fn = k >> 3; wt = k & 7; v = 0; p = nullptr; plen = 0;
  if (wt == 0) { sh = 0; while (i < n) { uint8_t c = b[i++]; v |= (uint64_t)(c & 0x7f) << sh; sh += 7; if (!(c & 0x80)) break; } return true; }
  if (wt == 2) { uint64_t l = 0; sh = 0; while (i < n) { uint8_t c = b[i++]; l |= (uint64_t)(c & 0x7f) << sh; sh += 7; if (!(c & 0x80)) break; }
    if (i + l > n) return false; p = b + i; plen = l; i += l; return true; }
  if (wt == 5) { i += 4; return true; }
  if (wt == 1) { i += 8; return true; }
  return false;
}
// Bose envelope: f1 class, f2 0, f3 type, f6 body, f7 sequence, f8 name
static String apEnvelope(int cls, int type, const String& body, uint32_t seq, const char* name) {
  String e;
  pbFieldV(e, 1, cls); pbFieldV(e, 2, 0); pbFieldV(e, 3, type); pbFieldB(e, 6, body); pbFieldV(e, 7, seq); pbFieldB(e, 8, String(name));
  String o; uint32_t l = e.length();
  o += (char)(l >> 24); o += (char)(l >> 16); o += (char)(l >> 8); o += (char)l; o += e;
  return o;
}
static bool readFrame(WiFiClient& c, std::vector<uint8_t>& out, uint32_t timeoutMs) {
  uint8_t h[4]; unsigned long t0 = millis(); size_t got = 0;
  while (got < 4) { if (!c.connected() || zs.stopReq) return false; int r = c.read(h + got, 4 - got); if (r > 0) got += r; else { if (millis() - t0 > timeoutMs) return false; vTaskDelay(1); } }
  uint32_t l = ((uint32_t)h[0] << 24) | ((uint32_t)h[1] << 16) | ((uint32_t)h[2] << 8) | h[3];
  if (l == 0 || l > 300000) return false;
  out.resize(l); got = 0; t0 = millis();
  while (got < l) { if (!c.connected() || zs.stopReq) return false; int r = c.read(out.data() + got, l - got); if (r > 0) { got += r; t0 = millis(); } else { if (millis() - t0 > 3000) return false; vTaskDelay(1); } }
  return true;
}
struct ApMsg { int cls = 0, type = 0; uint32_t seq = 0; String name; const uint8_t* body = nullptr; size_t bodyLen = 0; };
static ApMsg parseEnvelope(const std::vector<uint8_t>& e) {
  ApMsg m; size_t i = 0; int fn, wt; uint64_t v; const uint8_t* p; size_t pl;
  while (pbRead(e.data(), e.size(), i, fn, wt, v, p, pl)) {
    if (fn == 1 && wt == 0) m.cls = v; else if (fn == 3 && wt == 0) m.type = v; else if (fn == 7 && wt == 0) m.seq = v;
    else if (fn == 6 && wt == 2) { m.body = p; m.bodyLen = pl; } else if (fn == 8 && wt == 2) m.name = binStr(p, pl);
  }
  return m;
}
// Bose answer to SetURL/TransportControl: same body with f2=1 inserted after f1, class 3, same sequence
static String ackBody(const uint8_t* b, size_t n) {
  size_t i = 0; int fn, wt; uint64_t v; const uint8_t* p; size_t pl;
  if (!pbRead(b, n, i, fn, wt, v, p, pl)) return String();
  String o = binStr(b, i);
  pbFieldV(o, 2, 1);
  o += binStr(b + i, n - i);
  return o;
}

// ---------------------------------------------------------------- Ogg pages for tremor
static uint32_t oggCrcTable[256];
static void oggCrcInit() { for (int i = 0; i < 256; i++) { uint32_t r = (uint32_t)i << 24; for (int k = 0; k < 8; k++) r = (r & 0x80000000) ? (r << 1) ^ 0x04c11db7 : (r << 1); oggCrcTable[i] = r; } }
struct OggRing { uint8_t* buf = nullptr; size_t cap = 0, head = 0, tail = 0; SemaphoreHandle_t mx = nullptr; };
static OggRing og;
static size_t ogAvail() { return (og.head >= og.tail) ? og.head - og.tail : og.cap - (og.tail - og.head); }
// Diagnostics: copy of the first 16 KB of the assembled Ogg (http://<IP>/zoneogg) and last clock packet
static uint8_t* ogDbg = nullptr; static size_t ogDbgLen = 0;
// V5.3.7: RAW copy (already un-XORed) of the first 64 KB of audio of each stream (http://<IP>/zoneraw), to
// study formats we do not decode yet + a log of the first 12.
static const size_t ZS_RAW_CAP = 65536;
static uint8_t* zsRaw = nullptr; static size_t zsRawLen = 0; static int zsRecLog = 0;
static void zsRawReset() { zsRawLen = 0; zsRecLog = 0; }
static void zsRawAppend(const uint8_t* d, size_t n) {
  if (!zsRaw) zsRaw = (uint8_t*)heap_caps_malloc(ZS_RAW_CAP, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!zsRaw || zsRawLen >= ZS_RAW_CAP) return;
  size_t c = min(n, ZS_RAW_CAP - zsRawLen); memcpy(zsRaw + zsRawLen, d, c); zsRawLen += c;
}
static uint8_t clkLast[56]; static bool clkHave = false;
static bool ogWrite(const uint8_t* d, size_t n) {
  if (!ogDbg) ogDbg = (uint8_t*)heap_caps_malloc(16384, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (ogDbg && ogDbgLen < 16384) { size_t c = min(n, (size_t)(16384 - ogDbgLen)); memcpy(ogDbg + ogDbgLen, d, c); ogDbgLen += c; }
  for (int w = 0; w < 400 && og.cap - 1 - ogAvail() < n; w++) { if (zs.stopReq) return false; vTaskDelay(pdMS_TO_TICKS(5)); }
  if (og.cap - 1 - ogAvail() < n) return false;
  xSemaphoreTake(og.mx, portMAX_DELAY);
  for (size_t k = 0; k < n; k++) { og.buf[og.head] = d[k]; og.head = (og.head + 1) % og.cap; }
  xSemaphoreGive(og.mx);
  return true;
}
static uint32_t oggPageSeq = 0; static int64_t oggGranule = 0;
static void oggPutPacket(const uint8_t* pkt, size_t n, bool bos, bool isHeader) {
  uint8_t hdr[27 + 255]; int segs = n / 255 + 1; if (segs > 255) return;
  memcpy(hdr, "OggS", 4); hdr[4] = 0; hdr[5] = bos ? 0x02 : 0x00;
  int64_t gp = isHeader ? 0 : (oggGranule += 1024);
  for (int k = 0; k < 8; k++) hdr[6 + k] = (gp >> (8 * k)) & 0xff;
  uint32_t serial = zsSerial; for (int k = 0; k < 4; k++) hdr[14 + k] = (serial >> (8 * k)) & 0xff;
  for (int k = 0; k < 4; k++) hdr[18 + k] = (oggPageSeq >> (8 * k)) & 0xff; oggPageSeq++;
  memset(hdr + 22, 0, 4); hdr[26] = segs;
  size_t rem = n; for (int s = 0; s < segs; s++) { hdr[27 + s] = rem >= 255 ? 255 : rem; rem = rem >= 255 ? rem - 255 : 0; }
  size_t hl = 27 + segs; uint32_t crc = 0;
  for (size_t k = 0; k < hl; k++) crc = (crc << 8) ^ oggCrcTable[((crc >> 24) & 0xff) ^ hdr[k]];
  for (size_t k = 0; k < n; k++) crc = (crc << 8) ^ oggCrcTable[((crc >> 24) & 0xff) ^ pkt[k]];
  for (int k = 0; k < 4; k++) hdr[22 + k] = (crc >> (8 * k)) & 0xff;
  ogWrite(hdr, hl); ogWrite(pkt, n);
}
static size_t ogRead(void* ptr, size_t size, size_t nmemb, void*) {
  size_t want = size * nmemb, got = 0; unsigned long t0 = millis();
  while (got < want) {
    if (zs.stopReq || zsFlush) break;
    size_t av = ogAvail();
    // V5.5.58: no wait limit. Before, 4 s without audio from the master (a CDN gap on its side) = EOF for tremor: the
    // decoder exited, another started mid-song without headers (ov_open -132) and the slave stayed silent
    // until the next track. Now it only exits on a new stream (zsFlush) or end of zone (stopReq).
    if (av == 0) { if (got > 0) break; vTaskDelay(pdMS_TO_TICKS(5)); continue; }
    xSemaphoreTake(og.mx, portMAX_DELAY);
    size_t n = min(av, want - got);
    for (size_t k = 0; k < n; k++) { ((uint8_t*)ptr)[got + k] = og.buf[og.tail]; og.tail = (og.tail + 1) % og.cap; }
    xSemaphoreGive(og.mx);
    got += n;
  }
  zsOggConsumed += got;
  return got / size;
}

static int ogSeekNo(void*, ogg_int64_t, int) { return -1; }
static int ogCloseNo(void*) { return 0; }
static long ogTellNo(void*) { return -1; }

// V5.3.8: common synchronized write (Vorbis and MP3): block s[0..n) corresponds to media position mediaUs.
static int16_t zsZeros[1024];
static void zsPlayAt2(int16_t* s, int n, int64_t mediaUs, bool& aligned, unsigned long& lastLog, int64_t startUs, int64_t offUs, volatile bool* abortFlag) {
  int16_t* zeros = zsZeros;
  if (!abortFlag && zsStopped) return;   // V5.5.62: slave in STOP (cut): old audio still being decoded is dropped
    // measured latency (ring + feeder + DMA, from the I2S on_sent event): writing data does NOT change the
    // error; only inserted silence, removed samples and the drift between clocks change it.
    // V5.5.61: zsMasterAdjMs only on the slave (abortFlag null); the master already carries its lead in offUs
    int64_t dueLocal = startUs + mediaUs - offUs + (int64_t)(ZS_BASE_MS + zsTrimMs + (abortFlag || zsCodec == 2 ? 0 : zsMasterAdjMs)) * 1000;   // radio (MP3): the master does not play ahead
    int64_t L = audioEngine.outputLatencyFrames();
    int64_t aud = (int64_t)esp_timer_get_time() + L * 1000000LL / 44100;
    int64_t err = aud - dueLocal;   // + = it would come out late
    bool snap = !(aligned && err > -60000 && err < 60000);
    if (!snap) {
      // V5.3.2: error filter, 0.5 ms dead zone.
      // V5.5.63: before, 1..16 samples per 23 ms block (up to 1.6 % speed): at the start of a track, with a few ms of
      // error, that was heard for 1-2 s as a "chirp"/distortion until it settled. Now: filtered error
      // > 8 ms -> ONE exact jump (branch below); less -> 1..2 samples per block (<= 0.2 %, inaudible).
      zsErrMs = zsErrMs * 0.8f + (err / 1000.0f) * 0.2f;
      float ae = zsErrMs < 0 ? -zsErrMs : zsErrMs;
      if (ae > 8.0f) { snap = true; err = (int64_t)(zsErrMs * 1000.0f); }
      else {
        int k = ae > 3 ? 2 : 1;
        if (zsErrMs > 0.5f && n > k) { s += 2 * k; n -= k; zsDrops += k; }                              // late: remove k samples
        else if (zsErrMs < -0.5f) { for (int j = 0; j < k; j++) audioEngine.writePcmFrames(s, 1); zsDups += k; }   // early: repeat k
      }
    }
    if (snap) {
      if (err < 0) {         // early: insert exact silence
        int64_t zf = (-err) * 44100 / 1000000;
        if (zf > 3 * 44100) {
          zf = 3 * 44100;
          // V6.0.43 (diagnostics): before, one line per block (hundreds). Now the 1st one with the calculation data and
          // then a summary every 5 s with how many blocks and how much silence was inserted.
          static unsigned long advFirst = 0, advLast = 0; static uint32_t advN = 0; static int64_t advSil = 0;
          unsigned long nowA = millis();
          if (!advFirst || nowA - advLast > 3000) {
            advFirst = nowA; advN = 0; advSil = 0;
            sysLog("ZONE", "DIAG lead of " + String((long)(-err / 1000)) + " ms: silence limited to 3 s | media position " +
                           String((double)mediaUs / 1e6, 3) + " s, master start " + String((double)startUs / 1e6, 3) + " s, clock " +
                           String((double)offUs / 1e6, 3) + " s, TransportControl " + String((double)zs.startAtMasterUs / 1e6, 3) +
                           " s, latency " + String((long)(L * 1000 / 44100)) + " ms, clock OK " + String(zsClockOk ? "yes" : "no") +
                           " rtt " + String((long)(zsBestRttUs / 1000)) + " ms");
          }
          advN++; advSil += 3000; advLast = nowA;
          static unsigned long advRep = 0;
          if (nowA - advRep > 5000) { advRep = nowA; sysLog("ZONE", "DIAG lead goes on: " + String(advN) + " blocks in " + String((nowA - advFirst) / 1000) + " s, last " + String((long)(-err / 1000)) + " ms, silence inserted ~" + String((long)(advSil / 1000)) + " s"); }
        }
        while (zf > 0 && !(abortFlag ? *abortFlag : (zs.stopReq || zsFlush))) { int c = zf > 512 ? 512 : (int)zf; audioEngine.writePcmFrames(zeros, c); zf -= c; }
        aud = dueLocal;
      } else {               // late: drop samples to catch up
        if (err > 200000) {  // very late (e.g. queue full of old audio): empty the PCM queue and measure again
          audioEngine.clearRingBuffer();
          L = audioEngine.outputLatencyFrames();
          aud = (int64_t)esp_timer_get_time() + L * 1000000LL / 44100;
          err = aud - dueLocal;
          if (err < 0) err = 0;
        }
        int64_t dropF = err * 44100 / 1000000;
        if (dropF >= n) { zsDrops += n; n = 0; } else { s += dropF * 2; n -= dropF; zsDrops += dropF; }
        aud = dueLocal;
      }
      if (aligned) zsResyncs++;
      aligned = true; zsErrMs = 0; zsPlaying = true;
      // V5.3.5: at most 1 line per second. Each line also goes to the USB serial; with the port unread
      // each one took ~2 s and the Link went into a spiral (late -> resync -> line -> later).
      static unsigned long lastAlignLog = 0; static uint32_t alignQuiet = 0;
      if (millis() - lastAlignLog > (abortFlag ? 150UL : 1000UL)) {   // V6.0.7: the master logs almost all of them (diagnostics)
        lastAlignLog = millis();
        sysLog("ZONE", "aligned to the master's clock (position " + String((double)mediaUs / 1e6, 3) + " s, error" + String((long)(err / 1000)) + " ms, latency" + String((long)(L * 1000 / 44100)) + " ms" + (alignQuiet ? ", +" + String(alignQuiet) + " more" : String("")) + ")");
        alignQuiet = 0;
      } else alignQuiet++;
    }
    zsAudMediaUs = mediaUs; zsAudLocalUs = aud;
    if (n > 0) audioEngine.writePcmFrames(s, n);
    if (millis() - lastLog > 15000) { lastLog = millis(); sysLog("ZONE", "sync: error " + String(zsErrMs, 1) + " ms, removed" + String(zsDrops) + ", repeated" + String(zsDups) + ", resync" + String(zsResyncs)); }
}

static void zsPlayAt(int16_t* s, int n, int64_t mediaUs, bool& aligned, unsigned long& lastLog) {
  zsPlayAt2(s, n, mediaUs, aligned, lastLog, zs.startAtMasterUs, zs.clockOffsetUs, nullptr);
}

// ---------------------------------------------------------------- V5.3.8: MP3 decoder (radio in a zone)
// Bose logs: the master forwards the radio as RAW MP3 over the same 40003. Each audio record
// (type 0) carries ONE whole MP3 frame in its body and its position in µs in the header (+10), +26 123 µs per frame
// (1152 samples at 44.1 kHz). The type 3 record announces the codec in body[3]: 8 = Vorbis, 2 = MP3.
// In the og ring each frame goes as [0x4D 0x33][u16 length][i64 position µs][frame].
#include "mp3_decoder/mp3_decoder.h"
static bool ogReadExact(uint8_t* p, size_t n) {
  size_t got = 0;
  while (got < n && !zs.stopReq && !zsFlush) got += ogRead(p + got, 1, n - got, nullptr);
  return got == n;
}
static void zoneMp3Task(void*) {
  static Audio* dummyAudio = nullptr;            // MP3Decoder asks for an Audio& it does not use (only static records)
  if (!dummyAudio) dummyAudio = new Audio(1);    // never destroyed; its constructor does not open I2S
  MP3Decoder* dec = new MP3Decoder(*dummyAudio);
  int32_t* out = (int32_t*)heap_caps_malloc(1152 * 2 * 4, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  int16_t* pcm = (int16_t*)heap_caps_malloc(1152 * 2 * 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  uint8_t* frame = (uint8_t*)heap_caps_malloc(2048, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!dec || !out || !pcm || !frame || !dec->init(1152 * 2)) {
    sysLog("ZONE", "MP3: no memory for the decoder"); zsDecDead = true;
  } else {
    sysLog("ZONE", "decoding MP3 (radio) from the master");
    bool first = true, aligned = false; unsigned long lastLog = 0; uint32_t bad = 0;
    while (!zs.stopReq && !zsFlush) {
      uint8_t h[12];
      if (!ogReadExact(h, 2)) break;
      while (!(h[0] == 0x4D && h[1] == 0x33) && !zs.stopReq && !zsFlush) {   // misaligned: advance 1 by 1 to the mark
        bad++; h[0] = h[1]; if (!ogReadExact(h + 1, 1)) break;
      }
      if (!ogReadExact(h + 2, 10)) break;
      uint16_t len = h[2] | (h[3] << 8);
      int64_t ts = 0; for (int k = 7; k >= 0; k--) ts = (ts << 8) | h[4 + k];
      if (len == 0 || len > 2048 || !ogReadExact(frame, len)) break;
      int32_t left = len;
      int32_t rc = dec->decode(frame, &left, out);
      if (rc != 0) continue;   // MP3_NONE = 0; bit reservoir still empty or bad frame: next
      int n = (int)dec->getOutputSamples();
      if (n <= 0 || n > 1152) continue;
      for (int i = 0; i < n * 2; i++) pcm[i] = (int16_t)(out[i] >> 16);
      if (first) { first = false; audioEngine.claimCspotI2S(); stlink.playStatus = "PLAY_STATE"; }
      while (!zs.stopReq && !zsFlush && (!zsClockOk || zs.startAtMasterUs == 0)) { aligned = false; vTaskDelay(pdMS_TO_TICKS(20)); }
      if (zs.stopReq || zsFlush) break;
      zsDecFrames += n;
      zsPlayAt(pcm, n, ts, aligned, lastLog);
    }
    if (bad) sysLog("ZONE", "MP3: " + String(bad) + " misaligned headers");
  }
  if (dec) delete dec;
  if (out) heap_caps_free(out); if (pcm) heap_caps_free(pcm); if (frame) heap_caps_free(frame);
  zs.decTask = NULL;
  vTaskDelete(NULL);
}

// ---------------------------------------------------------------- V5.5.62: EXACT track anchor (like Bose)
// Before: start = time of the 1st marked packet - packet no. x 23.22 ms (assumes ALL Vorbis packets give
// 1024 samples). They do not: there are short and long blocks and the first packet gives no audio. The error changed per song
// (with an STLink master the right trim went from -55 to -40 depending on the track). Now the 1st byte of
// each packet is stored (mode -> block size) and, with the decoder's own setup, the REAL duration is added:
// output of packet n (n>=1) = block(n-1)/4 + block(n)/4. The mark of a packet that opens a page = granule of the previous
// page = start of ITS output. Track start (1st sample out, that of packet 1) = mark(k) - output(1..k-1).
// Copy of the START of tremor's codec_setup_info / vorbis_info_mode (codec_internal.h does not compile in C++: it uses
// a field called 'class'). Only these fields are read; the order must match cspot/src/codec_internal.h.
struct ZsVorbisMode { unsigned char blockflag; unsigned char mapping; };
struct ZsCodecSetupHead { long blocksizes[2]; int modes; int maps; int floors; int residues; int books; ZsVorbisMode* mode_param; };
typedef ZsCodecSetupHead codec_setup_info;
struct ZsAncInfo { uint8_t b[160][2]; volatile int16_t n; volatile int16_t k; volatile int64_t ts; };
static ZsAncInfo* zsAnc = nullptr;   // 8 serials, in PSRAM
static void zsAncReset(uint32_t ser) {
  if (!zsAnc) zsAnc = (ZsAncInfo*)heap_caps_calloc(8, sizeof(ZsAncInfo), MALLOC_CAP_SPIRAM);
  if (!zsAnc) return;
  ZsAncInfo& a = zsAnc[ser & 7]; a.n = 0; a.k = -1; a.ts = 0;
}
static void zsAncNote(uint32_t ser, uint32_t idx, const uint8_t* pkt, uint32_t plen, int64_t ts) {
  if (!zsAnc) return;
  ZsAncInfo& a = zsAnc[ser & 7];
  if (idx < 160 && (int)idx == a.n) { a.b[idx][0] = plen > 0 ? pkt[0] : 1; a.b[idx][1] = plen > 1 ? pkt[1] : 0; a.n = idx + 1; }
  if (ts >= 0 && idx >= 1 && a.k < 0 && (int)idx < a.n) { a.ts = ts; a.k = idx; }   // first useful mark (packet >= 1)
}
static const int64_t ZS_NO_ANCHOR = INT64_MIN;
static int64_t zsExactAnchor(OggVorbis_File* vf, uint32_t ser) {
  if (!zsAnc) return ZS_NO_ANCHOR;
  ZsAncInfo& a = zsAnc[ser & 7]; int k = a.k;
  if (k < 1 || k > a.n) return ZS_NO_ANCHOR;
  codec_setup_info* ci = (codec_setup_info*)vf->vi.codec_setup;
  if (!ci || ci->modes < 1 || !ci->mode_param) return ZS_NO_ANCHOR;
  int modebits = 0; int v = ci->modes; while (v > 1) { modebits++; v >>= 1; }
  auto bs = [&](int i) -> long {
    uint16_t w = a.b[i][0] | ((uint16_t)a.b[i][1] << 8);
    if (w & 1) return -1;   // not an audio packet
    int mode = (w >> 1) & ((1 << modebits) - 1); if (mode >= ci->modes) return -1;
    return ci->blocksizes[ci->mode_param[mode].blockflag ? 1 : 0];
  };
  int64_t samples = 0; int shortB = 0;
  for (int n = 1; n < k; n++) { long p = bs(n - 1), c = bs(n); if (p <= 0 || c <= 0) return ZS_NO_ANCHOR; samples += p / 4 + c / 4; if (c == ci->blocksizes[0]) shortB++; }
  return a.ts - samples * 1000000LL / 44100;
}

// ---------------------------------------------------------------- decoder (tremor) -> DAC
static void zoneDecoderTask(void*) {
  // V5.2.3: tremor calls seek_func(f,0,SEEK_CUR) without checking NULL if there is a datasource (PANIC PC=0):
  // non-seekable stream -> seek/tell return -1 and close does nothing.
  OggVorbis_File vf;
  ov_callbacks cb = { ogRead, ogSeekNo, ogCloseNo, ogTellNo };
  // NOTE: vorbisfile returns EOF if the datasource is NULL (it does not call read_func): pass a valid one
  int orc = ov_open_callbacks((void*)&og, &vf, nullptr, 0, cb);
  if (orc != 0) { zsDecDead = true; sysLog("ZONE", "could not open the master's Vorbis (ov_open " + String(orc) + ", Ogg assembled" + String(ogDbgLen) + " B)"); zs.decTask = NULL; vTaskDelete(NULL); return; }
  sysLog("ZONE", "decoding Vorbis from the master");
  static char pcm[4096];
  static int16_t zeros[1024];   // 1024 stereo frames... (used in 512 chunks)
  int sec = 0; bool first = true;
  // V5.3: each decoded block is written when ITS instant (master clock f4 + position) matches the
  // instant it will leave the DAC = now + (PCM queue + DMA). Before aligning, the DMA is primed with silence
  // so that latency is real. Fine drift: remove/repeat 1 sample; large error: resync.
  uint32_t curSerial = 0; int64_t T0 = -1; int64_t frames = 0; bool aligned = false; bool primed = false;
  unsigned long lastLog = 0;
  while (!zs.stopReq && !zsFlush) {
    long r = ov_read(&vf, pcm, sizeof(pcm), &sec);
    if (zsFlush) break;
    if (r <= 0) { if (r == OV_HOLE) continue; vTaskDelay(pdMS_TO_TICKS(10)); if (r == 0) break; continue; }
    if (first) { first = false; audioEngine.claimCspotI2S(); stlink.playStatus = "PLAY_STATE"; }
    if ((uint32_t)vf.current_serialno != curSerial) {   // another song / new stream
      curSerial = (uint32_t)vf.current_serialno; frames = 0; T0 = -1; aligned = false;
    }
    // V5.3.3: in a zone NEVER play "free": without a clock, without a start time (TransportControl 0 = stop) or without an
    // anchor it waits silently. (Before, after 3 s it played unaligned: old audio when the song changed.)
    while (!zs.stopReq && !zsFlush && (!zsClockOk || zs.startAtMasterUs == 0 || !zsAnchorOk[curSerial & 7])) { aligned = false; vTaskDelay(pdMS_TO_TICKS(20)); }
    if (zs.stopReq || zsFlush) break;
    if (T0 < 0) {
      // V5.5.62: exact anchor (real packet duration); if its mark has not arrived yet, wait up to 1.5 s
      int64_t ex = zsExactAnchor(&vf, curSerial);
      for (int w = 0; ex == ZS_NO_ANCHOR && w < 75 && !zs.stopReq && !zsFlush; w++) { vTaskDelay(pdMS_TO_TICKS(20)); ex = zsExactAnchor(&vf, curSerial); }
      if (zs.stopReq || zsFlush) break;
      int64_t est = zsAnchorUs[curSerial & 7];
      T0 = ex != ZS_NO_ANCHOR ? ex : est;
      sysLog("ZONE", ex != ZS_NO_ANCHOR ? "exact start" + String((double)ex / 1e6, 3) + " s (estimate was" + String((double)est / 1e6, 3) + ", diff" + String((long)((est - ex) / 1000)) + " ms, mark at packet " + String((int)zsAnc[curSerial & 7].k) + ")"
                                        : String("no exact anchor: using the estimate"));
    }
    int16_t* s = (int16_t*)pcm; int n = r / 4;
    zsDecFrames += n;
    (void)primed;
    int64_t mediaUs = T0 + frames * 1000000LL / 44100;
    frames += n;
    zsPlayAt(s, n, mediaUs, aligned, lastLog);
  }
  ov_clear(&vf);
  zs.decTask = NULL;
  vTaskDelete(NULL);
}

// ---------------------------------------------------------------- UDP 40005 clock (NTP style)
static WiFiUDP zoneUdp;
static void clockPing(uint64_t lastT1, uint64_t lastT2, uint64_t lastT3) {
  uint8_t p[56] = {0};
  const uint8_t h[16] = {0, 0, 0, 0, 0x0b, 0x05, 0xe9, 0x01, 0, 0, 0, 3, 0, 0, 0, 0};
  memcpy(p, h, 16);
  uint64_t now = (uint64_t)esp_timer_get_time();
  for (int k = 0; k < 8; k++) p[16 + k] = (now >> (56 - 8 * k)) & 0xff;
  for (int k = 0; k < 8; k++) p[24 + k] = (lastT2 >> (56 - 8 * k)) & 0xff;
  for (int k = 0; k < 8; k++) p[32 + k] = (lastT3 >> (56 - 8 * k)) & 0xff;
  for (int k = 0; k < 8; k++) p[40 + k] = (lastT1 >> (56 - 8 * k)) & 0xff;
  zoneUdp.beginPacket(zs.masterIp.c_str(), zs.clockPort); zoneUdp.write(p, 56); zoneUdp.endPacket();
}

// ---------------------------------------------------------------- zone thread
static volatile bool zsMasterLost = false;   // V5.5.64: the zone ended without anyone asking (master lost)
static bool zsNeedsWipe = false;  // V5.2.3: the zone may have ended by itself (master closed) before the removeZoneSlave
// V6.0.25: a Link slave got stuck for 19 s (slave loop stuck 19192 ms): WiFiClient::print waits up to 10 s
// when the send buffer is full (the master did not read for a moment), and credits go every 40 ms. It stopped answering
// pings and the master removed it. Now it only writes if the socket has room (select without waiting); otherwise it skips.
static uint32_t zsSendDrops = 0;
static bool zsCanSend(WiFiClient& c) {
  int fd = c.fd(); if (fd < 0) return false;
  fd_set ws; FD_ZERO(&ws); FD_SET(fd, &ws); struct timeval tv = {0, 0};
  return lwip_select(fd + 1, NULL, &ws, NULL, &tv) > 0;
}
static void zsSend(WiFiClient& c, const String& m) { if (zsCanSend(c)) c.print(m); else zsSendDrops++; }
static void zoneSlaveTask(void*) {
  zs.packets = 0; zs.bytesIn = 0; oggPageSeq = 0; oggGranule = 0; og.head = og.tail = 0; ogDbgLen = 0;
  zs.startAtMasterUs = 0; zs.clockOffsetUs = 0; zsPktOpen = 0; zsDecDead = false; zsFlush = false; zsRawReset(); zsCodec = 8;
  zsClockOk = false; zsBestRttUs = 0; zsPlaying = false; zsAudMediaUs = -1; zsErrMs = 0;
  zsDrops = zsDups = zsResyncs = 0; zsDecFrames = 0; zsOggConsumed = 0;
  for (int k = 0; k < 8; k++) zsAnchorOk[k] = false;
  zsLoadTrim();
  bool needAnchor = true; uint32_t audioIdx = 0;
  // clock filter: of the last 8 measurements the one with the lowest round trip is used (least affected by Wi-Fi)
  int64_t clkOff[8] = {0}, clkRtt[8] = {0}; int clkN = 0;
  bool reportedPlay = false, streamSent = false; unsigned long lastReport = 0;
  // 0) master state (what the slave shows)
  { HTTPClient h; h.setTimeout(2500); h.begin("http://" + zs.masterIp + ":8090/now_playing"); if (h.GET() == 200) zs.masterNowPlaying = h.getString(); h.end(); }
  // V5.5.61: is the master another STLink? It plays its own audio ZSP_LOCAL_ADV_US (140 ms) before its nominal time to
  // match a Bose slave; as a slave we must play ahead by the same amount or we sound ~140 ms late (by ear).
  zsMasterAdjMs = 0;
  { HTTPClient h; h.setConnectTimeout(1500); h.setTimeout(2500); h.begin("http://" + zs.masterIp + ":8090/info");
    // V5.5.63: -3 = calibrated by ear with the exact anchor (V5.5.62): -140 + slider +130, then +7 fine
    // V6.0.19: the Link master moved to ZSP_LOCAL_ADV 180 ms; Link->Link heard together with slider -55 -> -58.
    // It goes here (only with a Link master) and not in the slider, which would also move the slave of a Bose master.
    if (h.GET() == 200 && h.getString().indexOf("STPROLINK") != -1) zsMasterAdjMs = -58;
    h.end(); }
  sysLog("ZONE", zsMasterAdjMs ? "STLink master: trim " + String(zsMasterAdjMs) + " ms" : "Bose master: no lead");
  WiFiClient ctrl, data;
  uint32_t mySeq = 1, dataSeq = 1;
  if (!ctrl.connect(zs.masterIp.c_str(), zs.ctrlPort, 3000)) { sysLog("ZONE", "master without control 40002"); goto fin; }
  ctrl.setNoDelay(true);
  // 1) slave introduction (like a Bose slave)
  zsSend(ctrl, apEnvelope(1, 35, hexToBin("0a0f10f7ffffffffffffffff011800200012066175783a2f2f1a136d6f6a6f5f736d325f6e6f726d616c2e63666720002a0030003a00420050"), mySeq++, "AudioServerMsgCapabilities"));
  zsSend(ctrl, apEnvelope(1, 28, hexToBin("0800"), mySeq++, "AudioServerMsgSuspendState"));
  zsSend(ctrl, apEnvelope(1, 22, hexToBin("08021000180120002800"), mySeq++, "AudioServerMsgServerState"));
  zsSend(ctrl, apEnvelope(1, 57, hexToBin("0801"), mySeq++, "AudioServerMsgZoneState"));
  {
    std::vector<uint8_t> f;
    bool urlOk = false, dataWanted = false; unsigned long dataTryMs = 0; int dataTries = 0;
    unsigned long lastClock = 0; uint64_t cT1 = 0, cT2 = 0, cT3 = 0; bool udpOn = false;
    unsigned long lastCredit = 0;
    bool gotRx = false; unsigned long lastRx = millis();   // V5.5.64: last signal from the master (ping every 2 s on 40002/40003)
    unsigned long lastIter = millis(), lastCtrlRx = millis(), lastDataRx = millis(), lastQuietLog = 0;   // V6.0.22: diagnostics
    while (!zs.stopReq && ctrl.connected()) {
      // V6.0.22: slave loop stuck > 1 s (if it is the slave not reading, the master is not to blame)
      { unsigned long nowI = millis(); if (nowI - lastIter > 1000) sysLog("ZONE", "slave loop stuck " + String(nowI - lastIter) + " ms (sends skipped " + String(zsSendDrops) + ")"); lastIter = nowI; }
      // V6.0.22: warning after 5 s without anything from the master (before leaving), saying which channel is silent
      if (gotRx && millis() - lastRx > 5000 && millis() - lastQuietLog > 5000) {
        lastQuietLog = millis();
        sysLog("ZONE", "master silent " + String(millis() - lastRx) + " ms | control" + String(millis() - lastCtrlRx) + " ms (" + String(ctrl.available()) + " B) audio" +
                       String(millis() - lastDataRx) + " ms (" + String(data.available()) + " B, " + (data.connected() ? "connected" : "closed") + ") | Ogg cushion " + String(ogAvail()) + " B | RSSI" + String(WiFi.RSSI()));
      }
      // (when setting up, the master may take ~15 s to send the first thing: 30 s until the first message, then 20 s)
      // V6.0.22: 10 -> 20 s (a 4 s Spotify CDN hiccup on the master kicked a Link out of the zone)
      if (millis() - lastRx > (gotRx ? 20000UL : 30000UL)) { sysLog("ZONE", "the master gives no signal: leaving the zone"); break; }
      // --- control
      if (ctrl.available() >= 4) {
        lastRx = millis(); lastCtrlRx = lastRx; gotRx = true;
        if (!readFrame(ctrl, f, 2000)) break;
        ApMsg m = parseEnvelope(f);
        if (m.name.indexOf("SetClockMaster") != -1) {
          size_t i = 0; int fn, wt; uint64_t v; const uint8_t* p; size_t pl;
          while (pbRead(m.body, m.bodyLen, i, fn, wt, v, p, pl)) if (fn == 2 && wt == 0) zs.clockPort = v;
          if (!udpOn) { zoneUdp.begin(0); udpOn = true; }
          sysLog("ZONE", "master clock" + zs.masterIp + ":" + String(zs.clockPort));
        } else if (m.name.indexOf("SetURL") != -1) {
          size_t i = 0; int fn, wt; uint64_t v; const uint8_t* p; size_t pl; String url;
          while (pbRead(m.body, m.bodyLen, i, fn, wt, v, p, pl)) { if (fn == 1 && wt == 2) url = binStr(p, pl); if (fn == 4 && wt == 0) zs.zoneId = v; }
          int c = url.indexOf("://"), c2 = url.indexOf(':', c + 3), q = url.indexOf('?');
          if (c2 > 0) zs.dataPort = url.substring(c2 + 1, q > 0 ? q : url.length()).toInt();
          zsSend(ctrl, apEnvelope(3, m.type, ackBody(m.body, m.bodyLen), m.seq, m.name.c_str()));
          String st; pbFieldV(st, 1, 6); pbFieldV(st, 2, zs.zoneId); pbFieldV(st, 4, 0); pbFieldV(st, 5, 0);
          zsSend(ctrl, apEnvelope(1, 22, st, mySeq++, "AudioServerMsgServerState"));
          sysLog("ZONE", "SetURL" + url.substring(0, 50) + " id=" + String(zs.zoneId));
          if (urlOk) {   // V5.3.3: new stream (another song / "next"): drop EVERYTHING from the previous stream
            zsFlush = true;
            for (int w = 0; w < 200 && zs.decTask; w++) vTaskDelay(pdMS_TO_TICKS(10));
            data.stop(); urlOk = false;
            xSemaphoreTake(og.mx, portMAX_DELAY); og.head = og.tail = 0; xSemaphoreGive(og.mx);
            oggPageSeq = 0; oggGranule = 0; needAnchor = true; audioIdx = 0; zsPktOpen = 0;
            zsSerial = zsSerial + 1; for (int k = 0; k < 8; k++) zsAnchorOk[k] = false;
            if (zsCutSeen) audioEngine.clearRingBuffer();   // V5.5.61: on a natural end the end of the old track is allowed to play
            sysLog("ZONE", zsCutSeen ? "new track by cut: going quiet now" : "new track by natural end: finishing the current one");
            zsCutSeen = false; zsStopped = false;
            zsAudMediaUs = -1; zsDecDead = false;
            zsFlush = false;
            sysLog("ZONE", "new stream: previous audio discarded");
            zsRawReset();
          }
          if (data.connect(zs.masterIp.c_str(), zs.dataPort, 3000)) { data.setNoDelay(true); urlOk = true; dataWanted = false; }
          else { sysLog("ZONE", "master without audio " + String(zs.dataPort) + ": retrying"); dataWanted = true; dataTryMs = millis(); dataTries = 0; }
        } else if (m.name.indexOf("TransportControl") != -1) {
          size_t i = 0; int fn, wt; uint64_t v; const uint8_t* p; size_t pl;
          int64_t tc = 0; int ctl = -1;
          while (pbRead(m.body, m.bodyLen, i, fn, wt, v, p, pl)) { if (fn == 4 && wt == 0) tc = (int64_t)v; if (fn == 1 && wt == 0) ctl = (int)v; }
          // V5.5.61: the PCM queue is emptied only by STOP (cut: next/prev/seek) or a real PAUSE (with a time). The PAUSE at 0 and
          // the new track's PLAY at a NATURAL END do not touch it: what is left of the old track plays fully and the new one follows
          // seamlessly (zsPlayAt aligns it to its time). Before any time change emptied everything (~0.5 s of silence).
          // V6.0.43 (diagnostics): which command the master sends and how much its start moves (timeline jump)
          sysLog("ZONE", "DIAG TransportControl command " + String(ctl) + " (0 stop 1 play 2 pause) start " +
                         String((double)zs.startAtMasterUs / 1e6, 3) + " -> " + String((double)tc / 1e6, 3) + " s (jump " +
                         String((double)(tc - zs.startAtMasterUs) / 1e6, 3) + " s) | aligned " + String(zsPlaying ? "yes" : "no"));
          if (ctl == 0 || (ctl == 2 && tc != 0)) { audioEngine.clearRingBuffer(); zsCutSeen = true; }
          if (ctl == 0) zsStopped = true; else if (ctl == 1) zsStopped = false;   // V5.5.62: STOP = go quiet NOW until PLAY
          else if (ctl < 0 && tc != zs.startAtMasterUs) audioEngine.clearRingBuffer();   // no control field: as before
          zs.startAtMasterUs = tc;
          zsSend(ctrl, apEnvelope(3, m.type, ackBody(m.body, m.bodyLen), m.seq, m.name.c_str()));
          { String st; pbFieldV(st, 1, 3); pbFieldV(st, 2, zs.zoneId); pbFieldV(st, 4, 0); pbFieldV(st, 5, 0);   // like a Bose slave: 3 = starting
            pbFieldB(st, 12, "<?xml version=\"1.0\" encoding=\"UTF-8\" ?><AudioServerMsgTrackData frame_offset=\"0\" byte_offset=\"0\" time_offset=\"0\" latency_microsecs=\"0\" />");
            zsSend(ctrl, apEnvelope(1, 22, st, mySeq++, "AudioServerMsgServerState")); }
          sysLog("ZONE", "TransportControl (start at master clock " + String((double)zs.startAtMasterUs / 1e6, 3) + " s)");
        } else if (m.name.indexOf("SlavePingMsg") != -1) {
          zsSend(ctrl, apEnvelope(1, 55, "", mySeq++, "AudioServerMsgSlavePingResponseMsg"));
        } else {
          sysLog("ZONE", "control:" + m.name);
        }
      }
      // V5.5.58: the audio connection failed (the master briefly had no free TCP connections): retry every 1 s
      // instead of staying silent until the next SetURL.
      if (dataWanted && !urlOk && millis() - dataTryMs > 1000) {
        dataTryMs = millis(); dataTries++;
        if (data.connect(zs.masterIp.c_str(), zs.dataPort, 1500)) {
          data.setNoDelay(true); urlOk = true; dataWanted = false;
          sysLog("ZONE", "master audio connected on retry " + String(dataTries));
        } else if (dataTries >= 20) { dataWanted = false; sysLog("ZONE", "master without audio after 20 retries"); }
      }
      // --- audio
      { static bool dataDownLogged = false;   // V6.0.43 (diagnostics): the master closed the audio without notice
        if (urlOk && !data.connected()) { if (!dataDownLogged) { dataDownLogged = true; sysLog("ZONE", "DIAG the master closed the audio connection (Ogg cushion " + String(ogAvail()) + " B): no reconnection until another SetURL"); } }
        else dataDownLogged = false; }
      if (urlOk && data.connected()) {
        if (millis() - lastCredit > 40 || lastCredit == 0) {
          // 8 KB credits while there is room in the Ogg cushion
          if (og.cap - 1 - ogAvail() > 64 * 1024) {
            String b; pbFieldV(b, 1, 8192); pbFieldV(b, 5, 8192); pbFieldV(b, 6, zs.zoneId);
            zsSend(data, apEnvelope(2, 0, b, dataSeq++, "AudioServerMsgAcceptAudioDataRequest"));
          }
          lastCredit = millis();
        }
        while (data.available() >= 4 && !zs.stopReq) {
          lastRx = millis(); lastDataRx = lastRx;
          if (!readFrame(data, f, 2000)) {
            urlOk = false;
            // V6.0.43 (diagnostics): today there is no reconnection until the next SetURL; log it to know if this is what silences it
            sysLog("ZONE", "DIAG master audio cut (incomplete frame, connection " + String(data.connected() ? "open" : "closed") +
                           ", Ogg cushion " + String(ogAvail()) + " B, RSSI " + String(WiFi.RSSI()) + "): no reconnection until another SetURL");
            break;
          }
          ApMsg m = parseEnvelope(f);
          if (m.name.indexOf("SlavePing") != -1) { zsSend(data, apEnvelope(1, 55, "", dataSeq++, "AudioServerMsgSlavePingResponseMsg")); continue; }
          if (m.cls != 3 || !m.body) continue;
          // body: f5 = block XOR 0xAB
          size_t i = 0; int fn, wt; uint64_t v; const uint8_t* p; size_t pl; const uint8_t* blob = nullptr; size_t bl = 0;
          while (pbRead(m.body, m.bodyLen, i, fn, wt, v, p, pl)) if (fn == 5 && wt == 2) { blob = p; bl = pl; }
          if (!blob) continue;
          std::vector<uint8_t> x(bl); for (size_t k = 0; k < bl; k++) x[k] = blob[k] ^ 0xAB;
          zs.bytesIn += bl;
          zsRawAppend(x.data(), x.size());
          size_t r = 0;
          while (r + 38 <= x.size()) {
            if (!(x[r] == 0 && x[r + 1] == 0 && x[r + 2] == 0xb0 && x[r + 3] == 0x5e)) { r++; continue; }
            uint32_t ln = ((uint32_t)x[r + 4] << 24) | ((uint32_t)x[r + 5] << 16) | ((uint32_t)x[r + 6] << 8) | x[r + 7];
            if (r + 38 + ln > x.size()) break;
            const uint8_t* body = x.data() + r + 38;
            uint8_t kind = x[r + 8];  // 03 start, 02 Vorbis header, 00 audio
            if (zsRecLog < 12) {
              zsRecLog++;
              char hx[3 * 24 + 1]; int hp = 0;
              for (int k = 0; k < 24 && (size_t)k < ln; k++) hp += snprintf(hx + hp, sizeof(hx) - hp, "%02x", body[k]);
              char hh[61]; for (int k = 0; k < 30; k++) snprintf(hh + 2 * k, 3, "%02x", x[r + 8 + k]);
              sysLog("ZONE", "record type" + String(kind) + " length" + String(ln) + " hdr" + String(hh) + " body" + String(hx));
            }
            if (kind == 3 && ln >= 4) {   // V5.3.8: stream start: body[3] = codec (8 Vorbis, 2 MP3)
              int c = body[3];
              if (c != zsCodec) sysLog("ZONE", String("stream codec: ") + (c == 2 ? "MP3" : c == 8 ? "Vorbis" : String(c).c_str()));
              zsCodec = c;
            }
            if (zsCodec == 2) {   // V5.3.8: MP3 radio: one frame per audio record, with its position in µs
              if (kind == 0 && ln > 4 && ln <= 2048 && body[0] == 0xFF && (body[1] & 0xE0) == 0xE0) {
                const uint8_t* h = x.data() + r + 8;
                uint32_t aHi = ((uint32_t)h[2] << 24) | ((uint32_t)h[3] << 16) | ((uint32_t)h[4] << 8) | h[5];
                uint64_t ts = 0; for (int k = 0; k < 8; k++) ts = (ts << 8) | h[10 + k];
                static int64_t mp3LastTs = 0;
                int64_t t = (aHi != 0xffffffffU && ts > 0) ? (int64_t)ts : mp3LastTs + 26122;
                mp3LastTs = t;
                static uint8_t ent[12 + 2048];
                ent[0] = 0x4D; ent[1] = 0x33; ent[2] = ln & 0xff; ent[3] = (ln >> 8) & 0xff;
                for (int k = 0; k < 8; k++) ent[4 + k] = (uint8_t)((uint64_t)t >> (8 * k));
                memcpy(ent + 12, body, ln);
                ogWrite(ent, 12 + ln);
                zs.packets++; zsPktOpen++;
                if (zsPktOpen >= 2 && zs.decTask == NULL && !zsFlush && !zsDecDead) xTaskCreatePinnedToCore(zoneMp3Task, "zoneMp3", 16384, NULL, 3, &zs.decTask, 1);
              }
            } else if ((kind == 2 || kind == 0) && ln >= 176) {
              uint32_t plen = body[116] | (body[117] << 8) | (body[118] << 16) | ((uint32_t)body[119] << 24);
              if (plen > 0 && 176 + plen <= ln) {
                const uint8_t* pkt = body + 176;
                bool hdrPkt = (kind == 2);
                if (hdrPkt && pkt[0] == 0x01) {   // new Vorbis header = new logical stream (new serial)
                  if (zs.packets > 0) zsSerial = zsSerial + 1;
                  oggPageSeq = 0; oggGranule = 0; needAnchor = true; audioIdx = 0; zsAnchorOk[zsSerial & 7] = false;
                  zsAncReset(zsSerial);
                }
                if (!hdrPkt) {
                  // record header: +2 BE64 (0xffffffff…: no mark), +10 BE64 media position in µs
                  const uint8_t* h = x.data() + r + 8;
                  uint32_t aHi = ((uint32_t)h[2] << 24) | ((uint32_t)h[3] << 16) | ((uint32_t)h[4] << 8) | h[5];
                  uint64_t ts = 0; for (int k = 0; k < 8; k++) ts = (ts << 8) | h[10 + k];
                  if (needAnchor && aHi != 0xffffffffU && ts > 0) {
                    zsAnchorUs[zsSerial & 7] = (int64_t)ts - (int64_t)audioIdx * 23220; zsAnchorOk[zsSerial & 7] = true; needAnchor = false;
                    sysLog("ZONE", "media position at start " + String((double)zsAnchorUs[zsSerial & 7] / 1e6, 3) + " s (packet" + String(audioIdx) + ")");
                  }
                  zsAncNote(zsSerial, audioIdx, pkt, plen, (aHi != 0xffffffffU && ts > 0) ? (int64_t)ts : -1);   // V5.5.62
                  audioIdx++;
                }
                oggPutPacket(pkt, plen, hdrPkt && pkt[0] == 0x01, hdrPkt);
                zs.packets++;
                zsPktOpen++;
                if (zsPktOpen >= 4 && zs.decTask == NULL && !zsFlush && !zsDecDead) xTaskCreatePinnedToCore(zoneDecoderTask, "zoneDec", 12288, NULL, 3, &zs.decTask, 1);
              }
            }
            r += 38 + ln;
          }
        }
      }
      // --- V5.3: report to the master every 1 s, like a Bose slave (without this the master removes us after 60 s)
      if (zsPlaying && millis() - lastReport >= 1000) {
        lastReport = millis();
        if (!reportedPlay) { reportedPlay = true; zsSend(ctrl, apEnvelope(1, 28, hexToBin("0800"), mySeq++, "AudioServerMsgSuspendState")); }
        int64_t tOff = 0;
        if (zsAudMediaUs >= 0) tOff = (zsAudMediaUs + ((int64_t)esp_timer_get_time() - zsAudLocalUs)) / 1000;
        if (tOff < 0) tOff = 0;
        uint64_t fOff = zsDecFrames / 512, bOff = zsOggConsumed;
        String xml = "<?xml version=\"1.0\" encoding=\"UTF-8\" ?><AudioServerMsgTrackData frame_offset=\"" + String((uint32_t)fOff) + "\" byte_offset=\"" +
                     String((uint32_t)bOff) + "\" time_offset=\"" + String((uint32_t)tOff) + "\" latency_microsecs=\"0\" />";
        String st; pbFieldV(st, 1, 4); pbFieldV(st, 2, zs.zoneId); pbFieldV(st, 4, (uint64_t)tOff); pbFieldV(st, 5, bOff); pbFieldB(st, 12, xml);
        zsSend(ctrl, apEnvelope(1, 22, st, mySeq++, "AudioServerMsgServerState"));
        if (!streamSent) { streamSent = true; zsSend(ctrl, apEnvelope(1, 25, hexToBin("0800"), mySeq++, "AudioServerMsgStreamState")); }
      }
      // --- clock
      if (udpOn) {
        int ps = zoneUdp.parsePacket();
        if (ps == 56) {
          uint8_t p[56]; zoneUdp.read(p, 56); uint64_t t4 = (uint64_t)esp_timer_get_time();
          memcpy(clkLast, p, 56); clkHave = true;
          auto rd = [&](int o) { uint64_t v = 0; for (int k = 0; k < 8; k++) v = (v << 8) | p[o + k]; return v; };
          cT1 = rd(16); cT2 = rd(24); cT3 = rd(32);
          if (cT2 && cT3 && cT1 && cT1 <= t4) {
            int64_t off = (((int64_t)cT2 - (int64_t)cT1) + ((int64_t)cT3 - (int64_t)t4)) / 2;
            int64_t rtt = ((int64_t)t4 - (int64_t)cT1) - ((int64_t)cT3 - (int64_t)cT2);
            if (rtt >= 0 && rtt < 500000) {
              clkOff[clkN % 8] = off; clkRtt[clkN % 8] = rtt; clkN++;
              int nn = clkN < 8 ? clkN : 8, best = 0;
              for (int k = 1; k < nn; k++) if (clkRtt[k] < clkRtt[best]) best = k;
              zs.clockOffsetUs = clkOff[best]; zsBestRttUs = clkRtt[best];
              if (clkN >= 3) zsClockOk = true;
            }
          }
        }
        if (millis() - lastClock > (clkN < 6 ? 400UL : 2000UL)) { lastClock = millis(); clockPing(cT1, cT2, cT3); }
      }
      vTaskDelay(1);
    }
  }
fin:
  // V5.5.64: if NOBODY asked to leave (master off, no signal or connection closed) the zone cleans itself up from the main
  // loop (zoneSlaveLoop): empty zone + zoneUpdated to S_TOUCH_PRO. Before it stayed "in zone" until a removeZoneSlave.
  if (!zs.stopReq) zsMasterLost = true;
  zs.stopReq = true;   // (zsNeedsWipe stays true: the later removeZoneSlave clears to STANDBY)
  ctrl.stop(); data.stop(); zoneUdp.stop();
  for (int w = 0; w < 50 && zs.decTask; w++) vTaskDelay(pdMS_TO_TICKS(20));
  sysLog("ZONE", "end of the zone (packets " + String(zs.packets) + ", " + String(zs.bytesIn / 1024) + " KB)");
  stlink.zoneSlaveAudio = false;
  audioEngine.clearRingBuffer();
  zs.active = false;
  zs.task = NULL;
  vTaskDelete(NULL);
}

static unsigned long zsRestartAt = 0; static bool zsRestartDone = false;   // V5.3.1 (see zoneSlaveRejoinSoon)
static String zsRestartIp, zsRestartMac;
void zoneSlaveStart(const String& masterIp, const String& masterMac) {
  if (zs.active && zs.masterIp == masterIp) return;
  if (zs.masterIp != masterIp) zsRestartDone = false;
  if (zs.active) { zs.stopReq = true; for (int w = 0; w < 100 && zs.active; w++) delay(20); }
  if (!og.buf) { og.cap = 256 * 1024; og.buf = (uint8_t*)heap_caps_malloc(og.cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT); og.mx = xSemaphoreCreateMutex(); oggCrcInit(); }
  if (!og.buf) return;
  // the slave leaves its own audio: the master's plays
  extern void SpPlaybackStopForZone();
  SpPlaybackStopForZone();
  audioEngine.cleanWipe("SPOTIFY");
  stlink.zoneSlaveAudio = true;
  zsNeedsWipe = true;
  stlink.playStatus = "BUFFERING_STATE";
  zs.masterIp = masterIp; zs.masterMac = masterMac; zs.stopReq = false; zs.active = true;
  zs.ctrlPort = 40002; zs.dataPort = 40003; zs.clockPort = 40005;
  sysLog("ZONE", "slave of " + masterIp + " (" + masterMac + ")");
  xTaskCreatePinnedToCore(zoneSlaveTask, "zoneSlave", 12288, NULL, 2, &zs.task, 0);
}

// The master removes us: stop and confirm (like a Bose slave: POST removeZoneSlave with the full list)
void zoneSlaveStop(bool confirmToMaster) {
  zsRestartDone = false; zsRestartAt = 0;   // the master removed us: the next zone can reconnect again
  if (!zs.active && !zsNeedsWipe) return;
  zsNeedsWipe = false;
  String mip = zs.masterIp, mmac = zs.masterMac;
  zs.stopReq = true;
  for (int w = 0; w < 100 && zs.active; w++) delay(20);
  audioEngine.cleanWipe("STANDBY");
  stlink.nowItem = ContentItem();
  if (confirmToMaster && mip.length()) {
    String b = "<?xml version=\"1.0\" encoding=\"UTF-8\" ?><zone master=\"" + mmac + "\" senderIPAddress=\"" + WiFi.localIP().toString() +
               "\"><member ipaddress=\"" + mip + "\">" + mmac + "</member><member ipaddress=\"" + WiFi.localIP().toString() + "\">" + stlink.deviceId + "</member></zone>";
    HTTPClient h; h.setTimeout(2500); h.begin("http://" + mip + ":8090/removeZoneSlave"); h.addHeader("Content-Type", "text/plain"); h.POST(b); h.end();
  }
  sysLog("ZONE", "left the zone of " + mip);
}

// V5.3.1: Bose logs (BoseApp ZoneServiceImpl): if the zone was created with another MAC for our IP (S_TOUCH_PRO's
// radar stores 000000000000), when we connect the master resolves our real MAC, adds us as a NEW slave
// (addZoneSlave) and puts us back in "pending connection" with a 60 s timer; since we are already
// connected another "Slave connected" never arrives and it removes us via RemoveSlaveDueToTimeout. Fix: reconnect ONCE
// ~1.5 s after that addZoneSlave, so the master sees the connection and clears the list.
void zoneSlaveRejoinSoon(const String& masterIp, const String& masterMac) {
  if (!zs.active || zsRestartDone || zs.masterIp != masterIp) return;
  zsRestartDone = true; zsRestartIp = masterIp; zsRestartMac = masterMac; zsRestartAt = millis() + 1500;
  sysLog("ZONE", "the master re-added us while connected: reconnecting in 1.5 s (avoids its 60 s timer)");
}
void zoneSlaveLoop() {
  if (zsMasterLost && !zs.active) {   // V5.5.64 (see the end: in zoneSlaveTask)
    zsMasterLost = false;
    String mip = zs.masterIp;
    zoneSlaveStop(false);              // audio to standby (zsNeedsWipe)
    if (!stlink.zoneIsMaster) { stlink.zoneMaster = ""; stlink.zoneMembersXml = ""; stlink.zoneMasterIp = ""; }
    extern void notifyZone(); extern void notifyNowPlaying();
    notifyZone(); notifyNowPlaying();
    sysLog("ZONE", "master " + mip + " lost: zone cleared and notified");
    return;
  }
  if (!zsRestartAt || millis() < zsRestartAt) return;
  zsRestartAt = 0;
  if (!zs.active || zs.masterIp != zsRestartIp) return;
  zs.stopReq = true; for (int w = 0; w < 100 && zs.active; w++) delay(20);
  zs.active = false;
  zoneSlaveStart(zsRestartIp, zsRestartMac);
  sysLog("ZONE", "reconnected to master " + zsRestartIp);
}

static String clkHex() { if (!clkHave) return ""; String h; char b[3]; for (int i = 0; i < 56; i++) { snprintf(b, 3, "%02x", clkLast[i]); h += b; } return h; }
String zoneSlaveStatus() {
  if (!zsTrimLoaded) { zsLoadTrim(); zsTrimLoaded = true; }
  return String("{\"activa\":") + (zs.active ? "true" : "false") + ",\"maestra\":\"" + zs.masterIp + "\",\"id\":" + String(zs.zoneId) +
         ",\"paquetes\":" + String(zs.packets) + ",\"kb\":" + String(zs.bytesIn / 1024) + ",\"offsetUs\":" + String((double)zs.clockOffsetUs, 0) +
         ",\"colchonOgg\":" + String(og.buf ? ogAvail() : 0) + ",\"oggArmado\":" + String(ogDbgLen) + ",\"relojUltimo\":\"" + clkHex() + "\",\"ahoraLocalUs\":" + String((double)esp_timer_get_time(), 0) +
         ",\"relojOk\":" + (zsClockOk ? "true" : "false") + ",\"rttMs\":" + String((double)zsBestRttUs / 1000.0, 1) +
         ",\"arranqueMaestraS\":" + String((double)zs.startAtMasterUs / 1e6, 3) +
         ",\"posicionInicioS\":" + String(zsAnchorOk[zsSerial & 7] ? (double)zsAnchorUs[zsSerial & 7] / 1e6 : -1.0, 3) +
         ",\"suenaS\":" + String(zsAudMediaUs >= 0 ? (double)(zsAudMediaUs + ((int64_t)esp_timer_get_time() - zsAudLocalUs)) / 1e6 : -1.0, 3) +
         ",\"maestraSuenaS\":" + String(zs.startAtMasterUs ? (double)((int64_t)esp_timer_get_time() + zs.clockOffsetUs - zs.startAtMasterUs) / 1e6 : -1.0, 3) +
         ",\"errorMs\":" + String(zsErrMs, 1) + ",\"quitadas\":" + String(zsDrops) + ",\"repetidas\":" + String(zsDups) +
         ",\"resinc\":" + String(zsResyncs) + ",\"ajusteMs\":" + String(zsTrimMs) + ",\"baseMs\":" + String(ZS_BASE_MS) + ",\"totalMs\":" + String(ZS_BASE_MS + zsTrimMs) + "}";
}
void zoneRawDump(WebServer& s) {
  if (!zsRaw || zsRawLen == 0) { s.send(404, "text/plain", "no data"); return; }
  s.setContentLength(zsRawLen); s.send(200, "application/octet-stream", "");
  s.client().write(zsRaw, zsRawLen);
}
void zoneOggDump(WebServer& s) {
  if (!ogDbg || ogDbgLen == 0) { s.send(404, "text/plain", "no data"); return; }
  s.setContentLength(ogDbgLen); s.send(200, "application/octet-stream", "");
  s.client().write(ogDbg, ogDbgLen);
}

#endif

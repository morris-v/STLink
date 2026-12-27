#ifndef ZONE_MASTER_H
#define ZONE_MASTER_H
// ============================================================================
// STLink V5.4 — MASTER OF A BOSE ZONE (stage 1: MP3 RADIO)
// Data: network captures between two real Bose speakers + their internal logs.
//   * 8090: as master the zone is forwarded to the slaves (setZone / addZoneSlave / removeZoneSlave with
//     senderIPAddress = us, senderIsMaster="true"), just like Bose's ZoneServiceImpl::ForwardZoneRequest.
//   * 40002 control: the slave connects and sends Capabilities/SuspendState/ServerState/ZoneState; the master
//     sends SetClockMasterMsg(IP, 40005), SetURL(stream://IP:40003?...&id=N&force_connect=true) and
//     TransportControl(1, start, id). Ping (SlavePingMsg) every 2 s on 40002 and on 40003.
//   * 40003 audio: the slave requests 8 KB credits (AcceptAudioDataRequest); the master answers with
//     AcceptAudioData {f5 = block XOR 0xAB, f6 0, f9 0, f11 2, f13 id} made of records
//     [00 00 b0 5e][BE length][30 B header][body]:  type 3 (start, body[3] = codec 2 MP3),
//     type 2 (520 B: 03 + zeros), type 0 (ONE MP3 frame; header: 00 01 | 00000480<<32|no. | pos µs | byte | c5622000).
//   * 40005 clock (UDP 56 B): copy the query, +24 T2 (arrived), +32 T3 (leaves), +40 previous T1, +48 previous T3.
//   * Timing: the frame with position T plays at master clock (our esp_timer) start + T. We play it
//     the same way (with the same +90 ms base compensation that measures a Bose's latency).
// Source: only MPEG-1 Layer III 44.1 kHz MP3 radio over http:// (we read it ourselves, not audioLib). Spotify: stage 2.
// ============================================================================
#include <WiFi.h>
#include <WiFiUdp.h>
#include <HTTPClient.h>
#include <vector>
#include <lwip/sockets.h>
#include "zone_slave.h"

static const int ZM_SLOTS = 1200;          // ~31 s of 26 ms frames
static const int ZM_SLOT_BYTES = 1452;     // MPEG-1 L3 max. 1441 B
static const int ZM_MAX_SLAVES = 3;
static const int64_t ZM_LEAD_US = 9000000; // V5.4.10: the radio plays 9 s after it arrives (a Bose master keeps 12-16 s). That way frame f0
// (the one we play in 8.3 s) is already there when the slave requests audio; with 2 s, if the station sent little, the slave
// waited > 5 s, its connection timer expired and it reconnected out of sync.

struct ZmFrame { volatile uint32_t idx; uint16_t len; uint64_t off; };
static ZmFrame* zmF = nullptr; static uint8_t* zmBuf = nullptr;
static volatile uint32_t zmHead = 1;       // next frame number to write (they start at 1: position > 0)
static volatile bool zmActive = false;     // we are master with our own radio
static volatile bool zmStopReq = false;
static volatile int64_t zmStartUs = 0;     // TransportControl f4: local clock at which position 0 plays
static volatile uint32_t zmSession = 200;  // stream id (SetURL id)
// V5.5.1: with Spotify on, ~19 KB of SRAM is left and the network task (8 KB) could not be created. Its stacks go to PSRAM;
// a task with a PSRAM stack cannot delete itself: when done it suspends and zoneMasterStop deletes it.
static TaskHandle_t zmPsT[6]; static int zmPsN = 0;
// V5.5.21: while we are master, SSDP (1900) and UDP diagnostics (40099) are closed so 2 slaves fit in
// the core's 16 sockets (with 1 slave we were already at 15/16; 2 slaves did not fit).
volatile bool zmLean = false;
volatile int zmSlavesOn = 0;
struct ZmGone { String ip; unsigned long ms = 0; };
static ZmGone zmGone[4];
volatile bool zmAutoEnd = false;   // V5.5.34: no slaves -> the main loop ends the zone
// V6.0.48: slave given up (20 s without coming back) -> the main loop sends it removeZoneSlave. A Bose in a long pause
// only closes the audio and still believes it is in the zone (it kept forwarding its commands to the master).
static char zmKickXml[4][112];
static volatile bool zmKickOn[4] = {false, false, false, false};
static void zmSaveSlaves(const String& xml);   // V5.5.32: connected slaves (the 40099 diagnostics only close with 2+)
static String zmSram() { return String(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024) + " KB (block " + String(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL) / 1024) + ")"; }
static bool zmSpawn(TaskFunction_t f, const char* name, uint32_t stack, UBaseType_t prio, TaskHandle_t* h, int core, bool ps) {
  BaseType_t r = ps ? xTaskCreatePinnedToCoreWithCaps(f, name, stack, NULL, prio, h, core, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)
                    : xTaskCreatePinnedToCore(f, name, stack, NULL, prio, h, core);
  if (r != pdPASS && !ps) { ps = true; r = xTaskCreatePinnedToCoreWithCaps(f, name, stack, NULL, prio, h, core, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT); }
  if (r != pdPASS) { *h = NULL; sysLog("ZONE-M", String("could not create the task ") + name); return false; }
  if (ps && zmPsN < 6) zmPsT[zmPsN++] = *h;
  return true;
}
static bool zmIsPsTask(TaskHandle_t h) { for (int i = 0; i < zmPsN; i++) if (zmPsT[i] == h) return true; return false; }
static void zmTaskEnd() { if (zmIsPsTask(xTaskGetCurrentTaskHandle())) { while (true) vTaskSuspend(NULL); } vTaskDelete(NULL); }
static void zmReapTasks() { delay(30); for (int i = 0; i < zmPsN; i++) if (zmPsT[i]) vTaskDeleteWithCaps(zmPsT[i]); zmPsN = 0; }
static volatile bool zmSessionChanged = false;
static String zmUrl, zmTitle, zmSrc;
static TaskHandle_t zmRadioT = NULL, zmPlayT = NULL, zmNetT = NULL;
static volatile uint32_t zmFramesIn = 0, zmFramesPlayed = 0, zmBlobsOut = 0;
static String zmLastErr;
static inline int64_t zmTs(uint32_t idx) { return (int64_t)idx * 1152LL * 1000000LL / 44100LL; }

// ---------------------------------------------------------------- HTTP messages to the slaves (on the network thread)
struct ZmPost { String ip, path, body; };
static std::vector<ZmPost> zmPosts; static SemaphoreHandle_t zmPostMx = nullptr;
static void zmQueuePost(const String& ip, const String& path, const String& body) {
  if (!zmPostMx) zmPostMx = xSemaphoreCreateMutex();
  xSemaphoreTake(zmPostMx, portMAX_DELAY); zmPosts.push_back({ip, path, body}); xSemaphoreGive(zmPostMx);
}
// V5.5.31: master notification to its slaves (nowPlaying -> /notification). One queued per slave: the new one replaces
// the pending one (they do not pile up if several arrive in a row).
void zoneMasterNotifySlaves(const String& path, const String& body) {
  if (!zmNetT) return;
  String me = WiFi.localIP().toString(), x = stlink.zoneMembersXml; int p = 0;
  if (!zmPostMx) zmPostMx = xSemaphoreCreateMutex();
  while ((p = x.indexOf("ipaddress=\"", p)) != -1) {
    p += 11; String ip = x.substring(p, x.indexOf('"', p)); if (ip == me || ip.length() < 7) continue;
    xSemaphoreTake(zmPostMx, portMAX_DELAY);
    bool rep = false; for (auto& q : zmPosts) if (q.ip == ip && q.path == path) { q.body = body; rep = true; break; }
    if (!rep) zmPosts.push_back({ip, path, body});
    xSemaphoreGive(zmPostMx);
  }
}
static void zmFlushPosts() {
  if (!zmPostMx) return;
  while (true) {
    ZmPost p;
    xSemaphoreTake(zmPostMx, portMAX_DELAY);
    if (zmPosts.empty()) { xSemaphoreGive(zmPostMx); return; }
    p = zmPosts.front(); zmPosts.erase(zmPosts.begin());
    xSemaphoreGive(zmPostMx);
    HTTPClient h; h.setConnectTimeout(1500); h.setTimeout(2500); h.begin("http://" + p.ip + ":8090" + p.path);
    h.addHeader("Content-Type", "text/plain"); h.setUserAgent("Bose_Lisa/27.0.6");
    int c = h.POST(p.body); h.end();
    sysLog("ZONE-M", p.path + " -> " + p.ip + " (" + String(c) + ")");
  }
}
// V5.5.58: HTTP notifications go out on their OWN task. Before they went on the zone network thread: if a slave was slow
// to answer (-11 = 2.5 s), that thread neither delivered audio nor accepted connections -> the slave ran
// out of data after next. With a real Bose it did not show because it answers fast.
static TaskHandle_t zmPostT = NULL;
static void zmPostTask(void*) { while (true) { zmFlushPosts(); vTaskDelay(pdMS_TO_TICKS(30)); } }
static void zmPostTaskEnsure() { if (!zmPostT) xTaskCreatePinnedToCore(zmPostTask, "zmPost", 6144, NULL, 1, &zmPostT, 0); }

// ---------------------------------------------------------------- radio reading (raw MP3)
static String zmReadLine(WiFiClient& c, uint32_t toMs) {
  String s; unsigned long t0 = millis();
  while (millis() - t0 < toMs) {
    while (c.available()) { char ch = c.read(); if (ch == '\n') { s.trim(); return s; } if (s.length() < 600) s += ch; }
    if (!c.connected()) break;
    vTaskDelay(pdMS_TO_TICKS(5));
  }
  s.trim(); return s;
}
static bool zmOpen(WiFiClient& c, String url, int redirects) {
  if (!url.startsWith("http://")) { zmLastErr = "http:// only (" + url.substring(0, 40) + ")"; return false; }
  String rest = url.substring(7); int sl = rest.indexOf('/');
  String hp = sl < 0 ? rest : rest.substring(0, sl), path = sl < 0 ? "/" : rest.substring(sl);
  int co = hp.indexOf(':'); String host = co < 0 ? hp : hp.substring(0, co); int port = co < 0 ? 80 : hp.substring(co + 1).toInt();
  if (!c.connect(host.c_str(), port, 5000)) { zmLastErr = "cannot connect " + host; return false; }
  c.print("GET " + path + " HTTP/1.0\r\nHost: " + host + "\r\nUser-Agent: Bose_Lisa/27.0.6\r\nAccept: */*\r\nConnection: close\r\n\r\n");
  String st = zmReadLine(c, 6000);
  String loc;
  while (true) { String l = zmReadLine(c, 4000); if (l.length() == 0) break; if (l.startsWith("Location:") || l.startsWith("location:")) { loc = l.substring(9); loc.trim(); } }
  if ((st.indexOf(" 301") > 0 || st.indexOf(" 302") > 0 || st.indexOf(" 307") > 0) && loc.length() && redirects > 0) { c.stop(); return zmOpen(c, loc, redirects - 1); }
  if (st.indexOf(" 200") < 0) { zmLastErr = "response:" + st.substring(0, 40); return false; }
  return true;
}
static int zmMp3Len(const uint8_t* h) {   // only MPEG-1 Layer III at 44.1 kHz (what Bose sends in a zone)
  if (h[0] != 0xFF || (h[1] & 0xE0) != 0xE0) return 0;
  if (((h[1] >> 3) & 3) != 3 || ((h[1] >> 1) & 3) != 1) return 0;
  static const int br[16] = {0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 0};
  int bri = (h[2] >> 4) & 15, sri = (h[2] >> 2) & 3, pad = (h[2] >> 1) & 1;
  if (!br[bri] || sri != 0) return 0;
  return 144000 * br[bri] / 44100 + pad;
}
static volatile bool zmRadioQuit = false;   // V5.5.24: stop ONLY the radio engine (switch to Spotify with the zone set up)
static volatile bool zmWantSpot = false;    // V5.5.24: start the Spotify engine as soon as cspot plays
static volatile bool zmCutRadio = false;    // V5.5.36: cut the radio stream on the slaves now (radio -> Spotify)
static void zmNewSession() {   // new stream: position from 0 and new start time
  zmHead = 1; zmSession = zmSession + 1; zmStartUs = 0; zmSessionChanged = true;
}
static void zmRadioTask(void*) {
  uint8_t* buf = (uint8_t*)heap_caps_malloc(8192, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  uint64_t byteOff = 0; bool warned48 = false;
  while (!zmStopReq && !zmRadioQuit) {
    WiFiClient c;
    String url = zmUrl;
    if (!buf || !zmOpen(c, url, 3)) { sysLog("ZONE-M", "radio:" + zmLastErr); vTaskDelay(pdMS_TO_TICKS(3000)); continue; }
    sysLog("ZONE-M", "radio connected:" + url.substring(0, 60));
    zmNewSession(); byteOff = 0;
    size_t have = 0; unsigned long lastData = millis();
    while (!zmStopReq && !zmRadioQuit && url == zmUrl && c.connected() && millis() - lastData < 8000) {
      int a = c.available();
      if (a <= 0) { vTaskDelay(pdMS_TO_TICKS(5)); continue; }
      int r = c.read(buf + have, min((size_t)a, (size_t)8192 - have));
      if (r <= 0) continue;
      have += r; lastData = millis();
      size_t p = 0;
      while (p + 4 <= have) {
        int fl = zmMp3Len(buf + p);
        if (fl == 0) {
          if (buf[p] == 0xFF && (buf[p + 1] & 0xE0) == 0xE0 && ((buf[p + 2] >> 2) & 3) == 1 && !warned48) { warned48 = true; sysLog("ZONE-M", "48 kHz radio: not supported yet"); }
          p++; byteOff++; continue;
        }
        if (p + fl + 4 > have) break;   // V5.4.9: wait until the next frame's header is also seen
        if (zmMp3Len(buf + p + fl) == 0) { p++; byteOff++; continue; }   // false sync (FFEx bytes inside the audio)
        uint32_t idx = zmHead; int s = idx % ZM_SLOTS;
        memcpy(zmBuf + (size_t)s * ZM_SLOT_BYTES, buf + p, fl);
        zmF[s].len = fl; zmF[s].off = byteOff; zmF[s].idx = idx;
        if (zmStartUs == 0) zmStartUs = (int64_t)esp_timer_get_time() + ZM_LEAD_US - zmTs(idx);
        zmHead = idx + 1; zmFramesIn++;
        p += fl; byteOff += fl;
      }
      if (p) { memmove(buf, buf + p, have - p); have -= p; }
      if (have >= 8192) have = 0;   // garbage without frames: discard
    }
    c.stop();
    if (!zmStopReq && url == zmUrl) { sysLog("ZONE-M", "radio cut: reconnecting"); vTaskDelay(pdMS_TO_TICKS(1500)); }
  }
  if (buf) heap_caps_free(buf);
  zmRadioT = NULL; zmTaskEnd();
}

// ---------------------------------------------------------------- local playback (decode and play on time)
static void zmPlayTask(void*) {
  static Audio* dummyAudio = nullptr;
  if (!dummyAudio) dummyAudio = new Audio(1);
  MP3Decoder* dec = new MP3Decoder(*dummyAudio);
  int32_t* out = (int32_t*)heap_caps_malloc(1152 * 2 * 4, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  int16_t* pcm = (int16_t*)heap_caps_malloc(1152 * 2 * 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  uint8_t* fr = (uint8_t*)heap_caps_malloc(ZM_SLOT_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!dec || !out || !pcm || !fr || !dec->init(1152 * 2)) { sysLog("ZONE-M", "no memory for the local MP3"); }
  else {
    audioEngine.claimCspotI2S(); stlink.playStatus = "PLAY_STATE";
    uint32_t idx = 0, sess = 0; bool aligned = false; unsigned long lastLog = 0;
    while (!zmStopReq && !zmRadioQuit) {
      if (sess != zmSession) { sess = zmSession; idx = 1; aligned = false; audioEngine.clearRingBuffer(); dec->clear(); }
      if (zmStartUs == 0 || idx >= zmHead) { vTaskDelay(pdMS_TO_TICKS(5)); continue; }
      if (zmHead - idx > ZM_SLOTS - 20) idx = zmHead - 40;
      int s = idx % ZM_SLOTS;
      if (zmF[s].idx != idx) { idx++; continue; }
      // V5.4.10: with a 9 s cushion, wait until 1.5 s before its time to decode (the PCM ring only holds 3 s)
      if (zmStartUs + zmTs(idx) - (int64_t)esp_timer_get_time() > 1500000) { vTaskDelay(pdMS_TO_TICKS(20)); continue; }
      int len = zmF[s].len; memcpy(fr, zmBuf + (size_t)s * ZM_SLOT_BYTES, len);
      int32_t left = len;
      if (dec->decode(fr, &left, out) == 0) {
        int n = (int)dec->getOutputSamples();
        if (n > 0 && n <= 1152) {
          for (int i = 0; i < n * 2; i++) pcm[i] = (int16_t)(out[i] >> 16);
          zsPlayAt2(pcm, n, zmTs(idx), aligned, lastLog, zmStartUs, 0, &zmStopReq);
          zmFramesPlayed++;
        }
      }
      idx++;
    }
  }
  if (dec) delete dec;
  if (out) heap_caps_free(out); if (pcm) heap_caps_free(pcm); if (fr) heap_caps_free(fr);
  zmPlayT = NULL; zmTaskEnd();
}

// ---------------------------------------------------------------- protobuf to binary buffer (large blocks)
static void zbV(std::vector<uint8_t>& o, uint64_t v) { do { uint8_t b = v & 0x7f; v >>= 7; if (v) b |= 0x80; o.push_back(b); } while (v); }
static void zbFV(std::vector<uint8_t>& o, int fn, uint64_t v) { zbV(o, (uint64_t)fn << 3); zbV(o, v); }
static void zbFB(std::vector<uint8_t>& o, int fn, const uint8_t* p, size_t n) { zbV(o, ((uint64_t)fn << 3) | 2); zbV(o, n); o.insert(o.end(), p, p + n); }
static void zbEnv(std::vector<uint8_t>& out, int cls, int type, const std::vector<uint8_t>& body, uint32_t seq, const char* name) {
  std::vector<uint8_t> e; e.reserve(body.size() + 64);
  zbFV(e, 1, cls); zbFV(e, 2, 0); zbFV(e, 3, type); zbFB(e, 6, body.data(), body.size()); zbFV(e, 7, seq); zbFB(e, 8, (const uint8_t*)name, strlen(name));
  uint32_t l = e.size(); out.push_back(l >> 24); out.push_back(l >> 16); out.push_back(l >> 8); out.push_back(l);
  out.insert(out.end(), e.begin(), e.end());
}
static void zmRec(std::vector<uint8_t>& b, const uint8_t* hdr30, const uint8_t* body, uint32_t len) {
  const uint8_t m[4] = {0x00, 0x00, 0xb0, 0x5e}; b.insert(b.end(), m, m + 4);
  b.push_back(len >> 24); b.push_back(len >> 16); b.push_back(len >> 8); b.push_back(len);
  b.insert(b.end(), hdr30, hdr30 + 30); b.insert(b.end(), body, body + len);
}
static void zmRecHeaders(std::vector<uint8_t>& b) {
  uint8_t h[30] = {0}; h[26] = 0xc0;
  h[0] = 3; const uint8_t b3[9] = {0, 0, 0, 2, 0, 0, 0, 0, 0}; zmRec(b, h, b3, 9);
  h[0] = 2; static uint8_t b2[520]; b2[0] = 3; zmRec(b, h, b2, 520);
}
static void zmRecAudio(std::vector<uint8_t>& b, uint32_t idx, uint64_t off) {
  // V5.4.6: like a Bose master with live radio: flag 1, NO mark (0xffffffff<<32 | no.), position 0, stream byte, c0000000
  int s = idx % ZM_SLOTS; uint8_t h[30] = {0};
  h[0] = 0; h[1] = 1;
  uint64_t a = (0xffffffffULL << 32) | idx; for (int k = 0; k < 8; k++) h[2 + k] = a >> (56 - 8 * k);
  for (int k = 0; k < 8; k++) h[18 + k] = off >> (56 - 8 * k);
  h[26] = 0xc0;
  zmRec(b, h, zmBuf + (size_t)s * ZM_SLOT_BYTES, zmF[s].len);
}

// ---------------------------------------------------------------- connected slaves (40002 / 40003 / 40005)
struct ZmSlave {
  bool used = false; IPAddress ip; WiFiClient ctrl, data; bool dataOn = false;
  int rx = 0; bool intro = false; unsigned long connMs = 0, lastPing = 0, lastDPing = 0;
  uint32_t cseq = 1, dseq = 1; int32_t credit = 0; int reqs = 0; uint32_t next = 0, sess = 0; bool hdrSent = false;
  std::vector<uint32_t> rseq; uint32_t pseq = 2, f0 = 0; unsigned long playMs = 0; uint64_t boff = 0, boff0 = 0; bool played = false; unsigned long lastResync = 0;   // V5.4.6 (captured between two Bose speakers)
  std::vector<uint8_t> cb, db, wbuf; uint64_t pT1 = 0, pT3 = 0;
  String mac;   // V5.5.23 (requested from its /info when needed)
  unsigned long lastRxMs = 0; uint32_t ctrlDrops = 0;   // V6.0.24: last time the slave sent something (it answers pings every 2 s)
  uint32_t uid = 0, anch = 0, reqStream = 0; unsigned long pendMs = 0; bool pausedSent = false; bool needEos = false; bool cutDone = false; uint32_t cutSeq = 0; bool cutStopEarly = false; unsigned long stoppedMs = 0; unsigned long natUrlMs = 0; bool natStopper = false;   // V6.0.13   // V5.5: Spotify (V6.0.11 stoppedMs: since when it is STOPPED) (V5.5.61 cutSeq: last cut seen) (stream id on the slave, re-anchor, requested stream)
};
static ZmSlave zmSl[ZM_MAX_SLAVES];
static WiFiServer* zmCtrlSrv = nullptr; static WiFiServer* zmDataSrv = nullptr; static WiFiServer* zmDataSrv2 = nullptr; static WiFiUDP zmClk;
static bool zmTakeFrame(std::vector<uint8_t>& buf, std::vector<uint8_t>& env) {   // [BE length][envelope]
  if (buf.size() < 4) return false;
  uint32_t l = ((uint32_t)buf[0] << 24) | ((uint32_t)buf[1] << 16) | ((uint32_t)buf[2] << 8) | buf[3];
  if (l > 300000) { buf.clear(); return false; }
  if (buf.size() < 4 + l) return false;
  env.assign(buf.begin() + 4, buf.begin() + 4 + l); buf.erase(buf.begin(), buf.begin() + 4 + l);
  return true;
}
static int zmReadAll(WiFiClient& c, std::vector<uint8_t>& b) {
  uint8_t t[1024]; int a, n = 0;
  while ((a = c.available()) > 0) { int r = c.read(t, min(a, 1024)); if (r <= 0) break; b.insert(b.end(), t, t + r); n += r; }
  return n;
}
// V6.0.24: a slave disconnected abruptly (without closing TCP) -> the master kept writing to it: WiFiClient::write
// waits up to 10 s when the send buffer is full, and it did so twice per loop (20 s): no audio for anyone and the
// dead slave never left the zone. Now it only writes if the socket has room (select without waiting).
static bool zmCanSend(WiFiClient& c) { return zsCanSend(c); }   // (zone_slave.h)

static void zmCtrlPrint(ZmSlave& s, const String& m) { if (zmCanSend(s.ctrl)) s.ctrl.print(m); else s.ctrlDrops++; }
static void zmSendCtrlIntro(ZmSlave& s) {
  String ip = WiFi.localIP().toString();
  String b; pbFieldB(b, 1, ip); pbFieldV(b, 2, 40005);
  zmCtrlPrint(s, apEnvelope(2, 56, b, s.cseq++, "AudioServerMsgSetClockMasterMsg"));
  String url = "stream://" + ip + ":40003?no_delay&nonblocking&assuredforwarding&master=true&id=" + String(zmSession) + "&force_connect=true";
  // V5.4.6: live radio like a Bose master: url_is_realtime=1 (f7); TransportControl PAUSE now and PLAY 4 s later
  b = ""; pbFieldB(b, 1, url); pbFieldV(b, 3, 0); pbFieldV(b, 4, zmSession); pbFieldV(b, 7, 1); pbFieldV(b, 9, 120000); pbFieldV(b, 10, 300000);
  pbFieldV(b, 13, 30000); pbFieldV(b, 14, 5000); pbFieldV(b, 15, 5); pbFieldV(b, 26, 0);
  zmCtrlPrint(s, apEnvelope(2, 20, b, s.cseq++, "AudioServerMsgSetURL"));
  b = ""; pbFieldV(b, 1, 2); pbFieldV(b, 7, zmSession);
  zmCtrlPrint(s, apEnvelope(2, 21, b, s.cseq++, "AudioServerMsgTransportControl"));
  // first frame for this slave = the one we will play in ~4.3 s (byte 0 of its stream)
  { int64_t pos = (int64_t)esp_timer_get_time() + 8300000 - zmStartUs; /* V5.4.8: 8 s, some speakers take ~6 s to sync their clock */ s.f0 = pos > 0 ? (uint32_t)(pos * 44100LL / 1152LL / 1000000LL) : 1; if (s.f0 < 1) s.f0 = 1; }
  s.playMs = millis() + 8000; s.boff = 0; s.rseq.clear();
  s.intro = true; s.sess = zmSession; s.hdrSent = false; s.next = s.f0;
  sysLog("ZONE-M", "slave " + s.ip.toString() + ": SetClockMaster + SetURL id=" + String(zmSession) + " + TransportControl");
}
static void zmSendEos(ZmSlave& s, uint32_t oldId);
static void zmSendNewStream(ZmSlave& s) {   // like a Bose master when changing station: stop, new SetURL, prepare, play
  String ip = WiFi.localIP().toString(); String b;
  // V5.5.26 (Spotify<->radio change captured between two Bose speakers): STOP of the old stream + empty EOS on the
  // audio channel + new SetURL (no force) + PAUSE; PLAY afterwards. Without the EOS the slave stayed tied to the old stream.
  uint32_t oldId = s.uid ? s.uid : s.sess;
  pbFieldV(b, 1, 0); pbFieldV(b, 4, (uint64_t)esp_timer_get_time()); pbFieldV(b, 7, oldId);
  zmCtrlPrint(s, apEnvelope(2, 21, b, s.cseq++, "AudioServerMsgTransportControl"));
  zmSendEos(s, oldId); s.uid = 0;
  String url = "stream://" + ip + ":40003?no_delay&nonblocking&assuredforwarding&master=true&id=" + String(zmSession);
  // V5.4.9: same scheme as the initial join (live radio): realtime=1, PAUSE and PLAY afterwards with byte 0 = f0.
  // The slave already has its clock in sync, so ~3 s is enough.
  b = ""; pbFieldB(b, 1, url); pbFieldV(b, 3, 0); pbFieldV(b, 4, zmSession); pbFieldV(b, 7, 1); pbFieldV(b, 9, 120000); pbFieldV(b, 10, 300000);
  pbFieldV(b, 13, 30000); pbFieldV(b, 14, 5000); pbFieldV(b, 15, 5); pbFieldV(b, 26, 0);
  zmCtrlPrint(s, apEnvelope(2, 20, b, s.cseq++, "AudioServerMsgSetURL"));
  b = ""; pbFieldV(b, 1, 2); pbFieldV(b, 7, zmSession);
  zmCtrlPrint(s, apEnvelope(2, 21, b, s.cseq++, "AudioServerMsgTransportControl"));
  { int64_t pos = (int64_t)esp_timer_get_time() + 3300000 - zmStartUs; s.f0 = pos > 0 ? (uint32_t)(pos * 44100LL / 1152LL / 1000000LL) : 1; if (s.f0 < 1) s.f0 = 1; }
  s.playMs = millis() + 3000; s.played = false; s.boff = 0; s.dseq = 1;   // pending requests (rseq) are still valid
  s.sess = zmSession; s.hdrSent = false; s.next = s.f0;
  sysLog("ZONE-M", "slave " + s.ip.toString() + ": new stream id=" + String(zmSession));
}
static void zmFlushW(ZmSlave& s) {   // V5.4.12: writes what is pending without blocking more than ~200 ms
  unsigned long t0 = millis(); size_t w = 0;
  int fd = s.data.fd();
  while (fd >= 0 && w < s.wbuf.size() && millis() - t0 < 200) {
    // V6.0.24: non-blocking send (before data.write could hang for 10 s with a dead slave)
    int r = lwip_send(fd, s.wbuf.data() + w, min((size_t)1460, s.wbuf.size() - w), MSG_DONTWAIT);
    if (r > 0) w += r;
    else if (r < 0 && errno != EAGAIN && errno != EWOULDBLOCK) { s.data.stop(); break; }
    else vTaskDelay(pdMS_TO_TICKS(3));
  }
  if (w) s.wbuf.erase(s.wbuf.begin(), s.wbuf.begin() + w);
}
static void zmSendEos(ZmSlave& s, uint32_t oldId) {   // empty AcceptAudioData with endofstream (like a Bose master)
  if (!s.dataOn) return;
  std::vector<uint8_t> body; zbFV(body, 6, 1); zbFV(body, 9, 0); zbFV(body, 13, oldId);
  uint32_t rs = s.rseq.empty() ? s.dseq : s.rseq.front(); if (!s.rseq.empty()) { s.rseq.erase(s.rseq.begin()); if (s.reqs > 0) s.reqs--; }
  std::vector<uint8_t> out; zbEnv(out, 3, 0, body, rs, "AudioServerMsgAcceptAudioData");
  s.wbuf.insert(s.wbuf.end(), out.begin(), out.end()); zmFlushW(s);
}
static void zmServeData(ZmSlave& s) {
  if (!s.wbuf.empty()) { zmFlushW(s); if (!s.wbuf.empty()) return; }   // finish what is pending first
  if (!s.dataOn || !s.intro || s.reqs <= 0 || s.credit <= 0 || zmStartUs == 0 || s.sess != zmSession) return;
  if (s.next == 0) s.next = s.f0 ? s.f0 : ((zmHead > 40) ? zmHead - 25 : 1);
  // V5.4.9: SIGNED comparison. If the slave's byte 0 (f0) has not arrived from the radio yet, wait. Before, the
  // unsigned subtraction gave a huge number and jumped to zmHead-25 (audio from seconds before) -> offset > 1 s at times.
  if (s.next >= zmHead) return;
  if ((int32_t)(zmHead - s.next) > (ZM_SLOTS - 20)) s.next = zmHead - 25;
  // V5.4.3: like a Bose master: EACH request (8192) is answered with ONE single message of at least what was asked (8.6-13 KB).
  // With two 4 KB messages the slave considered the request lost ("LostRequest: 8192") and its connection
  // timer expired. We wait until there are enough frames before answering.
  size_t need = (size_t)s.credit;
  size_t avail = 0; for (uint32_t i = s.next; i < zmHead && avail < need; i++) avail += zmF[i % ZM_SLOTS].len + 38;
  if (avail + (s.hdrSent ? 0 : 600) < need) return;
  std::vector<uint8_t> blob; blob.reserve(need + 1600);
  if (!s.hdrSent) { zmRecHeaders(blob); s.hdrSent = true; s.boff0 = s.boff; }
  while (blob.size() < need && s.next < zmHead) {
    if (zmF[s.next % ZM_SLOTS].idx == s.next) { zmRecAudio(blob, s.next, s.boff); s.boff += zmF[s.next % ZM_SLOTS].len; }
    s.next++;
  }
  if (blob.empty()) return;
  for (auto& c : blob) c ^= 0xAB;
  std::vector<uint8_t> body; body.reserve(blob.size() + 32);
  bool firstMsg = (s.dseq == 1);
  zbFB(body, 5, blob.data(), blob.size()); zbFV(body, 6, 0); if (firstMsg) zbFV(body, 8, (uint32_t)s.boff0); zbFV(body, 9, 0); zbFV(body, 11, 2); if (firstMsg) zbFV(body, 12, s.boff0); zbFV(body, 13, zmSession);
  // V5.4.6 (captured): the response carries the seq OF THE REQUEST it answers (otherwise the slave ignores it and stops asking)
  uint32_t rs = s.rseq.empty() ? s.dseq : s.rseq.front(); if (!s.rseq.empty()) s.rseq.erase(s.rseq.begin()); s.dseq++;
  std::vector<uint8_t> out; zbEnv(out, 3, 0, body, rs, "AudioServerMsgAcceptAudioData");
  // V5.4.12: a message is NEVER abandoned halfway (cut off, the slave loses track of the stream, reconnects and stays
  // STOPPED). Whatever does not go out now stays in s.wbuf and goes first on the next loop.
  s.wbuf.insert(s.wbuf.end(), out.begin(), out.end());
  zmFlushW(s);
  s.reqs--; zmBlobsOut++;   // one response per request
}
#include "zone_master_spot.h"   // V5.5: master with Spotify
// V5.4.9: UDP 40005 clock on its own high-priority task, blocked on recvfrom. Before it was served inside the
// network loop (which can take up to 1.5 s sending audio): the arrival time (T2) came out late, the slave's clock took
// longer to converge (the slave was late to its PLAY) and its estimate was biased.
static TaskHandle_t zmClkT = NULL;
static void zmClockTask(void*) {
  int fd = lwip_socket(AF_INET, SOCK_DGRAM, 0);
  struct sockaddr_in a; memset(&a, 0, sizeof(a)); a.sin_family = AF_INET; a.sin_port = htons(40005); a.sin_addr.s_addr = htonl(INADDR_ANY);
  if (fd < 0 || lwip_bind(fd, (struct sockaddr*)&a, sizeof(a)) != 0) { sysLog("ZONE-M", "clock: could not open 40005"); if (fd >= 0) lwip_close(fd); zmClkT = NULL; zmTaskEnd(); return; }
  struct timeval tv = {0, 300000}; lwip_setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
  // V5.4.13: VOICE priority on Wi-Fi (DSCP EF/CS7, TOS 0xE0 -> WMM AC_VO) so the clock reply does not
  // wait behind the TCP audio bursts (40003/40030).
  { int tos = 0xE0; lwip_setsockopt(fd, IPPROTO_IP, IP_TOS, &tos, sizeof(tos)); }
  struct Prev { uint32_t ip; uint64_t t1, t3; } prev[ZM_MAX_SLAVES + 2] = {};
  while (!zmStopReq) {
    uint8_t q[64]; struct sockaddr_in from; socklen_t fl = sizeof(from);
    int n = lwip_recvfrom(fd, q, sizeof(q), 0, (struct sockaddr*)&from, &fl);
    uint64_t t2 = esp_timer_get_time();
    if (n != 56) continue;
    Prev* pv = nullptr; for (auto& p : prev) if (p.ip == from.sin_addr.s_addr) { pv = &p; break; }
    if (!pv) for (auto& p : prev) if (p.ip == 0) { p.ip = from.sin_addr.s_addr; pv = &p; break; }
    uint8_t r[56]; memcpy(r, q, 24); memset(r + 24, 0, 32);
    uint64_t t1 = 0; for (int k = 0; k < 8; k++) t1 = (t1 << 8) | q[16 + k];
    for (int k = 0; k < 8; k++) r[24 + k] = t2 >> (56 - 8 * k);
    if (pv && pv->t1) for (int k = 0; k < 8; k++) { r[40 + k] = pv->t1 >> (56 - 8 * k); r[48 + k] = pv->t3 >> (56 - 8 * k); }
    uint64_t t3 = esp_timer_get_time();
    for (int k = 0; k < 8; k++) r[32 + k] = t3 >> (56 - 8 * k);
    lwip_sendto(fd, r, 56, 0, (struct sockaddr*)&from, fl);
    // V5.4.13: like Bose's 'onWire' (T2_adj): the send time reported in the NEXT packet (+48) is the one
    // taken right after handing the packet to the driver, not the one before sending.
    if (pv) { pv->t1 = t1; pv->t3 = esp_timer_get_time(); }
  }
  lwip_close(fd); zmClkT = NULL; zmTaskEnd();
}
static void zmNetTask(void*) {
  // V5.4.5: 40030 = Bose's alternate audio port (no QoS). If the connection on 40003 (assuredforwarding) ever
  // failed, the slave remembers 'Have QOS in URL, REMOVING!' and goes straight to 40030. Same protocol.
  if (!zmCtrlSrv) { zmCtrlSrv = new WiFiServer(40002); zmDataSrv = new WiFiServer(40003); zmDataSrv2 = new WiFiServer(40030); }
  zmCtrlSrv->begin(); zmDataSrv->begin(); zmDataSrv2->begin(); zmCtrlSrv->setNoDelay(true); zmDataSrv->setNoDelay(true); zmDataSrv2->setNoDelay(true);
  sysLog("ZONE-M", "master listening on 40002/40003/40030/40005");
  std::vector<uint8_t> env;
  zmPostTaskEnsure();   // V5.5.58: the /notification messages go out on their own task (this thread no longer waits for the slaves)
  unsigned long zmLastIter = millis();   // V6.0.22: stuck-loop diagnostics (pings every 2 s depend on it)
  static const char* zmStage = "start"; static uint8_t zmStageSl = 0;
  while (!zmStopReq) {
    { unsigned long nowI = millis(); if (nowI - zmLastIter > 1000) sysLog("ZONE-M", "master loop stuck " + String(nowI - zmLastIter) + " ms (last stage: " + zmStage + ", slave " + String(zmStageSl) + ")"); zmLastIter = nowI; }
    zmStage = "top";
    // V5.5.36: radio -> Spotify: cut the slaves now (STOP + EOS of the radio stream); the Spotify stream comes afterwards
    if (zmCutRadio) {
      zmCutRadio = false;
      for (int i = 0; i < ZM_MAX_SLAVES; i++) if (zmSl[i].used && zmSl[i].intro) {
        ZmSlave& z = zmSl[i]; String b; pbFieldV(b, 1, 0); pbFieldV(b, 4, (uint64_t)esp_timer_get_time()); pbFieldV(b, 7, z.sess);
        zmCtrlPrint(z, apEnvelope(2, 21, b, z.cseq++, "AudioServerMsgTransportControl"));
        zmSendEos(z, z.sess); z.cutDone = true; z.lastResync = millis();   // its STOPPED must not trigger another join
        sysLog("ZONE-M", "slave " + z.ip.toString() + ": STOP (radio -> Spotify)");
      }
    }
    // V5.5.24: radio -> Spotify with the zone set up: as soon as cspot plays, Spotify engine and a new join for each slave
    if (zmWantSpot && !zmSpot && !zmActive && stlink.source == "SPOTIFY" && stlink.playStatus == "PLAY_STATE") {
      zmWantSpot = false;
      // V5.5.26: like a Bose master: STOP + EOS of the radio stream, Spotify SetURL, PAUSE and PLAY (zspSendStream non-join)
      for (int i = 0; i < ZM_MAX_SLAVES; i++) if (zmSl[i].used && zmSl[i].intro) { ZmSlave& z = zmSl[i]; z.uid = z.sess; z.needEos = !z.cutDone; z.cutDone = false; z.f0 = 0; z.playMs = 1; z.next = 0; }
      sysLog("ZONE-M", "SRAM with Spotify playing (before the zone engine): " + zmSram());
      zspStart();
    }
    static unsigned long lastMem = 0;
    if (millis() - lastMem > 10000) { lastMem = millis(); sysLog("ZONE-M", "SRAM " + String(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024) + " KB (min " + String(heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL) / 1024) + ", block" + String(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL) / 1024) + ") frames" + String(zmFramesIn) + " played" + String(zmFramesPlayed) + " blocks" + String(zmBlobsOut)); }
    // control connections
    zmStage = "accept";
    WiFiClient nc = zmCtrlSrv->accept();
    if (nc) {
      int k = -1; for (int i = 0; i < ZM_MAX_SLAVES; i++) if (zmSl[i].used && zmSl[i].ip == nc.remoteIP()) k = i;
      if (k < 0) for (int i = 0; i < ZM_MAX_SLAVES; i++) if (!zmSl[i].used) { k = i; break; }
      if (k >= 0) {
        ZmSlave& s = zmSl[k]; s.ctrl.stop(); s.data.stop();
        s = ZmSlave(); s.used = true; s.ip = nc.remoteIP(); s.ctrl = nc; s.ctrl.setNoDelay(true); s.connMs = millis(); s.lastRxMs = s.connMs;
        sysLog("ZONE-M", "slave connected (control) " + s.ip.toString());
      } else nc.stop();
    }
    WiFiClient nd = zmDataSrv->accept();
    if (!nd) nd = zmDataSrv2->accept();
    if (nd) {
      int k = -1; for (int i = 0; i < ZM_MAX_SLAVES; i++) if (zmSl[i].used && zmSl[i].ip == nd.remoteIP()) k = i;
      if (k >= 0) { ZmSlave& z = zmSl[k]; z.data.stop(); z.data = nd; z.data.setNoDelay(true); z.dataOn = true; z.credit = 0; z.reqs = 0; z.db.clear();
        // V5.4.9: new audio connection = new stream for it: headers again, requests and counters at zero; if there was
        // no PLAY yet it restarts from f0 with byte 0; if it was already playing, it continues and the 1st message carries its real byte.
        z.hdrSent = false; z.rseq.clear(); z.dseq = 1; z.pseq = 2; z.wbuf.clear(); if (!z.played) { z.next = z.f0; z.boff = 0; } sysLog("ZONE-M", "slave connected (audio) " + nd.remoteIP().toString()); }
      else nd.stop();
    }
    // clock: V5.4.9 on its own task (zmClockTask)
    { int n = 0; for (int i = 0; i < ZM_MAX_SLAVES; i++) if (zmSl[i].used) n++; zmSlavesOn = n; }
    // V5.5.34: a slave that left (powered off) and did not come back in 20 s: off the zone list, like Bose. If none
    // is left, the zone ends (done by the main loop: zmAutoEnd). Before getZone kept listing it and S_TOUCH_PRO
    // drew it even though it was off.
    for (auto& g : zmGone) if (g.ms && millis() - g.ms > 20000) {
      bool back = false; for (int i = 0; i < ZM_MAX_SLAVES; i++) if (zmSl[i].used && zmSl[i].ip.toString() == g.ip) back = true;
      if (!back) {
        String x = stlink.zoneMembersXml; int a = x.indexOf("<member ipaddress=\"" + g.ip + "\">");
        if (a != -1) {
          int e = x.indexOf("</member>", a);
          if (e != -1) {
            String mx = x.substring(a, e + 9);   // V6.0.48: tell it to leave (main loop)
            for (int k = 0; k < 4; k++) if (!zmKickOn[k] && mx.length() < sizeof(zmKickXml[k])) {
              strncpy(zmKickXml[k], mx.c_str(), sizeof(zmKickXml[k]) - 1); zmKickXml[k][sizeof(zmKickXml[k]) - 1] = 0; zmKickOn[k] = true; break; }
            x.remove(a, e + 9 - a);
          }
          stlink.zoneMembersXml = x;   // (no NVS here: this task has its stack in PSRAM and cannot write flash)
          sysLog("ZONE-M", "slave " + g.ip + " did not come back: out of the zone");
          String me = "<member ipaddress=\"" + WiFi.localIP().toString() + "\">"; String rest = x; int m = rest.indexOf(me);
          if (m != -1) { int e2 = rest.indexOf("</member>", m); if (e2 != -1) rest.remove(m, e2 + 9 - m); }
          if (rest.indexOf("<member") == -1) zmAutoEnd = true; else notifyZone();
        }
      }
      g.ms = 0; g.ip = "";
    }
    // each slave
    for (int i = 0; i < ZM_MAX_SLAVES; i++) {
      ZmSlave& s = zmSl[i]; if (!s.used) continue;
      zmStageSl = i; zmStage = "control";
      // V6.0.24: also considered gone if it sent nothing for 15 s (Links and Bose answer the ping every 2 s)
      bool mute = s.intro && millis() - s.lastRxMs > 15000;
      if (!s.ctrl.connected() || mute) {
        sysLog("ZONE-M", "slave " + s.ip.toString() + (mute ? " silent 15 s (no answer to pings, " + String(s.ctrlDrops) + " sends skipped)" : "") + " left");
        for (auto& g : zmGone) if (!g.ms) { g.ip = s.ip.toString(); g.ms = millis(); break; }   // V5.5.34
        s.ctrl.stop(); s.data.stop(); s = ZmSlave(); continue;
      }
      if (zmReadAll(s.ctrl, s.cb) > 0) s.lastRxMs = millis();
      while (zmTakeFrame(s.cb, env)) {
        ApMsg m = parseEnvelope(env); s.rx++;
        if (m.name.indexOf("ServerState") != -1 && m.body) {
          size_t j = 0; int fn, wt; uint64_t v; const uint8_t* p; size_t pl; int st = -1; uint64_t tOff = 0;
          while (pbRead(m.body, m.bodyLen, j, fn, wt, v, p, pl)) { if (fn == 1 && wt == 0) st = v; if (fn == 4 && wt == 0) tOff = v; }
          if (st == 2) { if (!s.stoppedMs) s.stoppedMs = millis(); } else if (st >= 0) s.stoppedMs = 0;   // V6.0.11
          // V6.0.13: some Bose slaves STOP when they receive the natural-end SetURL (they do not queue it) and stay there. If so: new
          // join right away, and it is flagged so that on the following natural ends it joins directly (1 s earlier).
          if (st == 2 && s.natUrlMs && millis() - s.natUrlMs < 1500) {
            s.natUrlMs = 0; s.natStopper = true; s.stoppedMs = 0; s.lastResync = millis(); s.playMs = 0; s.sess = 0;
            sysLog("ZONE-M", "slave " + s.ip.toString() + " stopped on the natural-end SetURL: immediate join");
          }
          if (st == 2 && s.played && millis() - s.lastResync > 15000) { s.lastResync = millis(); sysLog("ZONE-M", "slave " + s.ip.toString() + " STOPPED: new stream"); s.sess = 0; }
          static unsigned long lastSt = 0;
          // V5.4.10: check that the slave plays the same as we do. Its time_offset (ms) counts from
          // its byte 0 = our frame f0; the expected value is now - (start + ts(f0)). If it drifts > 300 ms, resync.
          if (st == 4 && s.played && tOff > 3000 && !zmSpot) {
            int64_t esperado = ((int64_t)esp_timer_get_time() - zmStartUs - zmTs(s.f0)) / 1000;
            int64_t dif = (int64_t)tOff - esperado;
            static unsigned long lastDif = 0;
            if (millis() - lastDif > 15000) { lastDif = millis(); sysLog("ZONE-M", "slave " + s.ip.toString() + " offset" + String((long)dif) + " ms"); }
            if ((dif > 300 || dif < -300) && millis() - s.lastResync > 20000) {
              // V5.4.11: WARNING ONLY. The automatic resync (s.sess = 0) fired on ONE odd reading (-479 ms),
              // reused the same stream id and the slave kept playing ~10 s of old audio -> 10 s offset.
              s.lastResync = millis(); sysLog("ZONE-M", "slave " + s.ip.toString() + " out of time (" + String((long)dif) + " ms) [warning only]");
            }
          }
          if (st != 4 || millis() - lastSt > 15000) { lastSt = millis(); sysLog("ZONE-M", "slave " + s.ip.toString() + " ServerState " + String(st) + " time_offset " + String((uint32_t)tOff) + " ms (us" + String((double)(esp_timer_get_time() - zmStartUs) / 1000.0, 0) + " ms)"); }
        }
      }
      zmStage = "zspSlaveTick";
      if (zmSpot) zspSlaveTick(s);
      zmStage = "control 2";
      if (!zmSpot && !s.intro && zmStartUs != 0 && (s.rx >= 4 || millis() - s.connMs > 800)) zmSendCtrlIntro(s);
      // V5.5.25: new stream (station change or Spotify -> radio) = the SAME full join that already works when setting up
      // the zone. The short change (zmSendNewStream, never tested) left the slave STOPPED and frozen.
      if (!zmSpot && s.intro && s.sess != zmSession && zmStartUs != 0) zmSendNewStream(s);   // V5.5.26: now with EOS, like a Bose master
      if (!zmSpot && s.intro && s.playMs && millis() >= s.playMs) {   // V5.4.6: PLAY once the slave has a cushion
        s.playMs = 0; s.played = true; String b; pbFieldV(b, 1, 1); pbFieldV(b, 4, (uint64_t)(zmStartUs + zmTs(s.f0))); pbFieldV(b, 7, zmSession);
        zmCtrlPrint(s, apEnvelope(2, 21, b, s.cseq++, "AudioServerMsgTransportControl"));
        sysLog("ZONE-M", "slave " + s.ip.toString() + ": PLAY (frame" + String(s.f0) + ")");
      }
      if (s.intro && millis() - s.lastPing > 2000) { s.lastPing = millis(); zmCtrlPrint(s, apEnvelope(1, 54, "", s.cseq++, "AudioServerMsgSlavePingMsg")); }
      if (s.dataOn) {
        if (!s.data.connected()) { s.dataOn = false; continue; }
        if (zmReadAll(s.data, s.db) > 0) s.lastRxMs = millis();
        while (zmTakeFrame(s.db, env)) {
          ApMsg m = parseEnvelope(env);
          if (m.name.indexOf("AcceptAudioDataRequest") != -1 && m.body) {
            size_t j = 0; int fn, wt; uint64_t v; const uint8_t* p; size_t pl;
            while (pbRead(m.body, m.bodyLen, j, fn, wt, v, p, pl)) {
              if (fn == 1 && wt == 0) { s.credit = (int32_t)v; s.reqs++; s.rseq.push_back(m.seq); }
              if (fn == 6 && wt == 0) s.reqStream = (uint32_t)v;   // V5.5.5: stream it requests (stream_id)
            }
          }
        }
        if (millis() - s.lastDPing > 2000) {
          s.lastDPing = millis();
          std::vector<uint8_t> e, empty; zbEnv(e, 1, 54, empty, s.pseq++, "AudioServerMsgSlavePingMsg"); s.wbuf.insert(s.wbuf.end(), e.begin(), e.end()); zmFlushW(s);
        }
        zmStage = "audio";
        if (zmSpot) zmServeDataSpot(s); else zmServeData(s);
      }
    }
    zmStage = "pause";
    vTaskDelay(pdMS_TO_TICKS(2));
  }
  for (int i = 0; i < ZM_MAX_SLAVES; i++) { zmSl[i].ctrl.stop(); zmSl[i].data.stop(); zmSl[i] = ZmSlave(); }
  zmCtrlSrv->stop(); zmDataSrv->stop(); zmDataSrv2->stop();
  zmFlushPosts();
  zmNetT = NULL; zmTaskEnd();
}

// ---------------------------------------------------------------- start / stop (called from the 8090 API)
static void zmSaveSlaves(const String& xml);
static bool zmIsRadioSrc(const String& s) { return s == "LOCAL_INTERNET_RADIO" || s == "INTERNET_RADIO" || s == "TUNEIN" || s == "UPNP"; }
static void zmStartRadioEngine(bool logout = true) {
  zmRadioQuit = false; zmActive = true; stlink.zoneMasterAudio = true; zmStartUs = 0; zmHead = 1;
  audioEngine.releaseAudioLib();   // we read the radio ourselves (raw MP3 to distribute)
  // V5.4.2: with radio we do not use Spotify: releasing its session frees sockets (the core has only 16 and the master
  // needs 40002 + 40003 + clock + the radio + 2 per slave). When the zone ends it logs in again.
  // V5.5.29: on a Spotify -> radio CHANGE with the zone set up the session is NOT closed (the player already stopped and released
  // the CDN): closing and reopening the cspot session lost ~12 KB of SRAM and then Spotify skipped by itself.
  if (logout) { extern void SpConnectionLogout(); SpConnectionLogout(); }
  zmSpawn(zmRadioTask, "zmRadio", 6144, 2, &zmRadioT, 0, false);
  zmSpawn(zmPlayTask, "zmPlay", 10240, 3, &zmPlayT, 1, false);
}
// V5.5.24: radio -> Spotify with the zone set up (Spotify preset on the master). Only the radio engine stops,
// Spotify logs in again and, once cspot plays, the network thread starts the Spotify engine (zmWantSpot).
bool zoneMasterRadioToSpotify() {
  if (!zmActive || !zmNetT) return false;
  sysLog("ZONE-M", "SRAM before stopping the radio: " + zmSram());
  zmRadioQuit = true;
  for (int w = 0; w < 100 && (zmRadioT || zmPlayT); w++) delay(20);
  delay(100); sysLog("ZONE-M", "SRAM with the radio stopped: " + zmSram());
  zmActive = false; stlink.zoneMasterAudio = false; zmStartUs = 0;
  for (int i = 0; i < ZM_MAX_SLAVES; i++) if (zmSl[i].used) { zmSl[i].playMs = 0; zmSl[i].pausedSent = false; zmSl[i].reqStream = 0; }
  zmWantSpot = true; zmCutRadio = true;   // V5.5.36: the network thread cuts the slaves NOW (STOP + EOS), like a Bose master
  stlink.track = ""; stlink.artist = ""; stlink.album = ""; stlink.artUrl = ""; stlink.stationName = ""; esdk.dirty = true;   // V5.5.35
  extern bool SpConnectionIsLoggedIn();
  if (!SpConnectionIsLoggedIn()) { extern void margeRequestTokenSoon(); margeRequestTokenSoon(); }   // V5.5.29: only if needed
  sysLog("ZONE-M", "zone: radio -> Spotify (waiting for cspot to play)");
  return true;
}
void zoneMasterStart() {
  if (zmActive || zmNetT) return;
  audioEngine.ringForZone();   // V7.0.4: frees 1.4 MB before asking for the zone buffers
  if (!zmF) { zmF = (ZmFrame*)heap_caps_calloc(ZM_SLOTS, sizeof(ZmFrame), MALLOC_CAP_SPIRAM); zmBuf = (uint8_t*)heap_caps_malloc((size_t)ZM_SLOTS * ZM_SLOT_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT); }
  if (!zmF || !zmBuf) { sysLog("ZONE-M", "no PSRAM for the master"); return; }
  zmStopReq = false; zmStartUs = 0; zmHead = 1; zmFramesIn = zmFramesPlayed = zmBlobsOut = 0;
  // V5.4.2: sockets (the core has 16; at rest we use 10). During the zone the TAP console
  // (17000, only for setup) and UPnP (8091) are not needed: they close and come back at the end.
  { extern WiFiServer serverTap; extern WebServer serverUpnp; serverTap.stop(); serverUpnp.stop(); }   // V5.5.37: ZeroConf 8200 is handled by wapiLoop (open like Bose; it only closes with 2+ slaves)
  { extern WiFiUDP ssdpUdp; zmLean = true; ssdpUdp.stop(); }   // V5.5.21 (the 40099 diagnostics close only with zmLean)
  sysLog("ZONE-M", "master start: free SRAM " + String(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024) + " KB (block" + String(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL) / 1024) + " KB)");
  zsLoadTrim();   // V5.4.9: the stored fine trim also applies to the master
  zmSpawn(zmClockTask, "zmClk", 3072, 6, &zmClkT, 0, false);   // internal if it fits (clock latency)
  zmSpawn(zmNetTask, "zmNet", 8192, 2, &zmNetT, 0, true);
  if (zmIsRadioSrc(stlink.source) && stlink.streamUrl.length()) {
    zmUrl = stlink.streamUrl; zmTitle = stlink.stationName; zmSrc = stlink.source;
    zmStartRadioEngine();
    sysLog("ZONE-M", "master with radio: " + zmTitle);
  } else if (stlink.source == "SPOTIFY") {
    zspStart();   // V5.5: Spotify stays in cspot; its Ogg is copied to the slaves
  } else {
    sysLog("ZONE-M", "master: source " + stlink.source + " not distributed yet (MP3 radio and Spotify)");
  }
}
void zoneMasterStop() {
  if (!zmNetT && !zmActive) return;
  bool hadRadio = zmActive; String url = zmUrl, title = zmTitle, src = zmSrc;
  zspStop();
  zmStopReq = true;
  for (int w = 0; w < 150 && (zmNetT || zmRadioT || zmPlayT || zmClkT || zspParseT); w++) delay(20);
  zmReapTasks();
  zmActive = false; stlink.zoneMasterAudio = false; zmSlavesOn = 0;   // V5.5.64: (the [NET] line kept appearing without a zone)
  zmSaveSlaves("");   // V5.4.11: we are no longer anyone's master
  { extern WiFiServer serverTap; extern WebServer serverUpnp; serverTap.begin(); serverUpnp.begin(); }
  { extern WiFiUDP ssdpUdp; zmLean = false; ssdpUdp.beginMulticast(IPAddress(239, 255, 255, 250), 1900); }   // V5.5.21
  sysLog("ZONE-M", "end of master");
  if (hadRadio && url.length()) { audioEngine.cleanWipe(src); audioEngine.startHttpStream(url, title, src); }   // normal radio comes back
  if (hadRadio) { extern void margeRequestTokenSoon(); margeRequestTokenSoon(); }   // log in to Spotify again
}
// Station change while we are master: the zone engine takes it (audio_engine asks)
bool zoneMasterTakeUrl(const String& url, const String& title, const String& src) {
  if (!zmActive && (zmSpot || zmWantSpot) && zmNetT) {   // V5.5.24: Spotify -> radio with the zone set up
    zmWantSpot = false;
    sysLog("ZONE-M", "SRAM before switching to radio: " + zmSram());
    extern void SpPlaybackStopForZone(); SpPlaybackStopForZone();
    zspStop(); for (int w = 0; w < 50 && zspParseT; w++) delay(20);
    zmTitle = title; zmSrc = src; zmUrl = url; stlink.stationName = title; stlink.source = src; stlink.streamUrl = url;
    for (int i = 0; i < ZM_MAX_SLAVES; i++) if (zmSl[i].used) { zmSl[i].playMs = 0; zmSl[i].pausedSent = true; zmSl[i].reqStream = 0; zmSl[i].played = false; zmSl[i].lastResync = millis(); }
    zmStartRadioEngine(false);   // V5.5.29: Spotify session alive
    // V5.5.35: no Spotify leftovers in what is shown (title/artist/cover) and notify NOW (slave screen)
    stlink.track = ""; stlink.artist = ""; stlink.album = ""; stlink.artUrl = ""; stlink.durationSec = 0; stlink.positionSec = 0;
    stlink.playStatus = "PLAY_STATE"; esdk.dirty = true;
    sysLog("ZONE-M", "zone: Spotify -> radio: " + title);
    return true;
  }
  if (!zmActive) return false;
  zmTitle = title; zmSrc = src; stlink.stationName = title; stlink.source = src; stlink.streamUrl = url;
  zmUrl = url;   // zmRadioTask notices it, reconnects and opens a new stream (the slaves receive a new SetURL)
  stlink.track = ""; stlink.artist = ""; stlink.album = ""; stlink.artUrl = ""; esdk.dirty = true;   // V5.5.35
  sysLog("ZONE-M", "new station in the zone: " + title);
  return true;
}
// 8090: forward to the slaves what the controller asked us (app / S_TOUCH_PRO), like Bose's ForwardZoneRequest
// V5.4.11: master farewell like Bose. The slaves are stored in NVS (stzone/esclavas = XML of <member>); at
// boot, if any remain (abrupt restart), removeZoneSlave is sent to them so they stop NOW and are not left hanging.
static void zmSaveSlaves(const String& xml) { Preferences p; p.begin("stzone", false); p.putString("esclavas", xml); p.end(); }
static String zmLoadSlaves() { Preferences p; p.begin("stzone", true); String x = p.getString("esclavas", ""); p.end(); return x; }
void zoneMasterGoodbyeOnBoot() {
  String x = zmLoadSlaves(); if (x.indexOf("<member") == -1) return;
  String me = WiFi.localIP().toString();
  String head = "<?xml version=\"1.0\" encoding=\"UTF-8\" ?><zone master=\"" + stlink.deviceId + "\" senderIPAddress=\"" + me + "\" senderIsMaster=\"true\">";
  int p = 0;
  while ((p = x.indexOf("<member", p)) != -1) {
    int e = x.indexOf("</member>", p); if (e == -1) break;
    String m = x.substring(p, e + 9); p = e + 9;
    int a = m.indexOf("ipaddress=\""); if (a == -1) continue; a += 11; String ip = m.substring(a, m.indexOf('"', a));
    if (ip == me) continue;
    HTTPClient h; h.setTimeout(2000); h.begin("http://" + ip + ":8090/removeZoneSlave"); h.addHeader("Content-Type", "text/plain");
    int c = h.POST(head + m + "</zone>"); h.end();
    sysLog("ZONE-M", "farewell at boot -> " + ip + " (" + String(c) + ")");
  }
  zmSaveSlaves("");
}
// V6.0.48: main loop: removeZoneSlave to the slaves the zone task gave up on
void zoneMasterKickPending() {
  for (int k = 0; k < 4; k++) {
    if (!zmKickOn[k]) continue;
    String m = zmKickXml[k]; zmKickOn[k] = false;
    int a = m.indexOf("ipaddress=\""); if (a == -1) continue; a += 11; String ip = m.substring(a, m.indexOf('"', a));
    String me = WiFi.localIP().toString(); if (ip == me) continue;
    String head = "<?xml version=\"1.0\" encoding=\"UTF-8\" ?><zone master=\"" + stlink.deviceId + "\" senderIPAddress=\"" + me + "\" senderIsMaster=\"true\">";
    HTTPClient h; h.setTimeout(2000); h.begin("http://" + ip + ":8090/removeZoneSlave"); h.addHeader("Content-Type", "text/plain");
    int c = h.POST(head + m + "</zone>"); h.end();
    String x = zmLoadSlaves(); if (x.indexOf(m) != -1) { x.replace(m, ""); zmSaveSlaves(x); }
    sysLog("ZONE-M", "slave " + ip + " given up: told to leave the zone (" + String(c) + ")");
  }
}
void zoneMasterForward(const String& path, const String& membersXml, const String& allMembersXml) {
  String me = WiFi.localIP().toString();
  if (path == "/removeZoneSlave") { String x = zmLoadSlaves(); int q = 0; while ((q = membersXml.indexOf("<member", q)) != -1) { int e = membersXml.indexOf("</member>", q); if (e == -1) break; x.replace(membersXml.substring(q, e + 9), ""); q = e + 9; } zmSaveSlaves(x); }
  else if (path == "/setZone") zmSaveSlaves(allMembersXml);
  else { String x = zmLoadSlaves(); if (x.indexOf(membersXml) == -1) zmSaveSlaves(x + membersXml); }
  String head = "<?xml version=\"1.0\" encoding=\"UTF-8\" ?><zone master=\"" + stlink.deviceId + "\" senderIPAddress=\"" + me + "\" senderIsMaster=\"true\">";
  int p = 0;
  while ((p = membersXml.indexOf("<member", p)) != -1) {
    int e = membersXml.indexOf("</member>", p); if (e == -1) break;
    int a = membersXml.indexOf("ipaddress=\"", p); String ip;
    if (a != -1 && a < e) { a += 11; ip = membersXml.substring(a, membersXml.indexOf('"', a)); }
    p = e + 9;
    if (ip.length() == 0 || ip == me) continue;
    zmQueuePost(ip, path, head + (path == "/setZone" ? allMembersXml : membersXml) + "</zone>");
  }
}
// V5.5.23: really connected slaves (live control) NOT in 'excluir', as <member> with their MAC
String zoneMasterRemainingXml(const String& excluir) {
  String x;
  for (int i = 0; i < ZM_MAX_SLAVES; i++) {
    ZmSlave& s = zmSl[i]; if (!s.used || !s.ctrl.connected()) continue;
    String ip = s.ip.toString(); if (excluir.indexOf("\"" + ip + "\"") != -1) continue;
    if (!s.mac.length()) {
      HTTPClient h; h.setTimeout(1500); h.begin("http://" + ip + ":8090/info");
      if (h.GET() == 200) { String inf = h.getString(); int a = inf.indexOf("deviceID=\""); if (a != -1) { a += 10; s.mac = inf.substring(a, inf.indexOf('"', a)); } }
      h.end();
    }
    if (s.mac.length()) x += "<member ipaddress=\"" + ip + "\">" + s.mac + "</member>";
  }
  return x;
}
String zoneMasterStatus() {
  String o = String("{\"maestra\":") + (zmNetT ? "true" : "false") + ",\"radio\":" + (zmActive ? "true" : "false") +
             ",\"spotify\":" + (zmSpot ? "true" : "false") + ",\"spPaquetes\":" + String(zspPkts) + ",\"spPerdidos\":" + String(zspTapLost) + ",\"spLocal\":" + String(zspLocalSess) +
             ",\"url\":\"" + zmUrl + "\",\"sesion\":" + String(zmSession) + ",\"cuadrosIn\":" + String(zmFramesIn) +
             ",\"tocados\":" + String(zmFramesPlayed) + ",\"bloquesOut\":" + String(zmBlobsOut) +
             ",\"colchonMs\":" + String(zmStartUs ? (long)((zmTs(zmHead) + zmStartUs - (int64_t)esp_timer_get_time()) / 1000) : 0) + ",\"esclavas\":[";
  bool f = true;
  for (int i = 0; i < ZM_MAX_SLAVES; i++) if (zmSl[i].used) {
    o += String(f ? "" : ",") + "{\"ip\":\"" + zmSl[i].ip.toString() + "\",\"audio\":" + (zmSl[i].dataOn ? "true" : "false") + ",\"credito\":" + String(zmSl[i].credit) + ",\"peticiones\":" + String(zmSl[i].reqs) + ",\"siguiente\":" + String(zmSl[i].next) + "}";
    f = false;
  }
  return o + "],\"error\":\"" + zmLastErr + "\"}";
}
#endif

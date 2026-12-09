// ============================================================================
// STLink V5.5 — ZONE MASTER WITH SPOTIFY (included inside zone_master.h)
// Like a Bose master with Spotify (network captures): NON real-time stream (SetURL f7=0), Vorbis audio as it
// arrives from the CDN. Records: type 3 (codec 8), type 2 = the 3 Vorbis headers, type 0 = one Vorbis packet, each with
// the 176 B structure (+116 length, +172 packet no., +168 44100; a Bose slave does not use the page fields).
// The record header carries the POSITION in µs on the first packet of each Ogg page (= granule of the previous
// page); this way the slave aligns by time even if it joins late.
// TransportControl PLAY at = local instant at which sample 0 of the track played (in the past), like a Bose master.
// Source: cspot (STLINK mod 8) copies the Ogg into stlinkOggTap and publishes stlinkPcmPos/stlinkTrackGen.
// Local playback: cspot's PCM is written with zsPlayAt2 on the same timeline.
// ============================================================================
extern "C" {
extern void (*stlinkOggTap)(const uint8_t* data, size_t n, size_t fileOffset);
extern volatile int64_t stlinkPcmPos;
extern volatile uint32_t stlinkTrackGen;
extern volatile bool stlinkWantHeaders;
}
static const int ZSP_SLOTS = 900;            // ~21 s of packets
static const int ZSP_SLOT_BYTES = 2304;
static const int64_t ZSP_LEAD_US = 2000000;  // local audio plays 2 s after decoding (at start)
// fixed lead of local audio on a Spotify master, calibrated by ear against real Bose slaves and other Links:
// 135 ms at first, then 35 ms with the PCM queue emptied on join (V5.5.14), 140 ms with the DMA always fed (V5.5.19),
// 150 ms with the 8 s reserve (V6.0.4) and 180 ms with the "join like next" (V6.0.8, empty reserve).
static const int64_t ZSP_LOCAL_ADV_US = 180000;
static const int64_t ZSP_JOIN_US = 1000000;  // a slave joins with audio that plays >= 1 s from now
struct ZspPkt { volatile uint32_t num; uint16_t len; uint8_t pageStart; uint32_t sess; uint32_t pktNo; int64_t ts; uint64_t boff; };
struct ZspTrack { volatile uint32_t sess = 0; volatile int64_t startUs = 0; volatile uint32_t startSess = 0;
                  uint8_t* hdr[3] = {nullptr, nullptr, nullptr}; uint16_t hlen[3] = {0, 0, 0}; volatile bool hdrOk = false; };
static ZspPkt* zspP = nullptr; static uint8_t* zspBuf = nullptr;
static ZspTrack zspT[4];
static volatile uint32_t zspHead = 1;        // next audio packet index
static volatile bool zmSpot = false;
static uint8_t* zspTap = nullptr; static const size_t ZSP_TAP_CAP = 192 * 1024;
static volatile size_t zspTapW = 0, zspTapR = 0;
static TaskHandle_t zspParseT = NULL;
static volatile uint32_t zspLocalSess = 0;   // session (track) playing locally
static volatile uint32_t zspAnchor = 0;      // goes up when local audio is re-anchored (pause): slaves receive a new stream
static volatile uint32_t zspPkts = 0, zspTapLost = 0;
static volatile bool zspPauseSeen = false;
static volatile bool zspEntryWait = false; static volatile int64_t zspEntryTargetMs = 0; static volatile unsigned long zspEntryWaitMs = 0;   // V6.0.8
// V5.5.16: cspot track (gen) -> session the parser gave it. Local audio takes the session from here (before it counted on its
// own and with a preset change, which opens 2 tracks in a row, it was one session behind -> slave waiting).
static volatile uint16_t zspGenKey[8]; static volatile uint32_t zspGenSess[8];   // V5.5.13: there was a real pause (stlink.playStatus) since the last re-anchor
static ZspTrack& zspTrk(uint32_t sess) { return zspT[sess & 3]; }

// ---------------------------------------------------------------- Ogg copy (cspot thread)
// Ring record: [off u32][n u16][data]. n=0 and off=0xffffffff = "jump allowed" (after a seek/re-read).
// V5.5.3: each record carries cspot's track no. (stlinkTrackGen): a new track is a change of that number,
// NOT a BOS (tremor re-reads the start of the file when opening and that was taken as another track -> slave waiting).
static const int ZSP_TH = 8;
static void zspTapPush(const uint8_t* d, size_t n, uint32_t off) {
  size_t used = zspTapW - zspTapR; if (ZSP_TAP_CAP - used < n + ZSP_TH) { zspTapLost++; return; }
  uint16_t g = (uint16_t)stlinkTrackGen;
  uint8_t h[ZSP_TH] = {(uint8_t)(off >> 24), (uint8_t)(off >> 16), (uint8_t)(off >> 8), (uint8_t)off, (uint8_t)(n >> 8), (uint8_t)n, (uint8_t)(g >> 8), (uint8_t)g};
  for (int i = 0; i < ZSP_TH; i++) zspTap[(zspTapW + i) % ZSP_TAP_CAP] = h[i];
  for (size_t i = 0; i < n; i++) zspTap[(zspTapW + ZSP_TH + i) % ZSP_TAP_CAP] = d[i];
  zspTapW += n + ZSP_TH;
}
// V6.0.8: outside a zone the start of each track is kept (24 KB: Vorbis headers) to join a zone without the CDN
static uint8_t* zspHdrCache = nullptr; static volatile size_t zspHdrLen = 0; static volatile uint32_t zspHdrGen = 0xffffffffu;
static const size_t ZSP_HDR_CAP = 24576;
static void zspTapCb(const uint8_t* d, size_t n, size_t off) {
  // V6.0.10: the copy is ALWAYS kept (also with the zone set up). Before only outside a zone: a track that started
  // with the zone set up was not copied and on re-arming it was re-read from the CDN (11 s stall, the master played first).
  if (d && n) {
    uint32_t g = stlinkTrackGen;
    if (g != zspHdrGen) { zspHdrGen = g; zspHdrLen = 0; }
    if (off == zspHdrLen && off < ZSP_HDR_CAP) {   // only what is contiguous from byte 0
      if (!zspHdrCache) zspHdrCache = (uint8_t*)heap_caps_malloc(ZSP_HDR_CAP, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
      if (zspHdrCache) { size_t c = n < ZSP_HDR_CAP - off ? n : ZSP_HDR_CAP - off; memcpy(zspHdrCache + off, d, c); zspHdrLen = off + c; }
    }
  }
  if (!zmSpot) return;
  if (!zspTap) return;
  if (!d) { zspTapPush(nullptr, 0, 0xffffffffu); return; }
  while (n > 0) { size_t c = n > 16000 ? 16000 : n; zspTapPush(d, c, (uint32_t)off); d += c; n -= c; off += c; }
}

// ---------------------------------------------------------------- Ogg parser -> packets
// Only consecutive pages (page no. +1) or the BOS (no. 0) are accepted: this ignores the probing reads
// of the end that tremor does when opening. After a cspot seek the "jump allowed" mark arrives.
static void zspParseTask(void*) {
  std::vector<uint8_t> acc, pkt; acc.reserve(32768); pkt.reserve(8192);
  uint32_t exp = 0xffffffffu; int64_t lastSeq = -1, prevGran = 0; bool acceptJump = false, havePkt = false;
  int hdrN = 0; uint32_t pktNo = 0; uint64_t boff = 0; uint32_t sess = 0; bool sawAudio = false;
  int32_t curGen = -1; uint32_t sessFirst = 0;   // current cspot track and first stored packet of this session
  static uint8_t* ch = nullptr;   // V5.5.2: in PSRAM (16 KB static in SRAM left Spotify without memory)
  if (!ch) ch = (uint8_t*)heap_caps_malloc(16000, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!ch) { zspParseT = NULL; zmTaskEnd(); return; }
  while (!zmStopReq && zmSpot) {   // V5.5.24: also ends when switching to radio with the zone set up
    if (zspTapR == zspTapW) { vTaskDelay(pdMS_TO_TICKS(5)); continue; }
    uint8_t h[ZSP_TH]; for (int i = 0; i < ZSP_TH; i++) h[i] = zspTap[(zspTapR + i) % ZSP_TAP_CAP];
    uint32_t off = ((uint32_t)h[0] << 24) | ((uint32_t)h[1] << 16) | ((uint32_t)h[2] << 8) | h[3]; size_t n = (h[4] << 8) | h[5];
    int32_t gen = (h[6] << 8) | h[7];
    for (size_t i = 0; i < n; i++) ch[i] = zspTap[(zspTapR + ZSP_TH + i) % ZSP_TAP_CAP];
    zspTapR += n + ZSP_TH;
    bool newTrack = false;
    if (gen != curGen) { newTrack = curGen >= 0; curGen = gen; if (!newTrack && sess == 0) { sess = zmSession; zspGenKey[gen & 7] = gen; zspGenSess[gen & 7] = sess; } }
    if (newTrack) {   // new track in cspot: new session; nothing is accepted until its BOS
      sess = zmSession + 1; zmSession = sess; { ZspTrack& t = zspTrk(sess); t.sess = sess; t.hdrOk = false; }
      zspGenKey[gen & 7] = gen; zspGenSess[gen & 7] = sess;
      hdrN = 0; lastSeq = -1; sawAudio = false; acceptJump = false; sessFirst = 0; acc.clear(); pkt.clear(); havePkt = false; exp = 0xffffffffu;
      sysLog("ZONE-M", "Spotify: new track in the stream (session " + String(sess) + ")");
    }
    if (n == 0) { if (off == 0xffffffffu) acceptJump = true; continue; }
    if (off != exp) { acc.clear(); pkt.clear(); havePkt = false; }   // jump: resync on the next "OggS"
    exp = off + n;
    acc.insert(acc.end(), ch, ch + n);
    size_t p = 0;
    while (true) {
      while (p + 4 <= acc.size() && memcmp(&acc[p], "OggS", 4) != 0) p++;
      if (p + 27 > acc.size()) break;
      int nseg = acc[p + 26]; if (p + 27 + nseg > acc.size()) break;
      size_t body = 0; for (int i = 0; i < nseg; i++) body += acc[p + 27 + i];
      if (p + 27 + nseg + body > acc.size()) break;
      uint8_t typ = acc[p + 5]; int64_t gran = 0; for (int k = 7; k >= 0; k--) gran = (gran << 8) | acc[p + 6 + k];
      uint32_t seq = acc[p + 18] | (acc[p + 19] << 8) | (acc[p + 20] << 16) | ((uint32_t)acc[p + 21] << 24);
      bool bos0 = (typ & 2) && seq == 0, cont = typ & 1;
      bool seqOk = lastSeq >= 0 && seq == (uint32_t)(lastSeq + 1);
      bool ok = bos0 || seqOk || (acceptJump && hdrN >= 3);
      if (ok) {
        if (bos0) {   // start of the file (on open or re-read): same track; what was already stored of it is rewritten
          if (sawAudio && sessFirst) zspHead = sessFirst;
          { ZspTrack& t = zspTrk(sess); t.sess = sess; t.hdrOk = false; }
          hdrN = 0; pktNo = 0; boff = 0; prevGran = 0; sawAudio = false; pkt.clear(); havePkt = false;
        } else if (!seqOk) { pkt.clear(); havePkt = false; prevGran = -1; }   // jump accepted: no position until the next page
        acceptJump = false; lastSeq = seq;
        bool skip = cont && !havePkt;            // continuation of a packet we do not have
        if (!cont && havePkt) { pkt.clear(); havePkt = false; }
        bool firstInPage = !skip; size_t q = p + 27 + nseg;
        for (int i = 0; i < nseg; i++) {
          int sl = acc[p + 27 + i];
          if (!skip) pkt.insert(pkt.end(), &acc[q], &acc[q] + sl);
          q += sl;
          if (sl < 255) {   // end of packet
            if (!skip) {
              pktNo++;
              ZspTrack& t = zspTrk(sess);
              if (hdrN < 3) {
                if (t.hdr[hdrN]) { heap_caps_free(t.hdr[hdrN]); t.hdr[hdrN] = nullptr; }
                t.hdr[hdrN] = (uint8_t*)heap_caps_malloc(pkt.size() + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
                if (t.hdr[hdrN]) { memcpy(t.hdr[hdrN], pkt.data(), pkt.size()); t.hlen[hdrN] = pkt.size(); }
                hdrN++; if (hdrN == 3) t.hdrOk = true;
              } else if (pkt.size() <= (size_t)ZSP_SLOT_BYTES && prevGran >= 0) {
                uint32_t idx = zspHead; int s = idx % ZSP_SLOTS; if (!sessFirst) sessFirst = idx;
                zspP[s].num = 0;
                memcpy(zspBuf + (size_t)s * ZSP_SLOT_BYTES, pkt.data(), pkt.size());
                zspP[s].len = pkt.size(); zspP[s].sess = sess; zspP[s].pktNo = pktNo; zspP[s].boff = boff;
                zspP[s].pageStart = firstInPage ? 1 : 0; zspP[s].ts = firstInPage ? prevGran * 1000000LL / 44100 : -1;
                zspP[s].num = idx; zspHead = idx + 1; boff += pkt.size(); sawAudio = true; zspPkts++;
              }
              firstInPage = false;
            }
            skip = false; pkt.clear(); havePkt = false;
          } else if (!skip) havePkt = true;
        }
        if (gran >= 0 && hdrN >= 3) prevGran = gran;
      }
      p += 27 + nseg + body;
    }
    if (p) acc.erase(acc.begin(), acc.begin() + p);
    if (acc.size() > 65536) acc.clear();
  }
  zspParseT = NULL; zmTaskEnd();
}

// ---------------------------------------------------------------- cspot PCM -> DAC on the zone timeline
bool zoneMasterSpotActive() { return zmSpot; }
size_t zoneMasterSpotPcm(uint8_t* buf, size_t bytes) {
  static uint32_t gen = 0; static bool aligned = false; static unsigned long lastLog = 0; static int64_t prevEndAbs = 0, lastPcmUs = 0;
  int n = bytes / 4; if (n <= 0) return bytes;
  int64_t startS = stlinkPcmPos - n; if (startS < 0) startS = 0;
  int64_t mediaUs = startS * 1000000LL / 44100;
  { // V6.0.7 diagnostics: jumps in cspot's PCM position within the same track (header re-read?)
    static int64_t expS = -1; static uint32_t expGen = 0; static uint8_t nLog = 0;
    if (expGen != stlinkTrackGen || zspLocalSess == 0) { expGen = stlinkTrackGen; expS = -1; nLog = 0; }
    if (expS >= 0 && (startS - expS > 64 || expS - startS > 64) && nLog < 15) {
      nLog++; sysLog("ZONE-M", "cspot PCM jump " + String((long)((startS - expS) * 1000 / 44100)) + " ms at " + String((double)mediaUs / 1e6, 2) + " s");
    }
    expS = startS + n;
  }
  int64_t now = esp_timer_get_time();
  // V6.0.8: joining a zone: the audio cspot already had ahead is dropped until the audio of the point being heard arrives
  // (zspStart requested seekMs there); max. 6 s.
  if (zspEntryWait) {
    int64_t d = mediaUs / 1000 - zspEntryTargetMs;
    if ((d > -1000 && d < 3000) || millis() - zspEntryWaitMs > 6000) {
      zspEntryWait = false; audioEngine.clearRingBuffer();
      sysLog("ZONE-M", "join like next: audio from " + String((double)mediaUs / 1e6, 1) + " s (requested" + String((double)zspEntryTargetMs / 1e3, 1) + " s, wait" + String(millis() - zspEntryWaitMs) + " ms)");
    } else return bytes;
  }
  if (gen != stlinkTrackGen || zspLocalSess == 0) {   // new track in cspot
    gen = stlinkTrackGen;
    uint16_t g16 = (uint16_t)gen;
    for (int w = 0; w < 40 && zspGenKey[g16 & 7] != g16; w++) vTaskDelay(pdMS_TO_TICKS(5));   // the parser is almost always ahead
    uint32_t sess = zspGenKey[g16 & 7] == g16 ? zspGenSess[g16 & 7] : (zspLocalSess == 0 ? zmSession : zspLocalSess + 1);
    ZspTrack& t = zspTrk(sess);
    // right after the previous track (no gap) if that is still in the future; otherwise now + cushion
    // V6.0.4: with a CUT (next/prev/LOAD) the old reserve was already emptied: the new track does NOT wait for its end (with an 8 s
    // reserve next would take 8 s); it is anchored to now + 1.2 s (same as after a pause, so slaves join together).
    extern volatile uint32_t stlinkCutSeq; static uint32_t seenCut = 0;
    bool cut = stlinkCutSeq != seenCut; seenCut = stlinkCutSeq;
    int64_t st = prevEndAbs - mediaUs;
    if (zspLocalSess == 0 || prevEndAbs < now + 300000) st = now + ZSP_LEAD_US - mediaUs;
    else if (cut) { st = now + 1200000 - mediaUs; audioEngine.clearRingBuffer(); }
    // V5.5.14: when JOINING the zone the PCM queue holds earlier audio (off the timeline): empty it, like a pause.
    // V6.0.8: joining = clean start just like a next (zspStart already took cspot back to the point
    // being heard and that audio arrives here): empty reserve, all at now + 2 s. (V6.0.7 kept the reserve and left a
    // fixed offset until the first next.)
    if (zspLocalSess == 0) audioEngine.clearRingBuffer();
    t.startUs = st; t.startSess = sess; zspLocalSess = sess; aligned = false;
    sysLog("ZONE-M", "Spotify: playing locally session " + String(sess) + " (position " + String((double)mediaUs / 1e6, 1) + " s)");
  } else {
    ZspTrack& t = zspTrk(zspLocalSess);
    // V5.5.12: on resume, cspot goes back to the pause point (it does not look "late"): re-anchor if PCM stopped > 0.5 s
    // V5.5.13: the gap only counts after a REAL pause (a cspot network stall caused false re-anchors)
    if (zspPauseSeen && (t.startUs + mediaUs < now - 400000 || now - lastPcmUs > 500000)) {   // after a pause: re-anchor and notify
      zspPauseSeen = false; audioEngine.clearRingBuffer();   // V5.5.14: no old audio from before the pause
      t.startUs = now + 1200000 - mediaUs; aligned = false; zspAnchor = zspAnchor + 1;   // V5.5.11: 1.2 s so the slave starts together
      sysLog("ZONE-M", "Spotify: re-anchored after pause (position " + String((double)mediaUs / 1e6, 1) + " s)");
    }
    // V6.0.5: CDN STALL of several seconds (when setting up the zone cspot re-reads the start of the file and one GET
    // took 11 s): local audio ended 9 s late and zsPlayAt2 dropped audio in chunks for ~5 s to catch up (out of
    // sync at the start). With > 1.5 s of real delay (there was already silence) re-anchor: continue where it was,
    // and the slaves receive PAUSE + PLAY with the new start (zspSlaveTick, "re-anchor without pause").
    else if (t.startUs + mediaUs < now - 1500000) {
      int64_t late = now - (t.startUs + mediaUs);
      audioEngine.clearRingBuffer();
      t.startUs = now + 1200000 - mediaUs; aligned = false; zspAnchor = zspAnchor + 1;
      sysLog("ZONE-M", "Spotify: re-anchored after a stall of " + String((long)(late / 1000)) + " ms (position " + String((double)mediaUs / 1e6, 1) + " s)");
    }
  }
  ZspTrack& t = zspTrk(zspLocalSess);
  zmStartUs = t.startUs;
  // V5.5.3: local audio played ~100 ms late compared to a Bose slave (matched with the slider at -100): fixed here
  zsPlayAt2((int16_t*)buf, n, mediaUs, aligned, lastLog, t.startUs, ZSP_LOCAL_ADV_US, &zmStopReq);
  lastPcmUs = esp_timer_get_time();
  prevEndAbs = t.startUs + mediaUs + (int64_t)n * 1000000LL / 44100;
  return bytes;
}

// ---------------------------------------------------------------- Vorbis records like a Bose master
static void zspStruct(uint8_t* s, uint32_t len, uint32_t pktNo, int hdrIdx) {
  memset(s, 0, 176);
  auto w = [&](int o, uint32_t v) { s[o] = v; s[o + 1] = v >> 8; s[o + 2] = v >> 16; s[o + 3] = v >> 24; };
  w(4, 0x41da50); w(112, 0x41567c); w(116, len); w(128, 1); w(168, 44100); w(172, pktNo);
  if (hdrIdx >= 0) { w(100, hdrIdx == 0 ? 0x38 : 0x64); w(132, hdrIdx == 0 ? 1 : 0); }
  else { w(8, 0x1061); w(12, 4); }
}
static void zspRecHeaders(std::vector<uint8_t>& b, ZspTrack& t) {
  uint8_t h[30] = {0}; h[26] = 0xc0;
  h[0] = 3; const uint8_t b3[9] = {0, 0, 0, 8, 0, 0, 0, 0, 0}; zmRec(b, h, b3, 9);   // codec 8 = Vorbis
  h[0] = 2;
  for (int i = 0; i < 3; i++) {
    std::vector<uint8_t> body(176 + t.hlen[i]); zspStruct(body.data(), t.hlen[i], i + 1, i); memcpy(body.data() + 176, t.hdr[i], t.hlen[i]);
    zmRec(b, h, body.data(), body.size());
  }
}
static void zspRecAudio(std::vector<uint8_t>& b, uint32_t idx) {
  int s = idx % ZSP_SLOTS; ZspPkt& p = zspP[s]; uint8_t h[30] = {0};
  bool ts = p.pageStart && p.ts >= 0;
  h[0] = 0; h[1] = p.pageStart;
  uint64_t a = ((ts ? 0x00000400ULL : 0xffffffffULL) << 32) | p.pktNo; for (int k = 0; k < 8; k++) h[2 + k] = a >> (56 - 8 * k);
  uint64_t tv = ts ? (uint64_t)p.ts : 0; for (int k = 0; k < 8; k++) h[10 + k] = tv >> (56 - 8 * k);
  for (int k = 0; k < 8; k++) h[18 + k] = p.boff >> (56 - 8 * k);
  if (ts) { h[26] = 0xc5; h[27] = 0x62; h[28] = 0x20; } else h[26] = 0xc0;
  std::vector<uint8_t> body(176 + p.len); zspStruct(body.data(), p.len, p.pktNo, -1); memcpy(body.data() + 176, zspBuf + (size_t)s * ZSP_SLOT_BYTES, p.len);
  zmRec(b, h, body.data(), body.size());
}
static void zspSendStream(ZmSlave& s, uint32_t sess, bool first) {   // SetURL (not real time) + PLAY at the start of the track
  ZspTrack& t = zspTrk(sess); String ip = WiFi.localIP().toString(); String b;
  uint32_t uid = sess + 10000 * (zspAnchor % 100);
  if (first) { pbFieldB(b, 1, ip); pbFieldV(b, 2, 40005); zmCtrlPrint(s, apEnvelope(2, 56, b, s.cseq++, "AudioServerMsgSetClockMasterMsg")); }
  // V5.5.7 (captured with Spotify and 'next'): STOP of the old stream, new SetURL, PAUSE, and PLAY 0.4 s later
  // V5.5.61: STOP only if there was a CUT (next/prev/seek/new queue) or it came from radio. On a natural end of the track NOT: the slave
  // finishes what is left of the old track and the new one follows seamlessly (before, a slave went quiet ~0.5 s on each change).
  extern volatile uint32_t stlinkCutSeq;
  bool cut = first || s.needEos || stlinkCutSeq != s.cutSeq || s.natStopper; s.cutSeq = stlinkCutSeq;   // V6.0.14 natStopper: like 'next'
  if (!first && cut) { b = ""; pbFieldV(b, 1, 0); pbFieldV(b, 4, (uint64_t)esp_timer_get_time()); pbFieldV(b, 7, s.uid);
                zmCtrlPrint(s, apEnvelope(2, 21, b, s.cseq++, "AudioServerMsgTransportControl")); b = "";
                if (s.needEos) { s.needEos = false; zmSendEos(s, s.uid); s.hdrSent = false; } }   // V5.5.26: it came from radio
  if (!first) sysLog("ZONE-M", "slave " + s.ip.toString() + (cut ? ": new track by CUT (STOP)" : s.cutStopEarly ? ": new track by CUT (STOP already sent)" : ": new track by natural end (no STOP)"));
  s.cutStopEarly = false;
  s.natUrlMs = (!first && !cut) ? millis() : 0;   // V6.0.13: does it stop with this natural-end SetURL?
  String url = "stream://" + ip + ":40003?no_delay&nonblocking&assuredforwarding&master=true&id=" + String(uid) + (first ? "&force_connect=true" : "");
  b = ""; pbFieldB(b, 1, url); pbFieldV(b, 3, 0); pbFieldV(b, 4, uid); pbFieldV(b, 7, 0); pbFieldV(b, 9, 120000); pbFieldV(b, 10, 300000);
  pbFieldV(b, 13, 30000); pbFieldV(b, 14, 5000); pbFieldV(b, 15, 5); pbFieldV(b, 26, 0);
  zmCtrlPrint(s, apEnvelope(2, 20, b, s.cseq++, "AudioServerMsgSetURL"));
  // V5.5.6: on a new track a Bose slave QUEUES the SetURL until the current one ends; a PLAY of the new session while it is still
  // on the previous one flushes everything ("TransportControl 1 for session 202, we are 201" -> FlushURLPlayback). The PLAY of the
  // new track goes out when its first request carries the new stream_id (zmServeDataSpot).
  b = ""; pbFieldV(b, 1, first ? 1 : 2); pbFieldV(b, 4, first ? (uint64_t)t.startUs : 0); pbFieldV(b, 7, uid);
  zmCtrlPrint(s, apEnvelope(2, 21, b, s.cseq++, "AudioServerMsgTransportControl"));   // join: PLAY; new track: PAUSE
  s.pendMs = millis() + 400;
  // V5.5.4: with a new SetURL the slave goes through STOPPED -> CONNECTING -> BUFFERING by itself; that STOPPED must not
  // trigger another join (an overlapping re-join left it waiting for data without requesting it)
  s.lastResync = millis();
  s.sess = sess; s.uid = uid; s.anch = zspAnchor; s.hdrSent = false; s.next = 0; s.boff = 0; s.dseq = 1; s.played = true; s.intro = true; s.playMs = first ? 0 : 2;
  sysLog("ZONE-M", "slave " + s.ip.toString() + ": Spotify session " + String(sess) + " id " + String(uid) + (first ? " (join)" : " (new track)"));
}
static bool zspReadyFor(uint32_t sess) { ZspTrack& t = zspTrk(sess); return t.sess == sess && t.hdrOk && t.startSess == sess; }
static void zmServeDataSpot(ZmSlave& s) {
  if (!s.wbuf.empty()) { zmFlushW(s); if (!s.wbuf.empty()) return; }
  if (!s.dataOn || !s.intro || s.sess == 0 || s.playMs == 1 || s.reqs <= 0 || s.credit <= 0) return;
  ZspTrack& t = zspTrk(s.sess); if (t.sess != s.sess || !t.hdrOk) return;
  // V5.5.5: a Bose slave keeps requesting the previous track until it finishes playing it ("DataAvailable for previous track:
  // actual 202, expected 201"); the new one is only sent when the request carries its stream_id.
  if (s.reqStream && s.reqStream != s.uid) {
    static unsigned long lastW = 0;
    if (millis() - lastW > 3000) { lastW = millis(); sysLog("ZONE-M", "slave " + s.ip.toString() + " requests stream" + String(s.reqStream) + " (we are at " + String(s.uid) + ")"); }
    if (s.reqStream < s.uid) { s.reqs = 0; s.rseq.clear(); }   // requests for the finished track: no answer
    return;
  }
  if (s.next == 0) {   // first packet: start of a page that plays >= 1 s from now (or the start of the track)
    int64_t pos = (int64_t)esp_timer_get_time() - t.startUs + ZSP_JOIN_US;
    if ((int64_t)esp_timer_get_time() < t.startUs) pos = 0;   // V5.5.8: track that has not started yet -> from the beginning
    uint32_t lo = zspHead > (uint32_t)(ZSP_SLOTS - 10) ? zspHead - (ZSP_SLOTS - 10) : 1;
    for (uint32_t i = lo; i < zspHead; i++) { ZspPkt& p = zspP[i % ZSP_SLOTS]; if (p.num == i && p.sess == s.sess && p.pageStart && p.ts >= 0 && p.ts >= pos) { s.next = i; break; } }
    if (s.next == 0) return;
    // V6.0.7: the master joins keeping its reserve (up to 8 s): the first stored audio plays up to 8 s later and the
    // slave only keeps 3 s -> wait until that audio is < 2.5 s away before sending it
    if (t.startUs + zspP[s.next % ZSP_SLOTS].ts > (int64_t)esp_timer_get_time() + 2500000) { s.next = 0; return; }
    sysLog("ZONE-M", "slave " + s.ip.toString() + ": joins at " + String((double)zspP[s.next % ZSP_SLOTS].ts / 1e6, 2) + " s into the track");
  }
  if ((int32_t)(zspHead - s.next) > (ZSP_SLOTS - 20)) { s.next = 0; return; }   // it fell behind: join again
  size_t need = (size_t)s.credit; bool endTrack = false;
  std::vector<uint8_t> blob; blob.reserve(need + 6000);
  bool hdr = !s.hdrSent; if (hdr) zspRecHeaders(blob, t);
  uint32_t nx = s.next; uint64_t bo = s.boff;
  while (blob.size() < need && nx < zspHead) {
    ZspPkt& p = zspP[nx % ZSP_SLOTS];
    if (p.num != nx) { nx++; continue; }
    if (p.sess != s.sess) { endTrack = true; break; }
    zspRecAudio(blob, nx); bo += p.len; nx++;
  }
  if (blob.size() < need && !endTrack) return;   // wait for more packets (one complete answer per request)
  s.next = nx; s.boff = bo;
  if (hdr) { s.hdrSent = true; s.boff0 = 0; }
  for (auto& c : blob) c ^= 0xAB;
  std::vector<uint8_t> body; body.reserve(blob.size() + 32);
  bool firstMsg = (s.dseq == 1);
  zbFB(body, 5, blob.data(), blob.size()); zbFV(body, 6, endTrack ? 1 : 0); if (firstMsg) zbFV(body, 8, 0); zbFV(body, 9, 0); zbFV(body, 11, 2); if (firstMsg) zbFV(body, 12, 0); zbFV(body, 13, s.uid);
  uint32_t rs = s.rseq.empty() ? s.dseq : s.rseq.front(); if (!s.rseq.empty()) s.rseq.erase(s.rseq.begin()); s.dseq++;
  std::vector<uint8_t> out; zbEnv(out, 3, 0, body, rs, "AudioServerMsgAcceptAudioData");
  s.wbuf.insert(s.wbuf.end(), out.begin(), out.end()); zmFlushW(s);
  s.reqs--; zmBlobsOut++;
  if (endTrack) { s.f0 = s.sess + 1; s.playMs = 1; sysLog("ZONE-M", "slave " + s.ip.toString() + ": end of track " + String(s.sess)); }   // f0 = pending session
}
static void zspSlaveTick(ZmSlave& s) {   // on every network thread loop
  if (!s.intro || s.sess == 0) {          // join (or it left STOPPED): the track playing locally
    if (s.intro || millis() - s.connMs > 800 || s.rx >= 4) { uint32_t ls = zspLocalSess; if (ls && zspReadyFor(ls)) zspSendStream(s, ls, true); }
    return;
  }
  // V5.5.62: CUT (next/prev/seek): STOP to the slave NOW, just like local audio goes quiet at once. Before the STOP went out
  // with the new track's SetURL (~1.5-3 s later) and the slave kept playing the old track meanwhile. The new SetURL
  // arrives later without another STOP (cutSeq already matched). lastResync: its STOPPED must not trigger a new join.
  { extern volatile uint32_t stlinkCutSeq;
    if (stlinkCutSeq != s.cutSeq && (s.playMs == 0 || s.playMs == 1)) {
      s.cutSeq = stlinkCutSeq; s.lastResync = millis();
      String b; pbFieldV(b, 1, 0); pbFieldV(b, 4, (uint64_t)esp_timer_get_time()); pbFieldV(b, 7, s.uid);
      zmCtrlPrint(s, apEnvelope(2, 21, b, s.cseq++, "AudioServerMsgTransportControl"));
      sysLog("ZONE-M", "slave " + s.ip.toString() + ": immediate STOP (cut)");
      s.cutStopEarly = true;
    } }
  // new track: the change is made when the old one finishes playing (0.4 s before the new one starts); with 'next' it is almost now
  // V5.5.16: if the next session never played (2 tracks in a row), jump to the one playing locally
  if (s.playMs == 1 && !zspReadyFor(s.f0) && zspLocalSess > s.f0 && zspReadyFor(zspLocalSess)) s.f0 = zspLocalSess;
  // slave waiting to join a session that no longer plays (no new packets): join the current one
  if (s.playMs == 0 && s.next == 0 && s.sess != zspLocalSess && zspLocalSess > s.sess && zspReadyFor(zspLocalSess)) { zspSendStream(s, zspLocalSess, true); return; }
  // V6.0.12 (after a natural end a Bose slave went quiet for a few seconds): the SetURL went out 0.4 s before the start and
  // the slave had sometimes already finished the old one and was STOPPED (it ignored it). Now it goes out 1.5 s earlier and the
  // PLAY waits for the slave to request the new stream (it already changed track) or for the start time, so the old one is not flushed.
  // V6.0.13: the above did NOT work (that slave stops on the SetURL, it does not queue it). Back to 0.4 s; slaves flagged
  // natStopper join the new track as a join (force_connect + PLAY at its start) 1 s earlier.
  // V6.0.14: the direct join did not work either (it stops the same way). For natStopper slaves the change is done like 'next'
  // (STOP + SetURL + PAUSE + PLAY), which they do follow (see cut in zspSendStream).
  if (s.playMs == 1) { if (zspReadyFor(s.f0) &&(int64_t)esp_timer_get_time() >= zspTrk(s.f0).startUs - 400000) zspSendStream(s, s.f0, false); return; }
  if (s.playMs == 2 && millis() >= s.pendMs && (s.reqStream == s.uid || (int64_t)esp_timer_get_time() >= zspTrk(s.sess).startUs)) {   // PLAY after the PAUSE, like a Bose master
    s.playMs = 0; ZspTrack& t = zspTrk(s.sess); String b; pbFieldV(b, 1, 1); pbFieldV(b, 4, (uint64_t)t.startUs); pbFieldV(b, 7, s.uid);
    zmCtrlPrint(s, apEnvelope(2, 21, b, s.cseq++, "AudioServerMsgTransportControl"));
    sysLog("ZONE-M", "slave " + s.ip.toString() + ": PLAY new track " + String(s.uid));
  }
  // V5.5.10: pause / resume. Pause -> PAUSE to the slave; on resume local audio is re-anchored (new start) and the
  // slave is sent PLAY of the SAME stream with that start (before: a new join, and the slave no longer answered).
  bool paused = stlink.playStatus == "PAUSE_STATE";
  // V6.0.11 (a Bose slave in a zone without playing): on a NATURAL end of track it finished the old one and went STOPPED
  // right when the new SetURL went out; that STOPPED was ignored (lastResync just set) and the slave does not report again:
  // it stayed silent without requesting data. If it stays STOPPED > 4 s while we play here: new join.
  if (s.stoppedMs && millis() - s.stoppedMs > 4000 && s.played && s.playMs == 0 && !s.pausedSent && !paused &&
      millis() - s.lastResync > 4000) {
    sysLog("ZONE-M", "slave " + s.ip.toString() + " has been" + String((millis() - s.stoppedMs) / 1000) + " s STOPPED: new join");
    s.stoppedMs = 0; s.lastResync = millis(); s.sess = 0; return;
  }
  auto tc =[&](int ctl, uint64_t at) { String b; pbFieldV(b, 1, ctl); pbFieldV(b, 4, at); pbFieldV(b, 7, s.uid); zmCtrlPrint(s, apEnvelope(2, 21, b, s.cseq++, "AudioServerMsgTransportControl")); };
  if (paused) zspPauseSeen = true;
  if (paused && !s.pausedSent && s.playMs == 0) { s.pausedSent = true; tc(2, (uint64_t)esp_timer_get_time()); sysLog("ZONE-M", "slave " + s.ip.toString() + ": PAUSE"); return; }
  if (!paused && s.pausedSent) { s.pausedSent = false; s.playMs = 3; s.pendMs = millis() + 2500; return; }   // wait for the re-anchor
  if (s.playMs == 3 && (s.anch != zspAnchor || millis() >= s.pendMs)) {   // V5.5.11: PLAY as soon as local audio sets its start
    s.playMs = 0; s.anch = zspAnchor; tc(1, (uint64_t)zspTrk(s.sess).startUs);
    sysLog("ZONE-M", "slave " + s.ip.toString() + ": PLAY (resume)"); return;
  }
  if (s.playMs == 0 && s.anch != zspAnchor && s.sess == zspLocalSess) {   // re-anchor without pause (stall): PAUSE and PLAY, like a Bose master
    s.anch = zspAnchor; tc(2, (uint64_t)esp_timer_get_time()); tc(1, (uint64_t)zspTrk(s.sess).startUs); sysLog("ZONE-M", "slave " + s.ip.toString() + ": PLAY (re-anchored)"); }
}
static bool zspStart() {
  if (!zspP) { zspP = (ZspPkt*)heap_caps_calloc(ZSP_SLOTS, sizeof(ZspPkt), MALLOC_CAP_SPIRAM); zspBuf = (uint8_t*)heap_caps_malloc((size_t)ZSP_SLOTS * ZSP_SLOT_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT); }
  if (!zspTap) zspTap = (uint8_t*)heap_caps_malloc(ZSP_TAP_CAP, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!zspP || !zspBuf || !zspTap) { sysLog("ZONE-M", "Spotify: no PSRAM"); return false; }
  for (int i = 0; i < ZSP_SLOTS; i++) zspP[i].num = 0;
  for (auto& t : zspT) { t.sess = 0; t.hdrOk = false; t.startUs = 0; t.startSess = 0; }
  zspHead = 1; zspTapW = zspTapR = 0; zspLocalSess = 0; zspPkts = zspTapLost = 0; zmSession = zmSession + 1;
  zspEntryWait = false;
  // V6.0.8: track headers from the copy stored when it was opened (zspTapCb outside a zone) -> WITHOUT asking the CDN.
  // Before stlinkWantHeaders made it re-read the start of the file (2 new GETs) and those requests stalled 2-11 s:
  // the master had no audio when joining and they sounded out of sync until the first next. Pushed BEFORE zmSpot=true
  // (while zmSpot is false the cspot thread does not write to the parser ring).
  bool hdrFromCache = false;
  if (zspHdrCache && zspHdrGen == stlinkTrackGen && zspHdrLen >= 8192) {
    for (size_t o = 0; o < zspHdrLen; o += 4096) { size_t c = zspHdrLen - o > 4096 ? 4096 : zspHdrLen - o; zspTapPush(zspHdrCache + o, c, (uint32_t)o); }
    zspTapPush(nullptr, 0, 0xffffffffu);   // jump allowed: the live stream continues
    hdrFromCache = true;
  }
  zmSpot = true; stlinkOggTap = zspTapCb;
  zmSpawn(zspParseTask, "zspParse", 6144, 2, &zspParseT, 0, true);
  if (!hdrFromCache) stlinkWantHeaders = true;   // cspot re-reads the start of the file: Vorbis headers of the track that was already playing
  sysLog("ZONE-M", "master with Spotify (session " + String(zmSession) + ")" + (hdrFromCache ? " — headers from the copy (" + String((unsigned)zspHdrLen) + " B), no CDN" : String(" — re-reading headers from the CDN")));
  return true;
}
static void zspStop() { zmSpot = false; zspLocalSess = 0; }   // V6.0.8: the hook stays installed (stores headers outside a zone)
static struct ZspTapInit { ZspTapInit() { stlinkOggTap = zspTapCb; } } zspTapInitObj;   // V6.0.8: from boot

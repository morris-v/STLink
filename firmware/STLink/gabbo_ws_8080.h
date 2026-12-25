#ifndef GABBO_WS_8080_H
#define GABBO_WS_8080_H
// ============================================================================
// STLink — WEBSOCKET 8080 ("gabbo" subprotocol), like the speaker's WebServer
//  - Greeting:  <SoundTouchSdkInfo serverVersion="4" serverBuild="trunk r46330 v4 epdbuild hepdswbld04" />
//  - Updates:   <updates deviceID=".."><nowPlayingUpdated>..</..></updates>, <userActivityUpdate deviceID=".." />, ...
//  - Client requests (Bose app / S_TOUCH_PRO WebApp):
//      <msg><header deviceID="" url="volume" method="POST"><request requestID="7"><info type="new"/></request>
//      </header><body><volume>30</volume></body></msg>
//    are served by the SAME dispatcher as 8090 and answered with the same <header> + <body>response</body>.
//  - Masked client frames (RFC 6455), ping/pong and close.
// ============================================================================
#include "stlink_state.h"
#include <WiFi.h>
#include <lwip/sockets.h>
#include <errno.h>
#include <mbedtls/sha1.h>
#include <mbedtls/base64.h>

String wapiDispatch(const String& path, const String& method, const String& body, int& code, const String& clientIp);

#define GABBO_MAX 6
WiFiServer serverGabbo(8080);
struct GabboClient {
  WiFiClient c;
  bool open = false;
  String rx;          // message being assembled (fragments)
};
static GabboClient gabbo[GABBO_MAX];

// V7.0.2: send with a time limit. NetworkClient::write retries 10 times with a 1 s select: a client that stopped
// receiving (phone asleep, out of range) blocked the loop ~10 s per write and the 30 s watchdog rebooted the Link.
// Now, if it does not receive within WS_SEND_MS, it is closed; it reconnects by itself when it is back.
#define WS_SEND_MS 500
static bool wsWriteAll(WiFiClient& c, const uint8_t* p, size_t n, unsigned long t0) {
  while (n > 0) {
    int fd = c.fd();
    if (fd < 0) return false;
    int r = send(fd, p, n, MSG_DONTWAIT);
    if (r > 0) { p += r; n -= r; continue; }
    if (r < 0 && errno != EAGAIN && errno != EWOULDBLOCK) return false;
    if (millis() - t0 >= WS_SEND_MS) return false;
    delay(5);
  }
  return true;
}

static void wsSendFrame(WiFiClient& c, uint8_t opcode, const uint8_t* data, size_t len) {
  if (!c || !c.connected()) return;
  uint8_t hdr[10]; size_t h = 0;
  hdr[h++] = 0x80 | opcode;
  if (len < 126) hdr[h++] = (uint8_t)len;
  else if (len <= 65535) { hdr[h++] = 126; hdr[h++] = (len >> 8) & 0xFF; hdr[h++] = len & 0xFF; }
  else { hdr[h++] = 127; for (int i = 7; i >= 0; i--) hdr[h++] = (i < 4) ? ((len >> (8 * i)) & 0xFF) : 0; }
  unsigned long t0 = millis();
  if (!wsWriteAll(c, hdr, h, t0) || (len && !wsWriteAll(c, data, len, t0))) {
    // half-sent frame = unusable stream: close it (gabboLoop frees the slot)
    sysLog("GABBO", "client " + c.remoteIP().toString() + " is not receiving: disconnecting it (" + String(millis() - t0) + " ms)");
    c.stop();
  }
}
static void wsSendText(WiFiClient& c, const String& s) { wsSendFrame(c, 0x1, (const uint8_t*)s.c_str(), s.length()); }

void wsBroadcast(const String& xml) {
  for (int i = 0; i < GABBO_MAX; i++) if (gabbo[i].open && gabbo[i].c.connected()) wsSendText(gabbo[i].c, xml);
}

static void gabboHandleMessage(int i, const String& m) {
  if (m.indexOf("<msg") == -1 || m.indexOf("<header") == -1) return;
  int hp = m.indexOf("<header");
  String url = xmlAttr(m, hp, "url");
  String method = xmlAttr(m, hp, "method");
  if (method.length() == 0) method = "GET";
  int rp = m.indexOf("<request");
  String reqId = (rp != -1) ? xmlAttr(m, rp, "requestID") : "0";
  String body = "";
  int b1 = m.indexOf("<body>");
  int b2 = m.lastIndexOf("</body>");
  if (b1 != -1 && b2 > b1) body = m.substring(b1 + 6, b2);
  int code = 200;
  String resp = wapiDispatch("/" + url, method, body, code, gabbo[i].c.remoteIP().toString());
  int d = resp.indexOf("?>");
  if (resp.startsWith("<?xml") && d != -1) resp = resp.substring(d + 2);
  String out = "<?xml version=\"1.0\" encoding=\"UTF-8\" ?><msg><header deviceID=\"" + stlink.deviceId + "\" url=\"" + xmlEscape(url) +
               "\" method=\"" + method + "\"><request requestID=\"" + reqId + "\" msgType=\"RESPONSE\"><info type=\"new\" /></request></header><body>" +   // V5.5.67: msgType like the real one
               resp + "</body></msg>";
  wsSendText(gabbo[i].c, out);
}

// Reads a complete frame if it already arrived (does not block more than ~300 ms per frame)
static bool gabboReadFrame(int i) {
  WiFiClient& c = gabbo[i].c;
  if (c.available() < 2) return false;
  uint8_t b0 = c.read(), b1 = c.read();
  bool fin = b0 & 0x80;
  uint8_t op = b0 & 0x0F;
  bool masked = b1 & 0x80;
  uint64_t len = b1 & 0x7F;
  unsigned long t0 = millis();
  auto need = [&](int n) { while (c.available() < n && c.connected() && millis() - t0 < 300) delay(1); return c.available() >= n; };
  if (len == 126) { if (!need(2)) return false; len = ((uint16_t)c.read() << 8) | c.read(); }
  else if (len == 127) { if (!need(8)) return false; len = 0; for (int k = 0; k < 8; k++) len = (len << 8) | c.read(); }
  uint8_t mask[4] = {0, 0, 0, 0};
  if (masked) { if (!need(4)) return false; for (int k = 0; k < 4; k++) mask[k] = c.read(); }
  if (len > 16384) { c.stop(); gabbo[i].open = false; return false; }
  String payload; payload.reserve(len + 1);
  for (uint64_t k = 0; k < len; k++) {
    if (!need(1)) break;
    uint8_t v = c.read();
    if (masked) v ^= mask[k & 3];
    payload += (char)v;
  }
  if (op == 0x8) { wsSendFrame(c, 0x8, nullptr, 0); c.stop(); gabbo[i].open = false; return false; }
  if (op == 0x9) { wsSendFrame(c, 0xA, (const uint8_t*)payload.c_str(), payload.length()); return true; }
  if (op == 0xA) return true;
  if (op == 0x1 || op == 0x0) {
    gabbo[i].rx += payload;
    if (fin) { String msg = gabbo[i].rx; gabbo[i].rx = ""; gabboHandleMessage(i, msg); }
  }
  return true;
}

void gabboBegin() { serverGabbo.begin(); serverGabbo.setNoDelay(true); }

void gabboLoop() {
  if (serverGabbo.hasClient()) {
    WiFiClient nc = serverGabbo.available();
    nc.setTimeout(1);
    String req;
    unsigned long t0 = millis();
    while (millis() - t0 < 800 && nc.connected()) {
      while (nc.available()) { req += (char)nc.read(); if (req.endsWith("\r\n\r\n")) break; }
      if (req.endsWith("\r\n\r\n")) break;
      delay(2);
    }
    int k = req.indexOf("Sec-WebSocket-Key:");
    if (k == -1) k = req.indexOf("sec-websocket-key:");
    if (k == -1) { nc.stop(); }
    else {
      String key = req.substring(k + 18, req.indexOf("\r\n", k)); key.trim();
      String comb = key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
      uint8_t sha[20]; mbedtls_sha1((const unsigned char*)comb.c_str(), comb.length(), sha);
      unsigned char b64[64]; size_t ol = 0; mbedtls_base64_encode(b64, sizeof(b64), &ol, sha, 20); b64[ol] = 0;
      String resp = "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                    "Sec-WebSocket-Accept: " + String((char*)b64) + "\r\n";
      if (req.indexOf("gabbo") != -1) resp += "Sec-WebSocket-Protocol: gabbo\r\n";
      resp += "\r\n";
      nc.print(resp);
      int slot = -1;
      for (int i = 0; i < GABBO_MAX; i++) if (!gabbo[i].open || !gabbo[i].c.connected()) { slot = i; break; }
      if (slot == -1) { // full: the oldest one is replaced
        gabbo[0].c.stop();
        for (int i = 0; i < GABBO_MAX - 1; i++) gabbo[i] = gabbo[i + 1];
        slot = GABBO_MAX - 1;
      }
      gabbo[slot].c = nc;
      gabbo[slot].open = true;
      gabbo[slot].rx = "";
      wsSendText(gabbo[slot].c, "<SoundTouchSdkInfo serverVersion=\"4\" serverBuild=\"trunk r46330 v4 epdbuild hepdswbld04\" />");
      Serial.printf("[GABBO 8080] client %s connected (slot %d)\n", nc.remoteIP().toString().c_str(), slot);
    }
  }
  for (int i = 0; i < GABBO_MAX; i++) {
    if (!gabbo[i].open) continue;
    if (!gabbo[i].c.connected()) { gabbo[i].open = false; gabbo[i].c.stop(); continue; }
    int guard = 0;
    while (gabbo[i].open && gabbo[i].c.available() >= 2 && guard++ < 4) { if (!gabboReadFrame(i)) break; }
  }
}

int gabboClientCount() { int n = 0; for (int i = 0; i < GABBO_MAX; i++) if (gabbo[i].open && gabbo[i].c.connected()) n++; return n; }

#endif

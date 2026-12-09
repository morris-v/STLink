// V5.5.54: ESP32 download speed diagnostics (to tell the ESP's Wi-Fi/TCP apart from TLS/cspot).
//   GET /speedtest?mode=raw|tls|bell&bytes=N&url=<url>
//   raw  = WiFiClient (plain HTTP), tls = WiFiClientSecure (Arduino mbedTLS, certificate not verified),
//   bell = bell::HTTPClient (the same TLS stack cspot uses for the CDN). Requests Range 0..N-1 and measures.
//   Blocks the loop for up to 15 s (feeds the watchdog). Result as text and in /log.
#pragma once
#include <WiFiClientSecure.h>
#include "BellHttpClient.h"

static bool stParseUrl(const String& url, bool& https, String& host, uint16_t& port, String& path) {
  int p = url.indexOf("://"); if (p < 0) return false;
  https = url.startsWith("https");
  String rest = url.substring(p + 3);
  int s = rest.indexOf('/'); String hp = s < 0 ? rest : rest.substring(0, s); path = s < 0 ? "/" : rest.substring(s);
  int c = hp.indexOf(':');
  host = c < 0 ? hp : hp.substring(0, c);
  port = c < 0 ? (https ? 443 : 80) : hp.substring(c + 1).toInt();
  return host.length() > 0;
}

String speedTestRun(const String& mode, const String& url, size_t want) {
  static uint8_t* buf = nullptr;
  if (!buf) buf = (uint8_t*)heap_caps_malloc(4096, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!buf) return "out of memory";
  const uint32_t LIMIT_MS = 15000;
  uint32_t t0 = millis(), tConn = 0, tFirst = 0;
  size_t got = 0; String err;
  int rssi = WiFi.RSSI();
  String range = "bytes=0-" + String((unsigned long)(want - 1));

  if (mode == "bell") {
    try {
      auto r = bell::HTTPClient::get(url.c_str(), {bell::HTTPClient::RangeHeader::range(0, want - 1)});
      tConn = millis() - t0;   // includes connection + TLS + response headers
      size_t total = r->contentLength(); if (total == 0 || total > want) total = want;
      auto& st = r->stream();
      while (got < total && millis() - t0 < LIMIT_MS) {
        size_t n = min((size_t)4096, total - got);
        st.read((char*)buf, n);
        size_t g = st.gcount();
        if (g == 0) { err = "read without data (timeout)"; break; }
        if (!tFirst) tFirst = millis() - t0;
        got += g;
        esp_task_wdt_reset();
      }
    } catch (const std::exception& e) { err = String("exception: ") + e.what(); }
    catch (...) { err = "exception"; }
  } else {
    bool https; String host, path; uint16_t port;
    if (!stParseUrl(url, https, host, port, path)) return "invalid url";
    WiFiClient plain; WiFiClientSecure sec;
    Client* c = &plain;
    if (mode == "tls") { sec.setInsecure(); sec.setTimeout(8); c = &sec; } else plain.setTimeout(8);
    if (!c->connect(host.c_str(), port)) { err = "cannot connect"; }
    else {
      tConn = millis() - t0;
      String req = "GET " + path + " HTTP/1.1\r\nHost: " + host + "\r\nRange: " + range + "\r\nConnection: close\r\nAccept: */*\r\n\r\n";
      c->write((const uint8_t*)req.c_str(), req.length());
      // skip headers
      String line; bool hdrDone = false; int status = 0;
      while (!hdrDone && millis() - t0 < LIMIT_MS) {
        if (!c->connected() && !c->available()) break;
        if (!c->available()) { delay(1); continue; }
        char ch = c->read();
        if (ch == '\n') { if (status == 0 && line.startsWith("HTTP/")) status = line.substring(9, 12).toInt();
                          if (line.length() <= 1) hdrDone = true; line = ""; }
        else line += ch;
      }
      if (!hdrDone) err = "no headers";
      else if (status != 200 && status != 206) err = "HTTP " + String(status);
      while (hdrDone && got < want && millis() - t0 < LIMIT_MS) {
        int a = c->available();
        if (a <= 0) { if (!c->connected()) break; delay(1); continue; }
        int n = c->read(buf, min((size_t)a, (size_t)4096));
        if (n > 0) { if (!tFirst) tFirst = millis() - t0; got += n; }
        esp_task_wdt_reset();
      }
      c->stop();
    }
  }
  uint32_t ms = millis() - t0;
  uint32_t dataMs = (tFirst && ms > tFirst) ? ms - tFirst : 0;
  float kbs = ms ? got / 1024.0f / (ms / 1000.0f) : 0;
  float kbsData = dataMs ? got / 1024.0f / (dataMs / 1000.0f) : 0;
  String out = "speedtest " + mode + ": " + String((unsigned long)got) + " B in " + String(ms) + " ms = " + String(kbs, 1) +
               " KB/s (connection " + String(tConn) + " ms, 1st byte " + String(tFirst) + " ms, data only " + String(kbsData, 1) +
               " KB/s) RSSI " + String(rssi) + " SRAM " + String(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024) + " KB" +
               (err.length() ? " ERROR: " + err : "");
  sysLog("DIAG", out);
  return out;
}

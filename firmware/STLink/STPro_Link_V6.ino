/*
 * ==============================================================================
 * STLink — A REPLICA OF THE "BOSE SOUNDTOUCH WIRELESS LINK ADAPTER" (binky variant)
 * Hardware: ESP32-S3 N16R8 (NiceMCU) + PCM5102A DAC + 6 presets + 4 keys
 *
 * Goal: S_TOUCH_PRO (unchanged) treats it exactly like a real Wireless Link ("SoundDock"): same /info,
 * same sources, native presets, local Marge cloud, Spotify token requested from Marge, console 17000,
 * gabbo WebSocket. The only difference inside: instead of Spotify's proprietary eSDK it runs cspot,
 * wrapped in a layer with the same API (esdk_cspot.h).
 * It also works on its own, without S_TOUCH_PRO, as a Spotify Connect speaker.
 *
 * Files:
 *   stlink_state.h      state, NVS, ContentItem, XML helpers
 *   audio_engine.h      I2S DAC, PSRAM buffer, HTTP radio
 *   esdk_cspot.h        "simulated eSDK": SpConnectionLogin*, SpPlayUri, SpPlayback*, ZeroConf 8200, introspect
 *   marge_client.h      cloud client (S_TOUCH_PRO): registration, account/full, cs3 token, power_on, presets, recents
 *   wapi_8090.h         8090 API identical to the real Link + sources/presets/keys/zone logic
 *   gabbo_ws_8080.h     WebSocket 8080 (notifications + <msg> requests)
 *   upnp_ssdp.h         UPnP MediaRenderer 8091 + SSDP
 *   tap_console_17000.h TAP console (setup / recovery from S_TOUCH_PRO)
 *   buttons_webui.h     physical buttons, local page :80, "Bose ST WLA" portal
 * ==============================================================================
 */
#include <WiFi.h>
#include <ESPmDNS.h>
#include <ArduinoOTA.h>
#include <esp_mac.h>
#include <mbedtls/platform.h>
#include <lwip/etharp.h>
#include <lwip/tcpip.h>
#include <esp_netif.h>
#include <esp_netif_net_stack.h>
#include <lwip/sockets.h>
#include <esp_task_wdt.h>
#include <esp_core_dump.h>
#include <esp_app_desc.h>   // V6.0.36: esp_app_get_elf_sha256 (mark an old core dump)
#include <esp_partition.h>

// V5.2.1: gratuitous ARP every 30 s. A speaker had the Link's IP bound to another device's MAC (stale ARP) and
// could not talk to it (no zone). This way every device on the network updates who owns our IP.
static void garpCb(void*) {
  esp_netif_t* nif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
  struct netif* n = nif ? (struct netif*)esp_netif_get_netif_impl(nif) : nullptr;
  if (n) etharp_gratuitous(n);
}

// V5.0.6: with Spotify playing, internal SRAM dropped to ~11 KB (max block 7 KB): the Arduino core ships
// CONFIG_MBEDTLS_INTERNAL_MEM_ALLOC and each TLS session (CDN, Web API, Marge) eats ~35 KB of internal RAM.
// mbedTLS lets us change its allocator: TLS goes to PSRAM (8 MB) and only falls back to SRAM if there is no room.
extern "C" void (*stlinkCspotLog)(const char*, long);   // V5.5.22: cspot errors (EOF, gaps, CDN) to the log
extern "C" uint32_t (*stlinkRingAheadMs)();   // V6.0.29 (cspot mod 22): PCM buffered but not yet heard, in ms
static void* tlsCalloc(size_t n, size_t size) {
  void* p = heap_caps_calloc(n, size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!p) p = heap_caps_calloc(n, size, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  return p;
}
#include "pins_config.h"
#include "stlink_state.h"
#include "audio_engine.h"
#include "esdk_cspot.h"
#include "marge_client.h"
#include "gabbo_ws_8080.h"
#include "zone_slave.h"
#include "zone_master.h"
#include "diag_silence.h"      // silence watchdog (log only)
#include "wapi_8090.h"
#include "upnp_ssdp.h"
#include "tap_console_17000.h"
#include "speedtest.h"      // V5.5.54: /speedtest
#include "buttons_webui.h"

STLinkState stlink;
Preferences prefs;
AudioEngine audioEngine;
const char* bootResetReason = "?";

// V5.0.5: in-memory log visible at http://<IP>/log — opening the USB serial port resets the board,
// so diagnostics are done over the network.
// V6.0.22: 60 lines lasted ~2 min in a zone and the cause of disconnections was lost. Now 1000 lines of
// up to 239 characters in PSRAM (~234 KB; without PSRAM, 60 in SRAM as before).
static const int LOG_W = 240;
static int LOG_N = 0;
static char* logBuf = nullptr;
static int logHead = 0;
static SemaphoreHandle_t logMutex = nullptr;
static void logInit() {
  if (logBuf) return;
  logBuf = (char*)heap_caps_calloc(1000, LOG_W, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (logBuf) LOG_N = 1000; else { logBuf = (char*)calloc(60, LOG_W); LOG_N = logBuf ? 60 : 0; }
}
void sysLog(const String& tag, const String& msg) {
  Serial.printf("[%s] %s\n", tag.c_str(), msg.c_str());
  if (!logMutex) logMutex = xSemaphoreCreateMutex();
  if (xSemaphoreTake(logMutex, pdMS_TO_TICKS(50)) == pdTRUE) {
    logInit();
    if (LOG_N) {
      snprintf(logBuf + logHead * LOG_W, LOG_W, "%7lu.%01lu [%s] %s", millis() / 1000, (millis() / 100) % 10, tag.c_str(), msg.c_str());
      logHead = (logHead + 1) % LOG_N;
    }
    xSemaphoreGive(logMutex);
  }
}
// last 'lastN' lines (0 = all)
String sysLogDump(int lastN = 60) {
  String o;
  if (!logMutex || !LOG_N) return o;
  if (xSemaphoreTake(logMutex, pdMS_TO_TICKS(500)) == pdTRUE) {
    int n = (lastN <= 0 || lastN > LOG_N) ? LOG_N : lastN;
    o.reserve(n * 90);
    for (int i = LOG_N - n; i < LOG_N; i++) { const char* s = logBuf + ((logHead + i) % LOG_N) * LOG_W; if (s[0]) { o += s; o += "\n"; } }
    xSemaphoreGive(logMutex);
  }
  return o;
}

// V6.0.1: the restart after OTA sometimes ended as a PANIC. The core dump is stored in the "coredump" partition
// (OTA does not erase it). At boot it is summarized here (task, cause, PC and backtrace) -> /log and /coredump_info;
// keep the ELF of each build to translate the addresses (addr2line). /coredump downloads the whole partition.
String coreDumpInfo = "no core dump";
void logCoreDumpSummary() {
  if (esp_core_dump_image_check() != ESP_OK) { coreDumpInfo = "no core dump"; return; }
  esp_core_dump_summary_t* s = (esp_core_dump_summary_t*)calloc(1, sizeof(esp_core_dump_summary_t));
  if (!s) return;
  if (esp_core_dump_get_summary(s) == ESP_OK) {
    char h[24];
    String o = String("task") + s->exc_task + " cause" + String(s->ex_info.exc_cause) +
               " vaddr 0x" + String(s->ex_info.exc_vaddr, HEX) + " PC 0x" + String(s->exc_pc, HEX) + " | bt";
    for (uint32_t i = 0; i < s->exc_bt_info.depth && i < 16; i++) { snprintf(h, sizeof(h), " 0x%08lx", (unsigned long)s->exc_bt_info.bt[i]); o += h; }
    if (s->exc_bt_info.corrupted) o += " (bt truncated)";
    String dumpElf = String((const char*)s->app_elf_sha256).substring(0, 9);
    o += String(" | elf ") + dumpElf;
    // V6.0.36: the core dump survives OTA; if it belongs to another build it is marked as old (one from 6.0.15
    // was once read as a new failure of 6.0.35).
    char cur[65] = {0};
    esp_app_get_elf_sha256(cur, sizeof(cur));
    bool viejo = dumpElf.length() && !String(cur).startsWith(dumpElf);
    if (viejo) o = "OLD (from another build, not this one) | " + o;
    coreDumpInfo = o;
    sysLog(viejo ? "PANIC-old" : "PANIC", o);
  } else coreDumpInfo = "unreadable core dump";
  free(s);
}

#include "lwip/priv/tcp_priv.h"   // V5.5.58: tcp_active_pcbs / tcp_tw_pcbs (only to count them in /log)
#include "ping/ping_sock.h"       // V5.5.60: network watchdog
#include <Update.h>
// V5.4.2: list of open sockets (if they run out, every new connection is refused)
// V5.5.58: also to /log every 5 s while in a zone (master or slave), when UDP 40099 is closed.
static String socketListStr() {
  int nSock = 0; String sl;
  for (int fd = LWIP_SOCKET_OFFSET; fd < LWIP_SOCKET_OFFSET + CONFIG_LWIP_MAX_SOCKETS; fd++) {
    struct sockaddr_in a; socklen_t al = sizeof(a);
    if (lwip_getsockname(fd, (struct sockaddr*)&a, &al) != 0) continue;
    int ty = 0; socklen_t tl = sizeof(ty); lwip_getsockopt(fd, SOL_SOCKET, SO_TYPE, &ty, &tl);
    struct sockaddr_in p; socklen_t pl = sizeof(p); bool hasPeer = lwip_getpeername(fd, (struct sockaddr*)&p, &pl) == 0;
    nSock++;
    sl += String(ty == SOCK_DGRAM ? "u" : "t") + String(ntohs(a.sin_port));
    if (hasPeer) sl += ">" + IPAddress(p.sin_addr.s_addr).toString().substring(10) + ":" + String(ntohs(p.sin_port));
    sl += " ";
  }
  // V5.5.58: lwIP TCP connections (active + TIME_WAIT share the CONFIG_LWIP_MAX_ACTIVE_TCP limit)
  int nAct = 0, nTw = 0;
  for (struct tcp_pcb* p = tcp_active_pcbs; p && nAct < 200; p = p->next) nAct++;
  for (struct tcp_pcb* p = tcp_tw_pcbs; p && nTw < 200; p = p->next) nTw++;
  return "tcp " + String(nAct) + "+" + String(nTw) + "tw/" + String(CONFIG_LWIP_MAX_ACTIVE_TCP) +
         " sockets " + String(nSock) + "/" + String(CONFIG_LWIP_MAX_SOCKETS) + ": " + sl;
}
// V5.5.60: NETWORK WATCHDOG. With large TCP windows, a few unread connections can hold all the Wi-Fi receive
// buffers: the board stays alive but receives nothing (no ping, no DNS) and does not recover by itself.
// Ping the router every 15 s; 6 failures in a row (90 s) while Wi-Fi is "connected" -> clean restart.
static volatile int netPingOk = 0;
static bool netPingGateway() {
  IPAddress gw = WiFi.gatewayIP(); if (gw == IPAddress(0, 0, 0, 0)) return true;
  esp_ping_config_t cfg = ESP_PING_DEFAULT_CONFIG();
  IP_ADDR4(&cfg.target_addr, gw[0], gw[1], gw[2], gw[3]);
  cfg.count = 2; cfg.interval_ms = 500; cfg.timeout_ms = 1500; cfg.task_stack_size = 3072;
  esp_ping_callbacks_t cbs = {}; cbs.on_ping_success = [](esp_ping_handle_t, void*) { netPingOk++; };
  esp_ping_handle_t ph = nullptr; int before = netPingOk;
  if (esp_ping_new_session(&cfg, &cbs, &ph) != ESP_OK) return true;   // no memory for the session: do not judge
  esp_ping_start(ph);
  vTaskDelay(pdMS_TO_TICKS(3500));
  esp_ping_stop(ph); esp_ping_delete_session(ph);
  return netPingOk != before;
}
static volatile uint8_t wifiLastReason = 0;   // V6.0.26
static String wifiLastIp;   // V6.0.27: IP we announce ourselves with (mDNS/Marge)

// V6.0.27: network restarts are SPACED OUT. No router (or a zombie router that does not answer):
// restart after 2, 5, 10 and 20 min (the count survives the restart in RTC memory); after the 20-min one, if there
// is still no network -> portal / retry cycle until the router answers. Router OK but no internet: wait; general
// restart only after 6 h like that.
RTC_NOINIT_ATTR static uint32_t rtcNetMagic, rtcNetRestarts;
static const uint16_t NET_WAIT_MIN[] = {2, 5, 10, 20};
static uint32_t netRestarts() { if (rtcNetMagic != 0x5A17C0DEu) { rtcNetMagic = 0x5A17C0DEu; rtcNetRestarts = 0; } return rtcNetRestarts; }
static uint32_t netWaitMin() { uint32_t k = netRestarts(); return NET_WAIT_MIN[k < 4 ? k : 3]; }
static void netRestartsReset() { netRestarts(); if (rtcNetRestarts) sysLog("NET", "router answers: network restart counter reset to 0 (was " + String(rtcNetRestarts) + ")"); rtcNetRestarts = 0; }
static void netRestart(const String& why) { netRestarts(); rtcNetRestarts++; sysLog("NET", "network restart #" + String(rtcNetRestarts) + ": " + why); stlinkRestart(why.c_str()); }
static bool netInternetOk() {   // V6.0.27: is there internet access? (TCP to public DNS servers, 3 s)
  WiFiClient c; bool ok = c.connect(IPAddress(8, 8, 8, 8), 53, 3000);
  if (!ok) ok = c.connect(IPAddress(1, 1, 1, 1), 53, 3000);
  c.stop(); return ok;
}
static void sockLogTask(void*) {
  int fails = 0; unsigned long lastPing = 0, lastNet = 0, netDownSince = 0; bool gwOkOnce = false;
  while (true) {
    vTaskDelay(pdMS_TO_TICKS(5000));
    // V6.0.11: removed the [NET] line every 5 s in a zone: it filled the log (60 lines) and wiped zone events
    // (a speaker lost audio and no trace was left). Router failures are still logged.
    if (millis() - lastPing >= 15000 && WiFi.status() == WL_CONNECTED && !Update.isRunning()) {
      lastPing = millis();
      int need = (int)(netWaitMin() * 60 / 15);   // 2 min = 8 failures ... 20 min = 80
      if (netPingGateway()) {
        if (fails >= 2) sysLog("NET", "router answers again after " + String(fails) + " failures");
        fails = 0; if (!gwOkOnce) { gwOkOnce = true; netRestartsReset(); }
      } else {
        fails++; if (fails <= 3 || fails % 8 == 0) sysLog("NET", "router not answering (" + String(fails) + "/" + String(need) + ") " + socketListStr());
        if (fails >= need) netRestart("router not answering " + String(netWaitMin()) + " min with Wi-Fi connected");
      }
      // internet (only while the router answers; not as zone master, which is short on sockets): every 5 min
      extern volatile bool zmLean;
      if (fails == 0 && !zmLean && millis() - lastNet > 300000UL) {
        lastNet = millis();
        if (netInternetOk()) { if (netDownSince) sysLog("NET", "internet back after " + String((millis() - netDownSince) / 60000) + " min"); netDownSince = 0; }
        else {
          if (!netDownSince) { netDownSince = millis(); sysLog("NET", "router OK but no internet: waiting"); }
          else if (millis() - netDownSince > 6UL * 3600000UL) stlinkRestart("no internet for 6 h (router OK)");
        }
      }
    } else if (WiFi.status() != WL_CONNECTED) fails = 0;
  }
}

// V5.4.1: diagnostics over UDP 40099 (any packet -> memory + last log lines). Works even if
// the web server / 8090 API are down (e.g. out of SRAM), without opening the serial port (which resets the board).
static void diagUdpTask(void*) {
  WiFiUDP u; bool on = false;
  while (true) {
    extern volatile bool zmLean; extern volatile int zmSlavesOn;
    // V5.5.38: always closed while we are master (with 8200 open for S_TOUCH_PRO, one slave already used 16/16 and
    // S_TOUCH_PRO could not query 8090: its screen stopped showing what was playing). Diagnostics during a zone: /log.
    bool cerrar = zmLean; (void)zmSlavesOn;
    if (on && cerrar) { u.stop(); on = false; }            // V5.5.21: closed while we are master (sockets)
    if (!on && cerrar) { vTaskDelay(pdMS_TO_TICKS(500)); continue; }
    if (!on && WiFi.status() == WL_CONNECTED) { u.begin(40099); on = true; }
    if (on && u.parsePacket() > 0) {
      uint8_t junk[32]; u.read(junk, sizeof(junk));
      String o = "uptime " + String(millis() / 1000) + " s | SRAM " + String(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024) +
                 " KB min " + String(heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL) / 1024) + " block" +
                 String(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL) / 1024) + " | PSRAM " + String(ESP.getFreePsram() / 1024) + " KB\n";
      o += socketListStr() + "\n";
      String l = sysLogDump(); if (l.length() > 1100) l = l.substring(l.length() - 1100);
      o += l;
      u.beginPacket(u.remoteIP(), u.remotePort()); u.write((const uint8_t*)o.c_str(), o.length()); u.endPacket();
    }
    vTaskDelay(pdMS_TO_TICKS(50));
  }
}

static void readMacs() {
  uint8_t m[6];
  esp_read_mac(m, ESP_MAC_WIFI_STA);   // V5.0.1: WiFi.macAddress() returns zeros before Wi-Fi starts
  char s[13];
  snprintf(s, sizeof(s), "%02X%02X%02X%02X%02X%02X", m[0], m[1], m[2], m[3], m[4], m[5]);
  stlink.deviceId = s;
  snprintf(s, sizeof(s), "%02X%02X%02X%02X%02X%02X", m[0], m[1], m[2], m[3], m[4], (uint8_t)(m[5] + 1));
  stlink.smscMac = s;
  stlink.serialNumber = "STPROLINK" + stlink.deviceId;
}

static void startMdns() {
  if (!MDNS.begin(stlink.mdnsName.c_str())) return;
  MDNS.setInstanceName(stlink.deviceName.c_str());
  MDNS.addService("http", "tcp", 80);
  MDNS.addService("soundtouch", "tcp", 8090);
  MDNS.addServiceTxt("soundtouch", "tcp", "DESCRIPTION", "SoundTouch");
  MDNS.addServiceTxt("soundtouch", "tcp", "MAC", stlink.deviceId.c_str());
  MDNS.addServiceTxt("soundtouch", "tcp", "MANUFACTURER", "Bose Corporation");
  MDNS.addServiceTxt("soundtouch", "tcp", "MODEL", STLINK_PRODUCT_NAME);
  MDNS.addService("spotify-connect", "tcp", 8200);
  MDNS.addServiceTxt("spotify-connect", "tcp", "CPath", "/zc");
  MDNS.addServiceTxt("spotify-connect", "tcp", "VERSION", "1.0");
  MDNS.addServiceTxt("spotify-connect", "tcp", "Stack", "SP");
}

static void startOta() {
  ArduinoOTA.setHostname(stlink.mdnsName.c_str());
  ArduinoOTA.onStart([]() { goStandby(); setRgbLed(255, 128, 0); });
  ArduinoOTA.onError([](ota_error_t) { setRgbLed(255, 0, 0); });
  ArduinoOTA.begin();
}

void setup() {
  setCpuFrequencyMhz(240);
  if (psramFound()) mbedtls_platform_set_calloc_free(tlsCalloc, heap_caps_free);
  // V5.5.33: malloc of 256 B or more goes to PSRAM (was 4 KB). With zone + Spotify + back through radio, SRAM ended
  // at 12 KB with a 1 KB max block (fragmented by thousands of small text/vector allocations) and cspot could not
  // read the CDN. Wi-Fi, DMA and stacks request SRAM explicitly and are not affected.
  if (psramFound()) heap_caps_malloc_extmem_enable(256);
  stlinkCspotLog = [](const char* w, long c) { sysLog("cspot", String(w) + " (" + String(c) + ")"); };   // V5.5.22
  stlinkRingAheadMs = []() -> uint32_t { return (uint32_t)(audioEngine.getRingAvail() / 176); };   // V6.0.29: position = when it is HEARD
  Serial.begin(115200);
  Serial.setTxTimeoutMs(0);   // V5.3.5: if nobody reads the USB port, do not wait (each line could block the writer for ~2 s)
  delay(500);
  setRgbLed(50, 40, 0);
  loadStateFromNVS();
  WiFi.mode(WIFI_STA);
  // V6.0.27: like Bose's wpa_supplicant ("Collapse ... for stronger signal"): scan all channels and
  // connect to the access point with the best signal (before: the first one that answered, even if another was stronger).
  WiFi.setScanMethod(WIFI_ALL_CHANNEL_SCAN);
  WiFi.setSortMethod(WIFI_CONNECT_AP_BY_SIGNAL);
  readMacs();
  buttonsBegin();

  Serial.println("\n=========================================================");
  Serial.println("  " STLINK_LINK_VERSION " — " STLINK_PRODUCT_NAME " (" STLINK_VARIANT ")");
  Serial.printf("  %s | deviceID %s | Marge %s | account %s\n", stlink.deviceName.c_str(), stlink.deviceId.c_str(),
                stlink.margeServerUrl.c_str(), stlink.margeAccountUUID.c_str());
  Serial.println("=========================================================");
  {
    const char* rr[] = {"UNKNOWN", "POWERON", "EXT", "SW", "PANIC", "INT_WDT", "TASK_WDT", "WDT", "DEEPSLEEP", "BROWNOUT", "SDIO", "USB", "JTAG", "EFUSE", "PWR_GLITCH", "CPU_LOCKUP"};
    int r = (int)esp_reset_reason();
    bootResetReason = (r >= 0 && r < 16) ? rr[r] : "?";
    Serial.printf("[BOOT] restart reason: %s | free SRAM %u KB\n", bootResetReason, heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024);
    sysLog("BOOT", String("restart reason: ") + bootResetReason + " | " STLINK_LINK_VERSION);
    logCoreDumpSummary();   // V6.0.1: PANIC after OTA -> the stored core dump is summarized in /log (no USB needed)
  }

  String ssid = stlink.wifiSsid, pass = stlink.wifiPass;
  // V5.5.42: no fixed fallback network ("Hotspot"): a board without saved Wi-Fi is BLANK and opens the portal.
  // V5.5.43: up to 5 attempts (~10 s each); if none connects -> portal (the Link needs no reset button).
  // The saved Wi-Fi is NOT erased: the portal keeps retrying (loop) in case the router was just off.
  // V6.0.26: reason of the last disconnection (Wi-Fi watchdog). V6.0.27: before the 1st attempt (decides portal or wait)
  WiFi.onEvent([](arduino_event_id_t, arduino_event_info_t info) { wifiLastReason = info.wifi_sta_disconnected.reason; }, ARDUINO_EVENT_WIFI_STA_DISCONNECTED);
  if (esp_reset_reason() == ESP_RST_POWERON) { netRestarts(); rtcNetRestarts = 0; }   // V6.0.27: power-on = new count
  if (ssid.length()) {
    WiFi.setHostname(stlink.mdnsName.c_str());
    for (int t = 1; t <= 5 && WiFi.status() != WL_CONNECTED; t++) {
      Serial.printf("[WIFI] attempt %d/5 to %s\n", t, ssid.c_str());
      WiFi.begin(ssid.c_str(), pass.c_str());
      for (int i = 0; i < 28 && WiFi.status() != WL_CONNECTED; i++) delay(350);
      if (WiFi.status() != WL_CONNECTED) { WiFi.disconnect(); delay(300); }
    }
    // V6.0.27: password rejected -> portal right away. Network missing (router off/zombie) -> keep
    // retrying 2/5/10/20 min with a restart between waits; after the 20-min one -> portal (which keeps retrying).
    uint8_t why = wifiLastReason;
    bool badPass = (why == WIFI_REASON_AUTH_FAIL || why == WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT || why == WIFI_REASON_HANDSHAKE_TIMEOUT || why == WIFI_REASON_AUTH_EXPIRE);
    // When PLUGGED IN (power-on) without network -> portal right away (to take it to another home and set it up). The
    // wait cycles are only for network restarts once installed (software restart, count in RTC).
    bool powerOn = (esp_reset_reason() == ESP_RST_POWERON);
    if (WiFi.status() != WL_CONNECTED && !badPass && !powerOn && netRestarts() >= 1 && netRestarts() < 4) {
      uint32_t mins = netWaitMin(); unsigned long t0 = millis();
      sysLog("WIFI", "no network at boot (reason " + String(why) + "): retry" + String(mins) + " min (network restart #" + String(netRestarts()) + ")");
      setRgbLed(128, 0, 0);
      while (WiFi.status() != WL_CONNECTED && millis() - t0 < mins * 60000UL) {
        WiFi.begin(ssid.c_str(), pass.c_str());
        for (int i = 0; i < 57 && WiFi.status() != WL_CONNECTED; i++) delay(350);   // ~20 s per attempt
        if (WiFi.status() != WL_CONNECTED) { WiFi.disconnect(); delay(300); }
      }
      if (WiFi.status() != WL_CONNECTED) netRestart("no network at boot " + String(mins) + " min");
    }
    // zombie router: Wi-Fi connects but the router does not answer, and the waits are used up -> portal
    if (WiFi.status() == WL_CONNECTED && netRestarts() >= 4 && !netPingGateway()) {
      sysLog("WIFI", "router still not answering after 4 restarts: portal");
      WiFi.disconnect(); delay(300);
    }
    if (WiFi.status() != WL_CONNECTED) sysLog("WIFI", badPass ? "password rejected (reason " + String(why) + "): portal" : "no network after the waits: portal");
  }
  if (WiFi.status() != WL_CONNECTED) { startCaptivePortal(); return; }

  WiFi.setSleep(false);
  WiFi.setAutoReconnect(true);
  // V7.0.3: NTP servers by IP, no DNS lookup. The first connection after boot makes the ESP32 core clear the DNS cache
  // without the lwIP lock; with the NTP lookup still pending the firmware can crash (assert udp_new_ip_type) and reboot.
  configTime(0, 0, "216.239.35.0", "216.239.35.4", "162.159.200.1");   // time.google.com x2, time.cloudflare.com
  Serial.printf("[WIFI] connected: %s\n", WiFi.localIP().toString().c_str());
  wifiLastIp = WiFi.localIP().toString();

  startMdns();
  // V5.4.2: no ArduinoOTA (one UDP socket less; update over USB or /update). The core only has 16 sockets.
  xTaskCreatePinnedToCore(diagUdpTask, "diagUdp", 4096, NULL, 1, NULL, 0);
  xTaskCreatePinnedToCore(sockLogTask, "sockLog", 6144, NULL, 1, NULL, 0);
  audioEngine.begin();
  audioEngine.setVolume(stlink.volume);
  SpInit();
  wapiBegin();
  gabboBegin();
  upnpBegin();
  tapBegin();
  webBegin();
  { extern void zoneMasterGoodbyeOnBoot(); zoneMasterGoodbyeOnBoot(); }   // V5.4.11: if we restart while master, tell the slaves
  margeBoot();   // cloud: BMX + account/full (presets/sources) + power_on -> token -> Spotify login

  setRgbLed(0, 30, 0);
  if (stlink.bootBeep) audioEngine.playBeep(0.4f);  // V5.3.4: beep at 40%; V6.0.41: can be turned off (Link page, NVS)

  // V5.5.48: loop watchdog. Once the Link HUNG (ping yes, HTTP no) when powered on with a preset from
  // standby, without a trace. If the loop does not cycle in 30 s, the watchdog triggers a PANIC: the core dump keeps
  // the exact line where it got stuck and the board recovers by itself instead of staying hung.
  { esp_task_wdt_config_t wc = {}; wc.timeout_ms = 30000; wc.idle_core_mask = 0; wc.trigger_panic = true;
    if (esp_task_wdt_reconfigure(&wc) != ESP_OK) esp_task_wdt_init(&wc);
    esp_task_wdt_add(NULL); }
}

void loop() {
  if (portalMode) {
    dnsPortal.processNextRequest(); serverWeb.handleClient();
    // V5.5.43: with saved Wi-Fi, the network is retried every 2 min; if it comes back (e.g. the router was off) the board
    // restarts normally. No retry while someone is connected to the portal (so the page is not cut).
    static unsigned long lastTry = millis();
    if (stlink.wifiSsid.length() && WiFi.softAPgetStationNum() == 0 && millis() - lastTry > 120000UL) {
      lastTry = millis();
      WiFi.begin(stlink.wifiSsid.c_str(), stlink.wifiPass.c_str());
      for (int i = 0; i < 28 && WiFi.status() != WL_CONNECTED; i++) { delay(350); dnsPortal.processNextRequest(); }
      // V6.0.27: only leave the portal if the router also answers (a zombie router gave Wi-Fi but no network)
      if (WiFi.status() == WL_CONNECTED && netPingGateway()) { netRestarts(); rtcNetRestarts = 0; Serial.println("[WIFI] network is back: normal restart"); delay(300); ESP.restart(); }
      WiFi.disconnect(false);
    }
    return;
  }

  esp_task_wdt_reset();   // V5.5.48: the loop is still alive
  wapiLoop();
  gabboLoop();
  esdkLoop();
  upnpLoop();
  tapLoop();
  serverWeb.handleClient();
  buttonsLoop();
  ledLoop();   // V5.5.47
  audioEngine.loop();
  zoneSlaveLoop();
  diagSilenceLoop();          // silence watchdog (log only)
  diagZoneMasterLoop();   // zone master memory (log only)

  static unsigned long lastGarp = 0;
  if (WiFi.status() == WL_CONNECTED && millis() - lastGarp > 30000UL) { lastGarp = millis(); tcpip_callback(garpCb, nullptr); }

  // Network: when the connection comes back, notify and renew the session (like NetManager -> SpConnectionSetConnectivity)
  static bool wasUp = true;
  bool up = (WiFi.status() == WL_CONNECTED);
  if (up != wasUp) {
    wasUp = up;
    wsBroadcast("<updates deviceID=\"" + stlink.deviceId + "\"><connectionStateUpdated state=\"" +
                String(up ? "NETWORK_WIFI_CONNECTED" : "NETWORK_WIFI_DISCONNECTED") + "\" up=\"" + String(up ? "true" : "false") + "\" signal=\"GOOD_SIGNAL\" /></updates>");
    if (up) { margeRequestTokenSoon(); if (!stlink.accountFullOk) margeSyncAccount(); }
    // V6.0.27: like BoseApp ("HandleNetworkUpDown - Same IP as before"): if the router gave us ANOTHER IP when the network
    // came back, announce ourselves again (mDNS) and re-register with Marge/S_TOUCH_PRO (BMX + account + power_on).
    if (up) {
      String ip = WiFi.localIP().toString();
      if (wifiLastIp.length() && ip != wifiLastIp) {
        sysLog("WIFI", "new IP" + ip + " (was " + wifiLastIp + "): mDNS and Marge registration again");
        wifiLastIp = ip;
        MDNS.end(); startMdns();
        margeBoot();
      }
    }
  }
  // V6.0.26: Wi-Fi watchdog. Once the home router restarted by itself and a Link stayed red
  // (no Wi-Fi) forever: the core's autoReconnect retries once and, if the router is not back yet, gives up.
  // Now: no network 10 s -> WiFi.begin every 20 s; no network 10 min -> restart (setup retries, then the portal, which
  // also retries every 2 min and restarts normally when the network is back).
  static unsigned long downSince = 0, lastRetry = 0; static int retries = 0;
  if (!up) {
    unsigned long n = millis();
    if (!downSince) { downSince = n; lastRetry = n; retries = 0; sysLog("WIFI", "network lost (reason " + String(wifiLastReason) + ")"); }
    if (n - downSince > 10000UL && n - lastRetry > 20000UL) {
      lastRetry = n; retries++;
      sysLog("WIFI", "retry" + String(retries) + " (no network " + String((n - downSince) / 1000) + " s, reason" + String(wifiLastReason) + ")");
      WiFi.disconnect(false); WiFi.begin(stlink.wifiSsid.c_str(), stlink.wifiPass.c_str());
    }
    if (n - downSince > netWaitMin() * 60000UL) netRestart("no Wi-Fi " + String(netWaitMin()) + " min");   // V6.0.27: 2/5/10/20 min
  } else if (downSince) {
    sysLog("WIFI", "network back after " + String((millis() - downSince) / 1000) + " s (" + String(retries) + " retries) IP" + WiFi.localIP().toString());
    downSince = 0;
  }
}

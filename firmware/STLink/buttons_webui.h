#ifndef BUTTONS_WEBUI_H
#define BUTTONS_WEBUI_H
// ============================================================================
// STLink — PHYSICAL BUTTONS + LOCAL PAGE (port 80) + SETUP PORTAL
// Buttons (like the Wireless Link remote): tap a preset = play it; hold 2 s = store what is
// playing (same as the speaker: userActivity on press and on release, no <key> on 8080).
// ============================================================================
#include "stlink_state.h"
#include "audio_engine.h"
#include "esdk_cspot.h"
#include <WebServer.h>
#include <DNSServer.h>
#include <Update.h>
#include <nvs_flash.h>

void handleKey(const String& key, const String& state, bool physical);  // wapi_8090.h

WebServer serverWeb(80);
DNSServer dnsPortal;
bool portalMode = false;
volatile unsigned long ledFlashUntil = 0;   // V5.5.47

// V5.5.47: the RGB LED shows what is playing. Blinks while playing: Spotify GREEN, radio BLUE, AUX
// YELLOW; steady in the same color when paused/loading; idle = dim; no Wi-Fi = red; button = white flash.
// (The portal sets steady blue and does not go through here.)
void ledLoop() {
  static uint32_t lastRgb = 0xFFFFFFFF;
  unsigned long now = millis();
  uint8_t r = 0, g = 0, b = 0;
  const String& s = stlink.source;
  bool radio = (s == "LOCAL_INTERNET_RADIO" || s == "INTERNET_RADIO" || s == "TUNEIN" || s == "UPNP");
  // V6.0.15: case with a white PLA window: everything at ~50 % (128) and the button flash at ~60 % (153)
  if (now < ledFlashUntil) { r = g = b = 153; }
  else if (WiFi.status() != WL_CONNECTED) { r = 128; }
  else if (s == "SPOTIFY" || radio || s == "AUX") {
    if (s == "SPOTIFY") g = 128; else if (radio) b = 128; else { r = 128; g = 90; }
    bool playing = (stlink.playStatus == "PLAY_STATE");
    // V6.0.21: in a zone, the slave blinks on the master's clock (master millis() = its esp_timer,
    // which is the zone clock) -> all Links in the zone blink together. Outside a zone, as before.
    uint64_t t = now;
    if (stlink.zoneSlaveAudio && zsClockOk) t = (uint64_t)(((int64_t)esp_timer_get_time() + zs.clockOffsetUs) / 1000);
    if (playing && (t % 1200) >= 700) { r = g = b = 0; }   // 0.7 s on / 0.5 s off
  } else { r = g = b = 128; }                                // standby (V6.0.15: 3 -> 128)
  uint32_t rgb = ((uint32_t)r << 16) | ((uint32_t)g << 8) | b;
  if (rgb != lastRgb) { lastRgb = rgb; setRgbLed(r, g, b); }
}

struct HwBtn { uint8_t pin; const char* key; bool stable; bool last; unsigned long chg; unsigned long downMs; bool held; unsigned long rep; };
static HwBtn hwBtns[] = {
  {BTN_PRESET_1, "PRESET_1"}, {BTN_PRESET_2, "PRESET_2"}, {BTN_PRESET_3, "PRESET_3"},
  {BTN_PRESET_4, "PRESET_4"}, {BTN_PRESET_5, "PRESET_5"}, {BTN_PRESET_6, "PRESET_6"},
  {BTN_POWER, "POWER"}, {BTN_VOL_PLUS, "VOLUME_UP"}, {BTN_VOL_PLUS_B, "VOLUME_UP"},
  {BTN_VOL_MINUS, "VOLUME_DOWN"}, {BTN_VOL_MINUS_B, "VOLUME_DOWN"}, {BTN_AUX, "AUX_INPUT"}, {BTN_AUX_B, "AUX_INPUT"},
};
static const int HW_N = sizeof(hwBtns) / sizeof(hwBtns[0]);

void buttonsBegin() {
  if (!stlink.enableHwButtons) return;
  for (int i = 0; i < HW_N; i++) {
    pinMode(hwBtns[i].pin, INPUT_PULLUP);
    hwBtns[i].stable = hwBtns[i].last = digitalRead(hwBtns[i].pin);
    hwBtns[i].chg = millis(); hwBtns[i].held = false;
  }
}

void buttonsLoop() {
  if (!stlink.enableHwButtons || millis() < 3000) return;
  unsigned long now = millis();
  for (int i = 0; i < HW_N; i++) {
    HwBtn& b = hwBtns[i];
    bool r = digitalRead(b.pin);
    if (r != b.last) { b.last = r; b.chg = now; }
    int deb = (b.pin == BTN_PRESET_6) ? 120 : 50;
    String key = b.key;
    bool isPreset = key.startsWith("PRESET_");
    if (now - b.chg > (unsigned long)deb && r != b.stable) {
      b.stable = r;
      if (r == LOW) { // press
        b.downMs = now; b.held = false; b.rep = now;
        ledFlashUntil = millis() + 200;   // V5.5.47: white flash on press (ledLoop draws it)
        handleKey(key, "press", true);
      } else {        // release
        if (isPreset) {
          if (b.held) notifyUserActivity();          // hold: only the release notification
          else handleKey(key, "release", true);      // tap: plays the preset
        } else notifyUserActivity();
      }
    }
    if (b.stable == LOW) {
      if (isPreset && !b.held && now - b.downMs >= 2000UL) { // PRESS_AND_HOLD (~2.0 s in the firmware)
        b.held = true;
        storePresetFromNowPlaying(key.substring(7).toInt());
      }
      if ((key == "VOLUME_UP" || key == "VOLUME_DOWN") && now - b.downMs > 500 && now - b.rep > 250) { b.rep = now; handleKey(key, "press", false); }
    }
  }
}

// ---------------------------------------------------------------- local page
static const char* CSS = "<style>body{background:#06080c;color:#00ff66;font-family:monospace;margin:0;padding:14px;text-align:center}"
  ".c{max-width:460px;margin:auto;background:#000;border:1px solid #00aa44;border-radius:8px;padding:14px}.s{background:#06121a;border:1px solid #005588;"
  "border-radius:5px;padding:10px;text-align:left;font-size:11px;color:#bde;line-height:1.7;margin:10px 0}button{background:#0a1810;color:#00ff66;"
  "border:1px solid #00aa44;border-radius:4px;padding:9px 0;font-family:monospace;font-weight:bold;cursor:pointer}.g{display:grid;gap:6px;margin:8px 0}"
  "input{background:#0a0a0a;border:1px solid #0077aa;color:#0fc;padding:7px;width:100%;box-sizing:border-box;font-family:monospace;margin-bottom:8px}a{color:#0af}</style>";

extern const char* bootResetReason;
static String webStatusJson() {
  String j = "{\"uptime\":" + String(millis() / 1000) + ",\"reset\":\"" + String(bootResetReason) +
             "\",\"sramMin\":" + String(heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL) / 1024) +
             ",\"sramBlk\":" + String(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL) / 1024) + ",\"source\":\"" + stlink.source + "\",\"status\":\"" + stlink.playStatus + "\",\"track\":\"" + jsonEscape(stlink.track) +
             "\",\"artist\":\"" + jsonEscape(stlink.artist) + "\",\"item\":\"" + jsonEscape(stlink.nowItem.itemName) + "\",\"vol\":" + String(stlink.volume) +
             ",\"preset\":" + String(stlink.activePreset) + ",\"spotify\":\"" + jsonEscape(SpConnectionIsLoggedIn() ? esdk.loginUser + " (" + esdk.loginKind + ")" : String("no session")) +
             "\",\"marge\":\"" + jsonEscape(stlink.margeServerUrl) + "\",\"acct\":\"" + stlink.margeAccountUUID + "\",\"full\":" + String(stlink.accountFullOk ? "true" : "false") +
             ",\"sram\":" + String(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024) + ",\"psram\":" + String(ESP.getFreePsram() / 1024) +
             ",\"ring\":" + String(audioEngine.getRingAvail()) + ",\"ringMax\":" + String(audioEngine.getRingSize()) + ",\"temp\":" + String(temperatureRead(), 1) +
             ",\"rssi\":" + String(WiFi.RSSI()) + ",\"huecos\":" + String(audioEngine.getGapCount()) + ",\"cortesI2S\":" + String(audioEngine.getI2sCuts()) + "}";   // V5.5.49
  return j;
}

void webBegin() {
  serverWeb.on("/", HTTP_GET, []() {
    String h = "<!DOCTYPE html><html><head><meta charset='UTF-8'><meta name='viewport' content='width=device-width,initial-scale=1'><title>" + xmlEscape(stlink.deviceName) +
               "</title>" + CSS + "</head><body><div class='c'><h2 style='margin:0;color:#fff'>🔊 " + xmlEscape(stlink.deviceName) + "</h2>"
               "<div style='font-size:10px;color:#0fc'>" STLINK_PRODUCT_NAME " · " STLINK_LINK_VERSION " (cspot)</div>"
               "<div class='s' id='st'>loading…</div>"
               "<div class='g' style='grid-template-columns:repeat(6,1fr)'>";
    for (int i = 1; i <= 6; i++) h += "<button title='" + xmlEscape(stlink.presets[i].ci.itemName) + "' onclick=\"k('PRESET_" + String(i) + "')\">" + String(i) + "</button>";
    h += "</div><div class='g' style='grid-template-columns:repeat(4,1fr)'><button onclick=\"k('POWER')\">⏻</button><button onclick=\"k('VOLUME_DOWN')\">VOL-</button>"
         "<button onclick=\"k('VOLUME_UP')\">VOL+</button><button onclick=\"k('PLAY_PAUSE')\">⏯</button></div>"
         // V5.3.2: multiroom sync fine-tuning: + = the Link plays later
         "<div style='border-top:1px solid #222;padding-top:10px;margin-top:6px'>"
         "<div style='font-size:10px'>MULTIROOM SYNC (Link later = +, earlier = −)</div>"
         "<div style='display:flex;align-items:center;gap:6px'>"
         "<button style='width:44px' onclick='za(-1)'>−</button>"
         "<input id='zr' type='range' min='-100' max='100' step='1' value='0' style='flex:1' oninput='zs(this.value)'>"
         "<button style='width:44px' onclick='za(1)'>+</button></div>"
         "<div style='font-size:14px;color:#fff;text-align:center'><b id='zv'>0</b> ms "
         "<button style='font-size:10px;padding:2px 8px;margin-left:8px' onclick='zs(0)'>DEFAULT (0)</button></div>"
         "<div style='font-size:9px;text-align:center;color:#888'>fine-tuning over the factory base (+90 ms)</div>"
         "<div class='s' id='zst' style='font-size:10px'>zone: …</div></div>"
         // V5.5.48: extra Spotify gain to match the radio (soft limiter, no distortion)
         "<div style='border-top:1px solid #222;padding-top:10px;margin-top:6px'>"
         "<div style='font-size:10px'>EXTRA SPOTIFY VOLUME (to match the radio)</div>"
         "<input id='sg' type='range' min='0' max='6' step='0.5' value='" + String(stlink.spotGainDb, 1) + "' style='width:100%' "
         "oninput=\"document.getElementById('sgv').textContent='+'+this.value;clearTimeout(window.sgt);var v=this.value;window.sgt=setTimeout(()=>fetch('/spgain?db='+v),300)\">"
         "<div style='font-size:14px;color:#fff;text-align:center'><b id='sgv'>+" + String(stlink.spotGainDb, 1) + "</b> dB</div></div>"
         "<form action='/save' method='POST' style='text-align:left;border-top:1px solid #222;padding-top:10px'>"
         "<div style='font-size:10px'>NAME:</div><input name='dname' value='" + xmlEscape(stlink.deviceName) + "'>"
         "<div style='font-size:10px'>.local DOMAIN:</div><input name='mdns' value='" + xmlEscape(stlink.mdnsName) + "'>"
         "<label style='font-size:11px'><input type='checkbox' name='hw' value='1' style='width:auto'" + String(stlink.enableHwButtons ? " checked" : "") + "> physical buttons</label>"
         " <label style='font-size:11px'><input type='checkbox' name='beep' value='1' style='width:auto'" + String(stlink.bootBeep ? " checked" : "") + "> beep on power-up</label>"
         "<button type='submit' style='width:100%;margin-top:8px'>SAVE</button></form>"
         "<p style='font-size:11px'><a href='/update'>OTA firmware</a> · <a href='/reset_wifi' onclick=\"return confirm('Erase Wi-Fi and open the setup portal?')\">erase Wi-Fi</a>"
         " · <a href='/factory_reset' style='color:#f66' onclick=\"return confirm('Erase EVERYTHING (Wi-Fi, name, presets, account, zone) and reset it to new?')\">factory reset</a></p></div>"
         "<script>function k(x){fetch('/key?k='+x)}function u(){fetch('/status.json').then(r=>r.json()).then(d=>{document.getElementById('st').innerHTML="
         "'<b>SOURCE:</b> '+d.source+' ('+d.status+')<br><b>PLAYING:</b> '+(d.item||'')+' — '+d.track+' '+d.artist+'<br><b>VOLUME:</b> '+d.vol+'% · <b>PRESET:</b> '+d.preset+"
         "'<br><b>SPOTIFY (eSDK):</b> '+d.spotify+'<br><b>MARGE:</b> '+d.marge+' · account '+d.acct+(d.full?' ✅':' ⏳')+"
         "'<br><b>MEM:</b> '+d.sram+' KB / PSRAM '+d.psram+' KB · buffer '+d.ring+' · '+d.temp+' °C'}).catch(()=>{})}setInterval(u,2500);u();"
         "var zt=null,zx=0;function zshow(v){document.getElementById('zr').value=v;document.getElementById('zv').textContent=(v>0?'+':'')+v}"
         "function zs(v){v=Math.max(-100,Math.min(100,parseInt(v)||0));zx=v;zshow(v);clearTimeout(zt);zt=setTimeout(()=>fetch('/zone?ajuste='+v),250)}"
         "function za(d){zs(zx+d)}"
         "function zu(first){fetch('/zone').then(r=>r.json()).then(z=>{if(first){zx=z.ajusteMs;zshow(zx)}"
         "document.getElementById('zst').innerHTML=z.activa?('zone with <b>'+z.maestra+'</b> · error '+z.errorMs+' ms · resync '+z.resinc):'no zone'}).catch(()=>{})}"
         "zu(true);setInterval(()=>zu(false),2000)</script></body></html>";
    serverWeb.send(200, "text/html", h);
  });
  serverWeb.on("/devices", HTTP_GET, []() { // diagnostics: which devices Spotify sees (answer in /log)
    bool ok = spWebApi("GET", "/v1/me/player/devices", "", "devices");
    serverWeb.send(200, "text/plain", ok ? "requested; see /log in 2 s" : "no token");
  });
  serverWeb.on("/zone", HTTP_GET, []() {
    if (serverWeb.hasArg("ajuste")) zoneSetTrimMs(serverWeb.arg("ajuste").toInt());   // V5.3: sync fine-tuning (ms, + = later)
    serverWeb.send(200, "application/json", zoneSlaveStatus());
  });
  serverWeb.on("/zoneogg", HTTP_GET, []() { zoneOggDump(serverWeb); });
  serverWeb.on("/zoneraw", HTTP_GET, []() { zoneRawDump(serverWeb); });
  serverWeb.on("/zonamaestra", HTTP_GET, []() { serverWeb.send(200, "application/json", zoneMasterStatus()); });
  // V6.0.22: /log = the whole log (up to 1000 lines); /log?n=100 = the last 100
  serverWeb.on("/log", HTTP_GET, []() { extern String sysLogDump(int); serverWeb.send(200, "text/plain; charset=utf-8", sysLogDump(serverWeb.hasArg("n") ? serverWeb.arg("n").toInt() : 0)); });
  serverWeb.on("/speedtest", HTTP_GET, []() {   // V5.5.54: see speedtest.h
    size_t n = serverWeb.hasArg("bytes") ? (size_t)serverWeb.arg("bytes").toInt() : 1048576;
    if (n < 1024) n = 1024;
    serverWeb.send(200, "text/plain", speedTestRun(serverWeb.arg("mode"), serverWeb.arg("url"), n));
  });
  serverWeb.on("/status.json", HTTP_GET, []() { serverWeb.sendHeader("Access-Control-Allow-Origin", "*"); serverWeb.send(200, "application/json", webStatusJson()); });
  serverWeb.on("/key", HTTP_GET, []() {
    String k = serverWeb.arg("k");
    if (k.startsWith("PRESET_")) { handleKey(k, "press", true); handleKey(k, "release", true); }
    else { handleKey(k, "press", true); notifyUserActivity(); }
    serverWeb.send(200, "text/plain", "OK");
  });
  serverWeb.on("/save", HTTP_POST, []() {
    String dn = serverWeb.arg("dname"); dn.trim();
    String md = serverWeb.arg("mdns"); md.trim(); md.toLowerCase();
    String clean; for (char ch : md) if (isAlphaNumeric(ch) || ch == '-') clean += ch;
    // V5.5.43: if the name changed and the .local still had the old name (or was empty), the .local follows the name
    if (dn.length() && (clean.length() == 0 || clean == mdnsSlug(stlink.deviceName))) clean = mdnsSlug(dn);
    bool hw = serverWeb.hasArg("hw");
    prefs.begin("stlink", false);
    if (dn.length()) { stlink.deviceName = dn; prefs.putString("dname", dn); }
    if (clean.length()) prefs.putString("mdns", clean);
    prefs.putBool("hw_btn", hw);
    prefs.putBool("bootbeep", serverWeb.hasArg("beep"));   // V6.0.41
    prefs.end();
    serverWeb.send(200, "text/html; charset=utf-8", "<meta http-equiv='refresh' content='15;url=/'><body style='background:#000;color:#0f0;font-family:monospace;text-align:center;padding:40px'>Saved. Restarting… (back by itself in 15 s)</body>");
    delay(800); stlinkRestart("/save");
  });
  serverWeb.on("/reset_wifi", HTTP_GET, []() { // Wi-Fi only (V4 also erased presets and cloud data)
    prefs.begin("stlink", false); prefs.remove("ssid"); prefs.remove("pass"); prefs.end();
    serverWeb.send(200, "text/plain; charset=utf-8", "Wi-Fi erased. Restarting in setup mode (" STLINK_SETUP_SSID ")…");
    delay(800); stlinkRestart("/reset_wifi");
  });
  serverWeb.on("/spgain", HTTP_GET, []() {   // V5.5.48: extra Spotify gain (0..6 dB), stored in NVS
    if (serverWeb.hasArg("db")) {
      stlink.spotGainDb = constrain(serverWeb.arg("db").toFloat(), 0.0f, 6.0f);
      prefs.begin("stlink", false); prefs.putFloat("spgain", stlink.spotGainDb); prefs.end();
    }
    serverWeb.send(200, "text/plain", String(stlink.spotGainDb, 1));
  });
  // V5.5.43: factory reset from the page (the Link has no reset button): erases the whole NVS -> boots clean
  // with the "Bose ST WLA" portal, like a freshly flashed board.
  serverWeb.on("/factory_reset", HTTP_GET, []() {
    serverWeb.send(200, "text/plain; charset=utf-8", "Erasing everything. Restarting in setup mode (" STLINK_SETUP_SSID ")…");
    delay(800);
    goStandby();
    SpShutdownForRestart(5000);   // V6.0.1: before erasing the NVS (afterwards the session has nothing to close with)
    nvs_flash_erase();
    ESP.restart();
  });
  // V6.0.1: core dump over the network (opening USB resets the board). /coredump_info = summary; /coredump = whole partition
  // (64 KB, ELF after a 24-byte header); /coredump?erase=1 erases it.
  serverWeb.on("/coredump_info", HTTP_GET, []() {
    extern String coreDumpInfo;
    serverWeb.send(200, "text/plain; charset=utf-8", coreDumpInfo);
  });
  serverWeb.on("/coredump", HTTP_GET, []() {
    if (serverWeb.hasArg("erase")) {
      esp_err_t e = esp_core_dump_image_erase();
      extern String coreDumpInfo; if (e == ESP_OK) coreDumpInfo = "no core dump (erased)";
      serverWeb.send(200, "text/plain", e == ESP_OK ? "erased" : "erase error");
      return;
    }
    const esp_partition_t* p = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_COREDUMP, NULL);
    if (!p) { serverWeb.send(404, "text/plain", "no coredump partition"); return; }
    serverWeb.setContentLength(p->size);
    serverWeb.send(200, "application/octet-stream", "");
    static uint8_t buf[2048];
    for (size_t off = 0; off < p->size; off += sizeof(buf)) {
      if (esp_partition_read(p, off, buf, sizeof(buf)) != ESP_OK) break;
      serverWeb.sendContent((const char*)buf, sizeof(buf));
    }
  });
  serverWeb.on("/update", HTTP_GET, []() {
    serverWeb.send(200, "text/html", String("<html><head><meta charset='UTF-8'>") + CSS + "</head><body><div class='c'><h3>OTA " STLINK_LINK_VERSION "</h3>"
      "<form method='POST' action='/update' enctype='multipart/form-data'><input type='file' name='update' accept='.bin'><button style='width:100%'>UPLOAD .BIN</button></form></div></body></html>");
  });
  serverWeb.on("/update", HTTP_POST, []() {
    if (Update.hasError()) serverWeb.send(200, "text/plain; charset=utf-8", "UPDATE FAILED");
    else serverWeb.send(200, "text/html; charset=utf-8", "<meta http-equiv='refresh' content='20;url=/'><body style='background:#000;color:#0f0;font-family:monospace;text-align:center;padding:40px'>OK. Restarting… (back by itself in 20 s)</body>");
    delay(800); stlinkRestart(Update.hasError() ? "OTA failed" : "OTA");
  }, []() {
    HTTPUpload& u = serverWeb.upload();
    // V5.5.57: OTA trace (after playing Spotify the upload used to stop at ~128 KB with the pioarduino network stack)
    static uint32_t otaT0 = 0, otaNext = 0;
    auto mem = []() { return String(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024) + " KB (block " +
                             String(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL) / 1024) + ")"; };
    if (u.status == UPLOAD_FILE_START) {
      otaT0 = millis(); otaNext = 0;
      // V6.0.2: the WebServer aborts the upload after 5 s without data (HTTP_MAX_SEND_WAIT). With Wi-Fi losses the PC
      // retries with growing waits and went over 5 s (cuts at 95 KB-2.4 MB). During OTA: 20 s.
      serverWeb.client().setTimeout(20000);
      sysLog("OTA", "start; SRAM " + mem());
      // V5.5.58: as zone master the OTA ended in TASK_WDT and the old version stayed: close the zone first
      if (zmNetT || zmActive) { zoneMasterStop(); sysLog("OTA", "zone (master) closed; SRAM " + mem()); }
      if (zs.active) zoneSlaveStop(false);
      goStandby();
      SpPlaybackStopForZone();   // V5.5.57: really stop the TrackPlayer (closes the CDN download) during OTA
      bool ok = Update.begin(UPDATE_SIZE_UNKNOWN);
      sysLog("OTA", String("Update.begin ") + (ok ? "OK" : "FAILED") + " in " + String(millis() - otaT0) + " ms; SRAM " + mem());
    }
    else if (u.status == UPLOAD_FILE_WRITE) {
      static uint32_t lastW = 0;
      uint32_t gap = (u.totalSize > u.currentSize) ? millis() - lastW : 0; lastW = millis();
      if (gap > 1500) sysLog("OTA", "pause of " + String(gap) + " ms without data at " + String(u.totalSize / 1024) + " KB");
      Update.write(u.buf, u.currentSize); esp_task_wdt_reset();   // V5.5.48: the upload takes >20 s
      if (u.totalSize >= otaNext) {
        otaNext = u.totalSize + 262144;
        sysLog("OTA", String(u.totalSize / 1024) + " KB in " + String(millis() - otaT0) + " ms; SRAM " + mem());
      }
    }
    else if (u.status == UPLOAD_FILE_END) {
      bool ok = Update.end(true);
      sysLog("OTA", String("end ") + String(u.totalSize / 1024) + " KB " + (ok ? "OK" : "FAILED") + " in " + String(millis() - otaT0) + " ms");
    }
    else if (u.status == UPLOAD_FILE_ABORTED) {
      sysLog("OTA", "ABORTED at " + String(u.totalSize / 1024) + " KB in " + String(millis() - otaT0) + " ms; SRAM " + mem());
      Update.abort();
    }
  });
  serverWeb.begin();
}

// ---------------------------------------------------------------- portal (no Wi-Fi), like the "Bose ST WLA" AP
void startCaptivePortal() {
  portalMode = true;
  setRgbLed(0, 0, 80);
  WiFi.mode(WIFI_AP_STA);
  WiFi.softAP(STLINK_SETUP_SSID);
  dnsPortal.start(53, "*", WiFi.softAPIP());
  serverWeb.on("/", HTTP_GET, []() {
    int n = WiFi.scanNetworks();
    String o;
    for (int i = 0; i < n; i++) o += "<option value='" + xmlEscape(WiFi.SSID(i)) + "'>" + xmlEscape(WiFi.SSID(i)) + " (" + String(WiFi.RSSI(i)) + " dBm)</option>";
    serverWeb.send(200, "text/html", String("<!DOCTYPE html><html><head><meta charset='UTF-8'><meta name='viewport' content='width=device-width,initial-scale=1'>") + CSS +
      "</head><body><div class='c'><h3>" STLINK_PRODUCT_NAME "</h3><form action='/save_setup' method='POST' style='text-align:left'>"
      "Network:<select name='ssid' style='width:100%;padding:8px;margin-bottom:8px'>" + o + "</select>Password:<input type='password' name='pass'>"
      "Name:<input name='dname' value='" + xmlEscape(stlink.deviceName) + "'><button style='width:100%'>SAVE AND CONNECT</button></form></div></body></html>");
  });
  serverWeb.on("/save_setup", HTTP_POST, []() {
    prefs.begin("stlink", false);
    prefs.putString("ssid", serverWeb.arg("ssid"));
    prefs.putString("pass", serverWeb.arg("pass"));
    if (serverWeb.arg("dname").length()) {
      prefs.putString("dname", serverWeb.arg("dname"));
      prefs.putString("mdns", mdnsSlug(serverWeb.arg("dname")));   // V5.5.43: the .local takes the given name
    }
    prefs.end();
    serverWeb.send(200, "text/html; charset=utf-8", "<body style='background:#000;color:#0f0;font-family:monospace;text-align:center;padding:40px'>Saved. Connecting…</body>");
    delay(1200); ESP.restart();
  });
  serverWeb.onNotFound([]() { serverWeb.sendHeader("Location", "http://192.168.4.1/", true); serverWeb.send(302, "text/plain", ""); });
  serverWeb.begin();
}

#endif

#ifndef MARGE_CLIENT_H
#define MARGE_CLIENT_H
// ============================================================================
// STLink — MARGE CLIENT (what BoseApp/MargeClient does on the real speaker)
// S_TOUCH_PRO acts as the Bose cloud (local "Marge" at http://s.t@<IP>/marge). This module asks that
// cloud exactly what a SoundTouch asks, through the same routes S_TOUCH_PRO's app.h serves:
//   - Device registration: POST <marge>/streaming/account/<acc>/device/     -> <adddeviceresponse><margetoken>
//   - Full account:     GET  <marge>/streaming/account/<acc>/full             -> native presets + sources
//   - Power on:         POST <marge>/streaming/support/power_on
//   - Auth server token: GET <marge>/streaming/device/<MAC>/streaming_token
//   - BMX catalog:      GET  <bmxRegistryUrl>                                 (LOCAL_INTERNET_RADIO)
//   - Spotify token:    POST <marge>/oauth/device/<MAC>/music/musicprovider/15/token/cs3 -> {access_token,expires_in}
//   - Store preset:     PUT  <marge>/streaming/account/<acc>/device/<MAC>/preset/<N>  (long press)
//   - Recent:           POST <marge>/streaming/account/<acc>/device/<MAC>/recent
// Everything runs on its own thread: while the Link waits for S_TOUCH_PRO, S_TOUCH_PRO can query the Link's
// 8090 (it does: account/full asks /info, storing asks /nowPlaying) without getting stuck.
// ============================================================================
#include "stlink_state.h"
#include "esdk_cspot.h"
#include <HTTPClient.h>

#define MARGE_CT "application/vnd.bose.streaming-v1.2+xml"

struct MargeJobs {
  volatile bool pair = false;
  volatile bool full = false;
  volatile bool powerOn = false;
  volatile bool token = false;
  volatile bool bmx = false;
  volatile uint8_t presetPut = 0;     // bits 1..6
  volatile bool recent = false;
  unsigned long tokenDueMs = 0;       // scheduled renewal (token timer)
  bool extAviso = false;              // V6.0.32: already logged that an external account is playing
  bool extLlaveOk = false;            // V6.0.32: already logged that the external account has its own key
  unsigned long fullRetryMs = 0;
  ContentItem recentItem;
};
static MargeJobs mj;
static TaskHandle_t margeTaskHandle = NULL;

inline String margeBase() { return baseUrlNoUser(stlink.margeServerUrl); }

static int margeHttp(const String& method, const String& url, const String& body, String& resp, int timeoutMs = 6000) {
  HTTPClient h;
  h.setConnectTimeout(3000);
  h.setTimeout(timeoutMs);
  if (!h.begin(url)) return -1;
  h.addHeader("Content-Type", MARGE_CT);
  h.addHeader("Accept", MARGE_CT);
  h.addHeader("User-Agent", "Bose/27.0.6 STPro_Link/5");
  if (stlink.margeToken.length()) h.addHeader("Authorization", stlink.margeToken);
  int code;
  if (method == "POST") code = h.POST(body);
  else if (method == "PUT") code = h.PUT(body);
  else code = h.GET();
  resp = (code > 0) ? h.getString() : "";
  h.end();
  return code;
}

// ---------------------------------------------------------------- account/full -> presets and sources
static String providerToSource(int id) {
  switch (id) { case 7: return "SPOTIFY"; case 11: return "LOCAL_INTERNET_RADIO"; case 2: return "INTERNET_RADIO";
                case 25: return "TUNEIN"; case 9: return "AUX"; default: return ""; }
}
static void applyAccountFull(const String& x) {
  // 1) Device presets (<device deviceid=MAC>...<presets><preset buttonNumber="N">)
  bool seen[7] = {false};
  int p = 0;
  while ((p = x.indexOf("<preset ", p)) != -1) {
    int e = x.indexOf("</preset>", p);
    if (e == -1) break;
    String blk = x.substring(p, e);
    p = e + 9;
    int n = xmlAttr(blk, 0, "buttonNumber").toInt();
    if (n < 1 || n > 6) continue;
    ContentItem c;
    c.type = xmlText(blk, "contentItemType");
    c.location = xmlText(blk, "location");
    c.itemName = xmlText(blk, "name");
    c.source = providerToSource(xmlText(blk, "sourceproviderid").toInt());
    c.sourceAccount = (c.source == "SPOTIFY") ? xmlText(blk, "username") : "";
    c.isPresetable = true;
    if (!c.source.length() || !c.location.length()) continue;
    StoredPreset& sp = stlink.presets[n];
    sp.ci = c; sp.used = true;
    if (!sp.createdOn) sp.createdOn = nowEpoch();
    sp.updatedOn = nowEpoch();
    seen[n] = true;
  }
  for (int i = 1; i <= 6; i++) if (!seen[i]) { stlink.presets[i] = StoredPreset(); }
  saveAllPresets();

  // 2) Account sources (<sources> after </devices>): the SPOTIFY one carries the user
  int s = x.indexOf("</devices>");
  if (s == -1) s = 0;
  String acct = "", cred = "";
  int q = s;
  while ((q = x.indexOf("<source ", q)) != -1) {
    int e = x.indexOf("</source>", q);
    if (e == -1) break;
    String blk = x.substring(q, e);
    q = e + 9;
    if (xmlText(blk, "sourceproviderid").toInt() != 7) continue;
    acct = xmlText(blk, "username");
    cred = xmlText(blk, "credential");
    break;
  }
  String prev = stlink.spotAccount;
  stlink.spotAccount = acct;
  stlink.spotCredential = cred;
  prefs.begin("stlink", false); prefs.putString("sp_acct", acct); prefs.end();
  stlink.accountFullOk = true;
  sysLog("MARGE", "account/full OK: Spotify '" + acct + "', presets " + String(seen[1]) + String(seen[2]) + String(seen[3]) +
                  String(seen[4]) + String(seen[5]) + String(seen[6]));
  if (acct.length()) {
    mj.token = true;                       // like the speaker: with the SPOTIFY source it requests its token
  } else if (prev.length() && esdk.loginKind == "oauth") {
    SpConnectionLogout();                  // the cloud removed the account: leave the session (like the speaker)
  }
}

// ---------------------------------------------------------------- jobs
static void jobPair() {
  if (stlink.margeAccountUUID.length() == 0 || !margeIsLocal()) return;
  String body = "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?><device deviceid=\"" + stlink.deviceId + "\">"
                "<name>" + xmlEscape(stlink.deviceName) + "</name><serialnumber>" + stlink.serialNumber + "</serialnumber>"
                "<firmwareVersion>" STLINK_FW_VERSION "</firmwareVersion><ipaddress>" + WiFi.localIP().toString() + "</ipaddress>"
                "<productcode>" STLINK_PRODUCT_NAME "</productcode></device>";
  String r;
  int code = margeHttp("POST", margeBase() + "/streaming/account/" + stlink.margeAccountUUID + "/device/", body, r);
  String tok = xmlText(r, "margetoken");
  if (tok.length()) { stlink.margeToken = tok; saveCloudConfig(); }
  sysLog("MARGE", "device registration in account " + stlink.margeAccountUUID + " -> HTTP " + String(code) + (tok.length() ? " (margetoken)" : ""));
  mj.full = true;
}

static void jobFull() {
  if (!margeIsLocal()) return;
  String acc = stlink.margeAccountUUID.length() ? stlink.margeAccountUUID : String("0");
  String r;
  int code = margeHttp("GET", margeBase() + "/streaming/account/" + acc + "/full", "", r, 9000);
  if (code == 200 && r.indexOf("<account") != -1) {
    applyAccountFull(r);
    notifyPresets();
    notifySourcesSoon();
    mj.fullRetryMs = 0;
  } else {
    sysLog("MARGE", "account/full failed (HTTP " + String(code) + "): retry in 60 s");
    mj.fullRetryMs = millis() + 60000UL;
  }
}

static void jobPowerOn() {
  if (!margeIsLocal()) return;
  String body = "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?><device-data><device id=\"" + stlink.deviceId +
                "\"><serialnumber>" + stlink.serialNumber + "</serialnumber><firmware-version>" STLINK_FW_VERSION
                "</firmware-version><product product_code=\"" STLINK_PRODUCT_NAME "\" type=\"" STLINK_VARIANT "\"/></device>"
                "<diagnostic-data><device-landscape><rssi>" + String(WiFi.RSSI()) + "</rssi><gateway-ip-address>" +
                WiFi.gatewayIP().toString() + "</gateway-ip-address></device-landscape></diagnostic-data></device-data>";
  String r;
  margeHttp("POST", margeBase() + "/streaming/support/power_on", body, r);
  margeHttp("GET", margeBase() + "/streaming/device/" + stlink.deviceId + "/streaming_token", "", r);
}

static void jobBmx() {
  if (stlink.bmxRegistryUrl.indexOf("bose.io") != -1) return;
  String r;
  int code = margeHttp("GET", baseUrlNoUser(stlink.bmxRegistryUrl), "", r);
  sysLog("MARGE", "BMX registry -> HTTP " + String(code) + (r.indexOf("LOCAL_INTERNET_RADIO") != -1 ? " (LOCAL_INTERNET_RADIO)" : ""));
}

static void jobToken() {
  if (!margeIsLocal() || stlink.spotAccount.length() == 0) return;
  String body = "{\"grant_type\":\"refresh_token\",\"refresh_token\":\"" + jsonEscape(stlink.spotCredential) +
                "\",\"username\":\"" + jsonEscape(stlink.spotAccount) + "\"}";
  HTTPClient h;
  h.setConnectTimeout(3000); h.setTimeout(8000);
  h.begin(margeBase() + "/oauth/device/" + stlink.deviceId + "/music/musicprovider/15/token/cs3");
  h.addHeader("Content-Type", "application/json");
  if (stlink.margeToken.length()) h.addHeader("Authorization", stlink.margeToken);
  int code = h.POST(body);
  String r = (code > 0) ? h.getString() : "";
  h.end();
  String tok = "";
  long exp = 0;
  int a = r.indexOf("\"access_token\"");
  if (a != -1) { a = r.indexOf('"', r.indexOf(':', a) + 1) + 1; tok = r.substring(a, r.indexOf('"', a)); }
  int e = r.indexOf("\"expires_in\"");
  if (e != -1) exp = r.substring(r.indexOf(':', e) + 1).toInt();
  if (code == 200 && tok.length() > 20) {
    if (exp < 120) exp = 120;
    stlink.spotTokenExpMs = millis() + (unsigned long)exp * 1000UL;
    mj.tokenDueMs = millis() + (unsigned long)(exp - 60) * 1000UL;     // "started token timer for %d seconds"
    sysLog("MARGE", "Spotify token received (lifetime " + String(exp / 60) + " min)");
    // V6.0.30: if an external account is playing (a guest's phone), the home token does NOT restart the session
    // (before it kicked it out and the music stopped). Checked every 5 min; once inactive it goes back home.
    esdk.homeToken = tok;   // V6.0.35: an external account's audio is requested with this
    if (esdk.conn == SP_LOGGED_IN && esdk.loginUser.length() && stlink.spotAccount.length() &&
        esdk.loginUser != stlink.spotAccount && esdk.activeDevice && !esdk.extVolverCasa) {
      mj.tokenDueMs = millis() + 300000UL;
      if (!mj.extAviso) { mj.extAviso = true; sysLog("MARGE", "external account playing '" + esdk.loginUser + "': its session is left alone"); }
      // V6.0.35: Spotify rejects login5/keymaster for cspot; audio goes with the home token (renewed here).
      if (!esdk.extCasaFalla) { cspot::setGlobalOAuthToken(tok.c_str()); return; }
      // The home token did not work: the phone's is used while it lasts (~1 h), then a clean return home.
      if (nowEpoch() - stlink.spotTokenChangedSec > 50UL * 60UL) {
        sysLog("MARGE", "external account without a usable token (the phone's is about to expire): back to the home account");
      } else {
        return;
      }
    }
    if (esdk.extVolverCasa) { esdk.extVolverCasa = false; esdk.extExterna = false; }
    mj.extAviso = false; mj.extLlaveOk = false;
    SpConnectionLoginOauthToken(stlink.spotAccount, tok);
  } else {
    mj.tokenDueMs = millis() + 60000UL;
    sysLog("MARGE", "Spotify token not available (HTTP " + String(code) + "): retry in 60 s");
  }
}

static void jobPresetPut(int n) {
  if (!margeIsLocal() || stlink.margeAccountUUID.length() == 0) return;
  const StoredPreset& p = stlink.presets[n];
  String body = "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?><preset id=\"" + String(n) + "\" buttonNumber=\"" + String(n) +
                "\" createdOn=\"" + String(p.createdOn) + "\" updatedOn=\"" + String(p.updatedOn) + "\">" + contentItemXml(p.ci, false) +
                "<contentItemType>" + xmlEscape(p.ci.type) + "</contentItemType><location>" + xmlEscape(p.ci.location) +
                "</location><name>" + xmlEscape(p.ci.itemName) + "</name></preset>";
  String r;
  int code = margeHttp("PUT", margeBase() + "/streaming/account/" + stlink.margeAccountUUID + "/device/" + stlink.deviceId +
                       "/preset/" + String(n), body, r, 9000);
  sysLog("MARGE", "preset " + String(n) + " '" + p.ci.itemName + "' sent to the cloud -> HTTP " + String(code));
}

static void jobRecent() {
  if (!margeIsLocal() || stlink.margeAccountUUID.length() == 0 || !mj.recentItem.isPresetable) return;
  String body = "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?><recent><contentItemType>" + xmlEscape(mj.recentItem.type) +
                "</contentItemType><location>" + xmlEscape(mj.recentItem.location) + "</location><name>" + xmlEscape(mj.recentItem.itemName) +
                "</name><lastplayedat>" + String(nowEpoch()) + "</lastplayedat></recent>";
  String r;
  margeHttp("POST", margeBase() + "/streaming/account/" + stlink.margeAccountUUID + "/device/" + stlink.deviceId + "/recent", body, r);
}

static void margeTask(void*) {
  vTaskDelay(pdMS_TO_TICKS(1500));
  while (true) {
    if (WiFi.status() == WL_CONNECTED) {
      if (mj.pair) { mj.pair = false; jobPair(); }
      if (mj.full) { mj.full = false; jobFull(); }
      if (mj.bmx) { mj.bmx = false; jobBmx(); }
      if (mj.powerOn) { mj.powerOn = false; jobPowerOn(); }
      if (esdk.extVolverCasa) mj.token = true;   // V6.0.35: return home requested by the external account without audio
      if (mj.token || (mj.tokenDueMs && (long)(millis() - mj.tokenDueMs) >= 0)) { mj.token = false; mj.tokenDueMs = 0; jobToken(); }
      if (mj.fullRetryMs && (long)(millis() - mj.fullRetryMs) >= 0) { mj.fullRetryMs = 0; jobFull(); }
      for (int n = 1; n <= 6; n++) if (mj.presetPut & (1 << n)) { mj.presetPut &= ~(1 << n); jobPresetPut(n); }
      if (mj.recent) { mj.recent = false; jobRecent(); }
    }
    vTaskDelay(pdMS_TO_TICKS(150));
  }
}

// ---------------------------------------------------------------- API for the rest of the firmware
void margeRequestTokenSoon() { mj.token = true; }
void margeSyncAccount() { mj.full = true; }              // TAP "sys syncMarge" / notification sourcesUpdated
void margePairSoon() { mj.pair = true; }
void margeSendPreset(int n) { if (n >= 1 && n <= 6) mj.presetPut |= (1 << n); }
void margeSendRecent(const ContentItem& c) { mj.recentItem = c; mj.recent = true; }

void margeBoot() { // speaker start-up: BMX, account, power on
  if (!margeIsLocal()) { sysLog("MARGE", "margeServerUrl = Bose cloud (factory): no local cloud, waiting for S_TOUCH_PRO"); return; }
  mj.bmx = true; mj.full = true; mj.powerOn = true;
  if (stlink.margeAccountUUID.length() && stlink.margeToken.length() == 0) mj.pair = true; // paired before 17000
  if (margeTaskHandle == NULL) xTaskCreatePinnedToCore(margeTask, "marge", 10240, NULL, 1, &margeTaskHandle, 1);
}
void margeStartTask() {
  if (margeTaskHandle == NULL) xTaskCreatePinnedToCore(margeTask, "marge", 10240, NULL, 1, &margeTaskHandle, 1);
}

#endif

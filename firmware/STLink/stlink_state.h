#ifndef STLINK_STATE_H
#define STLINK_STATE_H
// ============================================================================
// STLink — DEVICE STATE (replica of a "SoundTouch Wireless Link Adapter", binky variant)
// What on the real speaker lives in /mnt/nv (Presets.xml, Sources.xml, OverrideSdkPrivateCfg.xml,
// Marge.xml) lives here in NVS (Preferences "stlink").
// ============================================================================
#include <Arduino.h>
#include <Preferences.h>
#include <WiFi.h>
#include "pins_config.h"

#define STLINK_FW_VERSION   "27.0.6.46330.5043500 epdbuild.trunk.hepdswbld04.2022-08-04T11:20:29"
#define STLINK_PRODUCT_NAME "SoundTouch Wireless Link Adapter"   // BoseApp-binky.xml <productName>
#define STLINK_VARIANT      "binky"
#define STLINK_MODULE       "sm2"
#define STLINK_SETUP_SSID   "Bose ST WLA"                         // BoseApp-binky.xml <defaultSetupSsid>
#define STLINK_DEFAULT_VOL  50                                    // <volume defaultValue="50">
#define STLINK_LINK_VERSION "STPro_Link V6.0.42"

// Factory values (SoundTouchSdkPrivateCfg.xml). S_TOUCH_PRO changes them through 17000 during setup.
#define BOSE_MARGE_DEFAULT  "https://streaming.bose.com"
#define BOSE_BMX_DEFAULT    "https://content.api.bose.io/bmx/registry/v1/services"
#define BOSE_STATS_DEFAULT  "https://events.api.bosecm.com"
#define BOSE_SWUPD_DEFAULT  "https://worldwide.bose.com/updates/soundtouch"

// V5.5.42: no hard-coded fallback Wi-Fi; without saved Wi-Fi -> portal.

// ContentItem = Bose's unit of content (source + type + location + account + name)
struct ContentItem {
  String source = "";          // SPOTIFY, LOCAL_INTERNET_RADIO, INTERNET_RADIO, AUX, UPNP, STANDBY, INVALID_SOURCE
  String type = "";            // tracklisturl, stationurl, DO_NOT_RESUME, ...
  String location = "";        // /playback/container/<b64>, http://ESP/station.mp3?..., ...
  String sourceAccount = "";
  String itemName = "";
  String containerArt = "";
  bool isPresetable = true;
  bool valid() const { return source.length() > 0 && source != "INVALID_SOURCE"; }
};

struct StoredPreset {
  ContentItem ci;
  unsigned long createdOn = 0;
  unsigned long updatedOn = 0;
  bool used = false;
};

struct STLinkState {
  // Identity / network
  String wifiSsid, wifiPass;
  String mdnsName = "stlink";
  String deviceName = "STLink";
  String deviceId = "";          // SCM MAC (12 hex) = Bose deviceID
  String smscMac = "";           // 2nd MAC (on the real one: Wi-Fi interface)
  String serialNumber = "";
  String language = "4";         // <sysLanguage> (4 = Spanish on the real one)

  // Cloud configuration (what S_TOUCH_PRO writes through 17000 / setMargeAccount)
  String margeServerUrl = BOSE_MARGE_DEFAULT;
  String bmxRegistryUrl = BOSE_BMX_DEFAULT;
  String statsServerUrl = BOSE_STATS_DEFAULT;
  String swUpdateUrl = BOSE_SWUPD_DEFAULT;
  String margeAccountUUID = "";  // empty = not paired
  String margeToken = "";        // adddeviceresponse/margetoken
  bool   accountFullOk = false;  // /account/<id>/full already read (registers LOCAL_INTERNET_RADIO)

  // Spotify (what the cloud provides in the SPOTIFY source, sourceproviderid 7)
  String spotAccount = "";       // <username> of the SPOTIFY source in account/full (= sourceAccount)
  String spotCredential = "";    // <credential type="token_version_3">
  String spotAccessToken = "";
  unsigned long spotTokenExpMs = 0;
  unsigned long spotTokenChangedSec = 0;
  String connectUser = "";       // user that came in through Spotify Connect (phone app) or ZeroConf
  bool   connectFromPhone = false;

  // Playback
  String source = "STANDBY";
  String playStatus = "STOP_STATE"; // PLAY_STATE PAUSE_STATE BUFFERING_STATE STOP_STATE
  ContentItem nowItem;           // ContentItem currently playing
  ContentItem lastItem;          // for POWER (selectLastSource)
  String track, artist, album, stationName, artUrl, trackId, streamUrl;
  int durationSec = 0, positionSec = 0;
  unsigned long posUpdatedMs = 0;
  bool shuffle = false;
  String repeat = "REPEAT_OFF";
  bool seekSupported = true;
  int activePreset = 0;          // nowSelection
  bool receivedPlaybackRequest = false;

  // Volume
  int volume = STLINK_DEFAULT_VOL;
  bool muted = false;

  // Presets (1..6)
  StoredPreset presets[7];

  // Multiroom zone (same bookkeeping as Bose)
  String zoneMaster = "";        // master's MAC ("" = no zone)
  String zoneMasterIp = "";
  String zoneMembersXml = "";    // <member ipaddress=..>MAC</member>...
  bool   zoneIsMaster = false;
  volatile bool zoneSlaveAudio = false; // V5.2: playing the audio of a Bose master (multiroom)
  volatile bool zoneMasterAudio = false; // V5.4: we are master and our own engine (not audioLib) feeds the DAC

  // Misc
  String stProIp = "";           // IP of the margeServerUrl host (S_TOUCH_PRO)
  bool enableHwButtons = true;
  bool bootBeep = true;   // V6.0.41: power-up beep (can be turned off for bedrooms: no beep after a power cut)
  volatile float spotGainDb = 0.0f;      // V5.5.48: extra Spotify gain (0..6 dB) to match the radio
  bool powerSaving = true;
};

extern STLinkState stlink;
extern Preferences prefs;

// ---------------------------------------------------------------- XML / text helpers
inline String xmlEscape(const String& s) {
  String o; o.reserve(s.length() + 8);
  for (size_t i = 0; i < s.length(); i++) {
    char c = s[i];
    if (c == '&') o += "&amp;"; else if (c == '<') o += "&lt;"; else if (c == '>') o += "&gt;";
    else if (c == '"') o += "&quot;"; else if (c == '\'') o += "&apos;"; else o += c;
  }
  return o;
}
inline String xmlUnescape(String s) {
  s.replace("&lt;", "<"); s.replace("&gt;", ">"); s.replace("&quot;", "\""); s.replace("&apos;", "'");
  s.replace("&amp;", "&");
  return s;
}
inline String jsonEscape(const String& s) {
  String o; o.reserve(s.length() + 8);
  for (size_t i = 0; i < s.length(); i++) {
    char c = s[i];
    if (c == '"') o += "\\\""; else if (c == '\\') o += "\\\\"; else if (c == '\n') o += "\\n";
    else if (c == '\r') o += "\\r"; else if (c == '\t') o += "\\t"; else o += c;
  }
  return o;
}
// name="..." attribute inside the tag that starts at tagPos
inline String xmlAttr(const String& xml, int tagPos, const char* name) {
  if (tagPos < 0) return "";
  int end = xml.indexOf('>', tagPos);
  if (end == -1) end = xml.length();
  String k1 = String(" ") + name + "=\"";
  int a = xml.indexOf(k1, tagPos);
  char q = '"';
  if (a == -1 || a > end) { k1 = String(" ") + name + "='"; a = xml.indexOf(k1, tagPos); q = '\''; }
  if (a == -1 || a > end) return "";
  a += k1.length();
  int b = xml.indexOf(q, a);
  return (b == -1 || b > end) ? "" : xmlUnescape(xml.substring(a, b));
}
// Text of <tag>...</tag> (first occurrence from 'from')
inline String xmlText(const String& xml, const String& tag, int from = 0) {
  int a = xml.indexOf("<" + tag + ">", from);
  if (a == -1) return "";
  a += tag.length() + 2;
  int b = xml.indexOf("</" + tag + ">", a);
  return (b == -1) ? "" : xmlUnescape(xml.substring(a, b));
}
inline String urlDecode(const String& v) {
  String o;
  for (unsigned i = 0; i < v.length(); i++) {
    char c = v[i];
    if (c == '%' && i + 2 < v.length()) { o += (char)strtol(v.substring(i + 1, i + 3).c_str(), nullptr, 16); i += 2; }
    else if (c == '+') o += ' ';
    else o += c;
  }
  return o;
}
inline unsigned long nowEpoch() { time_t t = time(nullptr); return (t > 1700000000) ? (unsigned long)t : (1795000000UL + millis() / 1000); }

// Host:port of margeServerUrl ("http://s.t@192.168.1.50/marge" -> "192.168.1.50")
inline String hostOfUrl(String u) {
  int p = u.indexOf("://"); if (p != -1) u = u.substring(p + 3);
  p = u.indexOf('/'); if (p != -1) u = u.substring(0, p);
  p = u.lastIndexOf('@'); if (p != -1) u = u.substring(p + 1);
  return u;
}
// Base URL without "user@" (the ESP32 HTTPClient would take it as Basic Auth; the real speaker connects
// directly to the IP after the '@').
inline String baseUrlNoUser(String u) {
  int p = u.indexOf("://");
  String scheme = (p != -1) ? u.substring(0, p + 3) : "http://";
  String rest = (p != -1) ? u.substring(p + 3) : u;
  int slash = rest.indexOf('/');
  String hostPart = (slash != -1) ? rest.substring(0, slash) : rest;
  String path = (slash != -1) ? rest.substring(slash) : "";
  int at = hostPart.lastIndexOf('@'); if (at != -1) hostPart = hostPart.substring(at + 1);
  while (path.endsWith("/")) path.remove(path.length() - 1);
  return scheme + hostPart + path;
}
inline bool margeIsLocal() { return stlink.margeServerUrl.indexOf("bose.com") == -1 && stlink.margeServerUrl.length() > 8; }

// ---------------------------------------------------------------- ContentItem <-> XML
inline String contentItemXml(const ContentItem& c, bool withArt = true) {
  if (c.source == "STANDBY" || c.source.length() == 0) return "<ContentItem source=\"STANDBY\" isPresetable=\"false\" />";
  String x = "<ContentItem source=\"" + c.source + "\"";
  if (c.type.length()) x += " type=\"" + xmlEscape(c.type) + "\"";
  if (c.location.length() || c.source == "SPOTIFY" || c.source == "LOCAL_INTERNET_RADIO") x += " location=\"" + xmlEscape(c.location) + "\"";
  x += " sourceAccount=\"" + xmlEscape(c.sourceAccount) + "\"";
  x += String(" isPresetable=\"") + (c.isPresetable ? "true" : "false") + "\">";
  x += "<itemName>" + xmlEscape(c.itemName) + "</itemName>";
  if (withArt && c.containerArt.length()) x += "<containerArt>" + xmlEscape(c.containerArt) + "</containerArt>";
  x += "</ContentItem>";
  return x;
}
inline ContentItem parseContentItem(const String& xml) {
  ContentItem c;
  int p = xml.indexOf("<ContentItem");
  if (p == -1) p = xml.indexOf("<contentItem");
  if (p == -1) return c;
  c.source = xmlAttr(xml, p, "source");
  c.type = xmlAttr(xml, p, "type");
  c.location = xmlAttr(xml, p, "location");
  c.sourceAccount = xmlAttr(xml, p, "sourceAccount");
  String ip = xmlAttr(xml, p, "isPresetable");
  c.isPresetable = (ip != "false");
  c.itemName = xmlText(xml, "itemName", p);
  c.containerArt = xmlText(xml, "containerArt", p);
  return c;
}

// ---------------------------------------------------------------- NVS
inline void savePresetSlot(int i) {
  if (i < 1 || i > 6) return;
  prefs.begin("stlink", false);
  String k = "p" + String(i) + "_";
  StoredPreset& p = stlink.presets[i];
  prefs.putBool((k + "u").c_str(), p.used);
  prefs.putString((k + "s").c_str(), p.ci.source);
  prefs.putString((k + "t").c_str(), p.ci.type);
  prefs.putString((k + "l").c_str(), p.ci.location);
  prefs.putString((k + "a").c_str(), p.ci.sourceAccount);
  prefs.putString((k + "n").c_str(), p.ci.itemName);
  prefs.putString((k + "i").c_str(), p.ci.containerArt);
  prefs.putULong((k + "c").c_str(), p.createdOn);
  prefs.putULong((k + "d").c_str(), p.updatedOn);
  prefs.end();
}
inline void saveAllPresets() { for (int i = 1; i <= 6; i++) savePresetSlot(i); }

inline void saveCloudConfig() {
  prefs.begin("stlink", false);
  prefs.putString("marge", stlink.margeServerUrl);
  prefs.putString("bmx", stlink.bmxRegistryUrl);
  prefs.putString("stats", stlink.statsServerUrl);
  prefs.putString("swupd", stlink.swUpdateUrl);
  prefs.putString("acct", stlink.margeAccountUUID);
  prefs.putString("mtok", stlink.margeToken);
  prefs.end();
}

// V5.5.43: .local name derived from the device name ("Living Room" -> living-room.local)
inline String mdnsSlug(const String& name) {
  String s; bool dash = false;
  for (char ch : name) {
    if (isAlphaNumeric(ch)) { s += (char)tolower(ch); dash = false; }
    else if (s.length() && !dash) { s += '-'; dash = true; }
  }
  while (s.endsWith("-")) s.remove(s.length() - 1);
  if (s.length() > 32) s = s.substring(0, 32);
  return s.length() ? s : String("stlink");
}

inline void loadStateFromNVS() {
  prefs.begin("stlink", true);
  stlink.wifiSsid  = prefs.getString("ssid", "");
  stlink.wifiPass  = prefs.getString("pass", "");
  stlink.deviceName = prefs.getString("dname", "STLink");
  stlink.mdnsName  = prefs.getString("mdns", "");
  if (stlink.mdnsName.length() == 0) stlink.mdnsName = mdnsSlug(stlink.deviceName);   // V5.5.43
  stlink.volume    = prefs.getInt("vol", STLINK_DEFAULT_VOL);
  stlink.enableHwButtons = prefs.getBool("hw_btn", true);
  stlink.bootBeep = prefs.getBool("bootbeep", true);
  stlink.spotGainDb = constrain(prefs.getFloat("spgain", 0.0f), 0.0f, 6.0f);   // V5.5.48
  stlink.language  = prefs.getString("lang", "4");
  stlink.powerSaving = prefs.getBool("psave", true);
  stlink.margeServerUrl = prefs.getString("marge", BOSE_MARGE_DEFAULT);
  stlink.bmxRegistryUrl = prefs.getString("bmx", BOSE_BMX_DEFAULT);
  stlink.statsServerUrl = prefs.getString("stats", BOSE_STATS_DEFAULT);
  stlink.swUpdateUrl    = prefs.getString("swupd", BOSE_SWUPD_DEFAULT);
  stlink.margeAccountUUID = prefs.getString("acct", "");
  stlink.margeToken = prefs.getString("mtok", "");
  stlink.spotAccount = prefs.getString("sp_acct", "");
  stlink.shuffle = prefs.getBool("shuf", false);
  for (int i = 1; i <= 6; i++) {
    String k = "p" + String(i) + "_";
    StoredPreset& p = stlink.presets[i];
    p.used = prefs.getBool((k + "u").c_str(), false);
    p.ci.source = prefs.getString((k + "s").c_str(), "");
    p.ci.type = prefs.getString((k + "t").c_str(), "");
    p.ci.location = prefs.getString((k + "l").c_str(), "");
    p.ci.sourceAccount = prefs.getString((k + "a").c_str(), "");
    p.ci.itemName = prefs.getString((k + "n").c_str(), "");
    p.ci.containerArt = prefs.getString((k + "i").c_str(), "");
    p.ci.isPresetable = true;
    p.createdOn = prefs.getULong((k + "c").c_str(), 0);
    p.updatedOn = prefs.getULong((k + "d").c_str(), 0);
  }
  prefs.end();
  stlink.stProIp = margeIsLocal() ? hostOfUrl(stlink.margeServerUrl) : "";
  int c = stlink.stProIp.indexOf(':'); if (c != -1) stlink.stProIp = stlink.stProIp.substring(0, c);
}

static int pendingVolumeToSave = -1;
static unsigned long pendingVolumeTimeMs = 0;
inline void saveVolumeToNVS(int vol) {
  stlink.volume = constrain(vol, 0, 100);
  pendingVolumeToSave = stlink.volume;
  pendingVolumeTimeMs = millis();
}
inline void flushPendingVolumeToNVS() {
  if (pendingVolumeToSave >= 0 && millis() - pendingVolumeTimeMs >= 1500) {
    int v = pendingVolumeToSave; pendingVolumeToSave = -1;
    prefs.begin("stlink", false); prefs.putInt("vol", v); prefs.end();
  }
}

// ---------------------------------------------------------------- shared prototypes
void wsBroadcast(const String& xml);                  // gabbo_ws_8080.h
void notifyNowPlaying();                              // wapi_8090.h
void notifyVolume();
void notifyNowSelection(int slot);
void notifyPresets();
void notifySources();
void notifyZone();
void notifyUserActivity();
String buildNowPlayingXml();
String buildPresetsXml();
void selectContentItem(const ContentItem& c, int presetSlot);  // wapi_8090.h (STS: "select")
void goStandby();
void powerOnLastSource();
void storePresetFromNowPlaying(int slot);                      // long press
void sysLog(const String& tag, const String& msg);             // STPro_Link_V6.ino
void notifySourcesSoon();                                      // wapi_8090.h (from other threads)
void margeRequestTokenSoon();                                  // marge_client.h
void margeSyncAccount();
void margePairSoon();
void margeSendPreset(int n);
void margeSendRecent(const ContentItem& c);

#endif

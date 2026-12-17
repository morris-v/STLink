#ifndef WAPI_8090_H
#define WAPI_8090_H
// ============================================================================
// STLink — BOSE 8090 API, SAME RESPONSES AS A REAL WIRELESS LINK
// Template: what was captured read-only from a real SoundTouch Wireless Link Adapter
// (binky variant, firmware 27.0.6).
// A single dispatcher (wapiDispatch) serves 8090 over HTTP and the <msg> requests of WebSocket 8080.
// ============================================================================
#include "stlink_state.h"
#include "audio_engine.h"
#include "esdk_cspot.h"
#include "marge_client.h"
#include <WebServer.h>
#include <HTTPClient.h>
#include <vector>

WebServer serverWapi(8090);

static const char* XMLDECL = "<?xml version=\"1.0\" encoding=\"UTF-8\" ?>";
static volatile bool sourcesDirty = false;
static unsigned long keyPressMs[7] = {0};   // PRESET_1..6 pressed (to play / hold)
static unsigned long notifEndRestoreMs = 0;

inline String statusXml(const String& path) { return String(XMLDECL) + "<status>" + path + "</status>"; }
inline String errorXml(int value, const String& name, const String& text) {
  return String(XMLDECL) + "<errors deviceID=\"" + stlink.deviceId + "\"><error value=\"" + String(value) + "\" name=\"" + name +
         "\" severity=\"Unknown\">" + xmlEscape(text) + "</error></errors>";
}

// ---------------------------------------------------------------- state XML
String buildNowPlayingXml() {
  String d = stlink.deviceId;
  // V5.2: in a zone, the slave shows what the master plays (like a real Bose slave)
  // V5.3.6: search for "<nowPlaying " (with a space): "<nowPlaying" also matches "<nowPlayingUpdated" and the
  // Link returned the update wrapper instead of a clean <nowPlaying> like a real slave (S_TOUCH_PRO got confused).
  if (zs.active && zs.masterNowPlaying.indexOf("<nowPlaying ") != -1) {
    String x = zs.masterNowPlaying.substring(zs.masterNowPlaying.indexOf("<nowPlaying "));
    int e = x.indexOf("</nowPlaying>"); if (e != -1) x = x.substring(0, e + 13);
    int a = x.indexOf("deviceID=\""); if (a != -1) { int b = x.indexOf('"', a + 10); x = x.substring(0, a + 10) + d + x.substring(b); }
    return String(XMLDECL) + x;
  }
  if (stlink.source == "STANDBY") {
    return String(XMLDECL) + "<nowPlaying deviceID=\"" + d + "\" source=\"STANDBY\"><ContentItem source=\"STANDBY\" isPresetable=\"false\" /></nowPlaying>";
  }
  const ContentItem& c = stlink.nowItem;
  String x = String(XMLDECL) + "<nowPlaying deviceID=\"" + d + "\" source=\"" + stlink.source + "\"";
  if (c.sourceAccount.length() || stlink.source == "SPOTIFY") x += " sourceAccount=\"" + xmlEscape(c.sourceAccount) + "\"";
  x += ">";
  x += contentItemXml(c);
  if (stlink.source == "SPOTIFY") {
    x += "<track>" + xmlEscape(stlink.track) + "</track><artist>" + xmlEscape(stlink.artist) + "</artist><album>" + xmlEscape(stlink.album) +
         "</album><stationName></stationName>";
    x += stlink.artUrl.length() ? ("<art artImageStatus=\"IMAGE_PRESENT\">" + xmlEscape(stlink.artUrl) + "</art>") : String("<art artImageStatus=\"SHOW_DEFAULT_IMAGE\" />");
    if (stlink.durationSec > 0) x += "<time total=\"" + String(stlink.durationSec) + "\">" + String(stlink.positionSec) + "</time>";
    x += "<skipEnabled /><playStatus>" + stlink.playStatus + "</playStatus><shuffleSetting>" + String(stlink.shuffle ? "SHUFFLE_ON" : "SHUFFLE_OFF") +
         "</shuffleSetting><repeatSetting>" + stlink.repeat + "</repeatSetting><skipPreviousEnabled /><seekSupported value=\"" +
         String(stlink.seekSupported ? "true" : "false") + "\" /><account subscriptionType=\"spotify-connect\" /><streamType>TRACK_ONDEMAND</streamType>";
    if (stlink.trackId.length()) x += "<trackID>" + stlink.trackId + "</trackID>";
  } else if (stlink.source == "AUX") {
    x += "<playStatus>PLAY_STATE</playStatus>";
  } else { // LOCAL_INTERNET_RADIO / INTERNET_RADIO / UPNP / NOTIFICATION
    x += "<track>" + xmlEscape(stlink.track) + "</track><artist>" + xmlEscape(stlink.artist) + "</artist><album>" + xmlEscape(stlink.album) +
         "</album><stationName>" + xmlEscape(stlink.stationName) + "</stationName>";
    x += stlink.artUrl.length() ? ("<art artImageStatus=\"IMAGE_PRESENT\">" + xmlEscape(stlink.artUrl) + "</art>") : String("<art artImageStatus=\"SHOW_DEFAULT_IMAGE\" />");
    x += "<favoriteEnabled /><playStatus>" + stlink.playStatus + "</playStatus><streamType>RADIO_STREAMING</streamType>";
  }
  x += "</nowPlaying>";
  return x;
}

String buildPresetsXml() {
  String x = String(XMLDECL) + "<presets>";
  for (int i = 1; i <= 6; i++) {
    const StoredPreset& p = stlink.presets[i];
    if (!p.used) continue;
    x += "<preset id=\"" + String(i) + "\"";
    if (p.createdOn) x += " createdOn=\"" + String(p.createdOn) + "\" updatedOn=\"" + String(p.updatedOn) + "\"";
    x += ">" + contentItemXml(p.ci, false) + "</preset>";
  }
  x += "</presets>";
  return x;
}

String buildNowSelectionXml() {
  int s = stlink.activePreset;
  if (s >= 1 && s <= 6 && stlink.presets[s].used)
    return String(XMLDECL) + "<preset id=\"" + String(s) + "\">" + contentItemXml(stlink.presets[s].ci, false) + "</preset>";
  return String(XMLDECL) + "<preset id=\"0\"><ContentItem source=\"INVALID_SOURCE\" isPresetable=\"true\"><itemName></itemName></ContentItem></preset>";
}

String buildSourcesXml() {
  bool spReady = SpConnectionIsLoggedIn() && !stlink.connectFromPhone && stlink.spotAccount.length();
  String acct = stlink.spotAccount;
  String x = String(XMLDECL) + "<sources deviceID=\"" + stlink.deviceId + "\">";
  x += "<sourceItem source=\"AUX\" sourceAccount=\"AUX\" status=\"READY\" isLocal=\"true\" multiroomallowed=\"true\">AUX IN</sourceItem>";
  x += "<sourceItem source=\"AIRPLAY\" sourceAccount=\"AirPlay2DefaultUserName\" status=\"UNAVAILABLE\" isLocal=\"false\" multiroomallowed=\"false\">AirPlay2DefaultUserName</sourceItem>";
  x += "<sourceItem source=\"QPLAY\" sourceAccount=\"QPlay1UserName\" status=\"UNAVAILABLE\" isLocal=\"true\" multiroomallowed=\"true\">QPlay1UserName</sourceItem>";
  x += "<sourceItem source=\"QPLAY\" sourceAccount=\"QPlay2UserName\" status=\"UNAVAILABLE\" isLocal=\"true\" multiroomallowed=\"true\">QPlay2UserName</sourceItem>";
  x += "<sourceItem source=\"UPNP\" sourceAccount=\"UPnPUserName\" status=\"" + String(stlink.source == "UPNP" ? "READY" : "UNAVAILABLE") + "\" isLocal=\"false\" multiroomallowed=\"true\">UPnPUserName</sourceItem>";
  x += "<sourceItem source=\"BLUETOOTH\" status=\"UNAVAILABLE\" isLocal=\"true\" multiroomallowed=\"true\" />";
  x += "<sourceItem source=\"STORED_MUSIC_MEDIA_RENDERER\" sourceAccount=\"StoredMusicUserName\" status=\"UNAVAILABLE\" isLocal=\"false\" multiroomallowed=\"true\">StoredMusicUserName</sourceItem>";
  x += "<sourceItem source=\"NOTIFICATION\" status=\"UNAVAILABLE\" isLocal=\"false\" multiroomallowed=\"true\" />";
  if (acct.length())
    x += "<sourceItem source=\"SPOTIFY\" sourceAccount=\"" + xmlEscape(acct) + "\" status=\"" + String(spReady ? "READY" : "UNAVAILABLE") +
         "\" isLocal=\"false\" multiroomallowed=\"true\">" + xmlEscape(acct) + "</sourceItem>";
  x += "<sourceItem source=\"SPOTIFY\" sourceAccount=\"SpotifyConnectUserName\" status=\"" + String(stlink.connectFromPhone && SpConnectionIsLoggedIn() ? "READY" : "UNAVAILABLE") +
       "\" isLocal=\"false\" multiroomallowed=\"true\">SpotifyConnectUserName</sourceItem>";
  x += "<sourceItem source=\"SPOTIFY\" sourceAccount=\"SpotifyAlexaUserName\" status=\"UNAVAILABLE\" isLocal=\"false\" multiroomallowed=\"true\">SpotifyAlexaUserName</sourceItem>";
  x += "<sourceItem source=\"ALEXA\" status=\"UNAVAILABLE\" isLocal=\"false\" multiroomallowed=\"true\" />";
  if (stlink.accountFullOk) // the speaker registers LOCAL_INTERNET_RADIO when reading the account (S_TOUCH_PRO's GREEN indicator)
    x += "<sourceItem source=\"LOCAL_INTERNET_RADIO\" status=\"READY\" isLocal=\"false\" multiroomallowed=\"true\" />";
  x += "</sources>";
  return x;
}

String buildInfoXml() {
  String ip = WiFi.localIP().toString();
  return String(XMLDECL) + "<info deviceID=\"" + stlink.deviceId + "\"><name>" + xmlEscape(stlink.deviceName) + "</name><type>" STLINK_PRODUCT_NAME
         "</type><margeAccountUUID>" + xmlEscape(stlink.margeAccountUUID) + "</margeAccountUUID><components><component><componentCategory>SCM"
         "</componentCategory><softwareVersion>" STLINK_FW_VERSION "</softwareVersion><serialNumber>" + stlink.serialNumber +
         "</serialNumber></component><component><componentCategory>PackagedProduct</componentCategory><serialNumber>" + stlink.serialNumber +
         "P</serialNumber></component></components><margeURL>" + xmlEscape(stlink.margeServerUrl) + "</margeURL><networkInfo type=\"SCM\"><macAddress>" +
         stlink.deviceId + "</macAddress><ipAddress>" + ip + "</ipAddress></networkInfo><networkInfo type=\"SMSC\"><macAddress>" + stlink.smscMac +
         "</macAddress><ipAddress>" + ip + "</ipAddress></networkInfo><moduleType>" STLINK_MODULE "</moduleType><variant>" STLINK_VARIANT
         "</variant><variantMode>normal</variantMode><countryCode>US</countryCode><regionCode>US</regionCode></info>";
}

String buildZoneXml() {
  if (stlink.zoneMaster.length() == 0) return String(XMLDECL) + "<zone />";
  // V5.3.6: a real Bose slave answers its /getZone like this: the master as
  // sender (senderIsMaster="true") and ONLY itself as member.
  if (!stlink.zoneIsMaster && stlink.zoneMasterIp.length() && stlink.zoneMembersXml.indexOf(stlink.deviceId) != -1)
    return String(XMLDECL) + "<zone master=\"" + stlink.zoneMaster + "\" senderIPAddress=\"" + stlink.zoneMasterIp +
           "\" senderIsMaster=\"true\"><member ipaddress=\"" + WiFi.localIP().toString() + "\">" + stlink.deviceId + "</member></zone>";
  String x = String(XMLDECL) + "<zone master=\"" + stlink.zoneMaster + "\"";
  // V5.5.28: like a real Bose: the MASTER answers its getZone WITHOUT senderIPAddress / senderIsMaster
  if (!stlink.zoneIsMaster && stlink.zoneMasterIp.length()) x += " senderIPAddress=\"" + stlink.zoneMasterIp + "\"";
  x += ">" + stlink.zoneMembersXml + "</zone>";
  return x;
}

// ---------------------------------------------------------------- RECENTS (V5.1.0)
// The speaker stores the last presettable items it played (Recents in /mnt/nv). The Bose app requests them with
// <navigate menu="recents"/> (3rd tab: "Recents"); with nothing it answers totalItems 0.
struct RecentItem { ContentItem ci; unsigned long utc = 0; };
static std::vector<RecentItem> recentList;
static bool recentsLoaded = false;
static void recentsSave() {
  String x;
  for (auto& r : recentList) x += "<r t=\"" + String(r.utc) + "\">" + contentItemXml(r.ci) + "</r>";
  prefs.begin("stlink", false); prefs.putString("recents", x); prefs.end();
}
static void recentsLoad() {
  if (recentsLoaded) return;
  recentsLoaded = true;
  prefs.begin("stlink", true); String x = prefs.getString("recents", ""); prefs.end();
  int p = 0;
  while ((p = x.indexOf("<r ", p)) != -1 && recentList.size() < 10) {
    int e = x.indexOf("</r>", p); if (e == -1) break;
    String blk = x.substring(p, e);
    RecentItem r; r.utc = xmlAttr(blk, 0, "t").toInt(); r.ci = parseContentItem(blk);
    if (r.ci.valid()) recentList.push_back(r);
    p = e + 4;
  }
}
void addRecent(const ContentItem& c) {
  if (!c.valid() || !c.isPresetable || c.location.length() == 0) return; // "not sending recent because ... not presettable"
  recentsLoad();
  for (size_t i = 0; i < recentList.size(); i++) if (recentList[i].ci.location == c.location) { recentList.erase(recentList.begin() + i); break; }
  RecentItem r; r.ci = c; r.utc = nowEpoch();
  if (r.ci.containerArt.length() == 0 && stlink.artUrl.length() && c.source != "SPOTIFY") r.ci.containerArt = stlink.artUrl;
  recentList.insert(recentList.begin(), r);
  if (recentList.size() > 10) recentList.resize(10);
  recentsSave();
  wsBroadcast("<updates deviceID=\"" + stlink.deviceId + "\"><recentsUpdated /></updates>");
}
String buildNavigateRecentsXml() {
  recentsLoad();
  String x = String(XMLDECL) + "<navigateResponse menu=\"recents\"><totalItems>" + String(recentList.size()) + "</totalItems>";
  if (recentList.size()) {
    x += "<items>";
    for (auto& r : recentList)
      x += "<item Playable=\"1\"><name>" + xmlEscape(r.ci.itemName) + "</name><type>" + xmlEscape(r.ci.type) + "</type>" + contentItemXml(r.ci) + "</item>";
    x += "</items>";
  }
  x += "<utcTime>" + String(nowEpoch()) + "</utcTime></navigateResponse>";
  return x;
}
String buildRecentsXml() {
  recentsLoad();
  if (recentList.empty()) return String(XMLDECL) + "<recents />";
  String x = String(XMLDECL) + "<recents>";
  int id = 1;
  for (auto& r : recentList)
    x += "<recent deviceID=\"" + stlink.deviceId + "\" utcTime=\"" + String(r.utc) + "\" id=\"" + String(id++) + "\">" + contentItemXml(r.ci) + "</recent>";
  return x + "</recents>";
}

// ---------------------------------------------------------------- WebSocket updates
inline String upd(const String& inner) { return "<updates deviceID=\"" + stlink.deviceId + "\">" + inner + "</updates>"; }
inline String stripDecl(String s) { int d = s.indexOf("?>"); return (s.startsWith("<?xml") && d != -1) ? s.substring(d + 2) : s; }
void notifyNowPlaying() {
  String np = stripDecl(buildNowPlayingXml());
  wsBroadcast(upd("<nowPlayingUpdated>" + np + "</nowPlayingUpdated>"));
  // V5.5.31: like a real Bose: the master sends each slave its nowPlaying via POST /notification
  // (with masterIP); that way the slave's screen switches from Spotify to radio and back.
  if (stlink.zoneIsMaster && stlink.zoneMembersXml.length()) {
    extern void zoneMasterNotifySlaves(const String& path, const String& body);
    zoneMasterNotifySlaves("/notification", upd("<nowPlayingUpdated masterIP=\"" + WiFi.localIP().toString() + "\">" + np + "</nowPlayingUpdated>"));
  }
}
void notifyVolume() {
  wsBroadcast(upd("<volumeUpdated><volume deviceID=\"" + stlink.deviceId + "\"><targetvolume>" + String(stlink.volume) + "</targetvolume><actualvolume>" +
                  String(stlink.volume) + "</actualvolume><muteenabled>" + String(stlink.muted ? "true" : "false") + "</muteenabled></volume></volumeUpdated>"));
}
void notifyNowSelection(int slot) {
  if (slot < 1 || slot > 6) return;
  wsBroadcast(upd("<nowSelectionUpdated><preset id=\"" + String(slot) + "\">" + contentItemXml(stlink.presets[slot].ci, false) + "</preset></nowSelectionUpdated>"));
}
void notifyPresets() { wsBroadcast(upd("<presetsUpdated>" + stripDecl(buildPresetsXml()) + "</presetsUpdated>")); }
void notifySources() { wsBroadcast(upd("<sourcesUpdated />")); }
void notifySourcesSoon() { sourcesDirty = true; }
void notifyZone() { wsBroadcast(upd("<zoneUpdated>" + stripDecl(buildZoneXml()) + "</zoneUpdated>")); }
void notifyUserActivity() { wsBroadcast("<userActivityUpdate deviceID=\"" + stlink.deviceId + "\" />"); }

// ---------------------------------------------------------------- playback (what STS does on the speaker)
static bool playLocalRadio(const ContentItem& c) {
  // The location points to http://<S_TOUCH_PRO>/station.mp3?u=..&n=..&i=.. which returns the BMX JSON
  // {"name","imageUrl","audio":{"streamUrl","streams":[...]}} (silent_stream.h sendStationJson).
  String name = c.itemName, img = c.containerArt, stream = "";
  HTTPClient h;
  h.setConnectTimeout(2500); h.setTimeout(4000);
  if (h.begin(c.location)) {
    int code = h.GET();
    String j = (code == 200) ? h.getString() : "";
    h.end();
    int a = j.indexOf("\"streamUrl\"");
    if (a != -1) { a = j.indexOf('"', j.indexOf(':', a) + 1) + 1; stream = j.substring(a, j.indexOf('"', a)); stream.replace("\\/", "/"); }
    int n = j.indexOf("\"name\"");
    if (n != -1 && name.length() == 0) { n = j.indexOf('"', j.indexOf(':', n) + 1) + 1; name = j.substring(n, j.indexOf('"', n)); }
    int im = j.indexOf("\"imageUrl\"");
    if (im != -1) { im = j.indexOf('"', j.indexOf(':', im) + 1) + 1; img = j.substring(im, j.indexOf('"', im)); img.replace("\\/", "/"); }
  }
  if (stream.length() == 0) { // fallback: take u= from the location itself
    int u = c.location.indexOf("u=");
    if (u != -1) { int e = c.location.indexOf('&', u); stream = urlDecode(c.location.substring(u + 2, e == -1 ? c.location.length() : e)); }
  }
  if (stream.length() == 0) { sysLog("STS", "radio without stream: " + c.location); return false; }
  SpPlaybackPause();
  audioEngine.startHttpStream(stream, name, "LOCAL_INTERNET_RADIO");
  stlink.stationName = name;
  stlink.artUrl = img;
  return true;
}

void selectContentItem(const ContentItem& cIn, int presetSlot) {
  ContentItem c = cIn;
  if (presetSlot) stlink.activePreset = presetSlot; else stlink.activePreset = 0;
  if (c.source == "SPOTIFY") {
    String uri = locationToSpotifyUri(c.location);
    if (uri.length() == 0) { sysLog("STS", "SPOTIFY with invalid location: " + c.location); return; }
    // V5.5.27: Spotify preset while zone master with RADIO: stop the radio engine and release the Spotify
    // login (blocked while zoneMasterAudio); the zone switches to Spotify once cspot plays (zmWantSpot)
    if (stlink.zoneMasterAudio) { extern bool zoneMasterRadioToSpotify(); zoneMasterRadioToSpotify(); }
    if (stlink.source != "SPOTIFY") audioEngine.cleanWipe("SPOTIFY");
    stlink.source = "SPOTIFY";
    stlink.playStatus = "BUFFERING_STATE";
    if (c.sourceAccount.length() == 0) c.sourceAccount = stlink.spotAccount;
    stlink.nowItem = c;
    esdk.contextUri = uri;
    if (!SpConnectionIsLoggedIn()) {
      // Still connecting (boot): the eSDK stores the command (cachedPlaybackRequest) and plays it once connected.
      // If there is neither a token nor a session on the way: kSpErrorNetworkRequired (errorUpdate 1300), like the speaker.
      esdk.cachedUri = uri;
      stlink.receivedPlaybackRequest = true;
      if (esdk.conn == SP_LOGGED_OUT && stlink.spotAccessToken.length() == 0)
        wsBroadcast(upd("<errorUpdate><error value=\"1300\" name=\"MUSIC_SERVICE_COULD_NOT_CONNECT\" severity=\"Unknown\">kSpErrorNetworkRequired - not connected to Spotify</error></errorUpdate>"));
      margeRequestTokenSoon();
    } else {
      SpPlayUri(uri);
    }
  } else if (c.source == "LOCAL_INTERNET_RADIO" || c.source == "TUNEIN") {
    stlink.nowItem = c;
    playLocalRadio(c);
    stlink.nowItem = c;
  } else if (c.source == "INTERNET_RADIO" || c.source == "UPNP") {
    if (!c.location.startsWith("http")) { sysLog("STS", c.source + " without a playable URL"); return; }
    SpPlaybackPause();
    audioEngine.startHttpStream(c.location, c.itemName, c.source);
    stlink.nowItem = c;
  } else if (c.source == "AUX") {
    SpPlaybackPause();
    audioEngine.cleanWipe("AUX");
    stlink.playStatus = "PLAY_STATE";
    c.sourceAccount = "AUX"; if (c.itemName.length() == 0) c.itemName = "AUX IN";
    stlink.nowItem = c;
  } else {
    sysLog("STS", "unsupported source: " + c.source);
    return;
  }
  if (c.isPresetable) { margeSendRecent(c); addRecent(c); }
  notifyNowPlaying();
}

void playPresetSlot(int n) {
  if (n < 1 || n > 6 || !stlink.presets[n].used) return;
  // V5.0.8 (like the ST): pressing the Spotify preset that is ALREADY playing toggles shuffle (SF);
  // it stays that way (stored) until pressed again.
  if (n == stlink.activePreset && stlink.source == "SPOTIFY" && stlink.presets[n].ci.source == "SPOTIFY" &&
      (stlink.playStatus == "PLAY_STATE" || stlink.playStatus == "BUFFERING_STATE")) {
    stlink.shuffle = !stlink.shuffle;
    prefs.begin("stlink", false); prefs.putBool("shuf", stlink.shuffle); prefs.end();
    SpPlaybackEnableShuffle(stlink.shuffle);
    sysLog("PRESET", "preset " + String(n) + " again: SF " + String(stlink.shuffle ? "ON" : "OFF"));
    notifyNowSelection(n);
    notifyNowPlaying();
    return;
  }
  notifyNowSelection(n);
  selectContentItem(stlink.presets[n].ci, n);
}

// V5.5.64: a master going to standby dissolves the zone like Bose: removeZoneSlave to each slave, empty zone and
// zoneUpdated to S_TOUCH_PRO/app at once. Before it kept announcing the zone and S_TOUCH_PRO took a while to clear it.
void zoneMasterDissolve(const char* why) {
  if (!stlink.zoneIsMaster) return;
  String onlyMe = "<member ipaddress=\"" + WiFi.localIP().toString() + "\">" + stlink.deviceId + "</member>";
  String rest = stlink.zoneMembersXml; rest.replace(onlyMe, "");
  extern void zoneMasterForward(const String& path, const String& membersXml, const String& allMembersXml);
  extern void zoneMasterStop();
  if (rest.indexOf("<member") != -1) zoneMasterForward("/removeZoneSlave", rest, rest);
  stlink.zoneMaster = ""; stlink.zoneMembersXml = ""; stlink.zoneIsMaster = false; stlink.zoneMasterIp = "";
  sysLog("ZONE", String("master: dissolving the zone (") + why + ")");
  notifyZone();
  zoneMasterStop();
}

void goStandby() {
  zoneMasterDissolve("standby");
  if (stlink.source == "STANDBY") return;
  stlink.lastItem = stlink.nowItem;
  if (stlink.source == "SPOTIFY") SpPlaybackPause();
  audioEngine.cleanWipe("STANDBY");
  stlink.nowItem = ContentItem();
  stlink.activePreset = 0;
  notifyNowPlaying();
}

void powerOnLastSource() { // POWER from standby = selectLastSource
  if (stlink.source != "STANDBY") return;
  ContentItem c = stlink.lastItem;
  if (c.valid()) {
    int slot = 0;
    for (int i = 1; i <= 6; i++) if (stlink.presets[i].used && stlink.presets[i].ci.location == c.location) slot = i;
    if (c.source == "SPOTIFY" && SpPlaybackIsActiveDevice()) {
      audioEngine.cleanWipe("SPOTIFY"); stlink.source = "SPOTIFY"; stlink.nowItem = c; SpPlaybackPlay(); notifyNowPlaying();
    } else selectContentItem(c, slot);
  } else {
    selectContentItem(ContentItem{"AUX", "", "", "AUX", "AUX IN", "", true}, 0);
  }
}

// Long press of a preset (2 s, like the speaker): stores what is playing on that button
void storePresetFromNowPlaying(int slot) {
  if (slot < 1 || slot > 6) return;
  if (stlink.source == "STANDBY" || !stlink.nowItem.valid() || !stlink.nowItem.isPresetable) {
    sysLog("PRESET", "hold " + String(slot) + ": what is playing is not presettable (Action not available)");
    return;
  }
  StoredPreset& p = stlink.presets[slot];
  p.ci = stlink.nowItem;
  if (p.ci.type.length() == 0 || p.ci.type == "DO_NOT_RESUME") p.ci.type = (p.ci.source == "SPOTIFY") ? "tracklisturl" : "stationurl";
  if (p.ci.itemName.length() == 0) p.ci.itemName = stlink.stationName.length() ? stlink.stationName : stlink.album;
  p.ci.isPresetable = true;
  p.used = true;
  if (!p.createdOn) p.createdOn = nowEpoch();
  p.updatedOn = nowEpoch();
  savePresetSlot(slot);
  stlink.activePreset = slot;
  audioEngine.playBeep(); // V5.1.1: our own beep at half volume
  notifyPresets();
  margeSendPreset(slot);                    // PUT .../preset/N to the cloud (S_TOUCH_PRO replicates it to the others)
  sysLog("PRESET", "stored (hold) " + String(slot) + " = '" + p.ci.itemName + "'");
}

// Keys (/key API and physical buttons). PRESET_N: play on release (<2 s) / hold >= 2 s stores.
void handleKey(const String& key, const String& state, bool physical) {
  bool press = (state == "press"), release = (state == "release");
  if (physical) notifyUserActivity();
  if (key.startsWith("PRESET_")) {
    int n = key.substring(7).toInt();
    if (n < 1 || n > 6) return;
    if (press) { keyPressMs[n] = millis(); return; }
    if (release) {
      unsigned long held = keyPressMs[n] ? millis() - keyPressMs[n] : 0;
      keyPressMs[n] = 0;
      if (held >= 2000UL) storePresetFromNowPlaying(n);
      else playPresetSlot(n);
    }
    return;
  }
  if (!press) return;
  if (key == "POWER") { if (stlink.source == "STANDBY") powerOnLastSource(); else goStandby(); }
  else if (key == "PLAY") {
    if (stlink.source == "SPOTIFY") SpPlaybackPlay(); else if (stlink.source == "STANDBY") powerOnLastSource();
    else if (stlink.playStatus == "PAUSE_STATE") { audioEngine.togglePlayPause(); notifyNowPlaying(); }
  }
  else if (key == "PAUSE" || key == "STOP") {
    if (stlink.source == "SPOTIFY") SpPlaybackPause();
    else if (stlink.playStatus == "PLAY_STATE") audioEngine.togglePlayPause();
    if (stlink.source == "SPOTIFY") stlink.playStatus = "PAUSE_STATE";
    notifyNowPlaying();
  }
  else if (key == "PLAY_PAUSE") {
    if (stlink.source == "SPOTIFY") { if (esdk.isPlaying) SpPlaybackPause(); else SpPlaybackPlay(); }
    else if (stlink.source != "STANDBY") { audioEngine.togglePlayPause(); notifyNowPlaying(); }
  }
  else if (key == "NEXT_TRACK") { if (stlink.source == "SPOTIFY") SpPlaybackSkipToNext(); }
  else if (key == "PREV_TRACK") { if (stlink.source == "SPOTIFY") SpPlaybackSkipToPrev(); }
  else if (key == "VOLUME_UP" || key == "VOLUME_DOWN") {
    int v = constrain(stlink.volume + (key == "VOLUME_UP" ? 2 : -2), 0, 100);
    audioEngine.setVolume(v); SpPlaybackUpdateVolume(v); stlink.muted = false; notifyVolume();
  }
  else if (key == "MUTE") { stlink.muted = !stlink.muted; notifyVolume(); }
  else if (key == "SHUFFLE_ON" || key == "SHUFFLE_OFF") { if (stlink.source == "SPOTIFY") SpPlaybackEnableShuffle(key == "SHUFFLE_ON"); notifyNowPlaying(); }
  else if (key.startsWith("REPEAT_")) { if (stlink.source == "SPOTIFY") SpPlaybackEnableRepeat(key); notifyNowPlaying(); }
  else if (key == "AUX_INPUT") { selectContentItem(ContentItem{"AUX", "", "", "AUX", "AUX IN", "", true}, 0); }
}

// ---------------------------------------------------------------- zone (Bose bookkeeping)
static void zoneApply(const String& body, bool replace, bool add, bool remove) {
  int zp = body.indexOf("<zone");
  String master = xmlAttr(body, zp, "master");
  String members = "", removedXml = "";
  bool wasMaster = stlink.zoneIsMaster;
  String prevMembers = stlink.zoneMembersXml;   // V5.5.66: to notify all of them if the zone is dissolved
  int p = 0;
  while ((p = body.indexOf("<member", p)) != -1) {
    int e = body.indexOf("</member>", p);
    if (e == -1) break;
    String mac = body.substring(body.indexOf('>', p) + 1, e); mac.trim(); mac.replace(":", ""); mac.toUpperCase();
    String ip = xmlAttr(body, p, "ipaddress");
    String m1 = "<member ipaddress=\"" + ip + "\">" + mac + "</member>";
    members += m1;
    p = e + 9;
    if (remove) { if (stlink.zoneMembersXml.indexOf(m1) != -1) removedXml += m1; stlink.zoneMembersXml.replace(m1, ""); }
  }
  if (replace) { stlink.zoneMaster = master; stlink.zoneMembersXml = members; }
  else if (add) { if (stlink.zoneMaster.length() == 0) stlink.zoneMaster = master; stlink.zoneMembersXml += members; }
  master.toUpperCase();
  stlink.zoneIsMaster = (master == stlink.deviceId);
  String sender = xmlAttr(body, zp, "senderIPAddress");
  if (!stlink.zoneIsMaster && sender.length()) stlink.zoneMasterIp = sender;
  // If no slaves are left (or this one was left out), there is no zone
  String onlyMe = "<member ipaddress=\"" + WiFi.localIP().toString() + "\">" + stlink.deviceId + "</member>";
  String rest = stlink.zoneMembersXml; rest.replace(onlyMe, "");
  // V5.5.23: if we are master and a slave is removed, but OTHER really connected ones remain (e.g. one joined
  // without being on the list), we stay master with them. Before the whole zone was dissolved.
  if (wasMaster && remove && stlink.zoneIsMaster && rest.indexOf("<member") == -1) {
    extern String zoneMasterRemainingXml(const String& removedXml);
    String r = zoneMasterRemainingXml(removedXml + body);
    if (r.length()) { rest = r; sysLog("ZONE", "slaves still connected: staying master"); }
  }
  if (stlink.zoneIsMaster && rest.indexOf("<member") != -1) stlink.zoneMembersXml = onlyMe + rest;
  // V6.0.3: a SLAVE is in a zone while it has a master and is on the list. The addZoneSlave from an
  // STLink master carries ONLY the slave -> empty "rest" -> before the zone was cleared and its getZone returned <zone />.
  bool inZone = stlink.zoneIsMaster ? (rest.indexOf("<member") != -1)
                                    : (stlink.zoneMaster.length() && stlink.zoneMembersXml.indexOf(stlink.deviceId) != -1);
  if (!inZone) {
    stlink.zoneMaster = ""; stlink.zoneMembersXml = ""; stlink.zoneIsMaster = false; stlink.zoneMasterIp = "";
  }
  sysLog("ZONE", "zone -> " + stripDecl(buildZoneXml()));
  notifyZone();
  // V5.2: a Bose master adds us (setZone with senderIsMaster) or removes us (removeZoneSlave)
  bool fromMaster = xmlAttr(body, zp, "senderIsMaster") == "true";
  // V5.4: WE ARE the master (the app / S_TOUCH_PRO asked us): forward to the slaves and start the zone engine,
  // like Bose's ZoneServiceImpl::ForwardZoneRequest. A removeZoneSlave the slave echoes back no longer
  // finds the member and is not forwarded again.
  extern void zoneMasterForward(const String& path, const String& membersXml, const String& allMembersXml);
  extern void zoneMasterStart(); extern void zoneMasterStop();
  if (!fromMaster && (stlink.zoneIsMaster || wasMaster)) {
    if (replace && stlink.zoneIsMaster) { zoneMasterForward("/setZone", stlink.zoneMembersXml, stlink.zoneMembersXml); zoneMasterStart(); }
    else if (add && stlink.zoneIsMaster) { zoneMasterForward("/addZoneSlave", members, stlink.zoneMembersXml); zoneMasterStart(); }
    else if (remove && removedXml.length()) zoneMasterForward("/removeZoneSlave", removedXml, removedXml);
    // V5.5.66: the zone was dissolved (empty setZone from S_TOUCH_PRO/app, or the last one removed): removeZoneSlave to ALL we
    // had (and to connected ones not on the list), like Bose. Before, with an empty setZone only the master closed
    // and the slave only noticed when its connection dropped.
    if (wasMaster && !stlink.zoneIsMaster) {
      extern String zoneMasterRemainingXml(const String& excluir);
      String me = WiFi.localIP().toString(), avisar;
      int q = 0;
      while ((q = prevMembers.indexOf("<member", q)) != -1) {
        int e = prevMembers.indexOf("</member>", q); if (e == -1) break;
        String m = prevMembers.substring(q, e + 9); q = e + 9;
        if (m.indexOf("\"" + me + "\"") != -1 || removedXml.indexOf(m) != -1) continue;
        avisar += m;
      }
      avisar += zoneMasterRemainingXml(prevMembers + removedXml);
      if (avisar.length()) { zoneMasterForward("/removeZoneSlave", avisar, avisar); sysLog("ZONE", "zone dissolved: notifying " + avisar); }
    }
    if (!stlink.zoneIsMaster) zoneMasterStop();   // no slaves left
  }
  if (fromMaster && !stlink.zoneIsMaster && sender.length()) {
    if (remove && body.indexOf(stlink.deviceId) != -1) zoneSlaveStop(true);
    else if (add && zs.active && zs.masterIp == sender && body.indexOf(stlink.deviceId) != -1) zoneSlaveRejoinSoon(sender, master);   // V5.3.1
    // V6.0.17: when a Bose master dissolves the zone it sends an EMPTY setZone (no members); before that re-added us
    // as slave. Now we only join if the list includes us; a setZone from the master that does NOT include us = out of the zone.
    else if (!remove && body.indexOf(stlink.deviceId) != -1) zoneSlaveStart(sender, master);
    else if (!remove && zs.masterIp == sender) { sysLog("ZONE", "the master sent the zone without us: leaving"); zoneSlaveStop(false); notifyNowPlaying(); }
  }
}

// ---------------------------------------------------------------- dispatcher
static String serviceAvailabilityXml() {
  bool sp = SpConnectionIsLoggedIn() || stlink.spotAccount.length() > 0;
  return String(XMLDECL) + "<serviceAvailability><services>"
         "<service type=\"PANDORA\" isAvailable=\"false\" reason=\"PANDORA_GEO_RESTRICTION_ERROR\" />"
         "<service type=\"AIRPLAY\" isAvailable=\"false\" />"
         "<service type=\"ALEXA\" isAvailable=\"false\" />"
         "<service type=\"AMAZON\" isAvailable=\"false\" />"
         "<service type=\"BLUETOOTH\" isAvailable=\"false\" reason=\"INVALID_SOURCE_TYPE\" />"
         "<service type=\"BMX\" isAvailable=\"false\" />"
         "<service type=\"DEEZER\" isAvailable=\"false\" />"
         "<service type=\"LOCAL_INTERNET_RADIO\" isAvailable=\"" + String(stlink.accountFullOk ? "true" : "false") + "\" />"
         "<service type=\"LOCAL_MUSIC\" isAvailable=\"false\" />"
         "<service type=\"NOTIFICATION\" isAvailable=\"false\" />"
         "<service type=\"QPLAY\" isAvailable=\"false\" />"
         "<service type=\"SPOTIFY\" isAvailable=\"" + String(sp ? "true" : "false") + "\"" + String(sp ? "" : " reason=\"NO_ACCOUNT\"") + " />"
         "<service type=\"STORED_MUSIC_MEDIA_RENDERER\" isAvailable=\"false\" />"
         "<service type=\"UPNP\" isAvailable=\"false\" />"
         "</services></serviceAvailability>";
}

static const char* SUPPORTED_URLS[] = {"/info","/capabilities","/powerManagement","/pushCustomerSupportInfoToMarge","/netStats","/setMargeAccount","/name",
  "/storePreset","/networkInfo","/removePreset","/presets","/clockDisplay","/clockTime","/setMusicServiceAccount","/setMusicServiceOAuthAccount","/sources",
  "/key","/nameSource","/searchStation","/addStation","/removeStation","/genreStations","/select","/bookmark","/nowPlaying","/now_playing","/nowSelection",
  "/pdo","/removeMusicServiceAccount","/introspect","/volume","/DSPMonoStereo","/bass","/bassCapabilities","/setZone","/getZone","/addZoneSlave",
  "/removeZoneSlave","/addGroup","/removeGroup","/getGroup","/updateGroup","/supportedURLs","/pairLightswitch","/cancelPairLightswitch","/factoryDefault",
  "/language","/search","/navigate","/playbackRequest","/sourceDiscoveryStatus","/notification","/swUpdateStart","/swUpdateAbort","/swUpdateQuery",
  "/swUpdateCheck","/performWirelessSiteSurvey","/addWirelessProfile","/getActiveWirelessProfile","/stationInfo","/balance","/getBCOReset","/setBCOReset",
  "/trackInfo","/setup","/slaveMsg","/masterMsg","/serviceAvailability","/test","/listMediaServers","/requestToken","/soundTouchConfigurationStatus",
  "/clearPairedList","/enterPairingMode","/selectLastWiFiSource","/selectLastSoundTouchSource","/selectLastSource","/marge","/selectPreset",
  "/enterBluetoothPairing","/clearBluetoothPaired","/standby","/lowPowerStandby","/systemtimeout","/powersaving","/userActivity","/recents","/speaker",
  "/userRating","/userPlayControl","/selectLocalSource","/userTrackControl","/setProductSerialNumber","/setProductSoftwareVersion","/setPairedStatus",
  "/setPairingStatus","/criticalError","/marge","/playNotification","/setWiFiRadio","/bluetoothInfo","/setComponentSoftwareVersion","/OutputLatency",
  "/rebroadcastlatencymode"};

String wapiDispatch(const String& path, const String& method, const String& body, int& code, const String& clientIp) {
  code = 200;
  String d = stlink.deviceId;
  bool post = (method == "POST" || method == "PUT");

  if (path == "/info") return buildInfoXml();
  if (path == "/nowPlaying" || path == "/now_playing" || path == "/trackInfo") return buildNowPlayingXml();
  if (path == "/nowSelection") return buildNowSelectionXml();
  if (path == "/sources") return buildSourcesXml();
  if (path == "/getZone") return buildZoneXml();
  if (path == "/serviceAvailability") return serviceAvailabilityXml();
  if (path == "/capabilities")
    return String(XMLDECL) + "<capabilities deviceID=\"" + d + "\"><networkConfig><dualMode>true</dualMode><wsapiproxy>true</wsapiproxy><allInterfacesSupported />"
           "<wlanInterfaces /><security /></networkConfig><dspCapabilities><dspMonoStereo available=\"false\" /></dspCapabilities><lightswitch>false</lightswitch>"
           "<clockDisplay>false</clockDisplay><capability name=\"OutputLatency\" url=\"/OutputLatency\" info=\"\" /><capability name=\"rebroadcastlatencymode\" "
           "url=\"/rebroadcastlatencymode\" info=\"\" /><lrStereoCapable>false</lrStereoCapable><bcoresetCapable>false</bcoresetCapable>"
           "<disablePowerSaving>false</disablePowerSaving></capabilities>";
  if (path == "/supportedURLs") {
    String x = String(XMLDECL) + "<supportedURLs deviceID=\"" + d + "\">";
    for (auto u : SUPPORTED_URLS) x += String("<URL location=\"") + u + "\" />";
    return x + "</supportedURLs>";
  }
  if (path == "/presets") return buildPresetsXml();
  if (path == "/recents") return buildRecentsXml();
  if (path == "/navigate") {
    int np = body.indexOf("<navigate");
    // V5.5.67: also menu=recents without quotes (curl from PowerShell strips them; real speakers answer the same)
    if (xmlAttr(body, np, "menu") == "recents" || body.indexOf("menu=recents") != -1 || body.indexOf("menu='recents'") != -1) return buildNavigateRecentsXml();
    code = 404; return errorXml(1503, "HTTP_NOT_FOUND", "1503"); // same as the real Link (no browsing services)
  }
  if (path == "/swUpdateQuery")
    return String(XMLDECL) + "<swUpdateQueryResponse deviceID=\"" + d + "\"><state>IDLE</state><percentComplete>0</percentComplete><canAbort>false</canAbort></swUpdateQueryResponse>";
  if (path == "/listMediaServers") return String(XMLDECL) + "<ListMediaServersResponse />";
  if (path == "/bluetoothInfo") {
    String m = stlink.smscMac; String mm;
    for (int i = 0; i < 12 && i < (int)m.length(); i += 2) { if (i) mm += ":"; mm += m.substring(i, i + 2); }
    return String(XMLDECL) + "<BluetoothInfo BluetoothMACAddress=\"" + mm + "\" />";
  }
  if (path == "/getActiveWirelessProfile") return String(XMLDECL) + "<GetActiveWirelessProfileResponse><ssid>" + xmlEscape(WiFi.SSID()) + "</ssid></GetActiveWirelessProfileResponse>";
  if (path == "/webserver/pingRequest") { code = 404; return "ROMPAGER404"; } // the real one answers 404 (RomPager)
  if (path == "/getGroup") return String(XMLDECL) + "<group />";
  if (path == "/bassCapabilities") return String(XMLDECL) + "<bassCapabilities deviceID=\"" + d + "\"><bassAvailable>false</bassAvailable></bassCapabilities>";
  if (path == "/bass") return post ? statusXml("/bass") : String(XMLDECL) + "<bass deviceID=\"" + d + "\"><targetbass>0</targetbass><actualbass>0</actualbass></bass>";
  if (path == "/balance") return post ? statusXml("/balance") : String(XMLDECL) + "<balance deviceID=\"" + d + "\"><balanceAvailable>false</balanceAvailable><balanceMin>-7</balanceMin>"
                                         "<balanceMax>7</balanceMax><balanceDefault>0</balanceDefault><targetBalance>0</targetBalance><actualBalance>0</actualBalance></balance>";
  if (path == "/DSPMonoStereo") return post ? statusXml("/DSPMonoStereo") : String(XMLDECL) + "<DSPMonoStereo deviceID=\"" + d + "\"><mono enable=\"false\" /></DSPMonoStereo>";
  if (path == "/soundTouchConfigurationStatus")
    return String(XMLDECL) + "<SoundTouchConfigurationStatus status=\"" + String(stlink.margeAccountUUID.length() ? "SOUNDTOUCH_CONFIGURED" : "SOUNDTOUCH_NOT_CONFIGURED") + "\" />";
  if (path == "/powerManagement") return String(XMLDECL) + "<powerManagementResponse><powerState>FullPower</powerState><battery><capable>false</capable></battery></powerManagementResponse>";
  if (path == "/language") {
    if (post) { String l = xmlText(body, "sysLanguage"); if (l.length()) { stlink.language = l; prefs.begin("stlink", false); prefs.putString("lang", l); prefs.end(); } return statusXml("/language"); }
    return String(XMLDECL) + "<sysLanguage>" + stlink.language + "</sysLanguage>";
  }
  // V5.5.67: GET /powersaving on a real Link answers only <status>/powersaving</status> (reference
  // powersaving.xml); /systemtimeout keeps its own XML.
  if (path == "/powersaving" && !post) return statusXml("/powersaving");
  if (path == "/systemtimeout" || path == "/powersaving") {
    if (post) { stlink.powerSaving = body.indexOf(">false<") == -1; prefs.begin("stlink", false); prefs.putBool("psave", stlink.powerSaving); prefs.end(); return statusXml(path); }
    return String(XMLDECL) + "<systemtimeout><powersaving_enabled>" + String(stlink.powerSaving ? "true" : "false") + "</powersaving_enabled></systemtimeout>";
  }
  if (path == "/clockDisplay")
    return post ? statusXml("/clockDisplay") : String(XMLDECL) + "<clockDisplay><clockConfig timezoneInfo=\"America/Chihuahua\" userEnable=\"false\" timeFormat=\"TIME_FORMAT_12HOUR_ID\" "
                                               "userOffsetMinute=\"0\" brightnessLevel=\"70\" userUtcTime=\"0\" /></clockDisplay>";
  if (path == "/clockTime") return post ? statusXml("/clockTime") : String(XMLDECL) + "<clockTime utcTime=\"" + String(nowEpoch()) + "\" cueMusic=\"0\" timeFormat=\"TIME_FORMAT_12HOUR_ID\" brightness=\"70\" clockError=\"0\" utcSyncTime=\"" + String(nowEpoch()) + "\" />";
  if (path == "/networkInfo")
    return String(XMLDECL) + "<networkInfo wifiProfileCount=\"1\"><interfaces><interface type=\"WIFI_INTERFACE\" name=\"wlan0\" macAddress=\"" + stlink.smscMac +
           "\" ipAddress=\"" + WiFi.localIP().toString() + "\" ssid=\"" + xmlEscape(WiFi.SSID()) + "\" frequencyKHz=\"" + String(WiFi.channel() > 14 ? 5000000 + WiFi.channel() * 5000 : 2407000 + WiFi.channel() * 5000) +
           "\" state=\"NETWORK_WIFI_CONNECTED\" signal=\"" + String(WiFi.RSSI() > -55 ? "EXCELLENT_SIGNAL" : WiFi.RSSI() > -67 ? "GOOD_SIGNAL" : WiFi.RSSI() > -75 ? "MARGINAL_SIGNAL" : "POOR_SIGNAL") +
           "\" mode=\"STATION\" /></interfaces></networkInfo>";
  if (path == "/netStats") {
    int r = WiFi.RSSI();
    String q = r > -55 ? "Excellent" : r > -67 ? "Good" : r > -75 ? "Fair" : "Poor";
    return String(XMLDECL) + "<network-data><devices><device deviceID=\"" + d + "\"><deviceSerialNumber>" + stlink.serialNumber + "</deviceSerialNumber><interfaces><interface>"
           "<name>eth0</name><mac-addr>" + d + "</mac-addr><bindings><ipv4address>" + WiFi.localIP().toString() + "</ipv4address></bindings><running>true</running>"
           "<kind>Wireless</kind><ssid>" + xmlEscape(WiFi.SSID()) + "</ssid><rssi>" + q + "</rssi><frequencyKHz>" + String(2407000 + WiFi.channel() * 5000) +
           "</frequencyKHz></interface></interfaces></device></devices></network-data>";
  }
  if (path == "/name") {
    if (post) {
      String n = xmlText(body, "name"); n.trim();
      if (n.length()) { stlink.deviceName = n; prefs.begin("stlink", false); prefs.putString("dname", n); prefs.end(); wsBroadcast(upd("<nameUpdated />")); }
      return statusXml("/name");
    }
    return String(XMLDECL) + "<name>" + xmlEscape(stlink.deviceName) + "</name>";
  }
  if (path == "/volume") {
    if (post) {
      String v = xmlText(body, "volume");
      if (v.length()) { int nv = constrain(v.toInt(), 0, 100); audioEngine.setVolume(nv); SpPlaybackUpdateVolume(nv); stlink.muted = false; notifyVolume(); }
      return statusXml("/volume");
    }
    return String(XMLDECL) + "<volume deviceID=\"" + d + "\"><targetvolume>" + String(stlink.volume) + "</targetvolume><actualvolume>" + String(stlink.volume) +
           "</actualvolume><muteenabled>" + String(stlink.muted ? "true" : "false") + "</muteenabled></volume>";
  }
  if (path == "/key" && post) {
    int k = body.indexOf("<key");
    String state = xmlAttr(body, k, "state");
    String key = body.substring(body.indexOf('>', k) + 1, body.indexOf("</key>")); key.trim();
    handleKey(key, state, false);
    return statusXml("/key");
  }
  if (path == "/select" && post) {
    ContentItem c = parseContentItem(body);
    if (!c.valid()) { code = 400; return errorXml(1019, "CLIENT_XML_ERROR", "invalid ContentItem"); }
    int slot = 0;
    for (int i = 1; i <= 6; i++) if (stlink.presets[i].used && stlink.presets[i].ci.location == c.location && c.location.length()) slot = i;
    selectContentItem(c, slot);
    return statusXml("/select");
  }
  if (path == "/selectPreset" && post) {
    int n = xmlAttr(body, body.indexOf("<selectPreset"), "id").toInt();
    if (n < 1 || n > 6 || !stlink.presets[n].used) { code = 400; return errorXml(1012, "INVALID_PRESET", "preset " + String(n) + " is empty"); }
    playPresetSlot(n);
    return statusXml("/selectPreset");
  }
  if (path == "/storePreset" && post) {
    int pp = body.indexOf("<preset");
    int n = xmlAttr(body, pp, "id").toInt();
    ContentItem c = parseContentItem(body);
    if (n < 1 || n > 6 || !c.valid()) { code = 400; return errorXml(1019, "CLIENT_XML_ERROR", "invalid preset"); }
    StoredPreset& p = stlink.presets[n];
    p.ci = c; p.ci.isPresetable = true; p.used = true;
    unsigned long cOn = xmlAttr(body, pp, "createdOn").toInt(), uOn = xmlAttr(body, pp, "updatedOn").toInt();
    p.createdOn = cOn ? cOn : (p.createdOn ? p.createdOn : nowEpoch());
    p.updatedOn = uOn ? uOn : nowEpoch();
    savePresetSlot(n);
    notifyPresets();
    margeSendPreset(n);    // the speaker notifies the cloud (S_TOUCH_PRO recognizes it as an echo and ignores it)
    sysLog("PRESET", "storePreset " + String(n) + " = '" + c.itemName + "' (" + c.source + ")");
    return buildPresetsXml();
  }
  if (path == "/removePreset" && post) {
    int n = xmlAttr(body, body.indexOf("<preset"), "id").toInt();
    if (n >= 1 && n <= 6) { stlink.presets[n] = StoredPreset(); savePresetSlot(n); notifyPresets(); }
    return buildPresetsXml();
  }
  if (path == "/introspect" && post) {
    int ip = body.indexOf("<introspect");
    String src = xmlAttr(body, ip, "source"), acct = xmlAttr(body, ip, "sourceAccount");
    if (src == "SPOTIFY") {
      if (acct.length() == 0) { code = 400; return errorXml(1019, "CLIENT_XML_ERROR", "sourceAccount required"); }
      return spotifyIntrospectXml(acct);
    }
    code = 400; return errorXml(1005, "UNKNOWN_SOURCE_ERROR", "introspect not supported for " + src);
  }
  if (path == "/notification" && post && zs.active && body.indexOf("masterIP=") != -1 && body.indexOf("<nowPlaying") != -1) {
    { int np = body.indexOf("<nowPlaying "); if (np != -1) zs.masterNowPlaying = body.substring(np); } // what the master is playing
    notifyNowPlaying();
    return statusXml("/notification");
  }
  if (path == "/notification" && post) {
    if (body.indexOf("sourcesUpdated") != -1 || body.indexOf("presetsUpdated") != -1 || body.indexOf("acctModeUpdated") != -1) margeSyncAccount();
    return statusXml("/notification");
  }
  if (path == "/setMargeAccount" && post) {
    String acc = xmlText(body, "accountId"); acc.trim();
    if (acc.length() == 0) { code = 400; return errorXml(1019, "CLIENT_XML_ERROR", "accountId required"); }
    stlink.margeAccountUUID = acc;
    String bs = xmlText(body, "boseServer"); if (bs.length()) stlink.margeServerUrl = bs;
    String us = xmlText(body, "updateServer"); if (us.length()) stlink.swUpdateUrl = us;
    saveCloudConfig();
    margeStartTask();
    margePairSoon();       // device registration in the cloud AFTER answering (S_TOUCH_PRO is waiting for this response)
    sysLog("MARGE", "paired with account " + acc + " (requested by " + clientIp + ")");
    return statusXml("/setMargeAccount");
  }
  if (path == "/setMusicServiceOAuthAccount" && post) {
    int op = body.indexOf("<OAuthCredentials");
    if (xmlAttr(body, op, "source") == "SPOTIFY") {
      String user = xmlAttr(body, op, "user"), tok = xmlAttr(body, op, "code");
      if (tok.length() > 20) SpConnectionLoginOauthToken(user.length() ? user : stlink.spotAccount, tok);
    }
    return statusXml("/setMusicServiceOAuthAccount");
  }
  if (path == "/removeMusicServiceAccount" && post) {
    if (body.indexOf("SPOTIFY") != -1) SpConnectionLogout();
    return statusXml("/removeMusicServiceAccount");
  }
  if (path == "/standby" || path == "/lowPowerStandby") { goStandby(); return statusXml(path); }
  if (path == "/selectLastSource" || path == "/selectLastSoundTouchSource" || path == "/selectLastWiFiSource") { powerOnLastSource(); return statusXml(path); }
  if (path == "/selectLocalSource") { handleKey("AUX_INPUT", "press", false); return statusXml(path); }
  if (path == "/userActivity") { notifyUserActivity(); return statusXml("/userActivity"); }
  if (path == "/userPlayControl" && post) {
    String a = xmlText(body, "PlayControl");
    if (a == "PLAY_CONTROL" || a == "PLAY") handleKey("PLAY", "press", false);
    else if (a == "PAUSE_CONTROL" || a == "PAUSE" || a == "STOP_CONTROL" || a == "STOP") handleKey("PAUSE", "press", false);
    else handleKey("PLAY_PAUSE", "press", false);
    return statusXml("/userPlayControl");
  }
  if (path == "/userTrackControl" && post) {
    int tp = body.indexOf("<TrackControl");
    String a = body.substring(body.indexOf('>', tp) + 1, body.indexOf("</TrackControl>")); a.trim();
    if (a == "SEEK_TO_TIME") { long s = xmlAttr(body, tp, "startSecond").toInt(); SpPlaybackSeek(s * 1000L); stlink.positionSec = s; stlink.posUpdatedMs = millis(); }
    else if (a.indexOf("NEXT") != -1) handleKey("NEXT_TRACK", "press", false);
    else if (a.indexOf("PREV") != -1) handleKey("PREV_TRACK", "press", false);
    return statusXml("/userTrackControl");
  }
  if (path == "/speaker" && post) { // audio notification <play_info><url>..</url><volume>..</volume>
    String url = xmlText(body, "url");
    if (url.startsWith("http")) {
      stlink.lastItem = stlink.nowItem.valid() ? stlink.nowItem : stlink.lastItem;
      String vol = xmlText(body, "volume");
      if (vol.length()) audioEngine.setVolume(constrain(vol.toInt(), 0, 100));
      SpPlaybackPause();
      audioEngine.startHttpStream(url, xmlText(body, "service"), "NOTIFICATION");
      stlink.nowItem = ContentItem{"NOTIFICATION", "", url, "", xmlText(body, "message"), "", false};
      notifEndRestoreMs = 1;
      notifyNowPlaying();
    }
    return statusXml("/speaker");
  }
  if (path == "/playNotification") { audioEngine.playBeep(); return statusXml("/playNotification"); }
  // V5.5.15: who changes the zone (the zone used to dissolve "by itself" when changing preset)
  if ((path == "/setZone" || path == "/addZoneSlave" || path == "/removeZoneSlave" || ((path == "/slaveMsg" || path == "/masterMsg") && body.indexOf("<zone") != -1)) && (post || path.endsWith("Msg")))
    sysLog("ZONE", path + " from " + clientIp + ": " + body.substring(0, 220));
  if (path == "/setZone" && post) { zoneApply(body, true, false, false); return statusXml("/setZone"); }
  if (path == "/addZoneSlave" && post) { zoneApply(body, false, true, false); return statusXml("/addZoneSlave"); }
  if (path == "/removeZoneSlave" && post) { zoneApply(body, false, false, true); return statusXml("/removeZoneSlave"); }
  if (path == "/slaveMsg" || path == "/masterMsg") { if (body.indexOf("<zone") != -1) zoneApply(body, true, false, false); return statusXml(path); }
  if (path == "/OutputLatency") return String(XMLDECL) + "<OutputLatency deviceID=\"" + d + "\" latency=\"20\" />";
  if (path == "/rebroadcastlatencymode") return post ? statusXml(path) : String(XMLDECL) + "<rebroadcastlatencymode mode=\"SYNC_TO_ROOM\" controllable=\"false\" />";
  if (path == "/pdo" && post) {
    String cur = (stlink.source == "STANDBY") ? "Standby" : "On";
    return "Current State: '" + cur + "'";
  }
  if (path == "/marge") return String(XMLDECL) + "<marge><margeURL>" + xmlEscape(stlink.margeServerUrl) + "</margeURL><margeAccountUUID>" + xmlEscape(stlink.margeAccountUUID) + "</margeAccountUUID></marge>";
  if (path == "/requestToken") return String(XMLDECL) + "<bearertoken value=\"" + xmlEscape(stlink.margeToken) + "\" />";
  if (path == "/factoryDefault" && post) {
    prefs.begin("stlink", false); prefs.clear(); prefs.end();
    delay(300); stlinkRestart("/factoryDefault");
    return statusXml("/factoryDefault");
  }
  for (auto u : SUPPORTED_URLS) if (path == u) { sysLog("WAPI", "no effect: " + method + " " + path + " (" + clientIp + ")"); return statusXml(path); }
  code = 404;
  sysLog("WAPI", "404: " + method + " " + path + " (" + clientIp + ")" + (body.length() ? " body: " + body.substring(0, 80) : String("")));
  return errorXml(404, "HTTP_STATUS_NOT_FOUND", "unknown url " + path);
}

void wapiBegin() {
  serverWapi.onNotFound([]() {
    String m = (serverWapi.method() == HTTP_GET) ? "GET" : (serverWapi.method() == HTTP_POST) ? "POST" : (serverWapi.method() == HTTP_PUT) ? "PUT" : "OTHER";
    int code = 200;
    String body = serverWapi.hasArg("plain") ? serverWapi.arg("plain") : "";
    String r = wapiDispatch(serverWapi.uri(), m, body, code, serverWapi.client().remoteIP().toString());
    serverWapi.sendHeader("Access-Control-Allow-Origin", "*");
    if (r == "ROMPAGER404") { // same page as the speaker's RomPager server
      serverWapi.send(404, "text/html", "<html>\n<head>\n<title>Object Not Found</title>\n</head>\n<body>\n<h1>Object Not Found</h1>\nThe requested URL '" +
                      serverWapi.uri() + "' was not found on the RomPager Advanced server.<p>\n\n</body>\n</html>\n");
      return;
    }
    serverWapi.send(code, r.startsWith("Current State") ? "text/plain" : "text/xml", r);
  });
  serverWapi.begin();
}

void wapiLoop() {
  serverWapi.handleClient();
  { // V5.5.37: S_TOUCH_PRO probes 8200 (Spotify module) and raised an alarm with an STLink master; a Bose leaves it open.
    // Always open, except as master with 2+ slaves (then sockets do run short).
    extern volatile bool zmLean; extern volatile int zmSlavesOn; extern WebServer serverZeroConf; static bool zcClosed = false;
    bool cerrar = zmLean && zmSlavesOn >= 2;
    if (cerrar != zcClosed) { zcClosed = cerrar; if (cerrar) serverZeroConf.stop(); else serverZeroConf.begin(); sysLog("ZONE", String("ZeroConf 8200 ") + (cerrar ? "closed (2+ slaves)" : "open")); }
  }
  { extern void zoneMasterKickPending(); zoneMasterKickPending(); }   // V6.0.48
  { extern volatile bool zmAutoEnd;   // V5.5.34: the master has no slaves left (powered off): end of the zone, like Bose
    if (zmAutoEnd) { zmAutoEnd = false; stlink.zoneMaster = ""; stlink.zoneMembersXml = ""; stlink.zoneIsMaster = false; stlink.zoneMasterIp = "";
      sysLog("ZONE", "no slaves: end of the zone"); notifyZone(); extern void zoneMasterStop(); zoneMasterStop(); } }
  if (esdk.dirty) { esdk.dirty = false; notifyNowPlaying(); }
  if (esdk.volDirty) { esdk.volDirty = false; notifyVolume(); }
  if (sourcesDirty) { sourcesDirty = false; notifySources(); }
  // End of a /speaker notification: go back to what was before
  if (notifEndRestoreMs && stlink.source == "NOTIFICATION" && audioEngine.streamEnded) {
    notifEndRestoreMs = 0; audioEngine.streamEnded = false;
    ContentItem prev = stlink.lastItem;
    audioEngine.cleanWipe("STANDBY"); stlink.nowItem = ContentItem();
    if (prev.valid() && prev.source != "SPOTIFY") selectContentItem(prev, stlink.activePreset);
    else notifyNowPlaying();
  }
  // Time bar: the speaker sends nowPlayingUpdated ~every 30 s while Spotify plays
  static unsigned long lastNp = 0;
  if (stlink.source == "SPOTIFY" && stlink.playStatus == "PLAY_STATE" && millis() - lastNp > 30000UL) { lastNp = millis(); notifyNowPlaying(); }
}

#endif

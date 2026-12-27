#ifndef ESDK_CSPOT_H
#define ESDK_CSPOT_H
// ============================================================================
// STLink — "SIMULATED eSDK" ON TOP OF CSPOT
// The Bose speaker uses libspotify_embedded_shared.so (eSDK 3.88.29) with this API (taken from the
// binky firmware): SpInit, SpConnectionLoginOauthToken / LoginBlob / LoginZeroConf / Logout,
// SpConnectionIsLoggedIn, SpPlayUri, SpPlayPreset, SpPlaybackPlay/Pause/Seek/SkipToNext/SkipToPrev,
// SpPlaybackEnableShuffle/Repeat, SpPlaybackUpdateVolume, SpPlaybackIsActiveDevice, SpGetMetadata,
// SpZeroConfGetVars, and the kSpConnectionNotify* / kSpPlaybackNotify* events.
// Here each function is implemented with cspot (open-source Spotify Connect engine) + the Spotify Web API
// (for "play this URI on this device", which the eSDK does internally and cspot does not expose).
//
// How the session arrives (same as on the real speaker with S_TOUCH_PRO):
//   1) Marge (S_TOUCH_PRO) returns the SPOTIFY source with <username> in /account/<id>/full.
//   2) The Link requests the token: POST <marge>/oauth/device/<MAC>/music/musicprovider/15/token/cs3
//      -> {access_token, expires_in}.  (marge_client.h)
//   3) SpConnectionLoginOauthToken(username, token)  ==  cspot LoginBlob authType=3
//      (AUTHENTICATION_SPOTIFY_TOKEN: login to the Spotify AP with an OAuth token with "streaming" scope).
//   4) When it expires, the Link requests another token (like STSCertified "started token timer for %d seconds").
//   Also: ZeroConf 8200 (phone, or S_TOUCH_PRO with tokenType=accesstoken) = SpConnectionLoginZeroConf.
// The real speaker does NOT store Spotify credentials (SPOTIFY.<user>.xml only has account+shuffle):
// neither does the Link; everything comes again from Marge at boot.
// ============================================================================
#include "stlink_state.h"
#include "audio_engine.h"
#include <WebServer.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <map>
#include <memory>
#include <vector>

#ifdef USE_CSPOT_ENGINE
  #include "cspot.h"
  #include "BellLogger.h"
  #include "URLParser.h"
#endif
extern volatile uint32_t stlinkLoadFrames;   // SpircHandler.cpp (STLINK mod 12)

WebServer serverZeroConf(8200);

// ---------------------------------------------------------------- simulated eSDK state
enum SpConnState { SP_LOGGED_OUT = 0, SP_LOGGING_IN, SP_LOGGED_IN, SP_RECONNECTING };
struct EsdkSim {
  volatile SpConnState conn = SP_LOGGED_OUT;
  volatile bool loginRequested = false;
  volatile bool logoutRequested = false;
  volatile bool activeDevice = false;      // kSpPlaybackNotifyBecameActive / Inactive
  volatile bool isPlaying = false;
  volatile bool dirty = false;             // nowPlayingUpdated must be sent (from the main loop)
  volatile bool volDirty = false;
  volatile bool reachedPending = false;    // tell cspot the audio reached the output (TRACK_INFO)
  String cachedUri = "";                   // cachedPlaybackRequest: command that arrived before connecting
  uint8_t playRetries = 0;
  unsigned long playSentMs = 0;            // SpPlayUri sent and still no PLAYBACK_START
  volatile int startPosMs = -1;             // V6.0.28: position the track started at (transfer/LOAD in the middle of a song); -1 = no data
  unsigned long stuckSinceMs = 0;          // V5.5.40: retries used up and it still has not started
  uint32_t loadFramesAtPlay = 0;           // V5.5.41: Spirc LOADs counted when SpPlayUri was sent
  volatile bool muteUntilLoad = false;     // V6.0.5: preset requested: mute the old audio until its LOAD arrives
  unsigned long muteSinceMs = 0;
  unsigned long loadCheckMs = 0;           // V5.5.41: when to check whether the LOAD arrived
  bool fastRelogin = false;                // V5.5.41: the session was already rebuilt for this request
  volatile uint32_t beat = 0;              // V5.5.40: cspot loop iterations (to see if it got stuck)
  volatile bool applyShuffle = false;      // after a preset starts, apply the stored shuffle (SF)
  volatile bool helloRequested = false;    // re-announce in Spotify Connect before "play here"
  unsigned long loggedInMs = 0;
  String loginUser = "";                   // user the login was made with
  String loginKind = "";                   // "oauth" | "zeroconf"
  // V6.0.35: external account (Spotify Connect). Spotify rejects login5/keymaster for cspot, so audio is requested with
  // the home token (it does not expire: S_TOUCH_PRO renews it). If the CDN rejects it, the phone's is used, then back home.
  String homeToken = "";                   // last home token received from Marge
  volatile bool extExterna = false;        // the current session belongs to another account
  volatile bool extCasaFalla = false;      // the home token did not work for the external account's audio
  volatile bool extVolverCasa = false;     // request going back to the home account
  volatile uint8_t trackFails = 0;         // "Track failed to load" in a row
  String contextUri = "";                  // spotify:playlist:... currently playing
  String ctxName = "", ctxNameUri = "";    // V6.0.20: context name (playlist/album/artist) and which URI it belongs to
  String ctxAskUri = "";                   // V6.0.20: URI whose name was already requested from the Web API
  String ctxPendName = "", ctxPendUri = ""; volatile bool ctxPendOn = false;   // Web API response -> loop
  String deviceId = "";                    // Spotify Connect ID (40 hex) = Web API device_id
  String publicKey = "";
  unsigned long lastErrorMs = 0;
  int lastError = 0;                       // 0 ok; 1300 = kSpErrorNetworkRequired (like Bose's errorUpdate)
  uint8_t retries = 0;
};
static EsdkSim esdk;
// V6.0.4: title of the track "about to be heard" (see esdkApplyInfo)
struct EsdkPendInfo { String name, artist, album, art, tid; uint32_t durSec = 0; };
// V6.0.16 (Transfer without a song): cspot gives the id as a hex gid (32 characters = 16 bytes); a Bose's nowPlaying
// carries "spotify:track:<22-char base62>". Conversion: 128-bit number (big-endian) to base 62.
static String esdkGidToUri(const String& hex) {
  if (hex.length() != 32) return "";
  uint8_t n[16];
  for (int i = 0; i < 16; i++) {
    auto hv = [](char c) -> int { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1; };
    int h = hv(hex[2 * i]), l = hv(hex[2 * i + 1]); if (h < 0 || l < 0) return "";
    n[i] = (uint8_t)(h * 16 + l);
  }
  static const char* B62 = "0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ";
  char out[23]; out[22] = 0;
  for (int k = 21; k >= 0; k--) {   // 22 divisions by 62
    uint32_t rem = 0;
    for (int i = 0; i < 16; i++) { uint32_t cur = (rem << 8) | n[i]; n[i] = cur / 62; rem = cur % 62; }
    out[k] = B62[rem];
  }
  return String("spotify:track:") + out;
}
static EsdkPendInfo esdkPend; static volatile bool esdkPendOn = false; static volatile uint32_t esdkPendMark = 0;   // V7.0.4: mark in the reserve (it was a clock)
static volatile bool esdkDepleteWait = false;   // V7.0.4: the list ended but the reserve is still playing
static SemaphoreHandle_t esdkPendMx = nullptr;

#ifdef USE_CSPOT_ENGINE
static std::shared_ptr<cspot::LoginBlob>   spBlob = nullptr;
static std::shared_ptr<cspot::Context>     spCtx = nullptr;
static std::shared_ptr<cspot::SpircHandler> spSpirc = nullptr;
static TaskHandle_t spTask = NULL;
#endif

// ---------------------------------------------------------------- URI helpers
// "spotify:playlist:X" <-> "/playback/container/<base64 without '='>" (Bose preset format)
#include <mbedtls/base64.h>
inline String spotifyUriToLocation(const String& uri) {
  if (uri.startsWith("/playback/")) return uri;
  if (!uri.startsWith("spotify:")) return "";
  unsigned char out[400]; size_t olen = 0;
  if (mbedtls_base64_encode(out, sizeof(out) - 1, &olen, (const unsigned char*)uri.c_str(), uri.length()) != 0) return "";
  out[olen] = 0;
  String b = String((char*)out);
  while (b.endsWith("=")) b.remove(b.length() - 1);
  return "/playback/container/" + b;
}
inline String locationToSpotifyUri(const String& loc) {
  if (loc.startsWith("spotify:")) return loc;
  int p = loc.lastIndexOf('/');
  if (p == -1) return "";
  String b64 = loc.substring(p + 1);
  while (b64.length() % 4 != 0) b64 += "=";
  unsigned char out[400]; size_t olen = 0;
  if (mbedtls_base64_decode(out, sizeof(out) - 1, &olen, (const unsigned char*)b64.c_str(), b64.length()) != 0) return "";
  out[olen] = 0;
  String u = String((char*)out);
  return u.startsWith("spotify:") ? u : "";
}

// ---------------------------------------------------------------- Web API (what the eSDK does internally)
struct WebApiReq { String method, path, body, token, tag, uri; };
static void webApiRun(WebApiReq* r) {
  int code = -1;
  if (r->uri.length()) vTaskDelay(pdMS_TO_TICKS(1500)); // V5.0.9: give Spotify time to register the Hello
  for (int attempt = 0; attempt < 2; attempt++) {
    WiFiClientSecure sc; sc.setInsecure();
    HTTPClient h;
    h.setTimeout(5000);
    if (!h.begin(sc, "https://api.spotify.com" + r->path)) break;
    h.addHeader("Authorization", "Bearer " + r->token);
    h.addHeader("Content-Type", "application/json");
    if (r->body.length() == 0 && r->method != "GET") h.addHeader("Content-Length", "0"); // without this: HTTP 411
    if (r->method == "GET" && r->tag == "ctxname") attempt = 1;   // V6.0.20: no "transfer" retry
    if (r->method == "PUT") code = h.PUT(r->body);
    else if (r->method == "POST") code = h.POST(r->body);
    else code = h.GET();
    if (r->method == "GET" || code == 404) {
      String rb = h.getString();
      if (r->tag == "devices") { // summary: name=id(active) per device
        String sum; int p = 0;
        while ((p = rb.indexOf("\"id\"", p)) != -1) {
          int a = rb.indexOf('"', rb.indexOf(':', p) + 1) + 1; String id = rb.substring(a, rb.indexOf('"', a));
          int na = rb.indexOf("\"name\"", p); int nb = rb.indexOf('"', rb.indexOf(':', na) + 1) + 1; String nm = rb.substring(nb, rb.indexOf('"', nb));
          int ac = rb.indexOf("\"is_active\"", p); bool act = rb.substring(ac, ac + 20).indexOf("true") != -1;
          sum += nm + "=" + id.substring(0, 10) + (act ? "(active)" : " ");
          p = na + 6;
        }
        sysLog("eSDK", "Spotify sees:" + sum);
      } else if (r->tag == "ctxname") {   // V6.0.20: context name; r->body carries the requested URI
        String nm = "";
        int na = rb.indexOf("\"name\"");
        if (code == 200 && na != -1) {
          int a = rb.indexOf('"', rb.indexOf(':', na) + 1) + 1;
          for (int i = a; i < (int)rb.length(); i++) {
            char ch = rb[i];
            if (ch == '\\' && i + 1 < (int)rb.length()) { nm += rb[++i]; continue; }
            if (ch == '"') break;
            nm += ch;
          }
        }
        if (!esdk.ctxPendOn) { esdk.ctxPendName = nm; esdk.ctxPendUri = r->body; esdk.ctxPendOn = true; }
        sysLog("eSDK", "context name " + r->body + " -> " + (nm.length() ? "'" + nm + "'" : String("(no name, HTTP ") + code + ")"));
      } else {
        rb.replace("\n", " ");
        sysLog("eSDK", r->tag + " response:" + rb.substring(0, 300));
      }
    }
    h.end();
    sc.stop();
    if (code == 200 || code == 202 || code == 204) break;
    // 404 "Device not found": first transfer playback to this device (like BecomeActiveDevice)
    if (attempt == 0 && code == 404 && esdk.deviceId.length()) {
      WiFiClientSecure sc2; sc2.setInsecure();
      HTTPClient t; t.setTimeout(5000);
      t.begin(sc2, "https://api.spotify.com/v1/me/player");
      t.addHeader("Authorization", "Bearer " + r->token);
      t.addHeader("Content-Type", "application/json");
      t.PUT("{\"device_ids\":[\"" + esdk.deviceId + "\"],\"play\":false}");
      t.end(); sc2.stop();
      vTaskDelay(pdMS_TO_TICKS(600));
      continue;
    }
    break;
  }
  sysLog("eSDK", "Web API " + r->method + " " + r->path.substring(0, 40) + " -> HTTP " + String(code) + " (" + r->tag + ")");
  if (code == 401) { extern void margeRequestTokenSoon(); margeRequestTokenSoon(); }
  // V5.0.5: if "play this URI" was not accepted (device not yet announced in Connect, network), retry up to 3 times
  if (r->uri.length() && !(code == 200 || code == 202 || code == 204)) {
    if (esdk.playRetries < 3) { esdk.playRetries++; esdk.loggedInMs = millis(); esdk.cachedUri = r->uri; sysLog("eSDK", "SpPlayUri retry" + String(esdk.playRetries) + "/3 in 3 s"); }
  } // (the counter is reset only by PLAYBACK_START, not by a 204)
  delete r;
}
// V5.5.18: each call used to create a task with an 8 KB stack in internal SRAM; with zone master + preset change
// (play + shuffle back to back) SRAM reached 0 and the ESP crashed. Now: ONE fixed task with a PSRAM stack and a queue.
static QueueHandle_t webApiQ = NULL;
static void webApiWorker(void*) { WebApiReq* r; for (;;) if (xQueueReceive(webApiQ, &r, portMAX_DELAY) == pdTRUE) webApiRun(r); }
inline bool spWebApi(const String& method, const String& path, const String& body, const String& tag, const String& uri = "") {
  if (stlink.spotAccessToken.length() < 20) { sysLog("eSDK", String("no Marge token: cannot ") + tag); return false; }
  if (!webApiQ) {
    webApiQ = xQueueCreate(8, sizeof(WebApiReq*));
    if (xTaskCreatePinnedToCoreWithCaps(webApiWorker, "spWebApi", 8192, NULL, 1, NULL, 0, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS)
      xTaskCreatePinnedToCore(webApiWorker, "spWebApi", 8192, NULL, 1, NULL, 0);
  }
  WebApiReq* r = new WebApiReq{method, path, body, stlink.spotAccessToken, tag, uri};
  if (xQueueSend(webApiQ, &r, 0) != pdTRUE) { delete r; sysLog("eSDK", "Web API queue full:" + tag); return false; }
  return true;
}
inline String devQ() { return "device_id=" + esdk.deviceId; }

// ---------------------------------------------------------------- eSDK-style API
inline bool SpConnectionIsLoggedIn() { return esdk.conn == SP_LOGGED_IN; }
inline bool SpPlaybackIsActiveDevice() { return esdk.activeDevice; }

// SpConnectionLoginOauthToken: login with the OAuth token provided by Marge (or 8200 tokenType=accesstoken)
void SpConnectionLoginOauthToken(const String& user, const String& token) {
#ifdef USE_CSPOT_ENGINE
  if (token.length() < 20 || !spBlob) return;
  stlink.spotAccessToken = token;
  stlink.spotTokenChangedSec = nowEpoch();
  // V5.0.2: the same token lets cspot request audio from the CDN (instead of login5),
  // just like the speaker's eSDK uses the cloud token.
  cspot::setGlobalOAuthToken(token.c_str());
  // Already in a session with the same user: the eSDK only swaps the token (it does not restart the session).
  if (esdk.conn == SP_LOGGED_IN && (user.length() == 0 || user == esdk.loginUser)) {
    sysLog("eSDK", "token renewed (session intact)");
    return;
  }
  spBlob->username = user.c_str();
  spBlob->authType = 3; // AUTHENTICATION_SPOTIFY_TOKEN
  spBlob->authData = std::vector<uint8_t>(token.begin(), token.end());
  esdk.loginUser = user;
  esdk.loginKind = "oauth";
  stlink.connectFromPhone = false;
  esdk.retries = 0;
  esdk.loginRequested = true;
  sysLog("eSDK", "SpConnectionLoginOauthToken(user=" + user + ")");
#endif
}

// SpConnectionLoginZeroConf: the Spotify app on the phone "adds" the device (addUser with DH blob)
void SpConnectionLoginZeroConf(std::map<std::string, std::string>& q) {
#ifdef USE_CSPOT_ENGINE
  if (!spBlob) return;
  try {
    spBlob->loadZeroconfQuery(q);
    cspot::setGlobalOAuthToken(""); // another account (phone): cspot uses its own login5
    esdk.loginUser = spBlob->getUserName().c_str();
    esdk.loginKind = "zeroconf";
    stlink.connectFromPhone = true;
    stlink.connectUser = esdk.loginUser;
    esdk.retries = 0;
    esdk.loginRequested = true;
    sysLog("eSDK", "SpConnectionLoginZeroConf(user=" + esdk.loginUser + ")");
  } catch (...) {
    sysLog("eSDK", "ZeroConf: invalid blob (kSpErrorZeroConfLoginFailed)");
  }
#endif
}

void SpConnectionLogout() {
  esdk.logoutRequested = true;
  esdk.loginRequested = false;
  sysLog("eSDK", "SpConnectionLogout()");
}

// V6.0.1: occasional PANIC when restarting after OTA. The core dump: esdkCspot thread, LoadProhibited (null pointer)
// inside cspot. ESP.restart() shuts Wi-Fi down with the Spotify session alive and the Mercury thread keeps reading the
// dropping socket -> half reconnection -> null. Now every restart first closes the session (like a logout) and
// waits for the cspot thread to release it (max. maxMs).
void SpPlaybackStopForZone();
void SpShutdownForRestart(uint32_t maxMs) {
#ifdef USE_CSPOT_ENGINE
  if (esdk.conn == SP_LOGGED_OUT && !spSpirc) return;
  SpPlaybackStopForZone();
  esdk.logoutRequested = true;
  esdk.loginRequested = false;
  uint32_t t0 = millis();
  while ((esdk.conn != SP_LOGGED_OUT || spSpirc) && millis() - t0 < maxMs) { vTaskDelay(pdMS_TO_TICKS(50)); esdk.loginRequested = false; }
  sysLog("eSDK", String("session closed for restart in ") + String(millis() - t0) + " ms" +
                 ((esdk.conn == SP_LOGGED_OUT && !spSpirc) ? "" : " (did NOT release in time)"));
#endif
}
void stlinkRestart(const char* why) {
  sysLog("BOOT", String("restart: ") + why);
  SpShutdownForRestart(5000);
  delay(300);
  ESP.restart();
}

void SpPlaybackPause() {
#ifdef USE_CSPOT_ENGINE
  if (spSpirc && esdk.activeDevice) spSpirc->setPause(true);
#endif
  esdk.isPlaying = false;
}
// V5.3.5: when joining a zone as slave, our Spotify really STOPS (not just pause): pause on
// Spotify and TrackPlayer stop (releases the CDN connection and its decoder -> memory for the zone). It is
// what cspot does when another device takes control; the next "Load" (preset/app) starts it.
void SpPlaybackStopForZone() {
#ifdef USE_CSPOT_ENGINE
  if (spSpirc) {
    try {
      if (esdk.activeDevice) spSpirc->setPause(true);
      spSpirc->getTrackPlayer()->stop();
      sysLog("eSDK", "player stopped (joining zone as slave)");
    } catch (...) {}
  }
#endif
  esdk.isPlaying = false;
}
void SpPlaybackPlay() {
#ifdef USE_CSPOT_ENGINE
  if (spSpirc && esdk.activeDevice) { spSpirc->setPause(false); return; }
#endif
  spWebApi("PUT", "/v1/me/player/play?" + devQ(), "", "SpPlaybackPlay");
}
// V5.5.52: the Link's NEXT/PREV (button, S_TOUCH_PRO, Bose app) calls cspot directly, which does NOT send a NEXT/PREV
// event: the 8 s reserve kept playing the old song. resetState() already closed writing of old PCM (dataOutMutex),
// so the reserve is emptied here at once.
// V5.5.61: counts CUTS (next/prev/seek/new queue) so the zone master can tell a cut from the natural end of the
// track: on a cut it sends STOP to the slaves (they go quiet now); on a natural end it does not (the new one follows seamlessly).
volatile uint32_t stlinkCutSeq = 0;
inline void esdkFlushAfterSkip(const char* what) {
  stlinkCutSeq = stlinkCutSeq + 1;
  esdkPendOn = false;   // V6.0.4
  sysLog("cspot", String(what) + " (Link): emptying the reserve of " +
                  String((unsigned long)(audioEngine.getRingAvail() / 176)) + " ms");
  audioEngine.clearRingBuffer();
}
bool zoneMasterSpotActive();
void SpPlaybackSkipToNext() {
#ifdef USE_CSPOT_ENGINE
  // V7.0.4: at the end of a track cspot is already in the next one (up to 16 s before it is heard). A NEXT there skipped
  // TWO tracks: now only the rest of the old one is dropped and the next one, already stored, starts at once.
  if (spSpirc && esdk.activeDevice && esdkPendOn && !zoneMasterSpotActive()) {
    size_t cut = audioEngine.ringDropToMark(esdkPendMark);
    if (cut) {
      spSpirc->updatePositionMs(0);
      sysLog("cspot", "NEXT (Link) at the end of the track: " + String((unsigned long)(cut / 176)) + " ms dropped, the next one starts");
      return;
    }
  }
  if (spSpirc && esdk.activeDevice) { spSpirc->nextSong(); esdkFlushAfterSkip("NEXT"); return; }
#endif
  spWebApi("POST", "/v1/me/player/next?" + devQ(), "", "SkipToNext");
}
void SpPlaybackSkipToPrev() {
#ifdef USE_CSPOT_ENGINE
  if (spSpirc && esdk.activeDevice) { spSpirc->previousSong(); esdkFlushAfterSkip("PREV"); return; }
#endif
  spWebApi("POST", "/v1/me/player/previous?" + devQ(), "", "SkipToPrev");
}
void SpPlaybackSeek(long ms) {
  spWebApi("PUT", "/v1/me/player/seek?position_ms=" + String(ms) + "&" + devQ(), "", "SpPlaybackSeek");
}
void SpPlaybackEnableShuffle(bool on) {
  if (stlink.shuffle != on) { prefs.begin("stlink", false); prefs.putBool("shuf", on); prefs.end(); }
  stlink.shuffle = on;
  spWebApi("PUT", "/v1/me/player/shuffle?state=" + String(on ? "true" : "false") + "&" + devQ(), "", "EnableShuffle");
}
void SpPlaybackEnableRepeat(const String& mode) { // REPEAT_OFF / REPEAT_ONE / REPEAT_ALL
  stlink.repeat = mode;
  String st = (mode == "REPEAT_ONE") ? "track" : (mode == "REPEAT_ALL") ? "context" : "off";
  spWebApi("PUT", "/v1/me/player/repeat?state=" + st + "&" + devQ(), "", "EnableRepeat");
}
void SpPlaybackUpdateVolume(int vol100) {
#ifdef USE_CSPOT_ENGINE
  if (spSpirc) spSpirc->setRemoteVolume(map(constrain(vol100, 0, 100), 0, 100, 0, 65535));
#endif
}

// SpPlayUri: play a playlist/album/song on THIS device (what the speaker does with a native preset)
bool SpPlayUri(const String& uri) {
  if (!uri.startsWith("spotify:")) return false;
  // V5.5.24: we are zone master with radio (Spotify closed to save sockets): switch the zone to Spotify and
  // play the URI as soon as we are back in (cachedUri, like the eSDK's cachedPlaybackRequest)
  if (stlink.zoneMasterAudio) {
    extern bool zoneMasterRadioToSpotify();
    if (zoneMasterRadioToSpotify()) { esdk.cachedUri = uri; esdk.contextUri = uri; sysLog("eSDK", "SpPlayUri waiting (zone radio -> Spotify)"); return true; }
  }
  esdk.contextUri = uri;
  stlink.receivedPlaybackRequest = true;
  // V5.0.8: like the ST, the preset starts at the FIRST song (offset 0, second 0); shuffle (SF)
  // is applied afterwards according to what is stored on the device.
  String body = (uri.indexOf(":track:") != -1) ? "{\"uris\":[\"" + uri + "\"],\"position_ms\":0}"
                                               : "{\"context_uri\":\"" + uri + "\",\"offset\":{\"position\":0},\"position_ms\":0}";
  esdk.applyShuffle = true;
  if (esdk.deviceId.length() == 0) return false;
  sysLog("eSDK", "SpPlayUri(" + uri + ")");
  esdk.playSentMs = millis();
  esdk.loadFramesAtPlay = stlinkLoadFrames; esdk.loadCheckMs = millis();   // V5.5.41
  // V6.0.5: when powering on with a preset, the PREVIOUS song played for ~2 s (cspot resumed its old queue while
  // the Web API sent the LOAD). Until the preset's LOAD arrives (or 10 s), cspot's audio is discarded.
  esdk.muteSinceMs = millis(); esdk.muteUntilLoad = true; audioEngine.clearRingBuffer();
  esdk.helloRequested = true; // the cspot thread sends the Hello; the Web API waits 1.5 s
  return spWebApi("PUT", "/v1/me/player/play?" + devQ(), body, "SpPlayUri", uri);
}

// ---------------------------------------------------------------- ContentItem of what is playing
// V6.0.20: before, the name of what arrived through Connect was stlink.album, and at start (PLAYBACK_START) that was
// the album of the PREVIOUS track; then the "what /select asked for" branch kept it for the whole context (a preset
// was saved with the wrong album name). Now: playlist/artist -> the name is requested from the
// Web API; album -> the album of the track already applied (fresh); if unknown, empty (as S_TOUCH_PRO asked).
static String esdkCtxName(bool fresh) {
  const String& u = esdk.contextUri;
  if (u.length() == 0) return "";
  if (esdk.ctxNameUri == u) return esdk.ctxName;
  if (u.startsWith("spotify:album:")) {
    if (fresh && stlink.album.length()) { esdk.ctxName = stlink.album; esdk.ctxNameUri = u; return esdk.ctxName; }
    return "";
  }
  if (esdk.ctxAskUri != u) {
    String path;
    if (u.startsWith("spotify:playlist:")) path = "/v1/playlists/" + u.substring(17) + "?fields=name";
    else if (u.startsWith("spotify:artist:")) path = "/v1/artists/" + u.substring(15);
    if (path.length() && spWebApi("GET", path, u, "ctxname")) esdk.ctxAskUri = u;
  }
  return "";
}
static void esdkCtxNameTick();
inline void esdkRefreshNowItem(bool fresh = false) {
  ContentItem c;
  c.source = "SPOTIFY";
  c.location = spotifyUriToLocation(esdk.contextUri);
  bool own = (!stlink.connectFromPhone && stlink.spotAccount.length() && esdk.loginUser == stlink.spotAccount);
  c.sourceAccount = own ? stlink.spotAccount : "SpotifyConnectUserName";
  int slot = 0;
  for (int i = 1; i <= 6; i++) {
    const StoredPreset& p = stlink.presets[i];
    if (p.used && p.ci.source == "SPOTIFY" && c.location.length() && p.ci.location == c.location) { slot = i; break; }
  }
  if (slot) {
    c.type = "tracklisturl";
    c.itemName = stlink.presets[slot].ci.itemName;
    c.isPresetable = true;
  } else if (stlink.nowItem.source == "SPOTIFY" && stlink.nowItem.location == c.location && stlink.nowItem.itemName.length()) {
    c = stlink.nowItem; // what /select asked for (keeps name and type)
  } else {
    // Like the speaker: what arrives through Connect is DO_NOT_RESUME; presettable if it is the device's account.
    c.type = own ? "tracklisturl" : "DO_NOT_RESUME";
    c.itemName = esdkCtxName(fresh);
    c.isPresetable = own;
  }
  stlink.activePreset = slot;
  stlink.nowItem = c;
}

// ---------------------------------------------------------------- cspot thread
#ifdef USE_CSPOT_ENGINE
bool zoneMasterSpotActive(); size_t zoneMasterSpotPcm(uint8_t* buf, size_t bytes);   // V5.5 (zone_master_spot.h)
// V6.0.4: cspot announces the new track when it DECODES it; with an 8 s reserve the title changed up to 8 s before it
// was heard. Now the info is stored and applied when what is in the reserve (the end of the old track) has played.
// After a cut (next/prev/LOAD) the reserve is empty -> applied at once, as before.
static void esdkApplyInfo(const EsdkPendInfo& p) {
  if (stlink.source != "SPOTIFY") return;
  const bool sameTrack = p.tid.length() && p.tid == stlink.trackId;   // V7.0.5
  stlink.track = p.name; stlink.artist = p.artist; stlink.album = p.album; stlink.artUrl = p.art;
  stlink.durationSec = p.durSec; stlink.trackId = p.tid;
  // V6.0.28: the counter starts where the audio started. The position arrives in PLAYBACK_START, just before this TRACK_INFO.
  // V7.0.5: startPosMs = -1 -> repeated notice of the same track (notifyAudioReachedPlayback): do not reset the counter.
  if (esdk.startPosMs >= 0) { stlink.positionSec = esdk.startPosMs / 1000; stlink.posUpdatedMs = millis(); }
  else if (!sameTrack) { stlink.positionSec = 0; stlink.posUpdatedMs = millis(); }
  esdk.startPosMs = -1;
  if (spSpirc) esdk.contextUri = String(spSpirc->getContextUri().c_str());
  esdkRefreshNowItem(true);
  if (esdk.isPlaying) stlink.playStatus = "PLAY_STATE";
  esdk.dirty = true;
}
static void esdkPendDrop() { esdkPendOn = false; esdkDepleteWait = false; }
// V7.0.4: end of the list: STOP once the reserve has finished playing (the last 8 s used to be cut)
static void esdkDepleteTick() {
  if (!esdkDepleteWait) return;
  if (stlink.source != "SPOTIFY") { esdkDepleteWait = false; return; }
  if (audioEngine.getRingAvail() >= 4) return;
  esdkDepleteWait = false;
  stlink.playStatus = "STOP_STATE"; esdk.isPlaying = false; esdk.dirty = true;
  sysLog("cspot", "end of the list: the reserve finished playing");
}
static void esdkCtxNameTick() {   // V6.0.20: the context name arrived (Web API thread) -> apply it in the loop
  if (!esdk.ctxPendOn) return;
  String nm = esdk.ctxPendName, u = esdk.ctxPendUri; esdk.ctxPendOn = false;
  esdk.ctxName = nm; esdk.ctxNameUri = u;
  if (stlink.source == "SPOTIFY" && u == esdk.contextUri && stlink.nowItem.itemName.length() == 0 && stlink.activePreset == 0) {
    stlink.nowItem.itemName = nm; esdk.dirty = true;
  }
}
static void esdkPendTick() {   // from esdkLoop (main loop)
  if (!esdkPendOn || !esdkPendMx || audioEngine.ringUntilMark(esdkPendMark) > 0) return;
  EsdkPendInfo p;
  if (xSemaphoreTake(esdkPendMx, pdMS_TO_TICKS(20)) != pdTRUE) return;
  bool on = esdkPendOn; if (on) p = esdkPend; esdkPendOn = false;
  xSemaphoreGive(esdkPendMx);
  if (on) { esdkApplyInfo(p); sysLog("cspot", "title applied when heard: " + p.name); }
}
static void esdkAttachHandlers() {
  spSpirc->getTrackPlayer()->setDataCallback([](uint8_t* buffer, size_t bytes, std::string_view) -> size_t {
    if (stlink.zoneSlaveAudio) return 0; // V5.2: in a zone the master plays, not our Spotify
    if (stlink.source != "SPOTIFY" || stlink.playStatus == "PAUSE_STATE" || stlink.playStatus == "STOP_STATE") return 0;
    if (esdk.muteUntilLoad) {   // V6.0.5: old audio before the preset's LOAD: dropped
      if (stlinkLoadFrames != esdk.loadFramesAtPlay || millis() - esdk.muteSinceMs > 10000) {
        esdk.muteUntilLoad = false;
        sysLog("eSDK", "preset: old audio discarded" + String(millis() - esdk.muteSinceMs) + " ms until the LOAD");
      } else return bytes;
    }
    if (zoneMasterSpotActive()) return zoneMasterSpotPcm(buffer, bytes);   // V5.5: zone master with Spotify
    audioEngine.writePcmFrames((const int16_t*)buffer, bytes / 4, true);   // V5.5.50: 8 s ring
    return bytes;
  });
  spSpirc->setEventHandler([](std::unique_ptr<cspot::SpircHandler::Event> ev) {
    using E = cspot::SpircHandler::EventType;
    if (stlink.zoneSlaveAudio && ev->eventType != E::VOLUME) return; // in a zone, our Spotify is not in charge
    switch (ev->eventType) {
      case E::PLAYBACK_START: // kSpPlaybackNotifyBecameActive + Play
        esdk.activeDevice = true; esdk.isPlaying = true; esdkDepleteWait = false;
        esdk.startPosMs = std::get<int>(ev->data);   // V6.0.28: requestedPosition of the track (ms)
        if (esdk.startPosMs > 0) { stlink.positionSec = esdk.startPosMs / 1000; stlink.posUpdatedMs = millis(); }
        esdk.playSentMs = 0; esdk.playRetries = 0; esdk.fastRelogin = false; esdk.loadCheckMs = 0;
        if (stlink.source != "SPOTIFY") audioEngine.cleanWipe("SPOTIFY");
        audioEngine.claimCspotI2S();
        stlink.source = "SPOTIFY";
        stlink.playStatus = "BUFFERING_STATE";
        if (spSpirc) esdk.contextUri = String(spSpirc->getContextUri().c_str());
        esdkRefreshNowItem();
        esdk.reachedPending = true; // V5.0.3: the 1st track did not send TRACK_INFO
        esdk.dirty = true;
        break;
      case E::PLAY_PAUSE: {
        bool paused = std::get<bool>(ev->data);
        esdk.isPlaying = !paused;
        if (!paused) {
          esdk.activeDevice = true;
          if (stlink.source != "SPOTIFY") audioEngine.cleanWipe("SPOTIFY");
          audioEngine.claimCspotI2S();
          stlink.source = "SPOTIFY";
        }
        if (stlink.source == "SPOTIFY") stlink.playStatus = paused ? "PAUSE_STATE" : "PLAY_STATE";
        esdk.dirty = true;
        break;
      }
      case E::TRACK_INFO: { // kSpPlaybackNotifyMetadataChanged
        if (stlink.source != "SPOTIFY") break;
        auto info = std::get<cspot::TrackInfo>(ev->data);
        if (info.name.empty()) break; // event without data (track not loaded yet): another one arrives when it loads
        EsdkPendInfo p;
        p.name = info.name.c_str(); p.artist = info.artist.c_str(); p.album = info.album.c_str(); p.art = info.imageUrl.c_str();
        p.durSec = info.duration / 1000;
        { String tid = info.trackId.c_str(); p.tid = tid.startsWith("spotify:track:") ? tid : esdkGidToUri(tid); }   // V6.0.16
        uint32_t aheadMs = audioEngine.getRingAvail() / 176;   // what is left to play of the old track
        if (!esdkPendMx) esdkPendMx = xSemaphoreCreateMutex();
        if (aheadMs < 500 || stlink.track.length() == 0) { esdkPendOn = false; esdkApplyInfo(p); break; }
        if (xSemaphoreTake(esdkPendMx, pdMS_TO_TICKS(50)) == pdTRUE) {
          esdkPend = p; esdkPendMark = audioEngine.ringMark(); esdkPendOn = true; xSemaphoreGive(esdkPendMx);
          sysLog("cspot", "new title in " + String(aheadMs) + " ms (when heard): " + p.name);
        } else esdkApplyInfo(p);
        break;
      }
      case E::NEXT: case E::PREV: case E::FLUSH: // kSpPlaybackEventAudioFlush
        // V5.5.50: trace (FLUSH = Spotify changed the queue and cspot reloads the track: clears the reserve)
        sysLog("cspot", String(ev->eventType == E::FLUSH ? "FLUSH (LOAD or queue replaced)" : ev->eventType == E::NEXT ? "NEXT" : "PREV") +
                        ": emptying the reserve of " + String((unsigned long)(audioEngine.getRingAvail() / 176)) + " ms");
        audioEngine.clearRingBuffer(); stlinkCutSeq = stlinkCutSeq + 1;   // V5.5.61
        esdkPendDrop();   // V6.0.4: the track "about to be heard" will no longer play; its new TRACK_INFO is coming
        if (ev->eventType == E::FLUSH) {
          // V7.0.5: (1) a pending notice of the previous track must not use up the position asked by this LOAD;
          // (2) show NOW that Spotify gave us the music (playlist + loading). STPro looks 2.5 s after a transfer: on a slow
          // connection it saw STANDBY, assumed something else was playing and sent the Play again.
          esdk.reachedPending = false;
          if (!stlink.zoneMasterAudio) {
            if (stlink.source != "SPOTIFY") audioEngine.cleanWipe("SPOTIFY");   // leaves BUFFERING_STATE
            if (spSpirc) esdk.contextUri = String(spSpirc->getContextUri().c_str());
            esdkRefreshNowItem();
            esdk.dirty = true;
          }
        }
        break;
      case E::SEEK:
        audioEngine.clearRingBuffer(); stlinkCutSeq = stlinkCutSeq + 1;   // V5.5.61
        stlink.positionSec = std::get<int>(ev->data) / 1000;
        stlink.posUpdatedMs = millis();
        esdk.dirty = true;
        break;
      case E::VOLUME: { // volume from the Spotify app
        int v = map(std::get<int>(ev->data), 0, 65535, 0, 100);
        audioEngine.setVolume(v);
        esdk.volDirty = true;
        break;
      }
      case E::DEPLETED:
        esdkDepleteWait = true;   // V7.0.4: applied by esdkDepleteTick when the reserve is empty
        break;
      case E::DISC: // kSpPlaybackNotifyBecameInactive: another device took over playback
        esdk.activeDevice = false; esdk.isPlaying = false; esdkDepleteWait = false;
        if (stlink.source == "SPOTIFY") {
          audioEngine.releaseCspotI2S();
          stlink.lastItem = stlink.nowItem;
          stlink.source = "STANDBY"; stlink.playStatus = "STOP_STATE";
          stlink.nowItem = ContentItem(); stlink.activePreset = 0;
        }
        esdk.dirty = true;
        break;
      default: break;
    }
  });
}

static void esdkWorker(void*) {
  sysLog("eSDK", "cspot thread ready (core 0)");
  while (true) {
    if (esdk.logoutRequested) {
      esdk.logoutRequested = false;
      esdk.conn = SP_LOGGED_OUT; esdk.activeDevice = false; esdk.loginUser = ""; esdk.dirty = true;
    }
    // V5.4.7: as zone master with radio, Spotify does NOT come back in (the token renewal reconnected it and
    // that filled the 16 sockets: S_TOUCH_PRO could no longer read the STLink -> STANDBY and no volume bar).
    if (esdk.loginRequested && stlink.zoneMasterAudio) { vTaskDelay(pdMS_TO_TICKS(500)); continue; }
    if (esdk.loginRequested && WiFi.status() == WL_CONNECTED && spBlob && !spBlob->authData.empty()) {
      esdk.loginRequested = false;
      esdk.conn = (esdk.retries == 0) ? SP_LOGGING_IN : SP_RECONNECTING;
      bool ok = false;
      try {
        spCtx = cspot::Context::createFromBlob(spBlob);
        spCtx->config.deviceName = stlink.deviceName.c_str();
        spCtx->config.volume = map(stlink.volume, 0, 100, 0, 65535);
        spCtx->session->connectWithRandomAp();
        // V7.0.0: use the CANONICAL user name Spotify gives in APWelcome. With e-mail/Google/Apple/Facebook accounts
        // the userName the phone sends over ZeroConf may not be the canonical one, and since SpircHandler subscribes
        // to "hm://remote/user/<username>/", the session came up but never got the LOAD ("connects but does not play").
        // Cleared first so the previous account is not carried over.
        cspot::setCanonicalUser("");
        auto reusable = spCtx->session->authenticate(spBlob);
        if (reusable.size() > 0) {
          ok = true;
          {
            std::string canon = cspot::getCanonicalUser();
            if (!canon.empty() && canon != spBlob->getUserName()) {
              sysLog("eSDK", String("canonical user '") + canon.c_str() + "' (received '" + spBlob->getUserName().c_str() + "')");
              spBlob->username = canon;
            }
          }
          if (spBlob->getUserName().length()) esdk.loginUser = spBlob->getUserName().c_str();
          esdk.conn = SP_LOGGED_IN; esdk.retries = 0; esdk.lastError = 0; esdk.loggedInMs = millis();
          sysLog("eSDK", "kSpConnectionNotifyLoggedIn (" + esdk.loginUser + ", " + esdk.loginKind + ")");
          // Reconnections of the same session use the reusable credential (authType 1)
          spBlob->authData = reusable; spBlob->authType = 1;
          // V5.0.2: login5 (AccessKeyFetcher, token for the CDN) uses ctx->config.authData as
          // "stored_credential": it must be the reusable credential, not the login OAuth token.
          spCtx->config.authData = reusable;
          if (esdk.loginUser.length()) spCtx->config.username = esdk.loginUser.c_str();
          // V6.0.32 (cspot mod 23): Spotify Connect session with another account -> the session's own key
          // (login5 + hashcash, like the eSDK); the phone/home token is only a fallback.
          {
            bool externa = stlink.spotAccount.length() && esdk.loginUser.length() && esdk.loginUser != stlink.spotAccount;
            // V6.0.36 (cspot mod 24): the session's own key with client-token + login5, like librespot. This way the
            // Link is a full Spotify Connect device without S_TOUCH_PRO; the home token (if there is S_TOUCH_PRO) is a fallback.
            // V6.0.41: only with phone sessions (ZeroConf blob, credential compatible with login5). Home sessions
            // come in with the S_TOUCH_PRO 1-Click token: their credential never works for login5 -> S_TOUCH_PRO token.
            cspot::setPreferOwnKey(esdk.loginKind == "zeroconf");
            esdk.extExterna = externa; esdk.extCasaFalla = false; esdk.extVolverCasa = false; esdk.trackFails = 0;
            if (externa && esdk.homeToken.length() > 20) {
              cspot::setGlobalOAuthToken(esdk.homeToken.c_str());
              sysLog("eSDK", "Spotify Connect session of '" + esdk.loginUser + "': audio is requested with the home token");
            }
          }
          spCtx->session->startTask();
          spSpirc = std::make_shared<cspot::SpircHandler>(spCtx);
          spSpirc->subscribeToMercury();
          esdkAttachHandlers();
          extern void notifySourcesSoon(); notifySourcesSoon();
          while (!esdk.loginRequested && !esdk.logoutRequested && WiFi.status() == WL_CONNECTED) {
            spCtx->session->handlePacket();
            esdk.beat++;
            if (esdk.helloRequested && spSpirc) { esdk.helloRequested = false; spSpirc->sendHello(); }
            if (esdk.reachedPending && spSpirc) {
              esdk.reachedPending = false;
              // Only if cspot is waiting for that event (track just loaded): this way it never skips a song ahead.
              auto tq = spSpirc->getTrackQueue();
              if (tq && tq->notifyPending) spSpirc->notifyAudioReachedPlayback();
            }
          }
          sysLog("eSDK", "kSpConnectionNotifyDisconnect");
        }
      } catch (const std::exception& e) {
        sysLog("eSDK", String("exception:") + e.what());
      } catch (...) {
        sysLog("eSDK", "unknown exception");
      }
      if (spSpirc) { try { spSpirc->disconnect(); } catch (...) {} spSpirc.reset(); }
      spCtx.reset();
      esdk.activeDevice = false;
      if (stlink.source == "SPOTIFY") { stlink.playStatus = "STOP_STATE"; esdk.dirty = true; }
      if (!esdk.logoutRequested && !esdk.loginRequested) {
        // Like the eSDK on temporary errors: retry (kSpConnectionNotifyReconnect) with growing waits.
        esdk.conn = SP_RECONNECTING;
        esdk.lastError = ok ? 0 : 1300; esdk.lastErrorMs = millis();
        if (esdk.retries < 8) esdk.retries++;
        if (!ok && esdk.loginKind == "oauth") { extern void margeRequestTokenSoon(); margeRequestTokenSoon(); }
        vTaskDelay(pdMS_TO_TICKS(2000UL * esdk.retries));
        esdk.loginRequested = true;
      }
    }
    vTaskDelay(pdMS_TO_TICKS(100));
  }
}
#endif

// ---------------------------------------------------------------- ZeroConf 8200 (same as the speaker's eSDK)
String SpZeroConfGetInfoJson() {
  String active = (esdk.conn == SP_LOGGED_IN) ? esdk.loginUser : "";
  return String("{\"status\":101,\"statusString\":\"OK\",\"spotifyError\":0,\"version\":\"2.7.1\",") +
         "\"deviceID\":\"" + esdk.deviceId + "\",\"remoteName\":\"" + jsonEscape(stlink.deviceName) + "\"," +
         "\"activeUser\":\"" + jsonEscape(active) + "\",\"publicKey\":\"" + esdk.publicKey + "\"," +
         "\"deviceType\":\"SPEAKER\",\"libraryVersion\":\"3.88.29-gc4d4bb01\",\"accountReq\":\"DONTCARE\"," +
         "\"brandDisplayName\":\"Bose\",\"modelDisplayName\":\"Soundtouch\",\"resolverVersion\": \"0\"," +
         "\"groupStatus\": \"NONE\",\"tokenType\": \"default\",\"clientID\": \"65b708073fc0480ea92a077233ca87bd\"," +   // V6.0.40: like librespot: encrypted blob (DH) + librespot id -> login5+client-token accept the credential (Connect without S_TOUCH_PRO). 6.0.39 with accesstoken: the phone sent nothing. S_TOUCH_PRO's addUser (accesstoken) is unchanged.
         "\"productID\":70001,\"scope\": \"streaming\",\"availability\": \"\",\"voiceSupport\": \"NO\"}";
}

#ifdef USE_CSPOT_ENGINE
// V5.5.40: cspot errors (and key events: reconnect, track load, Spirc LOAD) go to /log;
// before they only went to serial and there was no way to know why a preset "did not start".
class StlinkCspotLogger : public bell::AbstractLogger {
  static void toLog(const char* kind, const std::string& file, int line, const char* fmt, va_list ap) {
    char b[160]; vsnprintf(b, sizeof(b), fmt, ap);
    size_t s = file.find_last_of("/\\");
    sysLog("cspot", String(kind) + " " + String(file.c_str() + (s == std::string::npos ? 0 : s + 1)) + ":" + String(line) + " " + b);
  }
 public:
  void error(std::string filename, int line, std::string sub, const char* fmt, ...) override {
    va_list ap; va_start(ap, fmt); toLog("E", filename, line, fmt, ap); va_end(ap);
    // V6.0.35: with an external account, 3 tracks in a row that fail to load = the audio token does not work
    if (strstr(fmt, "Track failed to load") && esdk.extExterna && ++esdk.trackFails >= 3) {
      esdk.trackFails = 0;
      if (!esdk.extCasaFalla && stlink.spotAccessToken.length() > 20 && stlink.spotAccessToken != esdk.homeToken &&
          nowEpoch() - stlink.spotTokenChangedSec < 50UL * 60UL) {
        esdk.extCasaFalla = true;
        cspot::setGlobalOAuthToken(stlink.spotAccessToken.c_str());
        sysLog("eSDK", "the home token does not work for the external account's audio: using the phone's");
      } else {
        esdk.extVolverCasa = true;
        sysLog("eSDK", "the external account cannot download audio: back to the home account");
      }
    }
  }
  // only the events useful for diagnostics (not "Received packet", "Notify frame" or the per-frame ones)
  static bool keep(const char* fmt) {
    static const char* w[] = {"econnect", "Got track", "Load frame", "loading", "Re-loading", "ailed", "replace frame", "same song", "CDN",
                              "No tracks", "Another player", "Skipp", "skipp", "utoplay", "ProductInfo"};
    for (auto s : w) if (strstr(fmt, s)) return true;
    return false;
  }
  void info(std::string filename, int line, std::string sub, const char* fmt, ...) override {
    if (strstr(fmt, "Got track")) esdk.trackFails = 0;
    if (!keep(fmt)) return;
    va_list ap; va_start(ap, fmt); toLog("I", filename, line, fmt, ap); va_end(ap);
  }
  void debug(std::string filename, int line, std::string sub, const char* fmt, ...) override {
    if (!keep(fmt)) return;
    va_list ap; va_start(ap, fmt); toLog("D", filename, line, fmt, ap); va_end(ap);
  }
};
#endif

void SpInit() {
#ifdef USE_CSPOT_ENGINE
  bell::bellGlobalLogger = new StlinkCspotLogger();
  spBlob = std::make_shared<cspot::LoginBlob>(stlink.deviceName.c_str());
  esdk.deviceId = spBlob->getDeviceId().c_str();
  // ZeroConf DH publicKey: taken from the JSON cspot builds
  String info = String(spBlob->buildZeroconfInfo().c_str());
  int a = info.indexOf("\"publicKey\"");
  if (a != -1) { a = info.indexOf('"', info.indexOf(':', a) + 1) + 1; esdk.publicKey = info.substring(a, info.indexOf('"', a)); }
  if (spTask == NULL) xTaskCreatePinnedToCore(esdkWorker, "esdkCspot", 24576, NULL, 2, &spTask, 0);
#endif

  serverZeroConf.on("/zc", HTTP_ANY, []() {
    String action = serverZeroConf.arg("action");
    std::map<std::string, std::string> q;
    for (int i = 0; i < serverZeroConf.args(); i++) {
      String k = serverZeroConf.argName(i);
      if (k != "plain" && k.length()) q[k.c_str()] = serverZeroConf.arg(i).c_str();
    }
#ifdef USE_CSPOT_ENGINE
    if (q.empty() && serverZeroConf.hasArg("plain")) { // unparsed x-www-form-urlencoded body
      String raw = serverZeroConf.arg("plain");
      int s = 0;
      while (s < (int)raw.length()) {
        int amp = raw.indexOf('&', s);
        String pair = (amp == -1) ? raw.substring(s) : raw.substring(s, amp);
        int eq = pair.indexOf('=');
        if (eq != -1) q[pair.substring(0, eq).c_str()] = bell::URLParser::urlDecode(pair.substring(eq + 1).c_str());
        if (amp == -1) break;
        s = amp + 1;
      }
      if (q.count("action")) action = q["action"].c_str();
    }
#endif
    String resp = "{\"status\":101,\"spotifyError\":0,\"statusString\":\"OK\"}";
    if (action == "getInfo" || (action.length() == 0 && serverZeroConf.method() == HTTP_GET)) {
      resp = SpZeroConfGetInfoJson();
    } else if (action == "addUser") {
      String user = q.count("userName") ? String(q["userName"].c_str()) : "";
      String blob = q.count("blob") ? String(q["blob"].c_str()) : "";
      String tokenType = q.count("tokenType") ? String(q["tokenType"].c_str()) : "";
      if (tokenType == "accesstoken" || (blob.startsWith("BQ") && !q.count("clientKey"))) {
        // Session handover by token (this is how S_TOUCH_PRO does it: primeZeroConfSpotify)
        if (user.length()) stlink.connectUser = user;
        SpConnectionLoginOauthToken(user.length() ? user : stlink.spotAccount, blob);
      } else if (blob.length() && q.count("clientKey")) {
        SpConnectionLoginZeroConf(q);
      } else {
        resp = "{\"status\":203,\"spotifyError\":-119,\"statusString\":\"ERROR-INVALID-ARGUMENTS\"}";
      }
    } else if (action == "resetUsers") {
      SpConnectionLogout();
    }
    serverZeroConf.sendHeader("Connection", "close");
    serverZeroConf.send(200, "application/json", resp);
  });
  serverZeroConf.begin();
  Serial.printf("[eSDK] ZeroConf 8200 ready (deviceID %s)\n", esdk.deviceId.c_str());
}

void esdkLoop() {
  serverZeroConf.handleClient();
#ifdef USE_CSPOT_ENGINE
  esdkPendTick();   // V6.0.4: title when heard
  esdkDepleteTick();   // V7.0.4
  esdkCtxNameTick();   // V6.0.20: context name from the Web API
#endif
  // cachedPlaybackRequest: once connected (and announced in Spotify Connect, ~3 s), play what is pending
  if (esdk.cachedUri.length() && esdk.conn == SP_LOGGED_IN && millis() - esdk.loggedInMs > 3000) {
    String u = esdk.cachedUri;
    esdk.cachedUri = "";
    if (stlink.source == "SPOTIFY") { sysLog("eSDK", String("cachedPlaybackRequest -> ") + u); SpPlayUri(u); }
  }
  // Now playing what the preset asked for: apply the shuffle (SF) stored on the device
  if (esdk.applyShuffle && esdk.activeDevice && esdk.playSentMs == 0 && stlink.playStatus == "PLAY_STATE") {
    esdk.applyShuffle = false;
    SpPlaybackEnableShuffle(stlink.shuffle);
  }
  // Web API accepted but cspot did not start in 20 s: request it again (max. 2). Note: loading a track takes
  // several seconds and each retry RESTARTS the load, which is why it does not retry sooner.
  if (esdk.playSentMs && millis() - esdk.playSentMs > 20000UL) {
    esdk.playSentMs = 0;
    if (stlink.source == "SPOTIFY" && stlink.playStatus == "BUFFERING_STATE" && esdk.playRetries < 2 && esdk.contextUri.length()) {
      esdk.playRetries++;
      sysLog("eSDK", "did not start in 20 s: retry " + String(esdk.playRetries) + "/2");
      SpPlayUri(esdk.contextUri);
    } else if (stlink.source == "SPOTIFY" && stlink.playStatus == "BUFFERING_STATE" && esdk.playRetries >= 2) {
      esdk.stuckSinceMs = millis();   // V5.5.40: not even with 2 retries -> the cspot session is rebuilt (below)
    }
  }
  // V5.5.41: cause found with the V5.5.40 log: after ~85-90 min Spotify still accepts the PUT play (204)
  // but the Spirc LOAD no longer reaches cspot (the Mercury subscription died without an error). When the session
  // is rebuilt the LOAD arrives at once. So: if no LOAD arrived 10 s after the request -> rebuild the session now
  // (once per request), without waiting for the 2 retries (~70 s).
  // V5.5.68: 10 s -> 6 s (with a healthy session the LOAD arrives ~2 s after the PUT). Root cause fixed
  // in cspot (STLINK mod 16): after reconnecting, Mercury did not re-subscribe to hm://remote.
  if (esdk.loadCheckMs && millis() - esdk.loadCheckMs > 6000UL) {
    esdk.loadCheckMs = 0;
    if (esdk.playSentMs && stlinkLoadFrames == esdk.loadFramesAtPlay && !esdk.fastRelogin &&
        stlink.source == "SPOTIFY" && esdk.conn == SP_LOGGED_IN && esdk.contextUri.length()) {
      esdk.fastRelogin = true;
      esdk.playSentMs = 0; esdk.playRetries = 0;
      sysLog("eSDK", "Spotify accepted but no LOAD arrived in 6 s: rebuilding the session and requesting again");
      esdk.cachedUri = esdk.contextUri;
      esdk.loginRequested = true;
    }
  }
  // V5.5.40: in a zone, after a long time, a preset stayed "thinking" forever (Web API 204 x3 but cspot
  // never started). If it is still the same 10 s after the retries ran out, the session is rebuilt (like the eSDK with
  // kSpConnectionNotifyReconnect) and the same thing is requested again once connected.
  if (esdk.stuckSinceMs && millis() - esdk.stuckSinceMs > 10000UL) {
    esdk.stuckSinceMs = 0;
    if (stlink.source == "SPOTIFY" && stlink.playStatus == "BUFFERING_STATE" && esdk.conn == SP_LOGGED_IN) {
      sysLog("eSDK", "cspot does not start: rebuilding the session and requesting again " + esdk.contextUri);
      esdk.playRetries = 0;
      esdk.cachedUri = esdk.contextUri;
      esdk.loginRequested = true;   // the cspot loop exits, disconnects and comes back in with the stored credential
    }
  }
  // V5.5.40: did the cspot loop get stuck? (if it does not advance in 15 s it goes to /log)
  { static uint32_t lb = 0; static unsigned long lbMs = 0; static bool said = false;
    if (esdk.conn != SP_LOGGED_IN || esdk.beat != lb) { lb = esdk.beat; lbMs = millis(); said = false; }
    else if (!said && millis() - lbMs > 15000UL) { said = true; sysLog("eSDK", "cspot loop stopped 15 s ago"); } }
}

// ---------------------------------------------------------------- Spotify /introspect (format of the real one)
// state: SpotifyState{Inactive,Active}{Selected,Unselected} (firmware names). playStatusState: the real one
// gives 8 at rest; the other values are estimates (0 play, 1 pause, 3 loading).
String spotifyIntrospectXml(const String& acct) {
  bool selected = (stlink.source == "SPOTIFY");
  String state = esdk.activeDevice ? (selected ? "ActiveSelected" : "ActiveUnselected")
                                   : (selected ? "InactiveSelected" : "InactiveUnselected");
  int pss = 8;
  if (selected && esdk.activeDevice) pss = (stlink.playStatus == "PLAY_STATE") ? 0 : (stlink.playStatus == "PAUSE_STATE") ? 1 : 3;
  (void)acct; // the speaker has one account per source; the Link, a single session: the active one is reported
  String user = (esdk.conn == SP_LOGGED_IN) ? esdk.loginUser : "";
  String x = "<?xml version=\"1.0\" encoding=\"UTF-8\" ?><spotifyAccountIntrospectResponse state=\"" + state +
             "\" user=\"" + xmlEscape(user) + "\" isPlaying=\"" + String(esdk.isPlaying ? "true" : "false") +
             "\" tokenLastChangedTimeSeconds=\"" + String(stlink.spotTokenChangedSec) + "\" tokenLastChangedTimeMicroseconds=\"0\"" +
             " shuffleMode=\"" + String(stlink.shuffle ? "ON" : "OFF") + "\" playStatusState=\"" + String(pss) +
             "\" currentUri=\"" + xmlEscape(selected ? esdk.contextUri : String("")) + "\" receivedPlaybackRequest=\"" +
             String(stlink.receivedPlaybackRequest ? "true" : "false") + "\" subscriptionType=\"\"><cachedPlaybackRequest />";
  x += "<nowPlaying skipPreviousSupported=\"" + String(selected ? "true" : "false") + "\" seekSupported=\"" +
       String(selected ? "true" : "false") + "\" resumeSupported=\"true\" collectData=\"true\"";
  if (selected && stlink.trackId.length()) x += " trackID=\"" + stlink.trackId + "\"";
  if (selected && stlink.durationSec > 0) x += " timetotal=\"" + String(stlink.durationSec) + "\" timeOffset=\"" + String(stlink.positionSec) + "\"";
  x += " /><contentItemHistory maxSize=\"10\" /></spotifyAccountIntrospectResponse>";
  return x;
}

#endif

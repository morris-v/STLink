#include "bell_arduino_config.h"
#include "AccessKeyFetcher.h"

#include <cstring>           // for strrchr
#include <initializer_list>  // for initializer_list
#include <map>               // for operator!=, operator==
#include <type_traits>       // for remove_extent_t
#include <vector>            // for vector

#include "BellLogger.h"    // for AbstractLogger
#include "CSpotContext.h"  // for Context
#include "BellHttpClient.h"
#include "Logger.h"            // for CSPOT_LOG
#include "MercurySession.h"    // for MercurySession, MercurySession::Res...
#include "NanoPBExtensions.h"  // for bell::nanopb::encode...
#include "NanoPBHelper.h"      // for pbEncode and pbDecode
#include "Packet.h"            // for cspot
#include "TimeProvider.h"      // for TimeProvider
#include "Utils.h"             // for string_format

#ifdef BELL_ONLY_CJSON
#include "cJSON.h"
#else
#include "nlohmann/json.hpp"      // for basic_json<>::object_t, basic_json
#include "nlohmann/json_fwd.hpp"  // for json
#endif

#include "protobuf/login5.pb.h"  // for LoginRequest

using namespace cspot;

static std::string CLIENT_ID =
    "65b708073fc0480ea92a077233ca87bd";  // Spotify web client's client id

static std::string SCOPES =
    "streaming,user-library-read,user-library-modify,user-top-read,user-read-"
    "recently-played";  // Required access scopes

// STLINK: external OAuth token (Marge). Protected by a mutex: written by the loop, read by the cspot thread.
#include <mutex>
static std::mutex g_oauthMutex;
static std::string g_oauthToken;
void cspot::setGlobalOAuthToken(const std::string& token) {
  std::scoped_lock l(g_oauthMutex);
  g_oauthToken = token;
}
std::string cspot::getGlobalOAuthToken() {
  std::scoped_lock l(g_oauthMutex);
  return g_oauthToken;
}

AccessKeyFetcher::AccessKeyFetcher(std::shared_ptr<cspot::Context> ctx)
    : ctx(ctx) {}

bool AccessKeyFetcher::isExpired() {
  if (accessKey.empty()) {
    return true;
  }

  if (ctx->timeProvider->getSyncedTimestamp() > expiresAt) {
    return true;
  }

  return false;
}

// ============================================================================================================
// STLINK mod 23: the session's own key with login5 + hashcash challenge.
// Spotify first answers login5 with a challenge (Challenges/hashcash); cspot's login5.pb did not know it and
// always failed ("Failed to fetch access token"). Same as librespot: the challenge is solved and resent with
// login_context. Used for Spotify Connect sessions (external account): this way they do not depend on the phone's token
// (lasts ~1 h and nobody renews it) or on the home one. Hand-written protobuf (spotify.login5.v3), no nanopb.
// ============================================================================================================
#include <atomic>
#include <cstring>
#include "esp_timer.h"
#include "mbedtls/sha1.h"
#include "WrappedSemaphore.h"
extern void (*stlinkCspotLog)(const char* what, long code);   // defined in TrackPlayer.cpp

static std::atomic<bool> g_preferOwn{false};
static std::atomic<int> g_ownState{0};
void cspot::setPreferOwnKey(bool p) {
  g_preferOwn = p;
  g_ownState = 0;
}
int cspot::ownKeyState() {
  return g_ownState;
}
static std::mutex g_canonMutex;
static std::string g_canonUser;
static std::atomic<int> g_lastErr{0};
void cspot::setCanonicalUser(const std::string& u) {
  std::scoped_lock l(g_canonMutex);
  g_canonUser = u;
}
std::string cspot::getCanonicalUser() {
  std::scoped_lock l(g_canonMutex);
  return g_canonUser;
}
int cspot::ownKeyLastError() {
  return g_lastErr;
}
// The phone's token is issued for the client_id the Link announces in ZeroConf (Bose's); the reusable credential
// may end up bound to it. That one is tried first, then cspot's.
// mod 24 (6.0.36): first cspot's/keymaster's, which is the one librespot uses on Linux with its client-token.
// 6.0.40 (tested): the reusable credential is bound to the client_id used to log in, and clienttoken only
// grants librespot's (65b708...). That is why the Link announces itself in ZeroConf with that id + blob: the phone logs in
// with it and login5 accepts. The other ids (Bose, S_TOUCH_PRO 1-Click) give BAD_REQUEST: only librespot's is left.
static const char* LOGIN5_CLIENT_IDS[] = {"65b708073fc0480ea92a077233ca87bd"};
static const int N_LOGIN5_IDS = 1;

namespace {
void pbVarint(std::vector<uint8_t>& o, uint64_t v) {
  while (v >= 0x80) { o.push_back((uint8_t)(v | 0x80)); v >>= 7; }
  o.push_back((uint8_t)v);
}
void pbKey(std::vector<uint8_t>& o, uint32_t field, uint8_t wt) { pbVarint(o, ((uint64_t)field << 3) | wt); }
void pbLen(std::vector<uint8_t>& o, uint32_t field, const uint8_t* d, size_t n) {
  pbKey(o, field, 2); pbVarint(o, n); o.insert(o.end(), d, d + n);
}
void pbLen(std::vector<uint8_t>& o, uint32_t field, const std::string& s) { pbLen(o, field, (const uint8_t*)s.data(), s.size()); }
void pbLen(std::vector<uint8_t>& o, uint32_t field, const std::vector<uint8_t>& v) { pbLen(o, field, v.data(), v.size()); }
void pbInt(std::vector<uint8_t>& o, uint32_t field, uint64_t v) { pbKey(o, field, 0); pbVarint(o, v); }

struct PbField { uint32_t field; uint8_t wt; uint64_t v; const uint8_t* p; size_t n; };
bool pbRdVarint(const uint8_t*& p, const uint8_t* end, uint64_t& out) {
  out = 0;
  for (int s = 0; p < end && s < 64; s += 7) {
    uint8_t b = *p++;
    out |= (uint64_t)(b & 0x7F) << s;
    if (!(b & 0x80)) return true;
  }
  return false;
}
// Reads the next field; false at the end or if the message is malformed
bool pbNext(const uint8_t*& p, const uint8_t* end, PbField& f) {
  if (p >= end) return false;
  uint64_t key;
  if (!pbRdVarint(p, end, key)) return false;
  f.field = (uint32_t)(key >> 3); f.wt = key & 7; f.v = 0; f.p = nullptr; f.n = 0;
  switch (f.wt) {
    case 0: return pbRdVarint(p, end, f.v);
    case 1: if (end - p < 8) return false; p += 8; return true;
    case 5: if (end - p < 4) return false; p += 4; return true;
    case 2: {
      uint64_t n;
      if (!pbRdVarint(p, end, n) || (uint64_t)(end - p) < n) return false;
      f.p = p; f.n = (size_t)n; p += n; return true;
    }
    default: return false;
  }
}
uint64_t be64(const uint8_t* b) {
  uint64_t v = 0;
  for (int i = 0; i < 8; i++) v = (v << 8) | b[i];
  return v;
}
// login5 hashcash (like librespot): target = SHA1(login_context)[12..20]; suffix = (target+counter,
// counter) big endian; valid when SHA1(prefix + suffix)[12..20] ends in 'length' zero bits.
bool solveHashcash(const std::vector<uint8_t>& lctx, const std::vector<uint8_t>& prefix, int length, uint8_t suffix[16]) {
  uint8_t md[20];
  mbedtls_sha1(lctx.data(), lctx.size(), md);
  uint64_t target = be64(md + 12);
  std::vector<uint8_t> buf(prefix);
  buf.resize(prefix.size() + 16);
  int64_t t0 = esp_timer_get_time();
  for (uint64_t counter = 0;; counter++) {
    if ((counter & 0x3FF) == 0 && esp_timer_get_time() - t0 > 5000000) return false;   // the challenge expires after 5 s
    uint64_t a = target + counter;
    for (int i = 0; i < 8; i++) {
      suffix[i] = (uint8_t)(a >> (56 - 8 * i));
      suffix[8 + i] = (uint8_t)(counter >> (56 - 8 * i));
    }
    memcpy(buf.data() + prefix.size(), suffix, 16);
    mbedtls_sha1(buf.data(), buf.size(), md);
    uint64_t r = be64(md + 12);
    int tz = r ? __builtin_ctzll(r) : 64;
    if (tz >= length) return true;
  }
}
}  // namespace

// ------------------------------------------------------------------------------------------------------------
// STLINK mod 24 (6.0.36): client-token (clienttoken.spotify.com), like librespot (core/src/spclient.rs).
// login5 requires it in the "client-token" header; without it it answered with an error (6.0.32/33). Requested as a Linux client
// with keymaster's client_id; sometimes a hashcash challenge arrives (hex prefix, empty context, suffix in
// UPPERCASE HEX). Valid ~2 h; kept in memory and renewed when it expires.
// ------------------------------------------------------------------------------------------------------------
static std::mutex g_ctMutex;
static std::string g_clientToken;
static unsigned long long g_ctExpMs = 0;
static const char* CT_CLIENT_ID = "65b708073fc0480ea92a077233ca87bd";
static const char* SPOTIFY_UA = "Spotify/124200290 Linux/0 (librespot)";

static std::vector<uint8_t> hexDecode(const std::string& h) {
  std::vector<uint8_t> o;
  auto nib = [](char c) -> int {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
  };
  for (size_t i = 0; i + 1 < h.size(); i += 2) {
    int a = nib(h[i]), b = nib(h[i + 1]);
    if (a < 0 || b < 0) break;
    o.push_back((uint8_t)((a << 4) | b));
  }
  return o;
}
static std::string hexUpper(const uint8_t* d, size_t n) {
  static const char* H = "0123456789ABCDEF";
  std::string s;
  for (size_t i = 0; i < n; i++) { s += H[d[i] >> 4]; s += H[d[i] & 15]; }
  return s;
}
static std::vector<uint8_t> ctPost(const std::vector<uint8_t>& body) {
  auto r = bell::HTTPClient::post("https://clienttoken.spotify.com/v1/clienttoken",
                                  {{"Content-Type", "application/x-protobuf"}, {"Accept", "application/x-protobuf"},
                                   {"User-Agent", SPOTIFY_UA}}, body);
  return r->bytes();
}

std::string cspot::getClientToken(const std::string& deviceId) {
  unsigned long long nowMs = (unsigned long long)(esp_timer_get_time() / 1000);
  {
    std::scoped_lock l(g_ctMutex);
    if (g_clientToken.length() && nowMs < g_ctExpMs) return g_clientToken;
  }
  // ClientTokenRequest { request_type=1 (CLIENT_DATA), client_data=2 { client_version=1, client_id=2,
  //   connectivity_sdk_data=3 { platform_specific_data=1 { desktop_linux=5 {system_name=1, release=2, version=3,
  //   hardware=4} }, device_id=2 } } }
  std::vector<uint8_t> lin, psd, csd, cd, req;
  pbLen(lin, 1, std::string("Linux"));
  pbLen(lin, 2, std::string("6.1.0"));
  pbLen(lin, 3, std::string("#1 SMP"));
  pbLen(lin, 4, std::string("aarch64"));
  pbLen(psd, 5, lin);
  pbLen(csd, 1, psd);
  pbLen(csd, 2, deviceId);
  pbLen(cd, 1, std::string("1.2.52.442"));
  pbLen(cd, 2, std::string(CT_CLIENT_ID));
  pbLen(cd, 3, csd);
  pbInt(req, 1, 1);
  pbLen(req, 2, cd);

  std::string tok;
  long refreshS = 0;
  try {
    std::vector<uint8_t> resp = ctPost(req);
    for (int round = 0; round < 3 && tok.empty(); round++) {
      // ClientTokenResponse { response_type=1, granted_token=2 {token=1, expires_after=2, refresh_after=3},
      //   challenges=3 { state=1, challenges=2 { type=1, evaluate_hashcash_parameters=4 {length=1, prefix=2} } } }
      std::string state, prefixHex;
      int hlen = -1;
      const uint8_t* p = resp.data();
      const uint8_t* end = p + resp.size();
      PbField f;
      while (pbNext(p, end, f)) {
        if (f.field == 2 && f.wt == 2) {
          const uint8_t* q = f.p; const uint8_t* qe = q + f.n; PbField g;
          while (pbNext(q, qe, g)) {
            if (g.field == 1 && g.wt == 2) tok.assign((const char*)g.p, g.n);
            else if (g.field == 3 && g.wt == 0) refreshS = (long)g.v;
          }
        } else if (f.field == 3 && f.wt == 2) {
          const uint8_t* q = f.p; const uint8_t* qe = q + f.n; PbField g;
          while (pbNext(q, qe, g)) {
            if (g.field == 1 && g.wt == 2) state.assign((const char*)g.p, g.n);
            else if (g.field == 2 && g.wt == 2 && hlen < 0) {
              const uint8_t* r1 = g.p; const uint8_t* re = r1 + g.n; PbField h;
              while (pbNext(r1, re, h)) {
                if (h.field != 4 || h.wt != 2) continue;
                const uint8_t* s = h.p; const uint8_t* se = s + h.n; PbField x;
                while (pbNext(s, se, x)) {
                  if (x.field == 1 && x.wt == 0) hlen = (int)x.v;
                  else if (x.field == 2 && x.wt == 2) prefixHex.assign((const char*)x.p, x.n);
                }
              }
            }
          }
        }
      }
      if (tok.length()) break;
      if (hlen < 0 || prefixHex.empty()) {
        if (stlinkCspotLog) stlinkCspotLog("client-token: response without token or challenge (bytes)", (long)resp.size());
        break;
      }
      uint8_t suffix[16];
      int64_t t0 = esp_timer_get_time();
      if (!solveHashcash(std::vector<uint8_t>(), hexDecode(prefixHex), hlen, suffix)) {
        if (stlinkCspotLog) stlinkCspotLog("client-token: challenge not solved in time (bits)", hlen);
        break;
      }
      if (stlinkCspotLog) stlinkCspotLog("client-token: reto hashcash resuelto (us)", (long)(esp_timer_get_time() - t0));
      // ClientTokenRequest { request_type=1 (2 = CHALLENGE_ANSWERS), challenge_answers=3 { state=1,
      //   answers=2 { ChallengeType=1 (3 = HASH_CASH), hash_cash=4 { suffix=1 } } } }
      std::vector<uint8_t> hc, ans, cas, req2;
      pbLen(hc, 1, hexUpper(suffix, 16));
      pbInt(ans, 1, 3);
      pbLen(ans, 4, hc);
      pbLen(cas, 1, state);
      pbLen(cas, 2, ans);
      pbInt(req2, 1, 2);
      pbLen(req2, 3, cas);
      resp = ctPost(req2);
    }
  } catch (...) {
    if (stlinkCspotLog) stlinkCspotLog("client-token: no connection", 0);
  }
  if (tok.empty()) return "";
  if (refreshS <= 0) refreshS = 3600;
  std::scoped_lock l(g_ctMutex);
  g_clientToken = tok;
  g_ctExpMs = nowMs + (unsigned long long)refreshS * 1000ULL;
  if (stlinkCspotLog) stlinkCspotLog("client-token: OK (renew in s)", refreshS);
  return tok;
}

std::string AccessKeyFetcher::getAccessKey() {
  std::string ext = getGlobalOAuthToken();   // cloud (Marge) or phone token, if there is one
  bool own = g_preferOwn || ext.length() <= 20;
  if (!own) return ext;
  if (!isExpired()) return accessKey;
  unsigned long long nowMs = (unsigned long long)(esp_timer_get_time() / 1000);
  // after a failure, if there is a fallback token login5 is not retried for 5 min (each attempt costs seconds)
  if (ext.length() <= 20 || lastFailMs == 0 || nowMs - lastFailMs > 300000ULL) {
    updateAccessKey();
    if (!isExpired()) { g_ownState = 1; return accessKey; }
    g_ownState = -1;
    lastFailMs = nowMs;
  }
  if (ext.length() > 20) return ext;
  return accessKey;
}

// STLINK mod 24: the session's own key (login5) even when there is an external token. The S_TOUCH_PRO token
// (Web API) does not work for Connect's internal services (context-resolve/autoplay answered 403).
std::string AccessKeyFetcher::getOwnAccessKey() {
  if (!isExpired()) return accessKey;
  unsigned long long nowMs = (unsigned long long)(esp_timer_get_time() / 1000);
  if (lastFailMs != 0 && nowMs - lastFailMs < 300000ULL) return "";
  updateAccessKey();
  if (!isExpired()) return accessKey;
  lastFailMs = nowMs;
  return "";
}

void AccessKeyFetcher::updateAccessKey() {
  if (keyPending) return;
  keyPending = true;

  bool success = false;
  int lastErr = 0;
  // combinations: client_id (Bose / cspot) x user (canonical from APWelcome / the login one)
  static int goodCombo = 0;   // the one that worked last time goes first
  std::string clientTok = getClientToken(ctx->config.deviceId);   // mod 24
  std::string canon = getCanonicalUser();
  std::string users[2] = {canon.length() ? canon : ctx->config.username, ctx->config.username};
  int nUsers = (users[0] == users[1]) ? 1 : 2;
  int nCombos = N_LOGIN5_IDS * nUsers;
  for (int k = 0; k < nCombos && !success; k++) {
  int combo = (goodCombo + k) % nCombos;
  const char* cid = LOGIN5_CLIENT_IDS[combo % N_LOGIN5_IDS];
  const std::string& user = users[combo / N_LOGIN5_IDS];
  std::vector<uint8_t> loginContext;
  uint8_t suffix[16] = {0};
  bool haveSolution = false;
  int64_t solveUs = 0;
  lastErr = 0;

  for (int round = 0; round < 3 && !success; round++) {
    // LoginRequest { client_info=1 {client_id=1, device_id=2}, login_context=2, challenge_solutions=3,
    //                stored_credential=100 {username=1, data=2} }
    std::vector<uint8_t> req, ci, sc;
    pbLen(ci, 1, std::string(cid));
    pbLen(ci, 2, ctx->config.deviceId);
    pbLen(req, 1, ci);
    if (!loginContext.empty()) pbLen(req, 2, loginContext);
    if (haveSolution) {
      // ChallengeSolutions { solutions=1 { hashcash=1 { suffix=1, duration=2 {seconds=1, nanos=2} } } }
      std::vector<uint8_t> dur, hs, sol, sols;
      pbInt(dur, 1, (uint64_t)(solveUs / 1000000));
      pbInt(dur, 2, (uint64_t)((solveUs % 1000000) * 1000));
      pbLen(hs, 1, suffix, 16);
      pbLen(hs, 2, dur);
      pbLen(sol, 1, hs);
      pbLen(sols, 1, sol);
      pbLen(req, 3, sols);
    }
    pbLen(sc, 1, user);
    pbLen(sc, 2, ctx->config.authData);
    pbLen(req, 100, sc);

    std::vector<uint8_t> resp;
    try {
      auto r = clientTok.length()
          ? bell::HTTPClient::post("https://login5.spotify.com/v3/login",
                                   {{"Content-Type", "application/x-protobuf"}, {"Accept", "application/x-protobuf"},
                                    {"User-Agent", SPOTIFY_UA}, {"client-token", clientTok}}, req)
          : bell::HTTPClient::post("https://login5.spotify.com/v3/login",
                                   {{"Content-Type", "application/x-protobuf"}, {"Accept", "application/x-protobuf"},
                                    {"User-Agent", SPOTIFY_UA}}, req);
      resp = r->bytes();
    } catch (...) {
      lastErr = -2;   // no connection to login5
      break;
    }

    // LoginResponse { ok=1 {username=1, access_token=2, stored_credential=3, access_token_expires_in=4},
    //                 error=2, challenges=3 { challenges=1 { hashcash=1 {prefix=1, length=2} } }, login_context=5 }
    std::string tok;
    int64_t expIn = 0;
    std::vector<uint8_t> prefix, newCtx;
    int hlen = -1, err = 0;
    bool challenged = false;
    const uint8_t* p = resp.data();
    const uint8_t* end = p + resp.size();
    PbField f;
    while (pbNext(p, end, f)) {
      if (f.field == 1 && f.wt == 2) {
        const uint8_t* q = f.p; const uint8_t* qe = q + f.n; PbField g;
        while (pbNext(q, qe, g)) {
          if (g.field == 2 && g.wt == 2) tok.assign((const char*)g.p, g.n);
          else if (g.field == 4 && g.wt == 0) expIn = (int64_t)g.v;
        }
      } else if (f.field == 2 && f.wt == 0) {
        err = (int)f.v;
      } else if (f.field == 3 && f.wt == 2) {
        challenged = true;
        const uint8_t* q = f.p; const uint8_t* qe = q + f.n; PbField c;
        while (pbNext(q, qe, c)) {
          if (c.field != 1 || c.wt != 2) continue;
          const uint8_t* r1 = c.p; const uint8_t* re = r1 + c.n; PbField h;
          while (pbNext(r1, re, h)) {
            if (h.field != 1 || h.wt != 2) continue;   // hashcash only (not "code")
            const uint8_t* s = h.p; const uint8_t* se = s + h.n; PbField x;
            while (pbNext(s, se, x)) {
              if (x.field == 1 && x.wt == 2) prefix.assign(x.p, x.p + x.n);
              else if (x.field == 2 && x.wt == 0) hlen = (int)x.v;
            }
          }
        }
      } else if (f.field == 5 && f.wt == 2) {
        newCtx.assign(f.p, f.p + f.n);
      }
    }

    if (tok.length() > 20) {
      success = true;
      accessKey = tok;
      long expiresIn = expIn > 0 ? (long)(expIn / 2) : 1800;   // renewed at half its lifetime
      this->expiresAt = ctx->timeProvider->getSyncedTimestamp() + (long long)expiresIn * 1000;
      goodCombo = combo;
      if (stlinkCspotLog) stlinkCspotLog("login5: session's own key OK (lifetime s)", (long)expIn);
      if (stlinkCspotLog) stlinkCspotLog("login5: combination used (0/1 client Bose/cspot, +2 login user)", (long)combo);
    } else if (challenged && hlen >= 0 && !prefix.empty() && !newCtx.empty() && !haveSolution) {
      loginContext = newCtx;
      int64_t t0 = esp_timer_get_time();
      if (!solveHashcash(loginContext, prefix, hlen, suffix)) { lastErr = -3; break; }
      solveUs = esp_timer_get_time() - t0;
      haveSolution = true;
      if (stlinkCspotLog) stlinkCspotLog("login5: reto hashcash resuelto (us)", (long)solveUs);
    } else {
      lastErr = err ? err : (challenged ? -4 : -1);
      break;
    }
  }
  if (!success && stlinkCspotLog) stlinkCspotLog("login5: combination rejected (combo*100 + error)", (long)(combo * 100 + lastErr));
  // only an invalid credential/request justifies trying another combination
  if (!success && lastErr != 1 && lastErr != 2) break;
  }

  // Fallback (STLINK mod 23b): keymaster over Mercury, inside the AP session itself (like librespot before
  // login5). Needs no separate credentials: the session is already authenticated with that account.
  // mod 24b (6.0.41): DISABLED. Spotify no longer answers it (47 B without token or 6 s without answer) and it delayed
  // the account change by ~12 s. The code is kept in case it works again.
  static const bool KEYMASTER_ON = false;
  if (!success && KEYMASTER_ON) {
    for (int c = 0; c < 2 && !success; c++) {
      auto sem = std::make_shared<bell::WrappedSemaphore>(1);
      auto out = std::make_shared<std::string>();
      auto okp = std::make_shared<std::atomic<bool>>(false);
      std::string uri = std::string("hm://keymaster/token/authenticated?scope=streaming&client_id=") +
                        LOGIN5_CLIENT_IDS[0] + "&device_id=" + ctx->config.deviceId;
      try {
        ctx->session->execute(MercurySession::RequestType::GET, uri, [sem, out, okp](MercurySession::Response& r) {
          if (!r.fail && r.parts.size() > 0) { out->assign(r.parts[0].begin(), r.parts[0].end()); *okp = true; }
          sem->give();
        });
      } catch (...) { break; }
      if (sem->twait(6000) != 0 || !*okp) {
        if (stlinkCspotLog) stlinkCspotLog("keymaster: no answer/failed (client 0=cspot 1=Bose)", c);
        continue;
      }
      // {"accessToken":"...","expiresIn":3600,"tokenType":"Bearer","scope":[...]}
      std::string& js = *out;
      size_t a = js.find("\"accessToken\"");
      if (a == std::string::npos) {
        if (stlinkCspotLog) stlinkCspotLog("keymaster: response without token (bytes)", (long)js.size());
        continue;
      }
      a = js.find('"', js.find(':', a) + 1) + 1;
      std::string tok = js.substr(a, js.find('"', a) - a);
      long expIn = 3600;
      size_t e = js.find("\"expiresIn\"");
      if (e != std::string::npos) expIn = atol(js.c_str() + js.find(':', e) + 1);
      if (tok.length() > 20) {
        success = true;
        accessKey = tok;
        this->expiresAt = ctx->timeProvider->getSyncedTimestamp() + (long long)(expIn > 0 ? expIn / 2 : 1800) * 1000;
        if (stlinkCspotLog) stlinkCspotLog("keymaster: session's own key OK (client 0=cspot 1=Bose)", c);
      }
    }
  }

  g_lastErr = success ? 0 : lastErr;
  if (!success) {
    CSPOT_LOG(error, "Failed to fetch access token");
    // -1 empty/odd response, -2 no connection, -3 challenge not solved in time, -4 other challenge; >0 Spotify LoginError
    if (stlinkCspotLog) stlinkCspotLog("login5: no own key (error)", lastErr);
  }
  keyPending = false;
}

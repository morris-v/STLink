#include "bell_arduino_config.h"
#pragma once

#include <atomic>      // or std::atomic
#include <functional>  // for function
#include <memory>      // for shared_ptr
#include <string>      // for string

namespace cspot {
struct Context;

// STLINK: OAuth token provided from outside (S_TOUCH_PRO's Marge "cloud", like Bose's eSDK).
// If set, AccessKeyFetcher uses it instead of requesting one from login5.
void setGlobalOAuthToken(const std::string& token);
std::string getGlobalOAuthToken();
// STLINK mod 23: Spotify Connect session (external account): the CDN key is obtained with the session itself
// (login5 + hashcash challenge, like the eSDK / librespot); the external token is only a fallback.
void setPreferOwnKey(bool prefer);
int ownKeyState();   // 0 = not tried, 1 = own key OK, -1 = login5 failed
void setCanonicalUser(const std::string& u);   // canonical name from APWelcome (login5 asks for it)
std::string getCanonicalUser();
int ownKeyLastError();   // last login5 error (Spotify LoginError or our own negative code)
// mod 24: client-token from clienttoken.spotify.com (login5 requires it); "" if it could not be obtained
std::string getClientToken(const std::string& deviceId);

class AccessKeyFetcher {
 public:
  AccessKeyFetcher(std::shared_ptr<cspot::Context> ctx);

  /**
  * @brief Checks if key is expired
  * @returns true when currently held access key is not valid
  */
  bool isExpired();

  /**
  * @brief Fetches a new access key
  * @remark In case the key is expired, this function blocks until a refresh is done.
  * @returns access key
  */
  std::string getAccessKey();
  std::string getOwnAccessKey();   // STLINK mod 24: always login5 ("" if it failed)

  /**
  * @brief Forces a refresh of the access key
  */
  void updateAccessKey();

 private:
  std::shared_ptr<cspot::Context> ctx;

  std::atomic<bool> keyPending = false;
  std::string accessKey;
  long long int expiresAt;
  unsigned long long lastFailMs = 0;   // STLINK mod 23: after a login5 failure it is not retried for 5 min
};
}  // namespace cspot

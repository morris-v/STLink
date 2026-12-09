#ifndef TAP_CONSOLE_17000_H
#define TAP_CONSOLE_17000_H
// ============================================================================
// STLink — TAP CONSOLE (port 17000), the commands S_TOUCH_PRO uses
//   Setup (bose_nvram_17000.h injectNvramCloudConfig):
//     sys configuration bmxRegistryUrl <url> | statsServerUrl <url> | margeServerUrl <url>
//     envswitch boseurls set <margeUrl> <swUpdateUrl>      -> persists (OverrideSdkPrivateCfg.xml)
//     getpdo CurrentSystemConfiguration                     -> prints the configuration
//     sys reboot
//   Recovery: sys net down / sys net up (reconnect network + eSDK), sys syncMarge (re-read the account)
//   Diagnostics: sys ver, spotify libuser, spotify connection, help
// "sys configuration ..." stays in memory; "envswitch boseurls set" makes it permanent (same as Bose).
// ============================================================================
#include "stlink_state.h"
#include "esdk_cspot.h"
#include "marge_client.h"

WiFiServer serverTap(17000);
static WiFiClient tapClient;
static String tapLine;
static bool tapRebootPending = false;
static unsigned long tapRebootAt = 0;

static String tapConfigDump() {
  return "CurrentSystemConfiguration:\r\n  margeServerUrl: " + stlink.margeServerUrl + "\r\n  statsServerUrl: " + stlink.statsServerUrl +
         "\r\n  swUpdateUrl: " + stlink.swUpdateUrl + "\r\n  bmxRegistryUrl: " + stlink.bmxRegistryUrl +
         "\r\n  usePandoraProductionServer: true\r\n  isZeroconfEnabled: true\r\n  saveMargeCustomerReport: false\r\n  margeAccountUUID: " +
         stlink.margeAccountUUID + "\r\n";
}

static void tapExec(String cmd) {
  cmd.trim();
  if (cmd.length() == 0) { tapClient.print("-> "); return; }
  String out = "";
  if (cmd == "sys configuration") out = tapConfigDump();
  else if (cmd.startsWith("sys configuration ")) {
    String rest = cmd.substring(18); rest.trim();
    int sp = rest.indexOf(' ');
    String key = (sp == -1) ? rest : rest.substring(0, sp);
    String val = (sp == -1) ? "" : rest.substring(sp + 1); val.trim();
    if (val.length()) {
      if (key == "margeServerUrl") stlink.margeServerUrl = val;
      else if (key == "bmxRegistryUrl") stlink.bmxRegistryUrl = val;
      else if (key == "statsServerUrl") stlink.statsServerUrl = val;
      else if (key == "swUpdateUrl") stlink.swUpdateUrl = val;
      out = key + " = " + val + "\r\n";
    } else out = tapConfigDump();
  }
  else if (cmd.startsWith("envswitch boseurls set")) {
    String rest = cmd.substring(22); rest.trim();
    int sp = rest.indexOf(' ');
    String marge = (sp == -1) ? rest : rest.substring(0, sp);
    String upd = (sp == -1) ? "" : rest.substring(sp + 1); upd.trim();
    if (marge.length()) stlink.margeServerUrl = marge;
    if (upd.length()) stlink.swUpdateUrl = upd;
    saveCloudConfig();
    out = "OverrideSdkPrivateCfg saved\r\n";
    sysLog("TAP", "cloud pointed to " + stlink.margeServerUrl + " (BMX " + stlink.bmxRegistryUrl + ")");
  }
  else if (cmd == "envswitch boseurls" || cmd == "envswitch") out = tapConfigDump();
  else if (cmd.startsWith("getpdo")) out = tapConfigDump();
  else if (cmd == "sys reboot" || cmd == "reboot") { out = "Rebooting...\r\n"; tapRebootPending = true; tapRebootAt = millis() + 800; }
  else if (cmd == "sys net down") { out = "Simulate network down\r\n"; SpConnectionLogout(); }
  else if (cmd == "sys net up") {
    out = "Simulate network up\r\n";
    if (stlink.spotAccessToken.length()) { esdk.retries = 0; SpConnectionLoginOauthToken(stlink.spotAccount, stlink.spotAccessToken); }
    else margeRequestTokenSoon();
  }
  else if (cmd == "sys syncMarge") { out = "syncMarge\r\n"; margeSyncAccount(); }
  else if (cmd == "sys ver" || cmd == "ver") out = String(STLINK_FW_VERSION) + " (" STLINK_LINK_VERSION ", " STLINK_VARIANT ")\r\n";
  else if (cmd == "spotify libuser") out = String("logged in: ") + (SpConnectionIsLoggedIn() ? "yes" : "no") + "  user: " + esdk.loginUser + "  via: " + esdk.loginKind + "\r\n";
  else if (cmd.startsWith("spotify connection")) out = String("connection state: ") + String((int)esdk.conn) + "  active device: " + (esdk.activeDevice ? "yes" : "no") + "\r\n";
  else if (cmd.startsWith("sys volume ")) { int v = cmd.substring(11).toInt(); audioEngine.setVolume(v); SpPlaybackUpdateVolume(v); notifyVolume(); out = "volume " + String(stlink.volume) + "\r\n"; }
  else if (cmd.startsWith("sys presetkey ")) {
    int n = cmd.substring(14).toInt();
    if (cmd.endsWith("ph")) storePresetFromNowPlaying(n); else { extern void playPresetSlot(int); playPresetSlot(n); }
    out = "presetkey " + String(n) + "\r\n";
  }
  else if (cmd == "help" || cmd == "?") out = "sys configuration [key value] | envswitch boseurls set <marge> <swupdate> | getpdo CurrentSystemConfiguration | "
                                             "sys reboot | sys net down|up | sys syncMarge | sys ver | sys volume N | sys presetkey N [p|ph] | spotify libuser | spotify connection\r\n";
  else out = "Unknown command: " + cmd + "\r\n";
  tapClient.print(out);
  tapClient.print("-> ");
}

void tapBegin() { serverTap.begin(); }

void tapLoop() {
  if (serverTap.hasClient()) {
    if (tapClient && tapClient.connected()) tapClient.stop();
    tapClient = serverTap.available();
    tapLine = "";
    tapClient.print("\r\n-> ");
  }
  if (tapClient && tapClient.connected()) {
    while (tapClient.available()) {
      char ch = tapClient.read();
      if (ch == '\r' || ch == '\n') { if (tapLine.length() || ch == '\r') tapExec(tapLine); tapLine = ""; }
      else if (tapLine.length() < 400) tapLine += ch;
    }
  }
  if (tapRebootPending && (long)(millis() - tapRebootAt) >= 0) {
    if (tapClient) tapClient.stop();
    stlinkRestart("TAP console");
  }
}

#endif

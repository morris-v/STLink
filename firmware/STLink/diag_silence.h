// diag_silence.h — DIAGNOSTICS ONLY, it does not change how STLink plays.
// Silence watchdog: if STLink says PLAY_STATE but its audio reserve has been empty for more than 5 s, it logs a full
// "snapshot" (memory, Spotify session, zone master/slave, Wi-Fi) and repeats it every 30 s while it stays silent; when the
// audio comes back it logs how long it lasted. Reason: a Link could go silent while saying "playing" and the log did not
// say why (a track that did not load after a preset; a slave after a time jump of its master).
#pragma once

static unsigned long dmSilentSince = 0, dmLastSnap = 0;
static bool dmMuted = false;

static String dmMem() {
  return "SRAM " + String(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024) + " KB (min " +
         String(heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL) / 1024) + ", block " +
         String(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL) / 1024) + ") | PSRAM " +
         String(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024) + " KB (block " +
         String(heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM) / 1024) + ")";
}

static void dmSnapshot(const char* what, unsigned long silentMs) {
  String s = String(what) + " " + String(silentMs / 1000) + " s | source " + stlink.source + "/" + stlink.playStatus +
             " | track '" + stlink.track.substring(0, 40) + "' | " + dmMem() + " | RSSI " + String(WiFi.RSSI()) +
             " | Spotify " + String(SpConnectionIsLoggedIn() ? "session up" : "NO session") + " | cspot track #" + String(stlinkTrackGen) +
             " | gaps " + String(audioEngine.getGapCount());
  if (zs.active)
    s += " | SLAVE of " + zs.masterIp + ": packets " + String(zs.packets) + ", aligned " + String(zsPlaying ? "yes" : "no") +
         ", STOP " + String(zsStopped ? "yes" : "no") + ", decoder " + String(zs.decTask ? "alive" : (zsDecDead ? "DEAD" : "not started")) +
         ", error " + String(zsErrMs, 1) + " ms, resyncs " + String(zsResyncs);
  if (zmSlavesOn > 0 || zmFramesIn > 0)
    s += " | MASTER: slaves " + String(zmSlavesOn) + ", blocks " + String(zmFramesIn) + "/" + String(zmFramesPlayed) + "/" + String(zmBlobsOut) +
         (zmLastErr.length() ? ", last error: " + zmLastErr : String(""));
  sysLog("DIAG", s);
}

static void diagSilenceLoop() {
  static unsigned long lastCheck = 0;
  if (millis() - lastCheck < 250) return;
  lastCheck = millis();
  bool shouldSound = (stlink.playStatus == "PLAY_STATE") && !(zs.active && zsStopped);
  bool silent = audioEngine.getRingAvail() == 0;
  if (!shouldSound || !silent) {
    if (dmMuted) dmSnapshot("SILENT ended after", millis() - dmSilentSince);
    dmMuted = false; dmSilentSince = 0;
    return;
  }
  if (!dmSilentSince) dmSilentSince = millis();
  unsigned long dur = millis() - dmSilentSince;
  if (!dmMuted && dur > 5000) { dmMuted = true; dmLastSnap = millis(); dmSnapshot("SILENT: says PLAY without audio for", dur); }
  else if (dmMuted && millis() - dmLastSnap > 30000) { dmLastSnap = millis(); dmSnapshot("SILENT still", dur); }
}

// Zone memory on the master: a snapshot when slaves join or leave
static void diagZoneMasterLoop() {
  static int lastOn = 0;
  int on = zmSlavesOn;
  if (on != lastOn) { sysLog("DIAG", "zone master: slaves " + String(lastOn) + " -> " + String(on) + " | " + dmMem()); lastOn = on; }
}

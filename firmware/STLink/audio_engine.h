#ifndef AUDIO_ENGINE_H
#define AUDIO_ENGINE_H

#include "stlink_state.h"
#include <driver/i2s_std.h>
#include <HTTPClient.h>
#include <memory>
#include <new>
#include <atomic>
#include <math.h>
#include "Audio.h" // ESP32-audioI2S library (schreibfaul1)
// V5.1.1: Bose's chime9.pcm was tried and did not sound good; back to our own beep
// (880 + 1318 Hz) at HALF volume (presets/notification). Power-up sound: boot_sound.h.
#include "boot_sound.h"

// ============================================================================
// HIGH-PERFORMANCE PCM RING BUFFER IN PSRAM (AGAINST SPOTIFY NETWORK DROPOUTS)
// ============================================================================
class PcmRingBuffer {
private:
  uint8_t* buffer = nullptr;
  size_t capacity = 0;
  std::atomic<size_t> head{0};
  std::atomic<size_t> tail{0};
  SemaphoreHandle_t mutex = nullptr;
  uint32_t totalIn = 0;   // V7.0.4: total bytes written (marks where the new track starts inside the reserve)

public:
  PcmRingBuffer() = default;
  size_t size() { return capacity; }
  // V7.0.4: changes the size keeping the oldest data (what plays next). false = no memory, left as it was.
  bool resize(size_t n) {
    if (!buffer || !mutex || n == capacity) return n == capacity;
    uint8_t* nb = (uint8_t*)heap_caps_malloc(n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!nb) return false;
    if (xSemaphoreTake(mutex, pdMS_TO_TICKS(300)) != pdTRUE) { heap_caps_free(nb); return false; }
    size_t t = tail.load(), keep = available();
    if (keep > n - 4) keep = n - 4;
    keep &= ~(size_t)3;
    size_t first = capacity - t; if (first > keep) first = keep;
    memcpy(nb, buffer + t, first);
    memcpy(nb + first, buffer, keep - first);
    uint8_t* old = buffer;
    buffer = nb; capacity = n; tail.store(0); head.store(keep);
    xSemaphoreGive(mutex);
    free(old);
    return true;
  }
  uint32_t mark() {
    uint32_t m = totalIn;
    if (mutex && xSemaphoreTake(mutex, pdMS_TO_TICKS(100)) == pdTRUE) { m = totalIn; xSemaphoreGive(mutex); }
    return m;
  }
  // bytes still to be played before the mark (0 = what comes after it is already heard)
  size_t untilMark(uint32_t m) {
    if (!mutex || xSemaphoreTake(mutex, pdMS_TO_TICKS(100)) != pdTRUE) return 4;   // busy: not yet
    int32_t d = (int32_t)available() - (int32_t)(totalIn - m);
    xSemaphoreGive(mutex);
    return d > 0 ? (size_t)d : 0;
  }
  // drops what is left before the mark; returns how much
  size_t dropToMark(uint32_t m) {
    if (!mutex || capacity == 0 || xSemaphoreTake(mutex, pdMS_TO_TICKS(200)) != pdTRUE) return 0;
    int32_t d = (int32_t)available() - (int32_t)(totalIn - m);
    size_t n = d > 0 ? ((size_t)d & ~(size_t)3) : 0;
    if (n) tail.store((tail.load() + n) % capacity, std::memory_order_release);
    xSemaphoreGive(mutex);
    return n;
  }
  ~PcmRingBuffer() {
    if (buffer) {
      free(buffer);
      buffer = nullptr;
    }
    if (mutex) {
      vSemaphoreDelete(mutex);
      mutex = nullptr;
    }
  }

  bool init(size_t size) {
    if (!mutex) mutex = xSemaphoreCreateMutex();
    if (xSemaphoreTake(mutex, pdMS_TO_TICKS(200)) == pdTRUE) {
      if (buffer) {
        free(buffer);
        buffer = nullptr;
      }
      capacity = size;
      head.store(0);
      tail.store(0);
      if (psramFound()) {
        buffer = (uint8_t*)ps_malloc(capacity);
      }
      if (!buffer) {
        buffer = (uint8_t*)malloc(capacity);
      }
      if (buffer) {
        memset(buffer, 0, capacity);
      }
      xSemaphoreGive(mutex);
    }
    return (buffer != nullptr);
  }

  void reset() {
    if (mutex && xSemaphoreTake(mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
      head.store(0);
      tail.store(0);
      xSemaphoreGive(mutex);
    } else {
      head.store(0);
      tail.store(0);
    }
  }

  size_t available() {
    size_t h = head.load(std::memory_order_relaxed);
    size_t t = tail.load(std::memory_order_relaxed);
    if (h >= t) return h - t;
    return capacity - (t - h);
  }

  size_t space() {
    return (capacity > 0) ? (capacity - 1 - available()) : 0;
  }

  size_t write(const uint8_t* data, size_t len) {
    if (!buffer || len == 0 || capacity == 0) return 0;
    if (mutex && xSemaphoreTake(mutex, pdMS_TO_TICKS(50)) == pdTRUE) {
      size_t h = head.load(std::memory_order_relaxed);
      size_t t = tail.load(std::memory_order_relaxed);
      size_t avail = (h >= t) ? (h - t) : (capacity - (t - h));
      size_t freeBytes = capacity - 1 - avail;
      if (len > freeBytes) len = freeBytes;
      if (len == 0) {
        xSemaphoreGive(mutex);
        return 0;
      }

      size_t firstPart = capacity - h;
      if (len <= firstPart) {
        memcpy(buffer + h, data, len);
        head.store((h + len) % capacity, std::memory_order_release);
      } else {
        memcpy(buffer + h, data, firstPart);
        memcpy(buffer, data + firstPart, len - firstPart);
        head.store(len - firstPart, std::memory_order_release);
      }
      totalIn += len;
      xSemaphoreGive(mutex);
      return len;
    }
    return 0;
  }

  size_t read(uint8_t* out, size_t maxLen) {
    if (!buffer || maxLen == 0 || capacity == 0) return 0;
    if (mutex && xSemaphoreTake(mutex, pdMS_TO_TICKS(50)) == pdTRUE) {
      size_t h = head.load(std::memory_order_relaxed);
      size_t t = tail.load(std::memory_order_relaxed);
      size_t avail = (h >= t) ? (h - t) : (capacity - (t - h));
      if (avail == 0) {
        xSemaphoreGive(mutex);
        return 0;
      }
      size_t toRead = (maxLen < avail) ? maxLen : avail;
      size_t firstPart = capacity - t;
      if (toRead <= firstPart) {
        memcpy(out, buffer + t, toRead);
        tail.store((t + toRead) % capacity, std::memory_order_release);
      } else {
        memcpy(out, buffer + t, firstPart);
        memcpy(out + firstPart, buffer, toRead - firstPart);
        tail.store(toRead - firstPart, std::memory_order_release);
      }
      xSemaphoreGive(mutex);
      return toRead;
    }
    return 0;
  }
};

class AudioEngine {
private:
  std::unique_ptr<Audio> audioLib;
  bool i2sLibActive = false;

  PcmRingBuffer pcmQueue;
  TaskHandle_t i2sFeederTaskHandle = NULL;
  volatile bool prebuffering = true;
  // V5.5.49: trace of audio GAPS (the PCM ring ran empty while playing). Sudden cuts were heard and
  // the log said nothing. Each gap >= 40 ms is logged with its length; /status.json exposes the total ("huecos").
  volatile uint32_t gapCount = 0;
  uint32_t gapStartMs = 0, lastDataMs = 0, prebufSinceMs = 0;
  volatile bool prebufStart = true;   // V5.5.50: true = start-up cushion (1 s), false = after a gap (0.5 s)
  bool gapActive = false;
  // V7.0.6: the log only noticed an empty reserve.
  // on_send_q_ovf reports each DMA block (11.6 ms) played WITHOUT our data. If a dropout is heard and this does not grow,
  // the problem is after the ESP32 (power, wiring or DAC).
  volatile uint32_t dmaEmpty = 0;
  uint32_t dmaEmptySeen = 0, lastWriteMs = 0;
  bool wrotePrev = false;
  volatile uint32_t i2sCutCount = 0;
  // V7.0.6: after a gap or a slow start, the NEXT/preset cushion grows from 0.4 to 1.5 s for 10 min
  uint32_t slowNetMs = 0; bool slowNet = false;
  size_t prebufLast = 0;   // V7.0.8: what the reserve held last time while filling the cushion

  void setupAudioCallbacks() {
    Audio::audio_info_callback = [this](Audio::msg_t m) {
      if (m.e == Audio::evt_streamtitle && m.msg) {
        String t = String(m.msg);
        t.trim();
        if (t.length() > 0) {
          stlink.track = t;
          Serial.printf("[AUDIO] 🎵 Track / Metadata: %s\n", t.c_str());
        }
      } else if (m.e == Audio::evt_name && m.msg) {
        String s = String(m.msg);
        s.trim();
        if (s.length() > 0) {
          stlink.stationName = s;
          Serial.printf("[AUDIO] 📻 Station: %s\n", s.c_str());
        }
      } else if (m.e == Audio::evt_eof) {
        stlink.playStatus = "STOP_STATE";
        streamEnded = true;
      }
    };
  }

  SemaphoreHandle_t audioLibMutex = nullptr;

  // V5.5.44: Spotify (personal account) -> radio from S_TOUCH_PRO crashed the board (PANIC: abort in
  // Audio::setPinout). Race: cspot kept writing and writePcmFrames re-created its I2S channel right after
  // releasing it, so the radio library found I2S busy and its ESP_ERROR_CHECK aborted. Now: (1) while the
  // radio requests I2S, cspot can NOT re-create it; (2) we wait until cspot's channel is really free; and
  // (3) if it is not released, the library is not started (better no audio than a restart).
  volatile bool radioWantsI2S = false;
  void claimAudioLib() {
    radioWantsI2S = true;
    for (int i = 0; i < 20; i++) { releaseCspotI2S(); if (!cspotTxHandle) break; delay(50); }
    if (cspotTxHandle) { sysLog("AUDIO", "cspot I2S channel was not released: radio does not start"); return; }
    if (!audioLibMutex) audioLibMutex = xSemaphoreCreateMutex();
    if (xSemaphoreTake(audioLibMutex, pdMS_TO_TICKS(500)) == pdTRUE) {
      // V5.5.45: the radio library aborts (ESP_ERROR_CHECK) if its i2s_new_channel fails. Before creating it we try to
      // open an identical channel (I2S0, 16 x 256 frames of 32 bits, DMA in internal SRAM); if that fails we retry for
      // 1 s and if it still fails the radio is not started and the cause goes to /log (instead of restarting).
      bool canOpen = audioLib != nullptr;
      for (int i = 0; i < 10 && !canOpen; i++) {
        i2s_chan_config_t pc = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
        pc.dma_desc_num = 16; pc.dma_frame_num = 256;
        pc.auto_clear = true; pc.allow_pd = false; pc.intr_priority = 2;   // identical to Audio::i2s_config()
        i2s_chan_handle_t probe = nullptr;
        esp_err_t e = i2s_new_channel(&pc, &probe, NULL);
        if (e == ESP_OK) {
          // the library also registers on_sent: test that too (that is where it aborted)
          i2s_event_callbacks_t cb = {}; cb.on_sent = onI2sSent;
          esp_err_t e2 = i2s_channel_register_event_callback(probe, &cb, this);
          i2s_del_channel(probe);
          if (e2 == ESP_OK) { canOpen = true; break; }
          e = e2;
          if (i == 0 || i == 9) sysLog("AUDIO", String("I2S0: on_sent registration failed:") + esp_err_to_name(e2));
        }
        if (i == 0 || i == 9)
          sysLog("AUDIO", String("I2S0 cannot be opened for the radio: ") + esp_err_to_name(e) + " (free DMA SRAM" +
                 String(heap_caps_get_free_size(MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL) / 1024) + " KB, block" +
                 String(heap_caps_get_largest_free_block(MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL) / 1024) + " KB, cspot " +
                 String(cspotTxHandle ? "with channel" : "no channel") + ")");
        releaseCspotI2S();
        delay(100);
      }
      if (!canOpen) { xSemaphoreGive(audioLibMutex); return; }
      if (!audioLib) sysLog("AUDIO", "I2S0 free: starting the radio library");
      if (!audioLib) {
        // V5.5.46: REAL CAUSE of the PANIC when switching to radio: since V5.5.33 (heap_caps_malloc_extmem_enable(256)) the
        // Audio object ended up in PSRAM, and I2S requires the user_data of its on_sent callback to be in internal RAM
        // (ISR) -> i2s_channel_register_event_callback = ESP_ERR_INVALID_ARG -> ESP_ERROR_CHECK aborts. It is created in
        // internal RAM on purpose (placement new; unique_ptr frees it with delete -> free, valid for heap_caps).
        void* mem = heap_caps_malloc(sizeof(Audio), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        if (!mem) { sysLog("AUDIO", "no internal RAM for the radio (" + String(sizeof(Audio)) + " B)"); xSemaphoreGive(audioLibMutex); return; }
        audioLib.reset(new (mem) Audio());
        setupAudioCallbacks();
        audioLib->setPinout(I2S_BCLK_PIN, I2S_LRC_PIN, I2S_DOUT_PIN);
        // V5.0.4: same volume law as Spotify (linear gain = volume/100). The library's default curve
        // gave -52 dB at 24 % (Spotify -12 dB): the radio sounded much quieter.
        audioLib->setVolumeSteps(100);
        audioLib->setVolumeCurve([](float t) { return (t <= 0.0f) ? -60.0f : 20.0f * log10f(t); });
        audioLib->setVolume(stlink.volume);
        i2sLibActive = true;
        Serial.printf("[AUDIO I2S] ✅ HTTP radio engine claimed (BCLK=%d, LRCK=%d, DOUT=%d)\n",
                      I2S_BCLK_PIN, I2S_LRC_PIN, I2S_DOUT_PIN);
      }
      xSemaphoreGive(audioLibMutex);
    }
  }

public:
  void releaseAudioLib() {
    radioWantsI2S = false;   // V5.5.44
    if (!audioLibMutex) audioLibMutex = xSemaphoreCreateMutex();
    if (xSemaphoreTake(audioLibMutex, pdMS_TO_TICKS(500)) == pdTRUE) {
      if (audioLib) {
        audioLib->stopSong();
        audioLib.reset();
        i2sLibActive = false;
        delay(30);
      }
      xSemaphoreGive(audioLibMutex);
    }
  }

private:
  static void i2sFeederTaskEntry(void* param) {
    AudioEngine* self = static_cast<AudioEngine*>(param);
    self->runFeederLoop();
    vTaskDelete(NULL);
  }

  void runFeederLoop() {
    const size_t chunkSize = 2048;
    uint8_t* chunkBuf = (uint8_t*)malloc(chunkSize);
    if (!chunkBuf) return;

    // V5.5.19: as Spotify zone master the DMA must NEVER run out of data. If it does, I2S plays its own zeros and
    // on_sent counts them as our audio already played -> the measured latency comes out short by a different amount each
    // time (that is why after joining a zone or changing preset it sometimes needed -100 ms and sometimes +100). Our own
    // counted silence keeps the fed - sent count exact.
    auto feedSilence = [&]() -> bool {
      extern bool zoneMasterSpotActive();
      if (cspotTxHandle == nullptr || !zoneMasterSpotActive()) return false;
      memset(chunkBuf, 0, 1024); size_t written = 0;
      if (i2sMutex && xSemaphoreTake(i2sMutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        if (i2s_channel_write(cspotTxHandle, chunkBuf, 1024, &written, pdMS_TO_TICKS(50)) == ESP_OK) framesFed += written / 4;
        xSemaphoreGive(i2sMutex);
      }
      return true;
    };
    while (true) {
      if (cspotTxHandle == nullptr || (stlink.source != "SPOTIFY" && !stlink.zoneMasterAudio) ||
          stlink.playStatus == "STOP_STATE" || stlink.playStatus == "PAUSE_STATE") {
        wrotePrev = false;
        gapActive = false;   // paused/stopped/other source: silence is normal, not a gap
        prebufSinceMs = millis(); prebufStart = true; prebuffering = true;   // V5.5.50: start = 1 s cushion
        if (!feedSilence()) vTaskDelay(pdMS_TO_TICKS(15));
        continue;
      }

      size_t avail = pcmQueue.available();
      // only counts if it was playing (not when starting a preset, where waiting for data is normal)
      if (avail == 0 && !gapActive && millis() - lastDataMs < 300) { gapActive = true; gapStartMs = millis(); }
      // V5.5.50: 0.5 s cushion at start or after the ring ran empty. With 23 ms (V2) the V5.5.49 trace showed
      // bursts of 70-1150 ms gaps right after each track change/skip (the CDN download starts slower than
      // real time). A short clean pause is better than stuttering. If nothing arrives in 1.5 s, play whatever there is.
      // On POWER-UP / preset start / resume (prebufStart) the cushion is 1 s (max wait 3 s): long cuts were heard
      // when powering on the speaker with the music continuing.
      if (avail == 0 && !prebuffering) { prebuffering = true; prebufSinceMs = millis(); prebufStart = false; }
      // V7.0.7: the maximum wait counts from the FIRST audio received. It used to count from the NEXT: if Spotify took
      // longer than that, the cushion was skipped: it played for an instant and went silent again.
      // V7.0.8: and it restarts whenever more arrives. It only gives up (plays what it has) after 6 s with nothing received.
      if (avail == 0) { prebufSinceMs = millis(); prebufLast = 0; }
      else if (avail > prebufLast) { prebufLast = avail; prebufSinceMs = millis(); }
      // V7.0.6: 0.4 s was not enough on a slow connection: the NEXT played ~1 s, went silent 0.7 s and came back.
      if (slowNet && millis() - slowNetMs > 600000u) slowNet = false;
      const uint32_t maxWait = 6000u;
      const size_t need = (millis() - prebufSinceMs > maxWait) ? 4 : slowNet ? (size_t)264600 : (prebufStart ? (size_t)70560 : (size_t)88200);
      if (avail < need && (avail == 0 || prebuffering) && feedSilence()) { prebuffering = true; continue; }
      if (avail == 0) {
        wrotePrev = false;
        vTaskDelay(pdMS_TO_TICKS(10));
        continue;
      }

      if (prebuffering) {
        if (avail < need) {
          wrotePrev = false;
          vTaskDelay(pdMS_TO_TICKS(5));
          continue;
        }
        prebuffering = false;
      }

      size_t toRead = (avail < chunkSize) ? avail : chunkSize;
      toRead &= ~3; // Multiple of 4 bytes (1 stereo 16-bit frame)
      if (toRead == 0) {
        vTaskDelay(pdMS_TO_TICKS(5));
        continue;
      }

      size_t readBytes = pcmQueue.read(chunkBuf, toRead);
      feederHoldFrames = readBytes / 4;   // V5.3: chunk taken out of the ring but not yet handed to the DMA
      if (readBytes > 0) lastDataMs = millis();
      if (gapActive && readBytes > 0) {   // V5.5.49: a gap ended
        gapActive = false;
        uint32_t dur = millis() - gapStartMs;
        if (dur >= 40) {
          extern void sysLog(const String& tag, const String& msg);
          // V7.0.7: the silence of a NEXT/preset is logged apart; "huecos" (gaps) only counts those in the middle of a song. Slow network =
          // a gap in the middle of a song, or a change that took more than 2 s.
          if (!prebufStart || dur > 2000) { slowNet = true; slowNetMs = millis(); }
          if (prebufStart) sysLog("AUDIO", "track change: " + String(dur) + " ms of silence | RSSI " + String(WiFi.RSSI()) + " dBm");
          else gapCount = gapCount + 1;
          if (!prebufStart) sysLog("AUDIO", "gap of " + String(dur) + " ms (PCM ring empty, Spotify did not deliver in time) #" + String(gapCount) +
                          " | RSSI" + String(WiFi.RSSI()) + " dBm");
        }
      }
      if (readBytes > 0) {
        // Apply instant digital volume to the output block (anti-pop / zero latency)
        int16_t* samples = (int16_t*)chunkBuf;
        size_t numSamples = readBytes / sizeof(int16_t);
        if (stlink.muted || stlink.volume == 0) {
          memset(chunkBuf, 0, readBytes);
        } else {
          float gain = (float)stlink.volume / 100.0f; // Full linear scale
          // V5.5.48: extra gain for Spotify (slider on the page, 0..+6 dB) with a soft limiter: up to 80 % of
          // full scale passes unchanged; above that it curves toward the limit without hard clipping (no distortion on peaks).
          float extra = (stlink.source == "SPOTIFY" && stlink.spotGainDb > 0.05f) ? powf(10.0f, stlink.spotGainDb / 20.0f) : 1.0f;
          if (extra == 1.0f) {
            for (size_t i = 0; i < numSamples; i++) samples[i] = (int16_t)(samples[i] * gain);
          } else {
            const float g = gain * extra, knee = 26214.0f, room = 32767.0f - 26214.0f;
            for (size_t i = 0; i < numSamples; i++) {
              float y = samples[i] * g, a = fabsf(y);
              if (a > knee) { float o = a - knee; a = knee + o / (1.0f + o / room); y = (y < 0) ? -a : a; }
              samples[i] = (int16_t)y;
            }
          }
        }

        size_t written = 0;
        esp_err_t err = ESP_FAIL;
        if (i2sMutex && xSemaphoreTake(i2sMutex, pdMS_TO_TICKS(100)) == pdTRUE) {
          if (cspotTxHandle != nullptr) {
            err = i2s_channel_write(cspotTxHandle, chunkBuf, readBytes, &written, pdMS_TO_TICKS(200));
          }
          xSemaphoreGive(i2sMutex);
        }
        lastI2sErr = (int)err;
        if (err == ESP_OK) {
          framesFed += (written / 4);
        }
        { // V7.0.6: did the DMA run out of data between this block and the previous one, or did the I2S not take it all?
          uint32_t e = dmaEmpty, d = e - dmaEmptySeen; dmaEmptySeen = e;
          uint32_t nowW = millis(), since = nowW - lastWriteMs; lastWriteMs = nowW;
          if (wrotePrev && (d > 0 || err != ESP_OK || written < readBytes)) {
            i2sCutCount = i2sCutCount + 1;
            static uint32_t lastSaid = 0;
            if (nowW - lastSaid > 500 || lastSaid == 0) {
              lastSaid = nowW;
              extern void sysLog(const String& tag, const String& msg);
              sysLog("AUDIO", "I2S DROPOUT #" + String(i2sCutCount) + ": " + String(d * 1000 * 512 / 44100) + " ms without data in the DMA, " + String(since) +
                              " ms since the previous block, err " + String((int)err) + ", written " + String(written) + "/" + String(readBytes) +
                              " | reserve " + String(pcmQueue.available() / 176) + " ms");
            }
          }
          wrotePrev = true;
        }
        feederHoldFrames = 0;
      }
    }
  }

public:
  volatile bool streamEnded = false;   // V5: end of a stream (/speaker notification) -> handled by wapi
  SemaphoreHandle_t i2sMutex = nullptr;
  i2s_chan_handle_t cspotTxHandle = nullptr;
  std::atomic<uint32_t> framesIn{0};
  std::atomic<uint32_t> framesFed{0};
  std::atomic<int> lastI2sErr{0};
  std::atomic<uint32_t> writeCallCount{0};
  size_t getRingAvail() { return pcmQueue.available(); }
  // V7.0.4: 16 s reserve when Spotify plays alone. A zone master needs ~4 MB of PSRAM: before building the zone the
  // reserve goes back to 8 s (and stays there until a restart, because the zone buffers are never released).
  static constexpr size_t RING_SOLO = 2822400;   // 16 s
  static constexpr size_t RING_ZONA = 1411200;   // 8 s
  size_t getRingSize() { return pcmQueue.size(); }
  void ringForZone() {
    if (pcmQueue.size() <= RING_ZONA) return;
    bool ok = pcmQueue.resize(RING_ZONA);
    extern void sysLog(const String& tag, const String& msg);
    sysLog("AUDIO", String(ok ? "reserve 16 s -> 8 s (zone master)" : "could not shrink the reserve") +
                    " | free PSRAM " + String(ESP.getFreePsram() / 1024) + " KB");
  }
  uint32_t ringMark() { return pcmQueue.mark(); }
  size_t ringUntilMark(uint32_t m) { return pcmQueue.untilMark(m); }
  size_t ringDropToMark(uint32_t m) { return pcmQueue.dropToMark(m); }
  unsigned long getGapCount() { return gapCount; }   // V5.5.49
  unsigned long getI2sCuts() { return i2sCutCount; }   // V7.0.6
  static bool IRAM_ATTR onI2sEmpty(i2s_chan_handle_t, i2s_event_data_t*, void* u) {
    AudioEngine* self = (AudioEngine*)u; self->dmaEmpty = self->dmaEmpty + 1; return false;
  }

  // V5.3 (zone): REAL latency up to the DAC. The DMA reports (on_sent) each block that finished playing;
  // the DMA still holds framesFed - sent, minus what already played of the current block.
  volatile uint32_t dmaSentFrames = 0;
  volatile int64_t dmaLastSentUs = 0;
  volatile uint32_t feederHoldFrames = 0;
  uint32_t dmaSentAdj = 0;
  static bool IRAM_ATTR onI2sSent(i2s_chan_handle_t, i2s_event_data_t* e, void* u) {
    AudioEngine* self = (AudioEngine*)u;
    self->dmaSentFrames += e->size / 4;
    self->dmaLastSentUs = esp_timer_get_time();
    return false;
  }
  int64_t outputLatencyFrames() {
    uint32_t fed = framesFed.load();
    uint32_t sent = dmaSentFrames - dmaSentAdj;
    int32_t inDma = (int32_t)(fed - sent);
    // V7.0.2: in standby the DMA keeps counting its own zeros; after 13.5 h without playing the 32-bit subtraction wraps
    // around and came out POSITIVE and huge (as a zone slave the Link then dropped all the audio: silent zone).
    // The DMA only holds 16 x 256 = 4096 frames: more than 8192 is impossible -> readjusted just like a gap.
    if (inDma < 0 || inDma > 8192) { dmaSentAdj += 0u - (uint32_t)inDma; inDma = 0; }   // there was a gap: the DMA played its own zeros
    int64_t into = (esp_timer_get_time() - dmaLastSentUs) * 44100 / 1000000;
    if (into < 0) into = 0; if (into > 512) into = 512;
    int64_t dma = inDma - into; if (dma < 0) dma = 0;
    return (int64_t)(pcmQueue.available() / 4) + feederHoldFrames + dma;
  }

  void begin() {
    if (!i2sMutex) i2sMutex = xSemaphoreCreateMutex();
    // V7.0.4: 16 s (2.8 MB) to ride out slow CDN requests; 8 s if it does not fit.
    bool ok = pcmQueue.init(RING_SOLO) || pcmQueue.init(RING_ZONA);
    if (ok) {
      Serial.printf("[AUDIO PSRAM] ✅ 529 KB anti-dropout PCM buffer allocated in PSRAM (%u KB free)\n",
                    (unsigned)(pcmQueue.size() / 1024), ESP.getFreePsram() / 1024);
    }

    // I2S feeder task on Core 0 with an 8 KB stack and soft priority 4
    if (i2sFeederTaskHandle == NULL) {
      xTaskCreatePinnedToCore(
        i2sFeederTaskEntry,
        "I2SFeeder",
        8192,
        this,
        4,
        &i2sFeederTaskHandle,
        0
      );
    }
  }

  void clearRingBuffer() {
    prebuffering = true; prebufSinceMs = millis(); prebufStart = true;   // V5.5.50
    pcmQueue.reset();
  }

  void setVolume(int vol0to100) {
    saveVolumeToNVS(vol0to100);
    if (audioLib) {
      audioLib->setVolume(stlink.muted ? 0 : stlink.volume);
    }
    Serial.printf("[AUDIO] 🔊 Volume set to %d%%\n", stlink.volume);
  }

  void playBoseChime() {
    Serial.println("[AUDIO] 🔔 Playing Bose confirmation BEEP / chime on the PCM5102A...");

    const int sr = 44100;
    const int tones[2] = { 880, 1318 };
    const int durMs[2] = { 80, 120 };
    float gain = (stlink.volume / 100.0f) * 0.60f;
    if (gain < 0.35f) gain = 0.35f;

    // 1. If CSpot has the I2S channel open, write directly to the PCM5102A DAC
    if (i2sMutex && xSemaphoreTake(i2sMutex, pdMS_TO_TICKS(100)) == pdTRUE) {
      if (cspotTxHandle != nullptr) {
        int16_t samplePair[2];
        size_t bytesWritten = 0;
        for (int t = 0; t < 2; t++) {
          int totalSamples = (sr * durMs[t]) / 1000;
          for (int n = 0; n < totalSamples; n++) {
            float env = 1.0f;
            if (n < 150) env = (float)n / 150.0f;
            else if (n > totalSamples - 350) env = (float)(totalSamples - n) / 350.0f;

            int16_t val = (int16_t)(sinf(2.0f * M_PI * tones[t] * n / sr) * 32767.0f * gain * env);
            samplePair[0] = val;
            samplePair[1] = val;
            i2s_channel_write(cspotTxHandle, samplePair, sizeof(samplePair), &bytesWritten, 100);
          }
          delay(35);
        }
        xSemaphoreGive(i2sMutex);
        return;
      }
      xSemaphoreGive(i2sMutex);
    }

    // 2. If no I2S channel is open, free resources and open a temporary channel
    if (audioLib) releaseAudioLib();
    releaseCspotI2S();

    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    chan_cfg.auto_clear = true;
    i2s_chan_handle_t tx_handle = NULL;
    
    if (i2s_new_channel(&chan_cfg, &tx_handle, NULL) == ESP_OK) {
      i2s_std_config_t std_cfg = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(44100),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
          .mclk = I2S_GPIO_UNUSED,
          .bclk = (gpio_num_t)I2S_BCLK_PIN,
          .ws   = (gpio_num_t)I2S_LRC_PIN,
          .dout = (gpio_num_t)I2S_DOUT_PIN,
          .din  = I2S_GPIO_UNUSED,
          .invert_flags = { .mclk_inv = false, .bclk_inv = false, .ws_inv = false },
        },
      };

      if (i2s_channel_init_std_mode(tx_handle, &std_cfg) == ESP_OK) {
        i2s_channel_enable(tx_handle);

        int16_t samplePair[2];
        size_t bytesWritten = 0;

        for (int t = 0; t < 2; t++) {
          int totalSamples = (sr * durMs[t]) / 1000;
          for (int n = 0; n < totalSamples; n++) {
            float env = 1.0f;
            if (n < 150) env = (float)n / 150.0f;
            else if (n > totalSamples - 350) env = (float)(totalSamples - n) / 350.0f;

            int16_t val = (int16_t)(sinf(2.0f * M_PI * tones[t] * n / sr) * 32767.0f * gain * env);
            samplePair[0] = val;
            samplePair[1] = val;
            i2s_channel_write(tx_handle, samplePair, sizeof(samplePair), &bytesWritten, 100);
          }
          delay(35);
        }

        delay(150);
        i2s_channel_disable(tx_handle);
      }
      i2s_del_channel(tx_handle);
    }
  }

  // V5.0.8: plays a 16-bit 44.1 kHz stereo PCM (Bose's ORIGINAL chime, chime_bose.h) over whatever
  // is playing: with Spotify it is written to cspot's I2S channel (music stops ~0.2 s); with radio the
  // radio engine is released, the chime plays and the same station is reconnected.
  // Our own beep (two tones) is generated once in PSRAM; played with playPcmChime (does not cut the radio).
  int16_t* beepPcm = nullptr;
  uint32_t beepFrames = 0;
  void playBeep(float scale = 1.0f) {   // V5.3.4: scale < 1 for the power-up beep
    if (!beepPcm) {
      const int sr = 44100, tones[2] = {880, 1318}, durMs[2] = {80, 120}, gapMs = 35;
      uint32_t total = 0;
      for (int t = 0; t < 2; t++) total += (sr * durMs[t]) / 1000 + (sr * gapMs) / 1000;
      beepPcm = (int16_t*)heap_caps_malloc(total * 4, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
      if (!beepPcm) return;
      uint32_t k = 0;
      for (int t = 0; t < 2; t++) {
        int n = (sr * durMs[t]) / 1000;
        for (int i = 0; i < n; i++) {
          float env = (i < 150) ? i / 150.0f : (i > n - 350) ? (n - i) / 350.0f : 1.0f;
          int16_t v = (int16_t)(sinf(2.0f * M_PI * tones[t] * i / sr) * 32767.0f * env);
          beepPcm[k * 2] = v; beepPcm[k * 2 + 1] = v; k++;
        }
        int g = (sr * gapMs) / 1000;
        for (int i = 0; i < g; i++) { beepPcm[k * 2] = 0; beepPcm[k * 2 + 1] = 0; k++; }
      }
      beepFrames = k;
    }
    // Gain of the V4 beep (vol*0.6, minimum 0.35) at HALF: it no longer stands out at low volume
    float g = (stlink.volume / 100.0f) * 0.60f;
    if (g < 0.35f) g = 0.35f;
    playPcmChime(beepPcm, beepFrames, g * 0.5f * scale);
  }

  // Power-up sound (button-42.wav), with the same gain as the beep
  void playBootSound() {
    float g = (stlink.volume / 100.0f) * 0.60f;
    if (g < 0.35f) g = 0.35f;
    playPcmChime(BOOT_SOUND_PCM, BOOT_SOUND_FRAMES, g * 0.5f);
  }

  void playPcmChime(const int16_t* pcm, uint32_t frames, float gainOverride = -1.0f) {
    float gain = (gainOverride >= 0.0f) ? gainOverride : (float)max(stlink.volume, 25) / 100.0f;
    auto writeTo = [&](i2s_chan_handle_t h) {
      int16_t buf[512];
      size_t w = 0;
      for (uint32_t i = 0; i < frames; ) {
        uint32_t n = min<uint32_t>(256, frames - i);
        for (uint32_t k = 0; k < n * 2; k++) buf[k] = (int16_t)(pgm_read_word(&pcm[i * 2 + k]) * gain);
        i2s_channel_write(h, buf, n * 4, &w, 200);
        i += n;
      }
    };
    if (i2sMutex && xSemaphoreTake(i2sMutex, pdMS_TO_TICKS(150)) == pdTRUE) {
      if (cspotTxHandle != nullptr) { writeTo(cspotTxHandle); xSemaphoreGive(i2sMutex); return; }
      xSemaphoreGive(i2sMutex);
    }
    String resumeUrl = (audioLib && stlink.streamUrl.length()) ? stlink.streamUrl : "";
    String resumeTitle = stlink.stationName, resumeSrc = stlink.source;
    if (audioLib) releaseAudioLib();
    i2s_chan_config_t cc = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    cc.auto_clear = true;
    i2s_chan_handle_t tx = NULL;
    if (i2s_new_channel(&cc, &tx, NULL) == ESP_OK) {
      i2s_std_config_t sc = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(44100),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = { .mclk = I2S_GPIO_UNUSED, .bclk = (gpio_num_t)I2S_BCLK_PIN, .ws = (gpio_num_t)I2S_LRC_PIN,
                      .dout = (gpio_num_t)I2S_DOUT_PIN, .din = I2S_GPIO_UNUSED,
                      .invert_flags = { .mclk_inv = false, .bclk_inv = false, .ws_inv = false } },
      };
      if (i2s_channel_init_std_mode(tx, &sc) == ESP_OK) {
        i2s_channel_enable(tx);
        writeTo(tx);
        int16_t z[256] = {0}; size_t w = 0;
        for (int r = 0; r < 8; r++) i2s_channel_write(tx, z, sizeof(z), &w, 50); // silence tail
        i2s_channel_disable(tx);
      }
      i2s_del_channel(tx);
    }
    if (resumeUrl.length()) {
      String keepUrl = resumeUrl; // startHttpStream clears streamUrl
      startHttpStream(keepUrl, resumeTitle, resumeSrc);
    }
  }

  void cleanWipe(const String& newSource = "STANDBY") {
    // 1. Stop and fully release the web radio library (frees 1.3 MB of PSRAM)
    releaseAudioLib();

    // 2. Clear the PCM ring buffer and reset the prebuffering state
    clearRingBuffer();

    // 3. If we switch to a source other than Spotify, release CSpot's I2S channel
    if (newSource != "SPOTIFY") {
      releaseCspotI2S();
    }

    // 4. Clear all global state variables and URLs in memory
    stlink.source = newSource;
    stlink.playStatus = (newSource == "STANDBY") ? "STOP_STATE" : "BUFFERING_STATE";
    stlink.streamUrl = "";
    stlink.stationName = (newSource == "SPOTIFY") ? "Spotify" : "";
    stlink.track = (newSource == "SPOTIFY") ? "Spotify Connect" : "";
    stlink.artist = "";
    stlink.album = "";
    stlink.artUrl = "";
    stlink.trackId = "";
    stlink.durationSec = 0;
    stlink.positionSec = 0;
    stlink.posUpdatedMs = millis();

    Serial.printf("[AUDIO] 🧹 Memory and buffers 100%% purged. Source: %s (free PSRAM: %u KB)\n",
                  newSource.c_str(), ESP.getFreePsram() / 1024);
  }

  // V5: 'src' = reported Bose source (LOCAL_INTERNET_RADIO, INTERNET_RADIO, UPNP, NOTIFICATION).
  // The /preset/N.mp3 tricks are gone (S_TOUCH_PRO only uses native presets).
  void startHttpStream(const String& url, const String& title, const String& src = "LOCAL_INTERNET_RADIO") {
    if (url.length() == 0) return;
    // V5.4: if we are master of a zone with our own radio, the zone engine changes the station
    extern bool zoneMasterTakeUrl(const String& url, const String& title, const String& src);
    if (zoneMasterTakeUrl(url, title, src)) return;
    Serial.printf("[AUDIO] 📻 HTTP stream (%s) on PCM5102A: '%s' -> %s\n", src.c_str(), title.c_str(), url.c_str());

    // Purge every trace of Spotify and the buffers before connecting the radio
    cleanWipe(src);
    streamEnded = false;

    stlink.source = src;
    stlink.playStatus = "BUFFERING_STATE";
    stlink.streamUrl = url;
    stlink.stationName = title;
    stlink.track = "";
    stlink.artist = "";
    stlink.album = "";
    stlink.durationSec = 0;
    stlink.positionSec = 0;

    claimAudioLib();
    if (audioLibMutex && xSemaphoreTake(audioLibMutex, pdMS_TO_TICKS(500)) == pdTRUE) {
      if (audioLib) {
        audioLib->stopSong();
        audioLib->connecttohost(url.c_str());
      }
      xSemaphoreGive(audioLibMutex);
    }
  }

  void claimCspotI2S() {
    releaseAudioLib();
    if (!i2sMutex) i2sMutex = xSemaphoreCreateMutex();
    if (xSemaphoreTake(i2sMutex, pdMS_TO_TICKS(300)) == pdTRUE) {
      if (!cspotTxHandle) {
        clearRingBuffer();
        // V7.0.6: the I2S interrupt stays on the core that CREATES the channel, and the caller here is almost always the
        // cspot decoder (core 1, shared with Spotify, web and API). It is created from a short task on core 0;
        // the caller waits holding the mutex.
        struct Mk { AudioEngine* self; SemaphoreHandle_t done; } mk{this, xSemaphoreCreateBinary()};
        bool started = mk.done && xTaskCreatePinnedToCore([](void* p) {
          Mk* m = (Mk*)p; m->self->createCspotChannel(); xSemaphoreGive(m->done); vTaskDelete(NULL);
        }, "i2sMk", 4096, &mk, 10, NULL, 0) == pdPASS;
        if (started) xSemaphoreTake(mk.done, portMAX_DELAY); else createCspotChannel();
        if (mk.done) vSemaphoreDelete(mk.done);
      }
      xSemaphoreGive(i2sMutex);
    }
  }

  void createCspotChannel() {   // V7.0.6: taken out of claimCspotI2S (called with i2sMutex held)

        i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
        chan_cfg.auto_clear = true;
        chan_cfg.dma_desc_num = 16;
        chan_cfg.dma_frame_num = 512; // 16 x 512 stereo frames = 32 KB anti-dropout DMA buffer
        if (i2s_new_channel(&chan_cfg, &cspotTxHandle, NULL) == ESP_OK) {
          i2s_std_config_t std_cfg = {
            .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(44100),
            .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO),
            .gpio_cfg = {
              .mclk = I2S_GPIO_UNUSED,
              .bclk = (gpio_num_t)I2S_BCLK_PIN,
              .ws   = (gpio_num_t)I2S_LRC_PIN,
              .dout = (gpio_num_t)I2S_DOUT_PIN,
              .din  = I2S_GPIO_UNUSED,
              .invert_flags = { .mclk_inv = false, .bclk_inv = false, .ws_inv = false },
            },
          };
          i2s_channel_init_std_mode(cspotTxHandle, &std_cfg);
          { i2s_event_callbacks_t cbs = {}; cbs.on_sent = onI2sSent; cbs.on_send_q_ovf = onI2sEmpty; i2s_channel_register_event_callback(cspotTxHandle, &cbs, this); }
          dmaSentFrames = 0; dmaSentAdj = 0; framesFed = 0; dmaLastSentUs = esp_timer_get_time();
          i2s_channel_enable(cspotTxHandle);
          extern void sysLog(const String& tag, const String& msg);
          sysLog("AUDIO", "I2S channel created on core " + String(xPortGetCoreID()));
    }
  }

  void releaseCspotI2S() {
    if (!i2sMutex) i2sMutex = xSemaphoreCreateMutex();
    if (xSemaphoreTake(i2sMutex, pdMS_TO_TICKS(200)) == pdTRUE) {
      if (cspotTxHandle) {
        clearRingBuffer();
        i2s_channel_disable(cspotTxHandle);
        i2s_del_channel(cspotTxHandle);
        cspotTxHandle = nullptr;
        Serial.println("[AUDIO I2S] ⚪ I2S channel released by CSpot.");
      }
      xSemaphoreGive(i2sMutex);
    }
  }

  void writePcmFrames(const int16_t* pcmStereo, size_t frameCount, bool fromCspot = false) {
    bool okSrc = (stlink.source == "SPOTIFY" || stlink.zoneMasterAudio);   // V5.4: zone master with its own radio
    if (!okSrc) return; // If we are not on Spotify, discard immediately
    if (!cspotTxHandle) {
      if (radioWantsI2S) return;   // V5.5.44: the radio is taking I2S; we do not take it away
      claimCspotI2S();
    }
    if (!cspotTxHandle) return;

    size_t bytes = frameCount * 4; // 16-bit stereo = 4 bytes per frame
    if (bytes == 0) return;

    // If the PSRAM buffer is full (3.0 s of audio stored), wait for the DAC to free some space
    int waitCount = 0;
    // V5.5.50: fill limit. 8 s only for Spotify alone (cspot); zone master and slave keep the previous 3 s
    // (same behavior: if it does not fit after 500 ms, it is discarded as when the 3 s ring was full).
    extern bool zoneMasterSpotActive();
    // V7.0.4: Spotify alone fills the whole reserve (16 s, or 8 s if it has been a zone master). Slaves stay at 3 s.
    const size_t cap = fromCspot ? pcmQueue.size() : zoneMasterSpotActive() ? RING_ZONA : (size_t)529200;
    while ((stlink.source == "SPOTIFY" || stlink.zoneMasterAudio) &&
           (pcmQueue.space() < bytes || pcmQueue.available() + bytes > cap) && waitCount < 100) {
      vTaskDelay(pdMS_TO_TICKS(5));
      waitCount++;
    }

    if (pcmQueue.available() + bytes > cap) return;   // V5.5.50: same as with the old full ring
    if (stlink.source == "SPOTIFY" || stlink.zoneMasterAudio) {
      pcmQueue.write((const uint8_t*)pcmStereo, bytes);
    }
  }

  void stopPlayback(bool goStandby = false) {
    cleanWipe(goStandby ? "STANDBY" : stlink.source);
  }

  void togglePlayPause() {
    if (stlink.source == "STANDBY") {
      stlink.source = "AUX";
      stlink.playStatus = "PLAY_STATE";
      stlink.stationName = "AUX Input";
      stlink.track = "Line-In Stereo";
      return;
    }
    if (stlink.playStatus == "PLAY_STATE") {
      stlink.playStatus = "PAUSE_STATE";
      if (audioLib) audioLib->pauseResume();
    } else {
      stlink.playStatus = "PLAY_STATE";
      if (audioLib) audioLib->pauseResume();
    }
  }

  void loop() {
    flushPendingVolumeToNVS();
    if (audioLib && stlink.source != "SPOTIFY" && stlink.source != "STANDBY" && audioLibMutex &&
        xSemaphoreTake(audioLibMutex, pdMS_TO_TICKS(10)) == pdTRUE) {
      if (audioLib) {
        audioLib->loop();
        if (audioLib->isRunning()) {
          if (stlink.playStatus != "PLAY_STATE") stlink.playStatus = "PLAY_STATE";
        }
      }
      xSemaphoreGive(audioLibMutex);
    }

    if (stlink.source == "SPOTIFY" && stlink.playStatus == "PLAY_STATE" && stlink.durationSec > 0) {
      unsigned long now = millis();
      if (now - stlink.posUpdatedMs >= 1000) {
        stlink.posUpdatedMs = now;
        if (stlink.positionSec < stlink.durationSec) {
          stlink.positionSec++;
        }
      }
    }
  }
};

extern AudioEngine audioEngine;

#endif // AUDIO_ENGINE_H
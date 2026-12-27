#include "bell_arduino_config.h"
#include "TrackPlayer.h"

#include <mutex>        // for mutex, scoped_lock
#include <string>       // for string
#include <type_traits>  // for remove_extent_t
#include <vector>       // for vector, vector<>::value_type

#include "BellLogger.h"        // for AbstractLogger
#include "BellUtils.h"         // for BELL_SLEEP_MS
#include "Logger.h"            // for CSPOT_LOG
#include "Packet.h"            // for cspot
#include "TrackQueue.h"        // for CDNTrackStream, CDNTrackStream::TrackInfo
#include "WrappedSemaphore.h"  // for WrappedSemaphore

#ifdef BELL_VORBIS_FLOAT
#define VORBIS_SEEK(file, position) \
  (ov_time_seek_page(file, (double)position / 1000))
#define VORBIS_READ(file, buffer, bufferSize, section) \
  (ov_read(file, buffer, bufferSize, 0, 2, 1, section))
#else
#define VORBIS_SEEK(file, position) (ov_time_seek_page(file, position))
#define VORBIS_READ(file, buffer, bufferSize, section) \
  (ov_read(file, buffer, bufferSize, section))
#endif

namespace cspot {
struct Context;
struct TrackReference;
}  // namespace cspot

using namespace cspot;

// STLINK mod 8: zone master hooks with Spotify (see _vorbisRead)
#include "esp_heap_caps.h"
#include "esp_timer.h"
extern "C" {
void (*stlinkOggTap)(const uint8_t* data, size_t n, size_t fileOffset) = nullptr;
volatile int64_t stlinkPcmPos = 0;      // sample (44.1 kHz) at the END of the last decoded block
volatile uint32_t stlinkTrackGen = 0;   // changes with each opened track
volatile bool stlinkWantHeaders = false; // ask the tap to re-read the start of the file (Vorbis headers)
void (*stlinkCspotLog)(const char* what, long code) = nullptr;   // STLINK mod 9: cspot errors to the Link's log
uint32_t (*stlinkRingAheadMs)() = nullptr;   // STLINK mod 22: ms of audio in the Link's reserve (not yet heard)
}

static size_t vorbisReadCb(void* ptr, size_t size, size_t nmemb,
                           TrackPlayer* self) {
  return self->_vorbisRead(ptr, size, nmemb);
}

static int vorbisCloseCb(TrackPlayer* self) {
  return self->_vorbisClose();
}

static int vorbisSeekCb(TrackPlayer* self, int64_t offset, int whence) {

  return self->_vorbisSeek(offset, whence);
}

static long vorbisTellCb(TrackPlayer* self) {
  return self->_vorbisTell();
}

TrackPlayer::TrackPlayer(std::shared_ptr<cspot::Context> ctx,
                         std::shared_ptr<cspot::TrackQueue> trackQueue,
                         EOFCallback eof, TrackLoadedCallback trackLoaded)
    : bell::Task("cspot_player", 48 * 1024, 5, 1) {
  this->ctx = ctx;
  this->eofCallback = eof;
  this->trackLoaded = trackLoaded;
  this->trackQueue = trackQueue;
  this->playbackSemaphore = std::make_unique<bell::WrappedSemaphore>(5);

  // Initialize vorbis callbacks
  vorbisFile = {};
  vorbisCallbacks = {
      (decltype(ov_callbacks::read_func))&vorbisReadCb,
      (decltype(ov_callbacks::seek_func))&vorbisSeekCb,
      (decltype(ov_callbacks::close_func))&vorbisCloseCb,
      (decltype(ov_callbacks::tell_func))&vorbisTellCb,
  };
}

TrackPlayer::~TrackPlayer() {
  isRunning = false;
  resetState();
  std::scoped_lock lock(runningMutex);
}

void TrackPlayer::start() {
  if (!isRunning) {
    isRunning = true;
    startTask();
  }
}

void TrackPlayer::stop() {
  isRunning = false;
  resetState();
  std::scoped_lock lock(runningMutex);
}

void TrackPlayer::resetState(bool paused) {
  // Mark for reset
  this->pendingReset = true;
  this->currentSongPlaying = false;
  this->startPaused = paused;

  std::scoped_lock lock(dataOutMutex);

  CSPOT_LOG(info, "Resetting state");
}

void TrackPlayer::seekMs(size_t ms) {
  if (inFuture) {
    // We're in the middle of the next track, so we need to reset the player in order to seek
    resetState();
  }

  CSPOT_LOG(info, "Seeking...");
  this->pendingSeekPositionMs = ms;
}

void TrackPlayer::runTask() {
  std::scoped_lock lock(runningMutex);

  std::shared_ptr<QueuedTrack> track, newTrack = nullptr;

  int trackOffset = 0;
  bool eof = false;
  bool endOfQueueReached = false;

  while (isRunning) {
    // Ensure we even have any tracks to play
    if (!this->trackQueue->hasTracks() ||
        (!pendingReset && endOfQueueReached && trackQueue->isFinished())) {
      this->trackQueue->playableSemaphore->twait(300);
      continue;
    }

    // Last track was interrupted, reset to default
    if (pendingReset) {
      track = nullptr;
      pendingReset = false;
      inFuture = false;
    }

    endOfQueueReached = false;

    // Wait 800ms. If next reset is requested in meantime, restart the queue.
    // Gets rid of excess actions during rapid queueing
    BELL_SLEEP_MS(50);

    if (pendingReset) {
      continue;
    }

    newTrack = trackQueue->consumeTrack(track, trackOffset);

    if (newTrack == nullptr) {
      if (trackOffset == -1) {
        // Reset required
        track = nullptr;
      }

      BELL_SLEEP_MS(100);
      continue;
    }

    track = newTrack;

    inFuture = trackOffset > 0;

    if (track->state != QueuedTrack::State::READY) {
      track->loadedSemaphore->twait(5000);

      if (track->state != QueuedTrack::State::READY) {
        CSPOT_LOG(error, "Track failed to load, skipping it");
        // STLINK mod 23 (diagnostics): which step the track got stuck at (0 QUEUED 1 PENDING_META 2 KEY_REQUIRED
        // 3 PENDING_KEY 4 CDN_REQUIRED 5 READY 6 FAILED) and the memory at that moment.
        if (stlinkCspotLog) {
          stlinkCspotLog("DIAG track did not load in 5 s: step (0 queue 1 meta 2/3 key 4 CDN 6 failed)", (long)track->state);
#ifdef ESP_PLATFORM
          stlinkCspotLog("DIAG track did not load: free SRAM KB", (long)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024));
          stlinkCspotLog("DIAG track did not load: SRAM block KB", (long)(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL) / 1024));
          stlinkCspotLog("DIAG track did not load: free PSRAM KB", (long)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024));
#endif
        }
        this->eofCallback();
        continue;
      }
    }

    CSPOT_LOG(info, "Got track ID=%s", track->identifier.c_str());

    currentSongPlaying = true;
    // STLINK mod 27 (V7.0.5): position asked by the LOAD, taken BEFORE reporting the track as loaded. That report makes another
    // thread call notifyAudioReachedPlayback, which sets requestedPosition = 0; if it beat the SEEK (opening the Ogg takes
    // ~1 s on a slow connection) a transferred track started from the beginning.
    const uint32_t loadPosition = track->requestedPosition;

    {
      std::scoped_lock lock(playbackMutex);

      currentTrackStream = track->getAudioFile();

      // Open the stream (STLINK mod 7: an expired URL or a dropout must not crash the ESP32)
      try {
        currentTrackStream->openStream();
      } catch (const std::exception& e) {
        CSPOT_LOG(error, "openStream failed: %s", e.what());
        if (stlinkCspotLog) stlinkCspotLog("openStream failed (CDN)", 0);
        currentTrackStream = nullptr;
        track = nullptr;
        this->eofCallback();
        continue;
      } catch (...) {
        CSPOT_LOG(error, "openStream failed with unknown exception");
        currentTrackStream = nullptr;
        track = nullptr;
        this->eofCallback();
        continue;
      }

      if (pendingReset || !currentSongPlaying) {
        continue;
      }

      if (trackOffset == 0 && pendingSeekPositionMs == 0) {
        this->trackLoaded(track, startPaused);
        startPaused = false;
      }

      stlinkTrackGen = stlinkTrackGen + 1;   // STLINK mod 8: new track
      int32_t r =
          ov_open_callbacks(this, &vorbisFile, NULL, 0, vorbisCallbacks);
      if (r != 0) {  // STLINK mod 7
        CSPOT_LOG(error, "ov_open_callbacks failed %d", r);
        ov_clear(&vorbisFile);
        currentTrackStream = nullptr;
        track->loading = false;
        track = nullptr;
        this->eofCallback();
        continue;
      }

      if (pendingSeekPositionMs > 0) {
        track->requestedPosition = pendingSeekPositionMs;
      }

      const uint32_t startPosition = track->requestedPosition > 0 ? track->requestedPosition : loadPosition;   // STLINK mod 27
      if (startPosition > 0) {
        // STLINK mod 25: fast seek (bounded 16 KB ranges on the keep-alive connection while seeking)
        struct SeekGuard { CDNAudioFile* f; ~SeekGuard() { if (f) f->setSeeking(false); } } sg{currentTrackStream.get()};
        currentTrackStream->setSeeking(true);
        int64_t sT0 = esp_timer_get_time();
        VORBIS_SEEK(&vorbisFile, startPosition);
        if (stlinkCspotLog) stlinkCspotLog("initial SEEK done (ms)", (long)((esp_timer_get_time() - sT0) / 1000));
        if (stlinkOggTap) stlinkOggTap(nullptr, 0, 0);   // STLINK mod 8: jump allowed
      }

      eof = false;
      int softErrors = 0;   // STLINK mod 9
      int readRetries = 0;  // STLINK mod 10
      track->loading = true;

      CSPOT_LOG(info, "Playing");

      while (!eof && currentSongPlaying) {
        // Execute seek if needed
        if (pendingSeekPositionMs > 0) {
          uint32_t seekPosition = pendingSeekPositionMs;

          // Reset the pending seek position
          pendingSeekPositionMs = 0;

          // Seek to the new position (STLINK mod 25: bounded 16 KB ranges on the keep-alive connection)
          {
            struct SeekGuard { CDNAudioFile* f; ~SeekGuard() { if (f) f->setSeeking(false); } } sg{currentTrackStream.get()};
            currentTrackStream->setSeeking(true);
            int64_t sT0 = esp_timer_get_time();
            VORBIS_SEEK(&vorbisFile, seekPosition);
            if (stlinkCspotLog) stlinkCspotLog("SEEK done (ms)", (long)((esp_timer_get_time() - sT0) / 1000));
          }
          if (stlinkOggTap) stlinkOggTap(nullptr, 0, 0);   // STLINK mod 8: jump allowed
        }

        // STLINK mod 8: the zone master asks for the headers of the track already playing: re-read the start and go back
        if (stlinkWantHeaders) {
          stlinkWantHeaders = false;
          static uint8_t* hb = nullptr;   // in PSRAM: internal SRAM is not enough with Spotify
          if (!hb) hb = (uint8_t*)heap_caps_malloc(4096, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
          if (stlinkOggTap && currentTrackStream && hb) {
            size_t pos = currentTrackStream->getPosition();
            currentTrackStream->seek(0);
            for (size_t got = 0; got < 24576;) {
              size_t off = currentTrackStream->getPosition();
              size_t r = currentTrackStream->readBytes(hb, 4096);
              if (r == 0) break;
              stlinkOggTap(hb, r, off); got += r;
            }
            currentTrackStream->seek(pos);
            stlinkOggTap(nullptr, 0, 0);
          }
        }

        long ret = 0;
        try {  // STLINK mod 7
          ret = VORBIS_READ(&vorbisFile, (char*)&pcmBuffer[0],
                            pcmBuffer.size(), &currentSection);
          if (ret > 0) stlinkPcmPos = ov_pcm_tell(&vorbisFile);   // STLINK mod 8
        } catch (...) {
          CSPOT_LOG(error, "VORBIS_READ exception");
          ret = -1;
          // STLINK mod 10: a CDN read that fails (momentary lack of SRAM or a dropout) is retried before
          // skipping the track (with zone master + back through radio it skipped one track after another)
          if (++readRetries <= 5) {
            if (stlinkCspotLog) stlinkCspotLog("lectura fallida: reintento", readRetries);
            BELL_SLEEP_MS(400 * readRetries);
            continue;
          }
        }
        if (ret > 0) readRetries = 0;

        if (ret == 0) {
          CSPOT_LOG(info, "EOF");
          if (stlinkCspotLog) stlinkCspotLog("end of file (EOF) at sample", (long)(stlinkPcmPos));
          // and done :)
          eof = true;
        } else if (ret < 0 && (ret == OV_HOLE || ret == OV_EBADLINK) && ++softErrors < 50) {
          // STLINK mod 9: gap/jump in the data = recoverable (tremor continues on the next page); before it was
          // treated as fatal and the track moved to the next one by itself
          if (stlinkCspotLog) stlinkCspotLog("gap in the Vorbis stream (continuing)", ret);
        } else if (ret < 0) {
          CSPOT_LOG(error, "An error has occured in the stream %d", ret);
          if (stlinkCspotLog) stlinkCspotLog("read error: moving to the next track", ret);
          currentSongPlaying = false;
          eof = true;  // STLINK mod 7: recover the thread and move to the next one
        } else {
          if (this->dataCallback != nullptr) {
            auto toWrite = ret;

            while (!eof && currentSongPlaying && !pendingReset && toWrite > 0) {
              int written = 0;
              {
                std::scoped_lock dataOutLock(dataOutMutex);
                // If reset happened during playback, return
                if (!currentSongPlaying || pendingReset)
                  break;

                written = dataCallback(pcmBuffer.data() + (ret - toWrite),
                                       toWrite, track->identifier);
              }
              if (written == 0) {
                BELL_SLEEP_MS(50);
              }
              toWrite -= written;
            }
          }
        }
      }
      ov_clear(&vorbisFile);

      CSPOT_LOG(info, "Playing done");

      // always move back to LOADING (ensure proper seeking after last track has been loaded)
      currentTrackStream = nullptr;
      track->loading = false;
    }

    if (eof) {
      track = nullptr;  // STLINK mod 7: the next track becomes the head (offset 0)
      if (trackQueue->isFinished()) {
        endOfQueueReached = true;
      }

      this->eofCallback();
    }
  }
}

// STLINK mod 8 (zone master with Spotify): hooks to copy the Ogg as it comes from the CDN and know which sample
// of the track is coming out in each PCM block. Defined/used by STLink (zone_master.h); nullptr = no effect.
size_t TrackPlayer::_vorbisRead(void* ptr, size_t size, size_t nmemb) {
  if (this->currentTrackStream == nullptr) {
    return 0;
  }
  size_t off = this->currentTrackStream->getPosition();
  size_t r = this->currentTrackStream->readBytes((uint8_t*)ptr, nmemb * size);
  if (stlinkOggTap && r) stlinkOggTap((const uint8_t*)ptr, r, off);
  return r;
}

size_t TrackPlayer::_vorbisClose() {
  return 0;
}

int TrackPlayer::_vorbisSeek(int64_t offset, int whence) {
  if (this->currentTrackStream == nullptr) {
    return 0;
  }
  switch (whence) {
    case 0:
      this->currentTrackStream->seek(offset);  // Spotify header offset
      break;
    case 1:
      this->currentTrackStream->seek(this->currentTrackStream->getPosition() +
                                     offset);
      break;
    case 2:
      this->currentTrackStream->seek(this->currentTrackStream->getSize() +
                                     offset);
      break;
  }

  return 0;
}

long TrackPlayer::_vorbisTell() {
  if (this->currentTrackStream == nullptr) {
    return 0;
  }
  return this->currentTrackStream->getPosition();
}

void TrackPlayer::setDataCallback(DataCallback callback) {
  this->dataCallback = callback;
}

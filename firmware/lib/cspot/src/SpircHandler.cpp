#include "bell_arduino_config.h"
#include "SpircHandler.h"

#include <cstdint>      // for uint8_t
#include <memory>       // for shared_ptr, make_unique, unique_ptr
#include <type_traits>  // for remove_extent_t
#include <utility>      // for move

#include "BellLogger.h"      // for AbstractLogger
#include "BellUtils.h"       // STLINK mod 24: BELL_SLEEP_MS
#include "CSpotContext.h"    // for Context::ConfigState, Context (ptr only)
#include "Logger.h"          // for CSPOT_LOG
#include "MercurySession.h"  // for MercurySession, MercurySession::Response
#include "NanoPBHelper.h"    // for pbDecode
#include "Packet.h"          // for cspot
#include "PlaybackState.h"   // for PlaybackState, PlaybackState::State
#include "TrackPlayer.h"     // for TrackPlayer
#include "TrackQueue.h"
#include "TrackReference.h"     // for TrackReference
#include "Utils.h"              // for stringHexToBytes
#include "pb_decode.h"          // for pb_release
#include "protobuf/spirc.pb.h"  // for Frame, State, Frame_fields, MessageTy...

using namespace cspot;

extern void (*stlinkCspotLog)(const char* what, long code);   // STLINK mod 21 (defined in TrackPlayer.cpp)
extern uint32_t (*stlinkRingAheadMs)();   // STLINK mod 22
// STLINK mod 12: counts the Spirc LOADs that arrive; the Link uses it to know whether Spotify really sent it
// the preset (after ~85 min the Mercury subscription stopped receiving them even though the Web API answered 204).
volatile uint32_t stlinkLoadFrames = 0;

SpircHandler::SpircHandler(std::shared_ptr<cspot::Context> ctx) {
  this->playbackState = std::make_shared<PlaybackState>(ctx);
  this->trackQueue = std::make_shared<cspot::TrackQueue>(ctx, playbackState);

  auto EOFCallback = [this]() {
    // STLINK mod 24: if the autoplay for the last track has not answered yet, wait for it up to 8 s (the Link's PCM
    // reserve keeps playing that long) before treating the list as finished
    for (int i = 0; i < 80 && trackQueue->isFinished() && trackQueue->autoplayInFlight(); i++) BELL_SLEEP_MS(100);
    if (trackQueue->isFinished()) {
      sendEvent(EventType::DEPLETED);
    } else {
      notifyAudioReachedPlayback();  // STLINK mod 4: move to the next one when finished
    }
  };

  auto trackLoadedCallback = [this](std::shared_ptr<QueuedTrack> track,
                                    bool paused = false) {
    playbackState->setPlaybackState(paused ? PlaybackState::State::Paused
                                           : PlaybackState::State::Playing);
    playbackState->updatePositionMs(track->requestedPosition);
    // STLINK mod 22: the track is DECODED ~8 s before it is heard (the Link's PCM reserve). The position
    // reported to Spotify must count from when it PLAYS: otherwise, on a transfer the other speaker started ~7 s ahead
    // (heard 45 s, reported 52). The measurement time is shifted by what is still left to play in the reserve.
    if (stlinkRingAheadMs) {
      uint32_t ahead = stlinkRingAheadMs();
      if (ahead > 0 && ahead < 60000)  // V7.0.4: the reserve is 16 s now (the limit was 15000)
        playbackState->innerFrame.state.position_measured_at += ahead;
    }

    this->notify();

    // Send playback start event, pause/unpause per request
    sendEvent(EventType::PLAYBACK_START, (int)track->requestedPosition);
    sendEvent(EventType::PLAY_PAUSE, paused);
    // STLINK: with MAX_TRACKS_PRELOAD=1 the TRACK_INFO of a track change could come out empty; here the track
    // is already READY with its full trackInfo.
    sendEvent(EventType::TRACK_INFO, track->trackInfo);
  };

  this->ctx = ctx;
  this->trackPlayer = std::make_shared<TrackPlayer>(
      ctx, trackQueue, EOFCallback, trackLoadedCallback);

  // Subscribe to mercury on session ready
  ctx->session->setConnectedHandler([this]() { this->subscribeToMercury(); });
}

void SpircHandler::subscribeToMercury() {
  // STLINK mod 4: no duplicate subscriptions. STLINK mod 16: but after a Mercury reconnection the
  // old subscription no longer exists on the server (a preset's LOAD never arrived): subscribe again.
  uint32_t rc = this->ctx->session->reconnectCount.load();
  if (this->isSubscribed && rc == this->subReconnectCount) return;
  if (this->isSubscribed) CSPOT_LOG(info, "Re-subscribing to hm://remote after reconnection");
  this->isSubscribed = true;
  this->subReconnectCount = rc;
  auto responseLambda = [this](MercurySession::Response& res) {
    if (res.fail)
      return;

    sendCmd(MessageType_kMessageTypeHello);
    CSPOT_LOG(debug, "Sent kMessageTypeHello!");

    // Assign country code
    this->ctx->config.countryCode = this->ctx->session->getCountryCode();
  };
  auto subscriptionLambda = [this](MercurySession::Response& res) {
    if (res.fail)
      return;
    CSPOT_LOG(debug, "Received subscription response");

    this->handleFrame(res.parts[0]);
  };

  ctx->session->executeSubscription(
      MercurySession::RequestType::SUB,
      "hm://remote/user/" + ctx->config.username + "/", responseLambda,
      subscriptionLambda);
}

void SpircHandler::loadTrackFromURI(const std::string& uri) {}

void SpircHandler::notifyAudioEnded() {
  playbackState->updatePositionMs(0);
  notify();
  trackPlayer->resetState(true);
}

void SpircHandler::notifyAudioReachedPlayback() {
  int offset = 0;

  // get HEAD track
  auto currentTrack = trackQueue->consumeTrack(nullptr, offset);

  // Do not execute when meta is already updated
  if (trackQueue->notifyPending) {
    trackQueue->notifyPending = false;

    if (currentTrack != nullptr) {  // STLINK mod 4: nullptr guard
      playbackState->updatePositionMs(currentTrack->requestedPosition);
      currentTrack->requestedPosition = 0;
    }
  } else {
    trackQueue->skipTrack(TrackQueue::SkipDirection::NEXT, false);
    playbackState->updatePositionMs(0);

    // we moved to next track, re-acquire currentTrack again
    currentTrack = trackQueue->consumeTrack(nullptr, offset);
  }

  this->notify();

  if (currentTrack != nullptr) {
    sendEvent(EventType::TRACK_INFO, currentTrack->trackInfo);
  }
}

void SpircHandler::sendHello() {
  sendCmd(MessageType_kMessageTypeHello);
}

// STLINK: URI of the playing context (playlist/album), for native Bose presets
std::string SpircHandler::getContextUri() {
  if (!playbackState) return "";
  const char* u = playbackState->innerFrame.state.context_uri;
  return u ? std::string(u) : std::string("");
}

void SpircHandler::updatePositionMs(uint32_t position) {
  playbackState->updatePositionMs(position);
  notify();
}

void SpircHandler::disconnect() {
  this->isSubscribed = false;  // STLINK mod 4
  this->trackQueue->stopTask();
  this->trackPlayer->stop();
  this->ctx->session->disconnect();
}

void SpircHandler::handleFrame(std::vector<uint8_t>& data) {
  // Decode received spirc frame
  playbackState->decodeRemoteFrame(data);

  switch (playbackState->remoteFrame.typ) {
    case MessageType_kMessageTypeNotify: {
      CSPOT_LOG(debug, "Notify frame");

      // Pause the playback if another player took control
      if (playbackState->isActive() &&
          playbackState->remoteFrame.device_state.is_active) {
        // STLINK mod 26 (V7.0.1): LATE notice. Right after our LOAD, the Notify of the device that was active before can
        // arrive still with is_active=true; cspot took it as another player taking over and stopped (preset -> STANDBY).
        // Like librespot, became_active_at is compared: if the other one became active BEFORE us, it is not a takeover.
        // Only during the 10 s after we became active, in case the other device has a wrong clock.
        const auto& other = playbackState->remoteFrame.device_state;
        const int64_t ours = playbackState->innerFrame.device_state.became_active_at;
        const int64_t sinceOurs = (int64_t)ctx->timeProvider->getSyncedTimestamp() - ours;
        const long diffS = other.has_became_active_at ? (long)((other.became_active_at - ours) / 1000) : 0;
        const char* otherName = other.name ? other.name : "?";
        if (other.has_became_active_at && other.became_active_at < ours && sinceOurs >= 0 && sinceOurs < 10000) {
          CSPOT_LOG(debug, "Another player: late notice from '%s' ignored (became active %ld s earlier)", otherName, -diffS);
          break;
        }
        CSPOT_LOG(debug, "Another player took control, pausing playback ('%s', time %d, diff %ld s)", otherName,
                  (int)other.has_became_active_at, diffS);
        playbackState->setActive(false);

        this->trackPlayer->stop();
        sendEvent(EventType::DISC);
      }
      break;
    }
    case MessageType_kMessageTypeSeek: {
      this->trackPlayer->seekMs(playbackState->remoteFrame.position);

      playbackState->updatePositionMs(playbackState->remoteFrame.position);

      notify();

      sendEvent(EventType::SEEK, (int)playbackState->remoteFrame.position);
      break;
    }
    case MessageType_kMessageTypeVolume:
      playbackState->setVolume(playbackState->remoteFrame.volume);
      this->notify();
      sendEvent(EventType::VOLUME, (int)playbackState->remoteFrame.volume);
      break;
    case MessageType_kMessageTypePause:
      setPause(true);
      break;
    case MessageType_kMessageTypePlay:
      setPause(false);
      break;
    case MessageType_kMessageTypeNext:
      if (nextSong()) {
        sendEvent(EventType::NEXT);
      }
      break;
    case MessageType_kMessageTypePrev:
      if (previousSong()) {
        sendEvent(EventType::PREV);
      }
      break;
    case MessageType_kMessageTypeLoad: {
      ::stlinkLoadFrames = ::stlinkLoadFrames + 1;  // STLINK mod 12
      this->trackPlayer->start();

      CSPOT_LOG(debug, "Load frame %d!", playbackState->remoteTracks.size());

      if (playbackState->remoteTracks.size() == 0) {
        CSPOT_LOG(info, "No tracks in frame, stopping playback");
        break;
      }

      playbackState->setActive(true);

      // STLINK mod 21: TRANSFER with continuity. The LOAD carries position_ms MEASURED at position_measured_at
      // (on a transfer it can be "0 at the start of the track"); the time elapsed since then must be added, as is already
      // done in Replace and in librespot. Before the song started at 0 (Link -> Link, 158 s -> 0).
      uint32_t loadPos = playbackState->remoteFrame.state.position_ms;
      {
        uint64_t meas = playbackState->remoteFrame.state.position_measured_at;
        uint64_t now = ctx->timeProvider->getSyncedTimestamp();
        bool playing = playbackState->remoteFrame.state.status == PlayStatus_kPlayStatusPlay;
        if (playing && meas > 0 && now > meas && now - meas < 6ULL * 3600000ULL) loadPos += (uint32_t)(now - meas);
        if (stlinkCspotLog) stlinkCspotLog("LOAD: requested position (ms)", (long)loadPos);
      }
      playbackState->updatePositionMs(loadPos);
      playbackState->setPlaybackState(PlaybackState::State::Playing);

      playbackState->syncWithRemote();

      // Update track list in case we have a new one
      trackQueue->updateTracks(loadPos, true);
      // STLINK mod 17: LOAD with shuffle already on (preset with SF on): shuffle what follows
      if (playbackState->remoteFrame.state.has_shuffle && playbackState->remoteFrame.state.shuffle) trackQueue->setShuffle(true);

      this->notify();

      // STLINK mod 15: the app sends song skips and presets as LOAD: empty the Link's PCM reserve
      // (8 s) right away so the new song starts immediately.
      sendEvent(EventType::FLUSH);
      // Stop the current track, if any
      trackPlayer->resetState();
      break;
    }
    case MessageType_kMessageTypeReplace: {
      CSPOT_LOG(debug, "Got replace frame %d",
                playbackState->remoteTracks.size());
      playbackState->syncWithRemote();

      // 1st track is the current one, but update the position
      bool cleared = trackQueue->updateTracks(
          playbackState->remoteFrame.state.position_ms +
              ctx->timeProvider->getSyncedTimestamp() -
              playbackState->innerFrame.state.position_measured_at,
          false);

      this->notify();

      // need to re-load all if streaming track is completed
      if (cleared) {
        sendEvent(EventType::FLUSH);
        trackPlayer->resetState();
      }
      break;
    }
    case MessageType_kMessageTypeShuffle: {
      CSPOT_LOG(debug, "Got shuffle frame");
      // STLINK mod 17: shuffle the local queue (before it only answered and kept the order)
      trackQueue->setShuffle(playbackState->remoteFrame.state.has_shuffle && playbackState->remoteFrame.state.shuffle);
      this->notify();
      break;
    }
    case MessageType_kMessageTypeRepeat: {
      CSPOT_LOG(debug, "Got repeat frame");
      this->notify();
      break;
    }
    default:
      break;
  }
}

void SpircHandler::setRemoteVolume(int volume) {
  playbackState->setVolume(volume);
  notify();
}

void SpircHandler::notify() {
  this->sendCmd(MessageType_kMessageTypeNotify);
}

bool SpircHandler::skipSong(TrackQueue::SkipDirection dir) {
  bool skipped = trackQueue->skipTrack(dir);

  // Reset track state
  trackPlayer->resetState(!skipped);

  // send NEXT or PREV event only when successful
  return skipped;
}

bool SpircHandler::nextSong() {
  return skipSong(TrackQueue::SkipDirection::NEXT);
}

bool SpircHandler::previousSong() {
  return skipSong(TrackQueue::SkipDirection::PREV);
}

std::shared_ptr<TrackPlayer> SpircHandler::getTrackPlayer() {
  return this->trackPlayer;
}

void SpircHandler::sendCmd(MessageType typ) {
  // Serialize current player state
  auto encodedFrame = playbackState->encodeCurrentFrame(typ);

  auto responseLambda = [=](MercurySession::Response& res) {
  };
  auto parts = MercurySession::DataParts({encodedFrame});
  ctx->session->execute(MercurySession::RequestType::SEND,
                        "hm://remote/user/" + ctx->config.username + "/",
                        responseLambda, parts);
}
void SpircHandler::setEventHandler(EventHandler handler) {
  this->eventHandler = handler;
}

void SpircHandler::setPause(bool isPaused) {
  if (isPaused) {
    CSPOT_LOG(debug, "External pause command");
    playbackState->setPlaybackState(PlaybackState::State::Paused);
  } else {
    CSPOT_LOG(debug, "External play command");

    playbackState->setPlaybackState(PlaybackState::State::Playing);
  }
  notify();
  sendEvent(EventType::PLAY_PAUSE, isPaused);
}

void SpircHandler::sendEvent(EventType type) {
  auto event = std::make_unique<Event>();
  event->eventType = type;
  event->data = {};
  eventHandler(std::move(event));
}

void SpircHandler::sendEvent(EventType type, EventData data) {
  auto event = std::make_unique<Event>();
  event->eventType = type;
  event->data = data;
  eventHandler(std::move(event));
}

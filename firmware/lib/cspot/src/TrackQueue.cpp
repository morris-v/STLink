#include "bell_arduino_config.h"
#include "TrackQueue.h"
#include <pb_decode.h>

#include <algorithm>
#include <functional>
#include <memory>
#include <mutex>

#include "AccessKeyFetcher.h"
#include "BellTask.h"
#include "CDNAudioFile.h"
#include "CSpotContext.h"
#include "BellHttpClient.h"
#include "Logger.h"
#include "Utils.h"
#include "WrappedSemaphore.h"
#ifdef BELL_ONLY_CJSON
#include "cJSON.h"
#else
#include "nlohmann/json.hpp"      // for basic_json<>::object_t, basic_json
#include "nlohmann/json_fwd.hpp"  // for json
#endif
#include "protobuf/metadata.pb.h"

using namespace cspot;
namespace TrackDataUtils {
bool countryListContains(char* countryList, const char* country) {
  uint16_t countryList_length = strlen(countryList);
  for (int x = 0; x < countryList_length; x += 2) {
    if (countryList[x] == country[0] && countryList[x + 1] == country[1]) {
      return true;
    }
  }
  return false;
}

bool doRestrictionsApply(Restriction* restrictions, int count,
                         const char* country) {
  for (int x = 0; x < count; x++) {
    if (restrictions[x].countries_allowed != nullptr) {
      return !countryListContains(restrictions[x].countries_allowed, country);
    }

    if (restrictions[x].countries_forbidden != nullptr) {
      return countryListContains(restrictions[x].countries_forbidden, country);
    }
  }

  return false;
}

bool canPlayTrack(Track& trackInfo, int altIndex, const char* country) {
  if (altIndex < 0) {

  } else {
    for (int x = 0; x < trackInfo.alternative[altIndex].restriction_count;
         x++) {
      if (trackInfo.alternative[altIndex].restriction[x].countries_allowed !=
          nullptr) {
        return countryListContains(
            trackInfo.alternative[altIndex].restriction[x].countries_allowed,
            country);
      }

      if (trackInfo.alternative[altIndex].restriction[x].countries_forbidden !=
          nullptr) {
        return !countryListContains(
            trackInfo.alternative[altIndex].restriction[x].countries_forbidden,
            country);
      }
    }
  }
  return true;
}
}  // namespace TrackDataUtils

void TrackInfo::loadPbTrack(Track* pbTrack, const std::vector<uint8_t>& gid) {
  // Generate ID based on GID
  trackId = bytesToHexString(gid);

  name = std::string(pbTrack->name);

  if (pbTrack->artist_count > 0) {
    // Handle artist data
    artist = std::string(pbTrack->artist[0].name);
  }

  if (pbTrack->has_album) {
    // Handle album data
    album = std::string(pbTrack->album.name);

    if (pbTrack->album.has_cover_group &&
        pbTrack->album.cover_group.image_count > 0) {
      auto imageId =
          pbArrayToVector(pbTrack->album.cover_group.image[0].file_id);
      imageUrl = "https://i.scdn.co/image/" + bytesToHexString(imageId);
    }
  }

  number = pbTrack->has_number ? pbTrack->number : 0;
  discNumber = pbTrack->has_disc_number ? pbTrack->disc_number : 0;
  duration = pbTrack->duration;
}

void TrackInfo::loadPbEpisode(Episode* pbEpisode,
                              const std::vector<uint8_t>& gid) {
  // Generate ID based on GID
  trackId = bytesToHexString(gid);

  name = std::string(pbEpisode->name);

  if (pbEpisode->covers->image_count > 0) {
    // Handle episode info
    auto imageId = pbArrayToVector(pbEpisode->covers->image[0].file_id);
    imageUrl = "https://i.scdn.co/image/" + bytesToHexString(imageId);
  }

  number = pbEpisode->has_number ? pbEpisode->number : 0;
  discNumber = 0;
  duration = pbEpisode->duration;
}

QueuedTrack::QueuedTrack(TrackReference& ref,
                         std::shared_ptr<cspot::Context> ctx,
                         uint32_t requestedPosition)
    : requestedPosition(requestedPosition), ctx(ctx) {
  this->ref = ref;

  loadedSemaphore = std::make_shared<bell::WrappedSemaphore>();
  state = State::QUEUED;
}

QueuedTrack::~QueuedTrack() {
  state = State::FAILED;
  loadedSemaphore->give();

  if (pendingMercuryRequest != 0) {
    ctx->session->unregister(pendingMercuryRequest);
  }

  if (pendingAudioKeyRequest != 0) {
    ctx->session->unregisterAudioKey(pendingAudioKeyRequest);
  }
}

std::shared_ptr<cspot::CDNAudioFile> QueuedTrack::getAudioFile() {
  if (state != State::READY) {
    return nullptr;
  }

  return std::make_shared<cspot::CDNAudioFile>(cdnUrl, audioKey);
}

void QueuedTrack::stepParseMetadata(Track* pbTrack, Episode* pbEpisode) {
  int alternativeCount, filesCount = 0;
  bool canPlay = false;
  AudioFile* selectedFiles = nullptr;

  const char* countryCode = ctx->config.countryCode.c_str();

  if (ref.type == TrackReference::Type::TRACK) {
    CSPOT_LOG(info, "Track name: %s", pbTrack->name);
    CSPOT_LOG(info, "Track duration: %d", pbTrack->duration);

    CSPOT_LOG(debug, "trackInfo.restriction.size() = %d",
              pbTrack->restriction_count);

    // Check if we can play the track, if not, try alternatives
    if (TrackDataUtils::doRestrictionsApply(
            pbTrack->restriction, pbTrack->restriction_count, countryCode)) {
      // Go through alternatives
      for (int x = 0; x < pbTrack->alternative_count; x++) {
        if (!TrackDataUtils::doRestrictionsApply(
                pbTrack->alternative[x].restriction,
                pbTrack->alternative[x].restriction_count, countryCode)) {
          selectedFiles = pbTrack->alternative[x].file;
          filesCount = pbTrack->alternative[x].file_count;
          trackId = pbArrayToVector(pbTrack->alternative[x].gid);
          break;
        }
      }
    } else {
      // We can play the track
      selectedFiles = pbTrack->file;
      filesCount = pbTrack->file_count;
      trackId = pbArrayToVector(pbTrack->gid);
    }

    if (trackId.size() > 0) {
      // Load track information
      trackInfo.loadPbTrack(pbTrack, trackId);
    }
  } else {
    // Handle episodes
    CSPOT_LOG(info, "Episode name: %s", pbEpisode->name);
    CSPOT_LOG(info, "Episode duration: %d", pbEpisode->duration);

    CSPOT_LOG(debug, "episodeInfo.restriction.size() = %d",
              pbEpisode->restriction_count);

    // Check if we can play the episode
    if (!TrackDataUtils::doRestrictionsApply(pbEpisode->restriction,
                                             pbEpisode->restriction_count,
                                             countryCode)) {
      selectedFiles = pbEpisode->file;
      filesCount = pbEpisode->file_count;
      trackId = pbArrayToVector(pbEpisode->gid);

      // Load track information
      trackInfo.loadPbEpisode(pbEpisode, trackId);
    }
  }

  // Find playable file
  for (int x = 0; x < filesCount; x++) {
    CSPOT_LOG(debug, "File format: %d", selectedFiles[x].format);
    if (selectedFiles[x].format == ctx->config.audioFormat) {
      fileId = pbArrayToVector(selectedFiles[x].file_id);
      break;  // If file found stop searching
    }

    // Fallback to OGG Vorbis 96kbps
    if (fileId.size() == 0 &&
        selectedFiles[x].format == AudioFormat_OGG_VORBIS_96) {
      fileId = pbArrayToVector(selectedFiles[x].file_id);
    }
  }

  // No viable files found for playback
  if (fileId.size() == 0) {
    CSPOT_LOG(info, "File not available for playback");

    // no alternatives for song
    state = State::FAILED;
    loadedSemaphore->give();
    return;
  }

  // Assign track identifier
  identifier = bytesToHexString(fileId);

  state = State::KEY_REQUIRED;
}

void QueuedTrack::stepLoadAudioFile(
    std::mutex& trackListMutex,
    std::shared_ptr<bell::WrappedSemaphore> updateSemaphore) {
  // Request audio key
  this->pendingAudioKeyRequest = ctx->session->requestAudioKey(
      trackId, fileId,
      [this, &trackListMutex, updateSemaphore](
          bool success, const std::vector<uint8_t>& audioKey) {
        std::scoped_lock lock(trackListMutex);

        if (success) {
          CSPOT_LOG(info, "Got audio key");
          this->audioKey =
              std::vector<uint8_t>(audioKey.begin() + 4, audioKey.end());

          state = State::CDN_REQUIRED;
        } else {
          CSPOT_LOG(error, "Failed to get audio key");
          state = State::FAILED;
          loadedSemaphore->give();
        }
        updateSemaphore->give();
      });

  state = State::PENDING_KEY;
}

extern __thread int stlinkNetMs;                            // STLINK mod 28 (TLSSocket.cpp)
extern void (*stlinkCspotLog)(const char* what, long code);

void QueuedTrack::stepLoadCDNUrl(const std::string& accessKey) {
  if (accessKey.size() == 0) {
    // Wait for access key
    return;
  }

  // Request CDN URL
  CSPOT_LOG(info, "Received access key, fetching CDN URL...");

  // STLINK mod 28 (V7.0.7): a single try with 4 s per read -> one lost packet delayed the track > 5 s or
  // skipped it. Now 2 s, 2 s and 4 s, with a new connection each time.
  static const int waits[3] = {2000, 2000, 4000};
  struct FastNet { ~FastNet() { stlinkNetMs = 4000; } } fastNet;
  for (int attempt = 0; attempt < 3; attempt++) {
  stlinkNetMs = waits[attempt];

  try {

    std::string requestUrl = string_format(
        "https://api.spotify.com/v1/storage-resolve/files/audio/interactive/"
        "%s?alt=json&product=9",
        bytesToHexString(fileId).c_str());

    auto req = bell::HTTPClient::get(
        requestUrl, {bell::HTTPClient::ValueHeader(
                        {"Authorization", "Bearer " + accessKey})});

    // Wait for response
    std::string_view result = req->body();

#ifdef BELL_ONLY_CJSON
    cJSON* jsonResult = cJSON_Parse(result.data());
    cdnUrl = cJSON_GetArrayItem(cJSON_GetObjectItem(jsonResult, "cdnurl"), 0)
                 ->valuestring;
    cJSON_Delete(jsonResult);
#else
    auto jsonResult = nlohmann::json::parse(result);
    cdnUrl = jsonResult["cdnurl"][0];
#endif

    CSPOT_LOG(info, "Received CDN URL, %s", cdnUrl.c_str());
    state = State::READY;
    loadedSemaphore->give();
    return;
  } catch (...) {
    if (stlinkCspotLog) stlinkCspotLog("track address: no answer (attempt)", attempt + 1);
    if (attempt < 2 && state == State::CDN_REQUIRED) continue;
    CSPOT_LOG(error, "Cannot fetch CDN URL");
    state = State::FAILED;
    loadedSemaphore->give();
    return;
  }
  }
}

void QueuedTrack::expire() {
  if (state != State::QUEUED) {
    state = State::FAILED;
    loadedSemaphore->give();
  }
}

void QueuedTrack::stepLoadMetadata(
    Track* pbTrack, Episode* pbEpisode, std::mutex& trackListMutex,
    std::shared_ptr<bell::WrappedSemaphore> updateSemaphore) {

  // Prepare request ID
  std::string requestUrl = string_format(
      "hm://metadata/3/%s/%s",
      ref.type == TrackReference::Type::TRACK ? "track" : "episode",
      bytesToHexString(ref.gid).c_str());

  auto responseHandler = [this, pbTrack, pbEpisode, &trackListMutex,
                          updateSemaphore](MercurySession::Response& res) {
    std::scoped_lock lock(trackListMutex);

    if (res.parts.size() == 0) {
      // Invalid metadata, cannot proceed
      state = State::FAILED;
      updateSemaphore->give();
      loadedSemaphore->give();
      return;
    }

    // Parse the metadata
    if (ref.type == TrackReference::Type::TRACK) {
      pb_release(Track_fields, pbTrack);
      pbDecode(*pbTrack, Track_fields, res.parts[0]);
    } else {
      pb_release(Episode_fields, pbEpisode);
      pbDecode(*pbEpisode, Episode_fields, res.parts[0]);
    }

    // Parse received metadata
    stepParseMetadata(pbTrack, pbEpisode);

    updateSemaphore->give();
  };
  // Execute the request
  pendingMercuryRequest = ctx->session->execute(
      MercurySession::RequestType::GET, requestUrl, responseHandler);

  // Set the state to pending
  state = State::PENDING_META;
}

TrackQueue::TrackQueue(std::shared_ptr<cspot::Context> ctx,
                       std::shared_ptr<cspot::PlaybackState> state)
    : bell::Task("CSpotTrackQueue", 1024 * 32, 2, 1),
      playbackState(state),
      ctx(ctx) {
  accessKeyFetcher = std::make_shared<cspot::AccessKeyFetcher>(ctx);
  processSemaphore = std::make_shared<bell::WrappedSemaphore>();
  playableSemaphore = std::make_shared<bell::WrappedSemaphore>();

  // Assign encode callback to track list
  playbackState->innerFrame.state.track.funcs.encode =
      &TrackReference::pbEncodeTrackList;
  playbackState->innerFrame.state.track.arg = &currentTracks;
  pbTrack = Track_init_zero;
  pbEpisode = Episode_init_zero;

  // Start the task
  startTask();
};

TrackQueue::~TrackQueue() {
  stopTask();

  std::scoped_lock lock(tracksMutex);

  pb_release(Track_fields, &pbTrack);
  pb_release(Episode_fields, &pbEpisode);
}

TrackInfo TrackQueue::getTrackInfo(std::string_view identifier) {
  for (auto& track : preloadedTracks) {
    if (track->identifier == identifier)
      return track->trackInfo;
  }
  return TrackInfo{};
}

void TrackQueue::runTask() {
  isRunning = true;

  std::scoped_lock lock(runningMutex);

  std::deque<std::shared_ptr<QueuedTrack>> trackQueue;

  while (isRunning) {
    processSemaphore->twait(100);

    // Make sure we have the newest access key
    accessKey = accessKeyFetcher->getAccessKey();

    int loadedIndex = currentTracksIndex;

    // No tracks loaded yet
    if (loadedIndex < 0) {
      continue;
    } else {
      std::scoped_lock lock(tracksMutex);

      trackQueue = preloadedTracks;
    }

    for (auto& track : trackQueue) {
      if (track) {
        this->processTrack(track);
      }
    }

    checkAutoplay();   // STLINK mod 24
  }
}

void TrackQueue::stopTask() {
  if (isRunning) {
    isRunning = false;
    processSemaphore->give();
    std::scoped_lock lock(runningMutex);
  }
}

std::shared_ptr<QueuedTrack> TrackQueue::consumeTrack(
    std::shared_ptr<QueuedTrack> prevTrack, int& offset) {
  std::scoped_lock lock(tracksMutex);

  if (currentTracksIndex == -1 || currentTracksIndex >= currentTracks.size()) {
    return nullptr;
  }

  // No previous track, return head
  if (prevTrack == nullptr) {
    offset = 0;

    return preloadedTracks[0];
  }

  // if (currentTracksIndex + preloadedTracks.size() >= currentTracks.size()) {
  //   offset = -1;

  //   // Last track in queue
  //   return nullptr;
  // }

  auto prevTrackIter =
      std::find(preloadedTracks.begin(), preloadedTracks.end(), prevTrack);

  if (prevTrackIter != preloadedTracks.end()) {
    // Get offset of next track
    offset = prevTrackIter - preloadedTracks.begin() + 1;
  } else {
    offset = 0;
  }

  if (offset >= preloadedTracks.size()) {
    // Last track in preloaded queue
    return nullptr;
  }

  // Return the current track
  return preloadedTracks[offset];
}

void TrackQueue::processTrack(std::shared_ptr<QueuedTrack> track) {
  switch (track->state) {
    case QueuedTrack::State::QUEUED:
      track->stepLoadMetadata(&pbTrack, &pbEpisode, tracksMutex,
                              processSemaphore);
      break;
    case QueuedTrack::State::KEY_REQUIRED:
      track->stepLoadAudioFile(tracksMutex, processSemaphore);
      break;
    case QueuedTrack::State::CDN_REQUIRED:
      track->stepLoadCDNUrl(accessKey);

      if (track->state == QueuedTrack::State::READY) {
        if (preloadedTracks.size() < MAX_TRACKS_PRELOAD) {
          // Queue a new track to preload
          queueNextTrack(preloadedTracks.size());
        }
      }
      break;
    default:
      // Do not perform any action
      break;
  }
}

bool TrackQueue::queueNextTrack(int offset, uint32_t positionMs) {
  const int requestedRefIndex = offset + currentTracksIndex;

  if (requestedRefIndex < 0 || requestedRefIndex >= currentTracks.size()) {
    return false;
  }

  // in case we re-queue current track, make sure position is updated (0)
  if (offset == 0 && preloadedTracks.size() &&
      preloadedTracks[0]->ref == currentTracks[currentTracksIndex]) {
    preloadedTracks.pop_front();
  }

  if (offset <= 0) {
    preloadedTracks.push_front(std::make_shared<QueuedTrack>(
        currentTracks[requestedRefIndex], ctx, positionMs));
  } else {
    preloadedTracks.push_back(std::make_shared<QueuedTrack>(
        currentTracks[requestedRefIndex], ctx, positionMs));
  }

  return true;
}

bool TrackQueue::skipTrack(SkipDirection dir, bool expectNotify) {
  bool skipped = true;
  std::scoped_lock lock(tracksMutex);

  if (dir == SkipDirection::PREV) {
    // STLINK mod 22: the measurement time may be in the future (track still in the Link's reserve): no overflow
    uint64_t nowTs = ctx->timeProvider->getSyncedTimestamp();
    uint64_t meas = playbackState->innerFrame.state.position_measured_at;
    uint64_t position = !playbackState->innerFrame.state.has_position_ms ? 0 : playbackState->innerFrame.state.position_ms;
    if (nowTs >= meas) position += nowTs - meas; else position = (meas - nowTs) < position ? position - (meas - nowTs) : 0;

    if (currentTracksIndex > 0 && position < 3000) {
      queueNextTrack(-1);

      if (preloadedTracks.size() > MAX_TRACKS_PRELOAD) {
        preloadedTracks.pop_back();
      }

      currentTracksIndex--;
    } else {
      queueNextTrack(0);
    }
  } else {
    if (currentTracks.size() > currentTracksIndex + 1) {
      preloadedTracks.pop_front();

      if (!queueNextTrack(preloadedTracks.size() + 1)) {
        CSPOT_LOG(info, "Failed to queue next track");
      }

      currentTracksIndex++;
    } else {
      skipped = false;
    }
  }

  if (skipped) {
    // Update frame data
    playbackState->innerFrame.state.playing_track_index = currentTracksIndex;

    if (expectNotify) {
      // Reset position to zero
      notifyPending = true;
    }
  }

  return skipped;
}

bool TrackQueue::hasTracks() {
  std::scoped_lock lock(tracksMutex);

  return currentTracks.size() > 0;
}

bool TrackQueue::isFinished() {
  std::scoped_lock lock(tracksMutex);
  return currentTracksIndex >= currentTracks.size() - 1;
}

// STLINK mod 17: with shuffle set through the Web API (S_TOUCH_PRO: PUT /me/player/shuffle) Spotify sends a Shuffle
// frame and expects the DEVICE to shuffle its queue (like librespot); cspot only answered Notify and kept the order.
// On: the current song stays and what follows is shuffled. Off: the original order comes back from the current one.
extern "C" uint32_t esp_random(void);
void TrackQueue::setShuffle(bool on) {
  std::scoped_lock lock(tracksMutex);
  playbackState->innerFrame.state.shuffle = on;
  playbackState->innerFrame.state.has_shuffle = true;
  if (currentTracksIndex < 0 || currentTracksIndex >= (int)currentTracks.size()) return;
  TrackReference cur = currentTracks[currentTracksIndex];
  if (on) {
    unshuffledTracks = currentTracks;
    for (int i = (int)currentTracks.size() - 1; i > currentTracksIndex + 1; i--) {
      int j = currentTracksIndex + 1 + (int)(esp_random() % (uint32_t)(i - currentTracksIndex));
      std::swap(currentTracks[i], currentTracks[j]);
    }
    CSPOT_LOG(info, "Shuffle ON: %d canciones barajadas", (int)currentTracks.size() - currentTracksIndex - 1);
  } else {
    if (unshuffledTracks.empty()) return;
    currentTracks = unshuffledTracks; unshuffledTracks.clear();
    for (int i = 0; i < (int)currentTracks.size(); i++) if (currentTracks[i] == cur) { currentTracksIndex = i; break; }
    playbackState->innerFrame.state.playing_track_index = currentTracksIndex;
    CSPOT_LOG(info, "Shuffle OFF: original order (current %d)", currentTracksIndex);
  }
  // redo what was preloaded after the current one (the one playing is not touched)
  if (preloadedTracks.size() > 1) { preloadedTracks.erase(preloadedTracks.begin() + 1, preloadedTracks.end()); queueNextTrack(1); }
}

// ---------------- STLINK mod 24: autoplay ----------------
// No cJSON: the station answer brings ~50 tracks with metadata and building the whole tree would eat the internal
// SRAM (as zone master ~65 KB are left). Taking the "spotify:track:<22>" ids from the "tracks" part is enough.
static std::vector<uint8_t> apBase62ToGid(const std::string& s) {
  static const char* a = "0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ";
  std::vector<uint8_t> g(16, 0);
  for (char c : s) {
    const char* f = strchr(a, c);
    uint32_t carry = f ? (uint32_t)(f - a) : 0;
    for (int i = 15; i >= 0; i--) {
      uint32_t v = (uint32_t)g[i] * 62 + carry;
      g[i] = v & 0xff;
      carry = v >> 8;
    }
  }
  return g;
}

// gid (16 bytes) -> "spotify:track:<22 base62>" (tracks from the Web API come with a gid only, no uri)
static std::string apTrackUri(const TrackReference& t) {
  if (t.uri.rfind("spotify:track:", 0) == 0) return t.uri;
  if (t.gid.size() != 16 || t.type != TrackReference::Type::TRACK) return "";
  static const char* a = "0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ";
  std::vector<uint8_t> n(t.gid);
  char out[22];
  for (int k = 21; k >= 0; k--) {
    uint32_t rem = 0;
    for (size_t i = 0; i < n.size(); i++) {
      uint32_t v = (rem << 8) | n[i];
      n[i] = (uint8_t)(v / 62);
      rem = v % 62;
    }
    out[k] = a[rem];
  }
  return "spotify:track:" + std::string(out, 22);
}

static void apParseStation(const std::string& body, std::vector<std::string>& ids, std::string& next) {
  size_t p = body.find("\"tracks\"");
  if (p == std::string::npos) p = 0;
  const std::string key = "spotify:track:";
  while ((p = body.find(key, p)) != std::string::npos && ids.size() < 60) {
    size_t s = p + key.size(), e = s;
    while (e < body.size() && isalnum((unsigned char)body[e])) e++;
    if (e - s == 22) {
      std::string id = body.substr(s, 22);
      if (std::find(ids.begin(), ids.end(), id) == ids.end()) ids.push_back(id);
    }
    p = e;
  }
  size_t n = body.find("\"next_page_url\"");
  if (n != std::string::npos) {
    size_t c = body.find(':', n);
    if (c != std::string::npos) {
      c++;
      while (c < body.size() && body[c] == ' ') c++;
      if (c < body.size() && body[c] == '"') {
        size_t q = body.find('"', c + 1);
        if (q != std::string::npos) next = body.substr(c + 1, q - c - 1);
      }
    }
  }
}

void TrackQueue::checkAutoplay() {
  std::string ctxUri, lastUri, url;
  uint32_t gen;
  {
    std::scoped_lock lock(tracksMutex);
    if (apRequested || apInFlight || currentTracksIndex < 0 || currentTracks.empty()) return;
    if (currentTracksIndex < (int)currentTracks.size() - 1) return;   // the last track is not playing yet
    if (playbackState->innerFrame.state.has_repeat && playbackState->innerFrame.state.repeat) return;
    apRequested = true;
    gen = listGen;
    const char* cu = playbackState->innerFrame.state.context_uri;
    ctxUri = cu ? cu : "";
    lastUri = apTrackUri(currentTracks.back());
    // the Web API (S_TOUCH_PRO: single track) sets a fake "spotify:webapi:..." context that Spotify does not know
    if (ctxUri.rfind("spotify:webapi:", 0) == 0) ctxUri.clear();
    if (!apStation.empty()) {
      // next batch of the same station
      url = (!apNextPage.empty() && apNextPage.size() < 240 && apNextPage.rfind("hm://", 0) == 0)
                ? apNextPage
                : "hm://radio-apollo/v3/stations/" + apStation;
    }
  }

  if (ctx->session->autoplayAttr == 0) {
    CSPOT_LOG(info, "Autoplay: turned off in the Spotify account, stopping at the end");
    return;
  }
  if (!url.empty()) {
    fetchStation(url, gen);
    return;
  }
  if (ctxUri.rfind("spotify:station:", 0) == 0 || ctxUri.rfind("spotify:dailymix:", 0) == 0) {
    {
      std::scoped_lock lock(tracksMutex);
      apStation = ctxUri;
    }
    fetchStation("hm://radio-apollo/v3/stations/" + ctxUri, gen);
    return;
  }
  std::string seed = !ctxUri.empty() ? ctxUri : lastUri;
  if (seed.empty() || seed.size() > 200) {
    CSPOT_LOG(info, "Autoplay: no context to ask for similar tracks");
    return;
  }
  // 1) current way (librespot 0.6): POST spclient /context-resolve/v1/autoplay (protobuf) with the session key
  if (fetchAutoplayHttp(seed, gen)) return;
  // 2) old way (librespot 0.4) over Mercury; Spotify already answered it empty, kept as a fallback
  CSPOT_LOG(info, "Autoplay: last track of <%s>, asking for a similar station", seed.c_str());
  apInFlight = true;
  ctx->session->execute(
      MercurySession::RequestType::GET, "hm://autoplay-enabled/query?uri=" + seed,
      [this, gen](MercurySession::Response& res) {
        std::string station;
        if (!res.fail && res.parts.size() > 0 && res.parts[0].size() > 0 && res.parts[0].size() < 200)
          station.assign(res.parts[0].begin(), res.parts[0].end());
        if (station.rfind("spotify:", 0) != 0) {
          CSPOT_LOG(error, "Autoplay: Spotify gave no station (fail=%d, parts=%d)", (int)res.fail,
                    (int)res.parts.size());
          apInFlight = false;
          return;
        }
        CSPOT_LOG(info, "Autoplay: station <%s>", station.c_str());
        {
          std::scoped_lock lock(tracksMutex);
          if (gen != listGen) {
            apInFlight = false;
            return;
          }
          apStation = station;
        }
        fetchStation("hm://radio-apollo/v3/stations/" + station, gen);
      });
}

static void apPbStr(std::vector<uint8_t>& b, int field, const std::string& s) {
  b.push_back((uint8_t)((field << 3) | 2));
  size_t n = s.size();
  while (n >= 0x80) {
    b.push_back((uint8_t)(n | 0x80));
    n >>= 7;
  }
  b.push_back((uint8_t)n);
  b.insert(b.end(), s.begin(), s.end());
}

// AutoplayContextRequest { context_uri = 1, recent_track_uri = 2 (repeated) } -> Context (protobuf) with pages of
// tracks; only the "spotify:track:<22>" ids are taken from the answer.
bool TrackQueue::fetchAutoplayHttp(const std::string& seed, uint32_t gen) {
  std::vector<std::string> recent;
  {
    std::scoped_lock lock(tracksMutex);
    int from = (int)currentTracks.size() - 10;
    for (int i = from < 0 ? 0 : from; i < (int)currentTracks.size(); i++) {
      std::string u = apTrackUri(currentTracks[i]);
      if (!u.empty()) recent.push_back(u);
    }
  }
  std::string key = accessKeyFetcher->getOwnAccessKey();
  if (key.empty()) {
    // the S_TOUCH_PRO token (Web API) gets 403 "RBAC: access denied" here: go straight to the Mercury route
    CSPOT_LOG(info, "Autoplay: no own key (login5), using the session route");
    return false;
  }
  std::vector<uint8_t> body;
  apPbStr(body, 1, seed);
  for (auto& u : recent) apPbStr(body, 2, u);

  bell::HTTPClient::Headers h = {{"Authorization", "Bearer " + key},
                                 {"Content-Type", "application/x-protobuf"},
                                 {"Accept", "application/x-protobuf"},
                                 {"User-Agent", "Spotify/124200290 Linux/0 (librespot)"}};
  std::string ct = getClientToken(ctx->config.deviceId);
  if (!ct.empty()) h.push_back({"client-token", ct});

  CSPOT_LOG(info, "Autoplay: last track of <%s>, asking for similar tracks (%d recent)", seed.c_str(),
            (int)recent.size());
  apInFlight = true;
  std::string resp;
  int code = 0;
  try {
    auto r = bell::HTTPClient::post("https://spclient.wg.spotify.com/context-resolve/v1/autoplay", h, body);
    auto bv = r->bytes();
    code = r->statusCode;
    resp.assign(bv.begin(), bv.end());
  } catch (...) {
    code = -1;
  }
  std::vector<std::string> ids;
  std::string next;
  if (code == 200) apParseStation(resp, ids, next);
  CSPOT_LOG(error, "Autoplay: context-resolve HTTP %d, %d bytes, %d tracks", code, (int)resp.size(), (int)ids.size());
  if (code != 200 && !resp.empty()) CSPOT_LOG(error, "Autoplay: answer: %.80s", resp.c_str());
  if (ids.empty()) {
    apInFlight = false;
    return false;
  }
  std::vector<TrackReference> refs;
  for (auto& id : ids) {
    TrackReference r;
    r.uri = "spotify:track:" + id;
    r.gid = apBase62ToGid(id);
    r.type = TrackReference::Type::TRACK;
    refs.push_back(r);
  }
  appendAutoplay(refs, gen);
  apInFlight = false;
  return true;
}

void TrackQueue::fetchStation(const std::string& url, uint32_t gen, int attempt) {
  apInFlight = true;
  CSPOT_LOG(info, "Autoplay: asking %s for tracks", url.c_str());
  ctx->session->execute(MercurySession::RequestType::GET, url, [this, gen, attempt](MercurySession::Response& res) {
    std::string body;
    for (auto& p : res.parts) body.append(p.begin(), p.end());   // the answer can come in several parts
    std::vector<std::string> ids;
    std::string next;
    if (!res.fail) apParseStation(body, ids, next);
    CSPOT_LOG(error, "Autoplay: route %d -> fail=%d parts=%d bytes=%d tracks=%d", attempt, (int)res.fail,
              (int)res.parts.size(), (int)body.size(), (int)ids.size());
    if (ids.empty()) {
      if (!body.empty()) CSPOT_LOG(error, "Autoplay: answer: %.100s", body.c_str());
      // other internal routes to read the same station
      std::string st;
      {
        std::scoped_lock lock(tracksMutex);
        st = apStation;
      }
      if (!st.empty() && attempt < 2) {
        std::string nu = (attempt == 0) ? "hm://context-resolve/v1/" + st
                                        : "hm://radio-apollo/v3/stations/" + st + "?autoplay=true";
        fetchStation(nu, gen, attempt + 1);
        return;
      }
      apInFlight = false;
      return;
    }
    std::vector<TrackReference> refs;
    for (auto& id : ids) {
      TrackReference r;
      r.uri = "spotify:track:" + id;
      r.gid = apBase62ToGid(id);
      r.type = TrackReference::Type::TRACK;
      refs.push_back(r);
    }
    {
      std::scoped_lock lock(tracksMutex);
      apNextPage = next;
    }
    appendAutoplay(refs, gen);
    apInFlight = false;
  });
}

void TrackQueue::appendAutoplay(std::vector<TrackReference>& refs, uint32_t gen) {
  std::scoped_lock lock(tracksMutex);
  if (gen != listGen) {
    CSPOT_LOG(info, "Autoplay: the list changed while the answer was coming, dropped");
    return;
  }
  // do not repeat tracks already in the list
  refs.erase(std::remove_if(refs.begin(), refs.end(),
                            [&](const TrackReference& r) {
                              for (auto& t : currentTracks)
                                if (t.uri == r.uri) return true;
                              return false;
                            }),
             refs.end());
  if (refs.empty()) {
    CSPOT_LOG(info, "Autoplay: all received tracks were already in the list");
    return;
  }
  unshuffledTracks.clear();
  currentTracks.insert(currentTracks.end(), refs.begin(), refs.end());
  // like librespot: keep only 10 tracks of history so the list does not grow forever
  if (currentTracksIndex > 10) {
    int drop = currentTracksIndex - 10;
    currentTracks.erase(currentTracks.begin(), currentTracks.begin() + drop);
    currentTracksIndex -= drop;
    playbackState->innerFrame.state.playing_track_index = currentTracksIndex;
  }
  apRequested = false;
  CSPOT_LOG(info, "Autoplay: %d tracks added to the queue (current %d of %d)", (int)refs.size(),
            (int)currentTracksIndex + 1, (int)currentTracks.size());
}

bool TrackQueue::updateTracks(uint32_t requestedPosition, bool initial) {
  std::scoped_lock lock(tracksMutex);
  bool cleared = true;

  // Copy requested track list
  currentTracks = playbackState->remoteTracks;
  unshuffledTracks.clear();   // STLINK mod 17: new list from the remote control (already in its order)
  // STLINK mod 24: new list -> pending autoplay answers are dropped; a LOAD (new playlist/preset) forgets the
  // station; a Replace (add to queue, reorder) keeps it.
  listGen++;
  apRequested = false;
  if (initial) {
    apStation.clear();
    apNextPage.clear();
  }
  currentTracksIndex = playbackState->innerFrame.state.playing_track_index;

  if (initial) {
    // Clear preloaded tracks
    preloadedTracks.clear();

    if (currentTracksIndex < currentTracks.size()) {
      // Push a song on the preloaded queue
      queueNextTrack(0, requestedPosition);
    }

    // We already updated track meta, mark it
    notifyPending = true;

    playableSemaphore->give();
  } else if (preloadedTracks[0]->loading) {
    // try to not re-load track if we are still loading it

    // remove everything except first track
    preloadedTracks.erase(preloadedTracks.begin() + 1, preloadedTracks.end());

    // Push a song on the preloaded queue
    CSPOT_LOG(info, "Keeping current track %d", currentTracksIndex);
    queueNextTrack(1);

    cleared = false;
  } else if (preloadedTracks.size() && currentTracksIndex < currentTracks.size() &&
             preloadedTracks[0]->ref == currentTracks[currentTracksIndex]) {
    // STLINK mod 14: a Replace (shuffle on power-up, add to queue, reorder) with the SAME song
    // playing no longer reloads it: before the PCM ring was cleared (FLUSH) and it was downloaded again -> long cuts.
    // Only what comes after is redone.
    preloadedTracks.erase(preloadedTracks.begin() + 1, preloadedTracks.end());
    CSPOT_LOG(info, "Replace: same song, keeping %d", currentTracksIndex);
    queueNextTrack(1);
    cleared = false;
  } else {
    // Clear preloaded tracks
    preloadedTracks.clear();

    // Push a song on the preloaded queue
    CSPOT_LOG(info, "Re-loading current track");
    queueNextTrack(0, requestedPosition);
  }

  return cleared;
}

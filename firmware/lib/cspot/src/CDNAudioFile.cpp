#include "bell_arduino_config.h"
#include "CDNAudioFile.h"

#include <string.h>          // for memcpy
#include <stdexcept>
extern __thread int stlinkNetMs;   // STLINK mod 28 (TLSSocket.cpp)
#include "esp_timer.h"       // STLINK mod 13
extern void (*stlinkCspotLog)(const char* what, long code);   // STLINK mod 13 (defined in TrackPlayer.cpp)
#include <functional>        // for __base
#include <initializer_list>  // for initializer_list
#include <map>               // for operator!=, operator==
#include <string_view>       // for string_view
#include <type_traits>       // for remove_extent_t

#include "AccessKeyFetcher.h"  // for AccessKeyFetcher
#include "BellLogger.h"        // for AbstractLogger
#include "Crypto.h"
#include "Logger.h"            // for CSPOT_LOG
#include "Packet.h"            // for cspot
#include "SocketStream.h"      // for SocketStream
#include "Utils.h"             // for bigNumAdd, bytesToHexString, string...
#include "WrappedSemaphore.h"  // for WrappedSemaphore
#ifdef BELL_ONLY_CJSON
#include "cJSON.h"
#else
#include "nlohmann/json.hpp"      // for basic_json<>::object_t, basic_json
#include "nlohmann/json_fwd.hpp"  // for json
#endif

using namespace cspot;

CDNAudioFile::CDNAudioFile(const std::string& cdnUrl,
                           const std::vector<uint8_t>& audioKey)
    : cdnUrl(cdnUrl), audioKey(audioKey) {
  this->crypto = std::make_unique<Crypto>();
}

size_t CDNAudioFile::getPosition() {
  return this->position;
}

void CDNAudioFile::seek(size_t newPos) {
  this->enableRequestMargin = true;
  this->position = newPos;
}

void CDNAudioFile::openStream() {
  CSPOT_LOG(info, "Opening HTTP stream to %s", this->cdnUrl.c_str());

  // STLINK mod 28 (V7.0.7): on a connection that loses packets, opening a track waited > 7 s before retrying
  // (a NEXT with 12 s of silence). Now 2 s, 2 s and 4 s per read, with a new connection each time, and the header is
  // checked to be complete. Afterwards the connection goes back to the normal 4 s of the continuous download.
  static const int esperas[3] = {2000, 2000, 4000};
  struct FastNet { ~FastNet() { stlinkNetMs = 4000; } } fastNet;
  int64_t osT0 = esp_timer_get_time();
  for (int intento = 0;; intento++) {
    stlinkNetMs = esperas[intento];
    try {
  this->httpConnection.reset();

  // Open connection, read first 128 bytes
  this->httpConnection = bell::HTTPClient::get(
      this->cdnUrl,
      {bell::HTTPClient::RangeHeader::range(0, OPUS_HEADER_SIZE - 1)});
  if (this->httpConnection->statusCode != 200 && this->httpConnection->statusCode != 206)
    throw std::runtime_error("CDN: invalid HTTP code");

  this->httpConnection->stream().read((char*)header.data(), OPUS_HEADER_SIZE);
  if (this->httpConnection->stream().gcount() != OPUS_HEADER_SIZE ||
      this->httpConnection->totalLength() <= (size_t)(OPUS_HEADER_SIZE + OPUS_FOOTER_PREFFERED))
    throw std::runtime_error("CDN: incomplete header");
  this->totalFileSize =
      this->httpConnection->totalLength() - SPOTIFY_OPUS_HEADER;

  this->decrypt(header.data(), OPUS_HEADER_SIZE, 0);

  // Location must be dividable by 16
  size_t footerStartLocation =
      (this->totalFileSize - OPUS_FOOTER_PREFFERED + SPOTIFY_OPUS_HEADER) -
      (this->totalFileSize - OPUS_FOOTER_PREFFERED + SPOTIFY_OPUS_HEADER) % 16;

  this->footer = std::vector<uint8_t>(
      this->totalFileSize - footerStartLocation + SPOTIFY_OPUS_HEADER);
  this->httpConnection->get(
      cdnUrl, {bell::HTTPClient::RangeHeader::last(footer.size())});

  this->httpConnection->stream().read((char*)footer.data(),
                                      this->footer.size());
  if (this->httpConnection->stream().gcount() != (std::streamsize)this->footer.size())
    throw std::runtime_error("CDN: incomplete footer");

  this->decrypt(footer.data(), footer.size(), footerStartLocation);
      break;
    } catch (...) {
      if (stlinkCspotLog) stlinkCspotLog("opening track: the CDN did not answer, new connection (ms since start)", (long)((esp_timer_get_time() - osT0) / 1000));
      if (intento >= 2) throw;
    }
  }
  this->httpConnection->stream().rdbuf()->setTimeoutMs(2000);   // mod 28b: 4 s once the first block arrives
  this->firstBlock = true;
  {
    long ms = (long)((esp_timer_get_time() - osT0) / 1000);
    if (stlinkCspotLog && ms > 1500) stlinkCspotLog("opening track took (ms)", ms);
  }
  CSPOT_LOG(info, "Header and footer bytes received");
  this->position = 0;
  this->lastRequestPosition = 0;
  this->lastRequestCapacity = 0;
  this->streamOpen = false;   // STLINK mod 19: the connection is clean (header and trailer fully read)
  this->connDirty = false;
}

size_t CDNAudioFile::readBytes(uint8_t* dst, size_t bytes) {
  size_t offsetPosition = position + SPOTIFY_OPUS_HEADER;
  size_t actualFileSize = this->totalFileSize + SPOTIFY_OPUS_HEADER;

  if (position + bytes >= this->totalFileSize) {
    return 0;
  }

  // // Opus tries to read header, use prefetched data
  if (offsetPosition < OPUS_HEADER_SIZE &&
      bytes + offsetPosition <= OPUS_HEADER_SIZE) {
    memcpy(dst, this->header.data() + offsetPosition, bytes);
    position += bytes;
    return bytes;
  }

  // // Opus tries to read footer, use prefetched data
  if (offsetPosition >= (actualFileSize - this->footer.size())) {
    size_t toReadBytes = bytes;

    if ((position + bytes) > this->totalFileSize) {
      // Tries to read outside of bounds, truncate
      toReadBytes = this->totalFileSize - position;
    }

    size_t footerOffset =
        offsetPosition - (actualFileSize - this->footer.size());
    memcpy(dst, this->footer.data() + footerOffset, toReadBytes);

    position += toReadBytes;
    return toReadBytes;
  }

  // Data not in the headers. Make sense of whats going on.
  // Position in bounds :)
  if (offsetPosition >= this->lastRequestPosition &&
      offsetPosition < this->lastRequestPosition + this->lastRequestCapacity) {
    size_t toRead = bytes;

    if ((toRead + offsetPosition) >
        this->lastRequestPosition + lastRequestCapacity) {
      toRead = this->lastRequestPosition + lastRequestCapacity - offsetPosition;
    }

    memcpy(dst, this->httpBuffer.data() + offsetPosition - lastRequestPosition,
           toRead);
    position += toRead;

    return toRead;
  } else {
    size_t requestPosition = (offsetPosition) - ((offsetPosition) % 16);
    if (this->enableRequestMargin && requestPosition > SEEK_MARGIN_SIZE) {
      requestPosition = (offsetPosition - SEEK_MARGIN_SIZE) -
                        ((offsetPosition - SEEK_MARGIN_SIZE) % 16);
      this->enableRequestMargin = false;
    }

    // STLINK mod 13: time each CDN block; >2.5 s is logged
    int64_t stT0 = esp_timer_get_time();
    bool stReopen = false;
    // STLINK mod 19: CONTINUOUS. If the open response continues right where needed, the next block is read
    // from it (no new GET). Otherwise (seek, new track, failure), GET Range from here to the END of the file.
    // STLINK mod 17/18: new connection if it fails or drops (socket timeout 4 s), max. 3 attempts; 200/206 required;
    // if everything fails it returns 0 (end of track: moves to the next one) instead of hanging the thread.
    const size_t fileEnd = this->totalFileSize + SPOTIFY_OPUS_HEADER;   // exclusivo
    bool ok = false;
    struct FastNet { ~FastNet() { stlinkNetMs = 4000; } } fastNet;   // STLINK mod 28b
    for (int intento = 0; intento < 3 && !ok; intento++) {
      stlinkNetMs = (this->firstBlock && intento < 2) ? 2000 : 4000;
      try {
        bool seguido = this->streamOpen && requestPosition == this->streamPos && this->streamPos < this->streamEnd;
        if (!seguido) {
          if (this->streamOpen && this->streamPos < this->streamEnd) this->connDirty = true;   // body left unread
          this->streamOpen = false;
          // STLINK mod 25: while seeking ask for exact 16 KB blocks -> they are read whole and the keep-alive connection stays clean
          size_t reqEnd = fileEnd;
          if (this->seekingMode && requestPosition + SEEK_CHUNK_SIZE < reqEnd) reqEnd = requestPosition + SEEK_CHUNK_SIZE;
          auto hdrs = bell::HTTPClient::Headers{bell::HTTPClient::RangeHeader::range(requestPosition, reqEnd - 1)};
          if (intento == 0 && !this->connDirty && this->httpConnection) {
            try {
              this->httpConnection->get(cdnUrl, hdrs);
            } catch (...) {
              CSPOT_LOG(error, "CDN connection lost, reopening");
              stReopen = true;
              this->httpConnection.reset();
              this->httpConnection = bell::HTTPClient::get(cdnUrl, hdrs);
            }
          } else {
            stReopen = true;
            if (intento > 0 && stlinkCspotLog) stlinkCspotLog("CDN: response cut, new connection (attempt)", intento + 1);
            // STLINK mod 25: close the old connection FIRST (after a jump it still holds the unread rest of the track
            // and fills the network buffers); otherwise the new one failed 1-2 times (~5 s each).
            this->httpConnection.reset();
            this->httpConnection = bell::HTTPClient::get(cdnUrl, hdrs);
          }
          this->connDirty = false;
          int sc = this->httpConnection->statusCode;   // STLINK mod 18: 403/503 from the CDN -> another attempt
          if (sc != 200 && sc != 206) {
            if (stlinkCspotLog) stlinkCspotLog("CDN: invalid HTTP response", sc);
            this->connDirty = true;
            continue;
          }
          size_t cl = this->httpConnection->contentLength();
          if (cl == 0) { this->connDirty = true; continue; }
          this->streamOpen = true;
          this->streamPos = requestPosition;
          this->streamEnd = requestPosition + cl;
        }
        size_t want = this->streamEnd - this->streamPos;
        if (want > this->httpBuffer.size()) want = this->httpBuffer.size();
        this->httpConnection->stream().read((char*)this->httpBuffer.data(), want);
        size_t got = (size_t)this->httpConnection->stream().gcount();
        if (got != want) {
          // cut mid-response: what was received is used (multiple of 16 for AES) and the connection is dropped
          this->streamOpen = false;
          this->connDirty = true;
          got -= got % 16;
          if (got == 0) continue;
        }
        this->lastRequestPosition = this->streamPos;
        this->lastRequestCapacity = got;
        this->streamPos += got;
        if (this->streamPos >= this->streamEnd) this->streamOpen = false;   // complete answer: clean keep-alive
        ok = true;
        if (this->firstBlock) { this->firstBlock = false; this->httpConnection->stream().rdbuf()->setTimeoutMs(4000); }
      } catch (...) {
        this->streamOpen = false;
        this->connDirty = true;
      }
    }
    if (!ok) {
      this->lastRequestCapacity = 0;
      if (stlinkCspotLog) stlinkCspotLog("CDN not answering after 3 attempts: moving to the next track (ms)",
                                         (long)((esp_timer_get_time() - stT0) / 1000));
      return 0;
    }
    {
      long ms = (long)((esp_timer_get_time() - stT0) / 1000);
      if (stlinkCspotLog && (ms > 2500 || stReopen))
        stlinkCspotLog(stReopen ? "CDN: new/reopened GET, 64 KB block took (ms)" : "slow CDN: 64 KB block took (ms)", ms);
    }
    this->decrypt(this->httpBuffer.data(), lastRequestCapacity,

                  this->lastRequestPosition);

    return readBytes(dst, bytes);
  }

  return bytes;
}

size_t CDNAudioFile::getSize() {
  return this->totalFileSize;
}

void CDNAudioFile::decrypt(uint8_t* dst, size_t nbytes, size_t pos) {
  auto calculatedIV = bigNumAdd(audioAESIV, pos / 16);

  this->crypto->aesCTRXcrypt(this->audioKey, calculatedIV, dst, nbytes);
}

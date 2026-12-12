#include "music_download.h"

#include "diag_log.h"
#include "music_browse.h"
#include "network.h"
#include "system_monitor.h"
#include "tls_pool.h"
#include "voice_audio.h"
#include "yandex_music.h"

#include <WiFi.h>
#include <algorithm>
#include <cstring>
#include <new>

namespace {
constexpr size_t ReadBlock = 1536;
constexpr uint32_t StallMs = 3500;
constexpr uint8_t MaxRecoveries = 2;
constexpr uint32_t ReconnectMs = 12000;
constexpr size_t CardReadBlock = 16 * 1024;
constexpr size_t CardFallbackBlock = 4 * 1024;
constexpr size_t NetworkStackReserve = 5 * 1024;
constexpr int CacheWriteFailed = -3;
constexpr size_t CardPrefillBytes = 16 * 1024;
// Allow for the list request and the following media handshake.
constexpr uint32_t CardBrowseReserveMs = YandexBrowseTimeoutMs + 5000;
constexpr uint32_t CardReactionReserveMs = 12000;
constexpr uint32_t ReadAheadStackBytes = 6144;
constexpr size_t ReadAheadBlock = 2048;
}

MusicDownload::MusicDownload(WiFiClientSecure& client, HTTPClient& request, String& url, String& finalUrl,
                             const String& id, uint8_t quality)
    : net(client), http(request), mediaUrl(url), finalMediaUrl(finalUrl), trackId(id), quality(quality) {}

MusicDownload::~MusicDownload() {
    stop();
    if (playback) {
        vStreamBufferDelete(playback);
    }
}

bool MusicDownload::reserve() {
    for (const size_t bytes : {size_t(10240), size_t(6144)}) {
        playback = xStreamBufferCreate(bytes, 1);
        if (playback) {
            bufferBytes = bytes;
            return true;
        }
    }
    return false;
}

bool MusicDownload::begin(const LikedTrack& track, uint32_t duration, uint64_t limit,
                          uint32_t offset, uint32_t length) {
    mediaOffset = offset;
    totalBytes.store(length);
    lastDataAt = millis();
    if (!offset && limit && !cachedMusicBytes(track.id)) {
        const uint32_t capacity = length ? length
            : std::min<uint64_t>(duration ? uint64_t(duration) * 80 + 65536 : 32000000, 100000000);
        if (capacity <= limit) {
            const uint32_t nominalRate = (track.bitrate ? track.bitrate : 320) * 125;
            const uint32_t observedRate = duration && length ? uint64_t(length) * 1000 / duration : 0;
            browseReserveBytes = uint64_t(std::max(nominalRate, observedRate)) * CardBrowseReserveMs / 1000;
            cache.reset(new (std::nothrow) MusicCacheFile);
            if (cache && !cache->beginDownload(track, duration, capacity, limit)) {
                cache.reset();
            }
            readingCard.store(bool(cache));
            failed.store(!cache);
            if (cache) {
                readAheadStarted = xTaskCreate(readAheadTask, "music-read-ahead", ReadAheadStackBytes,
                                               this, 1, nullptr) == pdPASS;
                if (!readAheadStarted) {
                    diagLogf("CACHE read-ahead task unavailable");
                }
            }
        }
    } else if (!limit) {
        diagLogf("CACHE disabled");
    }
    setMusicMediaActive(true);
    scheduled = scheduleMusicDownload(*this);
    if (!scheduled) {
        setMusicMediaActive(false);
    }
    return scheduled;
}

void MusicDownload::finishOnNetworkTask() {
    closeMedia();
    if (largestNetworkRead) {
        diagLogf("MEDIA cache read max=%u bytes, reads over 4 KiB=%u, stack low watermark=%u",
                 largestNetworkRead, largeNetworkReads, unsigned(uxTaskGetStackHighWaterMark(nullptr)));
    }
    if (playbackEnd.load() == -1 && confirmed.load()) {
        publishCache();
    }
    if (!playbackEnd.load()) {
        playbackEnd.store(-2);
    }
    setMusicBrowseBuffering(false);
    setMusicMediaActive(false);
    stopped.store(true);
}

void MusicDownload::stop(bool keepCache) {
    stopping.store(true);
    if (scheduled) {
        wakeMusicNetwork();
        while (!stopped.load()) {
            delay(1);
        }
        scheduled = false;
    }
    if (readAheadStarted) {
        while (!readerFinished.load()) {
            delay(1);
        }
        readAheadStarted = false;
    }
    if (keepCache && confirmed.load() && playbackEnd.load() == -1) {
        publishCache();
    }
    if (growingReads.count || finishedReads.count) {
        diagLogf("CACHE read timing: growing %u reads, %u over 20ms, max %ums; finished %u reads, %u over 20ms, max %ums; empty buffer reads %u",
                 growingReads.count, growingReads.over20ms, growingReads.maxMs,
                 finishedReads.count, finishedReads.over20ms, finishedReads.maxMs, readAheadMisses);
        growingReads = {};
        finishedReads = {};
        readAheadMisses = 0;
    }
    cache.reset();
}

bool MusicDownload::readyToDecode() const {
    if (!readAheadStarted && readingCard.load()) {
        return receivedBytes.load() >= CardPrefillBytes || playbackEnd.load() != 0;
    }
    const size_t ready = xStreamBufferBytesAvailable(playback);
    return ready >= bufferBytes * 3 / 4 || playbackEnd.load() != 0;
}

int MusicDownload::read(uint8_t* dest, size_t size) {
    const bool fromCardBuffer = readAheadStarted && readingCard.load();
    if (fromCardBuffer) {
        // The reader publishes EOF only after queuing its final bytes from the card.
        const int result = cardReadFailed.load() && playbackEnd.load() ? -2 : cardPlaybackEnd.load();
        const size_t count = xStreamBufferReceive(playback, dest, size, 0);
        if (!count && !result) {
            ++readAheadMisses;
        }
        return count ? int(count) : result;
    }
    if (!readAheadStarted) {
        std::lock_guard<std::mutex> lock(sourceLock);
        if (readingCard.load()) {
            const int result = playbackEnd.load();
            const size_t available = receivedBytes.load() - cardReadOffset;
            if (cardReadFailed.load()) {
                return result ? -2 : 0;
            }
            if (!available || !size) {
                return available ? 0 : result;
            }
            const int count = readCardAudio(dest, std::min(size, available));
            return count < 0 && !result ? 0 : count;
        }
    }
    // Read EOF before the queue. The producer publishes it only after its final send.
    const int result = playbackEnd.load();
    const size_t count = xStreamBufferReceive(playback, dest, size, 0);
    return count ? int(count) : result;
}

bool MusicDownload::seek(uint32_t positionMs, uint32_t durationMs, uint32_t& skipMs) {
    std::lock_guard<std::mutex> lock(sourceLock);
    const uint32_t total = totalBytes.load();
    if (!canSeek() || !total || positionMs > musicBufferedSeekLimit(durationMs, receivedBytes.load(), total, tagBytes())) {
        return false;
    }
    uint32_t offset;
    if (!cache->seekDownload(positionMs, durationMs, total, offset, skipMs)) {
        return false;
    }
    // The reader and decoder both use non-blocking queue operations.
    xStreamBufferReset(playback);
    cardReadOffset = offset;
    cardPlaybackEnd.store(0);
    return true;
}

void MusicDownload::readAheadTask(void* argument) {
    auto& download = *static_cast<MusicDownload*>(argument);
    trackTaskStack(ReadAheadStackBytes);
    download.fillPlaybackFromCard();
    untrackTaskStack();
    download.readerFinished.store(true);
    vTaskDelete(nullptr);
}

void MusicDownload::fillPlaybackFromCard() {
    uint8_t block[ReadAheadBlock];
    while (!stopping.load() && readingCard.load()) {
        const size_t space = xStreamBufferSpacesAvailable(playback);
        if (space < sizeof(block) && !playbackEnd.load()) {
            delay(4);
            continue;
        }
        {
            std::lock_guard<std::mutex> lock(sourceLock);
            if (!readingCard.load() || cardReadFailed.load()) {
                return;
            }
            const int result = playbackEnd.load();
            const size_t available = receivedBytes.load() - cardReadOffset;
            if (result && !available) {
                cardPlaybackEnd.store(result);
            } else if (available && space) {
                const int count = readCardAudio(block, std::min({sizeof(block), space, available}));
                if (count < 0) {
                    return;
                }
                if (count > 0) {
                    xStreamBufferSend(playback, block, count, 0);
                }
            }
        }
        delay(cardPlaybackEnd.load() ? 15 : 4);
    }
}

int MusicDownload::readCardAudio(uint8_t* buffer, size_t size) {
    auto& timing = playbackEnd.load() == -1 ? finishedReads : growingReads;
    const auto readStarted = millis();
    const int count = cache->readDownload(buffer, size, cardReadOffset);
    const uint32_t readMs = millis() - readStarted;
    ++timing.count;
    timing.over20ms += readMs > 20;
    timing.maxMs = std::max(timing.maxMs, readMs);
    if (count < 0) {
        cardReadFailed.store(true);
        failed.store(true);
    } else {
        cardReadOffset += count;
    }
    return count;
}

bool MusicDownload::fallbackFromCard() {
    {
        std::lock_guard<std::mutex> lock(sourceLock);
        // The queue may still hold card audio. Resume just after those bytes.
        receivedBytes.store(cardReadOffset);
        readingCard.store(false);
        cache.reset();
    }
    failed.store(true);
    diagLogf("CACHE resuming network playback at %u", received());
    return recover();
}

void MusicDownload::publishCache() {
    if (cache && !cacheFinalized) {
        const uint32_t started = millis();
        const bool saved = cache->completeDownload(musicCacheLimit());
        cacheFinalized = true;
        failed.store(!saved);
        diagLogf("CACHE completed bytes=%u saved=%d duration=%ums", received(), int(saved), millis() - started);
        Serial.printf("Music download complete: %u bytes, cached=%d\n", received(), int(saved));
    }
}

int MusicDownload::readNetwork(uint8_t* dest, size_t size) {
    const uint32_t length = totalBytes.load();
    const uint32_t received = receivedBytes.load();
    if (length && received == length) {
        return -1;
    }
    const int available = net.available();
    if (available > 0) {
        size = std::min(size, size_t(available));
        if (length) {
            size = std::min<size_t>(size, length - received);
        }
        const int got = net.read(dest, size);
        if (got > 0) {
            lastDataAt = millis();
            return got;
        }
    }
    if (!net.connected()) {
        return (length ? received < length : WiFi.status() != WL_CONNECTED) ? -2 : -1;
    }
    return millis() - lastDataAt >= StallMs ? -2 : 0;
}

int MusicDownload::readAndCache(uint8_t* block, size_t size) {
    const int count = readNetwork(block, size);
    if (count > 0) {
        largestNetworkRead = std::max(largestNetworkRead, uint32_t(count));
        largeNetworkReads += size_t(count) > CardFallbackBlock;
        if (!cache->append(block, count)) {
            return CacheWriteFailed;
        }
        const size_t offset = receivedBytes.load();
        if (offset < sizeof(id3Header)) {
            const size_t headerBytes = std::min<size_t>(count, sizeof(id3Header) - offset);
            memcpy(id3Header + offset, block, headerBytes);
            if (offset + headerBytes == sizeof(id3Header)) {
                id3Bytes.store(mp3TagBytes(id3Header));
            }
        }
    }
    return count;
}

// Keep the large allocation out of the frames that reopen TLS or browse music.
__attribute__((noinline)) int MusicDownload::readLargeCachedBlock() {
    uint8_t block[CardReadBlock];
    return readAndCache(block, sizeof(block));
}

__attribute__((noinline)) int MusicDownload::readSmallCachedBlock() {
    uint8_t block[CardFallbackBlock];
    return readAndCache(block, sizeof(block));
}

__attribute__((noinline)) int MusicDownload::readPlaybackBlock() {
    uint8_t block[ReadBlock];
    const int count = readNetwork(block, sizeof(block));
    if (count > 0) {
        xStreamBufferSend(playback, block, count, 0);
    }
    return count;
}

void MusicDownload::closeMedia() {
    net.stop();
    http.end();
}

bool MusicDownload::resumeMedia(uint32_t position) {
    const uint32_t length = totalBytes.load();
    const uint32_t fullLength = mediaOffset + length;
    for (uint8_t attempt = 0; attempt < 2 && !stopping.load() && !replyAudioCancelled(); ++attempt) {
        closeMedia();
        if (attempt && refreshYandexMediaUrl(trackId, quality, mediaUrl) == 200) {
            finalMediaUrl = "";
        }
        const String& url = !finalMediaUrl.isEmpty() ? finalMediaUrl : mediaUrl;
        const uint32_t openStarted = millis();
        const int status = openYandexMedia(net, http, url, position, &finalMediaUrl);
        const uint32_t openMs = millis() - openStarted;
        diagLogf("MEDIA open ms=%u status=%d pos=%u heap=%u max=%u", openMs, status,
                 position, ESP.getFreeHeap(), ESP.getMaxAllocHeap());
        Serial.printf("MEDIA open ms=%u status=%d pos=%u heap=%u max=%u\n", openMs, status,
                      position, ESP.getFreeHeap(), ESP.getMaxAllocHeap());
        uint32_t fullSize = 0;
        if (status == 206 && position && mediaRangeStartsAt(http, position, fullSize)
            && (!length || fullSize == fullLength)) {
            totalBytes.store(fullSize - mediaOffset);
            diagLogf("MEDIA resumed byte=%u", position);
            return true;
        }
        if (status == 200 && !position) {
            const int size = http.getSize();
            if (!length || (size > 0 && uint32_t(size) == length)) {
                if (size > 0) {
                    totalBytes.store(size);
                }
                return true;
            }
        }
        diagLogf("MEDIA range rejected byte=%u status=%d", position, status);
    }
    closeMedia();
    return false;
}

bool MusicDownload::recover() {
    if (recoveries >= MaxRecoveries || stopping.load() || replyAudioCancelled() || !wifiEnabled()) {
        return false;
    }
    ++recoveries;
    pauseForNetwork();
    if (WiFi.status() != WL_CONNECTED) {
        waitingForWifi.store(true);
        WiFi.reconnect();
        const uint32_t start = millis();
        while (!stopping.load() && !replyAudioCancelled() && wifiEnabled()
               && WiFi.status() != WL_CONNECTED && millis() - start < ReconnectMs) {
            delay(50);
        }
        waitingForWifi.store(false);
    }
    resumeAfterNetwork();
    return playbackEnd.load() == 0;
}

void MusicDownload::pauseForNetwork() {
    busy.store(true);
    closeMedia();
}

void MusicDownload::resumeAfterNetwork() {
    if (WiFi.status() != WL_CONNECTED || stopping.load() || replyAudioCancelled()
        || !resumeMedia(received())) {
        playbackEnd.store(-2);
    }
    lastDataAt = millis();
    busy.store(false);
}

void MusicDownload::serviceBrowse() {
    const auto mode = pendingMusicBrowse();
    if (mode == MusicBrowseMode::None) {
        setMusicBrowseBuffering(false);
        return;
    }
    if (mode == MusicBrowseMode::Offline) {
        setMusicBrowseBuffering(false);
        runMusicBrowse(mode);
        return;
    }
    if (mode == MusicBrowseMode::Likes && runMusicBrowse(mode, true)) {
        setMusicBrowseBuffering(false);
        return;
    }
    // A cover never reopens the media socket: the audio buffer is too small to cover two TLS
    // handshakes, so the sync loop fetches it after the download finishes.
    if (mode == MusicBrowseMode::Cover) {
        setMusicBrowseBuffering(false);
        return;
    }
    // The TLS pool reserves contiguous I/O buffers for both the control call and the
    // media reopen, so lists no longer need to wait for the whole download to finish.
    // The audio-ahead reserve gate below keeps playback continuous during the brief pause.
    if (!confirmed.load() || !readyToDecode()) {
        setMusicBrowseBuffering(true);
        return;
    }

    if (readingCard.load()) {
        uint32_t ahead;
        {
            std::lock_guard<std::mutex> lock(sourceLock);
            ahead = receivedBytes.load() - cardReadOffset;
            if (readAheadStarted) {
                ahead += xStreamBufferBytesAvailable(playback);
            }
        }
        const uint32_t reserve = mode == MusicBrowseMode::Reaction || mode == MusicBrowseMode::Cover
            ? uint64_t(browseReserveBytes) * CardReactionReserveMs / CardBrowseReserveMs
            : browseReserveBytes;
        if (ahead < reserve) {
            setMusicBrowseBuffering(true);
            return;
        }
        diagLogf("BROWSE using %u buffered bytes (target %u)", ahead, reserve);
    }
    setMusicBrowseBuffering(false);
    const uint32_t started = millis();
    const uint32_t missesBefore = readAheadMisses;
    // Close the media socket so only one TLS session is live; the pool guarantees the
    // control call a contiguous I/O buffer (no -32512 fragmentation failure). The decoder
    // keeps playing from the read-ahead buffer / SD cache during the brief pause.
    pauseForNetwork();
    runMusicBrowse(mode);
    resumeAfterNetwork();
    const uint32_t elapsed = millis() - started;
    const uint32_t misses = readAheadMisses - missesBefore;
    diagLogf("CONTROL mode=%d ms=%u misses=%u pool=%u heap=%u max=%u", int(mode), elapsed, misses,
             unsigned(tlsPoolUsedSlots()), ESP.getFreeHeap(), ESP.getMaxAllocHeap());
    Serial.printf("CONTROL mode=%d ms=%u misses=%u pool=%u heap=%u max=%u\n", int(mode), elapsed, misses,
                  unsigned(tlsPoolUsedSlots()), ESP.getFreeHeap(), ESP.getMaxAllocHeap());
}

bool MusicDownload::pump() {
    if (stopping.load() || replyAudioCancelled() || playbackEnd.load()) {
        return false;
    }
    const bool cached = readingCard.load();
    if (cached && cardReadFailed.load()) {
        return fallbackFromCard();
    }
    const size_t space = xStreamBufferSpacesAvailable(playback);
    // A paused or slow decoder can fill the queue. This is backpressure, not a CDN stall.
    if (!cached && space < ReadBlock) {
        lastDataAt = millis();
        serviceBrowse();
        return true;
    }
    int count;
    if (cached) {
        if (!networkReadLimit) {
            const auto stackFrame = reinterpret_cast<uintptr_t>(__builtin_frame_address(0));
            const auto stackBase = reinterpret_cast<uintptr_t>(pxTaskGetStackStart(nullptr));
            const bool room = stackFrame >= stackBase + CardReadBlock + NetworkStackReserve;
            networkReadLimit = room ? CardReadBlock : CardFallbackBlock;
            diagLogf("MEDIA cache read limit=%u bytes", unsigned(networkReadLimit));
        }
        count = networkReadLimit == CardReadBlock ? readLargeCachedBlock() : readSmallCachedBlock();
        if (count == CacheWriteFailed) {
            return fallbackFromCard();
        }
    } else {
        count = readPlaybackBlock();
    }
    if (count > 0) {
        receivedBytes.fetch_add(count);
    } else if (count < 0) {
        if (count == -2) {
            diagLogf("MEDIA interrupted byte=%u/%u heap=%u max=%u", received(), total(),
                     ESP.getFreeHeap(), ESP.getMaxAllocHeap());
            if (recover()) {
                return true;
            }
        } else if (!totalBytes.load()) {
            totalBytes.store(receivedBytes.load());
        }
        playbackEnd.store(count);
        return false;
    }
    serviceBrowse();
    return true;
}

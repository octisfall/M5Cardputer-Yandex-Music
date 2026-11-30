#include "music_download.h"

#include "diag_log.h"
#include "music_browse.h"
#include "network.h"
#include "system_monitor.h"
#include "voice_audio.h"
#include "yandex_music.h"

#include <WiFi.h>
#include <algorithm>
#include <new>

namespace {
constexpr size_t ReadBlock = 1536;
constexpr uint32_t StallMs = 3500;
constexpr uint8_t MaxRecoveries = 2;
constexpr uint32_t ReconnectMs = 12000;
#if MUSIC_ONLY
constexpr size_t CardReadBlock = 4096;
constexpr size_t CardPrefillBytes = 16 * 1024;
// Allow for the list request and the following media handshake.
constexpr uint32_t CardBrowseReserveMs = YandexBrowseTimeoutMs + 5000;
constexpr uint32_t ReadAheadStackBytes = 6144;
constexpr size_t ReadAheadBlock = 2048;
#endif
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
#if MUSIC_ONLY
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
#else
        failed.store(!cache.begin(track, duration, capacity, limit));
#endif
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
#if MUSIC_ONLY
    if (playbackEnd.load() == -1 && confirmed.load()) {
        publishCache();
    }
#endif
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
#if MUSIC_ONLY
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
#else
    if (cache.failed()) {
        failed.store(true);
    }
    cache.finish(keepCache && confirmed.load() && playbackEnd.load() == -1);
#endif
}

bool MusicDownload::readyToDecode() const {
#if MUSIC_ONLY
    if (!readAheadStarted && readingCard.load()) {
        return receivedBytes.load() >= CardPrefillBytes || playbackEnd.load() != 0;
    }
#endif
    const size_t ready = xStreamBufferBytesAvailable(playback);
    return ready >= bufferBytes * 3 / 4 || playbackEnd.load() != 0;
}

int MusicDownload::read(uint8_t* dest, size_t size) {
#if MUSIC_ONLY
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
#endif
    // Read EOF before the queue. The producer publishes it only after its final send.
    const int result = playbackEnd.load();
    const size_t count = xStreamBufferReceive(playback, dest, size, 0);
    return count ? int(count) : result;
}

#if MUSIC_ONLY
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
                return;
            }
            if (available && space) {
                const int count = readCardAudio(block, std::min({sizeof(block), space, available}));
                if (count < 0) {
                    return;
                }
                if (count > 0) {
                    xStreamBufferSend(playback, block, count, 0);
                }
            }
        }
        delay(4);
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
        const bool saved = cache->completeDownload(musicCacheLimit());
        cacheFinalized = true;
        failed.store(!saved);
        diagLogf("CACHE completed bytes=%u saved=%d", received(), int(saved));
        Serial.printf("Music download complete: %u bytes, cached=%d\n", received(), int(saved));
    }
}
#endif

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
        const int status = openYandexMedia(net, http, url, position, &finalMediaUrl);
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
#if MUSIC_ONLY
    if (mode == MusicBrowseMode::Offline) {
        setMusicBrowseBuffering(false);
        runMusicBrowse(mode);
        return;
    }
    if (mode == MusicBrowseMode::Likes && runMusicBrowse(mode, true)) {
        setMusicBrowseBuffering(false);
        return;
    }
#endif
    if (!confirmed.load() || !readyToDecode()) {
        setMusicBrowseBuffering(true);
        return;
    }

#if MUSIC_ONLY
    if (readingCard.load()) {
        uint32_t ahead;
        {
            std::lock_guard<std::mutex> lock(sourceLock);
            ahead = receivedBytes.load() - cardReadOffset;
            if (readAheadStarted) {
                ahead += xStreamBufferBytesAvailable(playback);
            }
        }
        if (ahead < browseReserveBytes) {
            setMusicBrowseBuffering(true);
            return;
        }
        diagLogf("BROWSE using %u buffered bytes (target %u)", ahead, browseReserveBytes);
    }
#endif
    setMusicBrowseBuffering(false);
#if !MUSIC_ONLY
    if (mode == MusicBrowseMode::Likes && ESP.getMaxAllocHeap() >= 48u * 1024u
        && runMusicBrowse(mode, true)) {
        return;
    }
#endif
    pauseForNetwork();
    runMusicBrowse(mode);
    resumeAfterNetwork();
}

bool MusicDownload::pump() {
    if (stopping.load() || replyAudioCancelled() || playbackEnd.load()) {
        return false;
    }
#if MUSIC_ONLY
    const bool cached = readingCard.load();
    if (cached && cardReadFailed.load()) {
        return fallbackFromCard();
    }
#else
    constexpr bool cached = false;
#endif
    const size_t space = xStreamBufferSpacesAvailable(playback);
    // A paused or slow decoder can fill the queue. This is backpressure, not a CDN stall.
    if (!cached && space < ReadBlock) {
        lastDataAt = millis();
        serviceBrowse();
        return true;
    }
#if MUSIC_ONLY
    uint8_t block[CardReadBlock];
    const int count = readNetwork(block, cached ? sizeof(block) : ReadBlock);
#else
    // Let a temporarily busy card catch up before reading another network block.
    const uint32_t now = millis();
    if (xStreamBufferBytesAvailable(playback) >= ReadBlock * 3 && !cache.hasRoom(ReadBlock)) {
        if (!cacheWaitAt) {
            cacheWaitAt = now;
        }
        if (now - cacheWaitAt < 180) {
            lastDataAt = now;
            return true;
        }
    } else {
        cacheWaitAt = 0;
    }
    uint8_t block[ReadBlock];
    const int count = readNetwork(block, sizeof(block));
#endif
    if (count > 0) {
#if MUSIC_ONLY
        if (cached) {
            if (!cache->append(block, count)) {
                return fallbackFromCard();
            }
        } else {
            xStreamBufferSend(playback, block, count, 0);
        }
        receivedBytes.fetch_add(count);
#else
        xStreamBufferSend(playback, block, count, 0);
        receivedBytes.fetch_add(count);
        cache.append(block, count);
#endif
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

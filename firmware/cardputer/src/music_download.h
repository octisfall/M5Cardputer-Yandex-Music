#pragma once

#include "mp3_stream.h"
#include "music_cache.h"
#include <atomic>
#include <freertos/stream_buffer.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <mutex>

class MusicDownload : public Mp3Source {
public:
    MusicDownload(WiFiClientSecure& net, HTTPClient& http, String& url, String& finalUrl,
                  const String& id, uint8_t quality);
    ~MusicDownload();
    bool reserve();
    bool begin(const LikedTrack& track, uint32_t duration, uint64_t limit, uint32_t offset, uint32_t length);
    bool pump();
    void finishOnNetworkTask();
    void pauseForNetwork();
    void resumeAfterNetwork();
    void stop(bool keepCache = false);
    int read(uint8_t* dest, size_t size) override;

    void confirmMp3() { confirmed = true; }
    bool readyToDecode() const;
    bool interrupted() const { return playbackEnd.load() == -2; }
    bool busyNow() const { return busy.load(); }
    bool reconnecting() const { return waitingForWifi.load(); }
    uint32_t received() const { return mediaOffset + receivedBytes.load(); }
    uint32_t total() const {
        const uint32_t length = totalBytes.load();
        return length ? mediaOffset + length : 0;
    }
    bool cacheFailed() const {
#if MUSIC_ONLY
        return failed.load();
#else
        return failed.load() || cache.failed();
#endif
    }

private:
    int readNetwork(uint8_t* dest, size_t size);
    bool resumeMedia(uint32_t position);
    bool recover();
    bool fallbackFromCard();
    void publishCache();
#if MUSIC_ONLY
    static void readAheadTask(void* argument);
    void fillPlaybackFromCard();
    int readCardAudio(uint8_t* buffer, size_t size);
#endif
    void closeMedia();
    void serviceBrowse();

    WiFiClientSecure& net;
    HTTPClient& http;
    String& mediaUrl;
    String& finalMediaUrl;
    const String& trackId;
    const uint8_t quality;
#if MUSIC_ONLY
    struct CardReadTiming {
        uint32_t count = 0;
        uint32_t over20ms = 0;
        uint32_t maxMs = 0;
    };
    std::unique_ptr<MusicCacheFile> cache;
    std::mutex sourceLock;
    std::atomic<bool> readingCard{false};
    std::atomic<bool> cardReadFailed{false};
    uint32_t cardReadOffset = 0;
    uint32_t browseReserveBytes = 0;
    CardReadTiming growingReads;
    CardReadTiming finishedReads;
    uint32_t readAheadMisses = 0;
    std::atomic<int> cardPlaybackEnd{0};
    std::atomic<bool> readerFinished{false};
    bool readAheadStarted = false;
    bool cacheFinalized = false;
#else
    MusicCacheWriter cache;
    uint32_t cacheWaitAt = 0;
#endif
    StreamBufferHandle_t playback = nullptr;
    size_t bufferBytes = 0;
    uint32_t mediaOffset = 0;
    std::atomic<uint32_t> receivedBytes{0};
    std::atomic<uint32_t> totalBytes{0};
    std::atomic<int> playbackEnd{0};
    std::atomic<bool> stopping{false};
    std::atomic<bool> stopped{false};
    std::atomic<bool> failed{false};
    std::atomic<bool> busy{false};
    std::atomic<bool> waitingForWifi{false};
    bool scheduled = false;
    std::atomic<bool> confirmed{false};
    uint8_t recoveries = 0;
    uint32_t lastDataAt = 0;
};

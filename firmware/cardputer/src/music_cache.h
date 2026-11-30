#pragma once

#include "voice_audio.h"
#include <memory>

bool listMusicCache(int offset, MusicList& list, bool useIndex = false);
bool trimMusicCache(uint64_t limit);
bool clearMusicCache();
uint32_t musicCacheUsedMB();
bool hasCachedMusic();
uint32_t cachedMusicBytes(const String& id);

// Resuming deeper than the threshold into a track jumps to an estimated byte position instead of
// decoding (or downloading) its whole beginning silently.
constexpr uint32_t MusicSeekThresholdMs = 8000;
constexpr uint32_t MusicSeekMarginMs = 3000;
// Byte offset to start an MP3 of `bytes` bytes at `startMs`, or 0 to read from the top.
uint32_t mp3SeekByte(uint32_t startMs, uint32_t durationMs, uint32_t tag, uint32_t bytes);
// Size of the ID3v2 tag described by the first ten file bytes (`lead`), 0 when there is none.
uint32_t mp3TagBytes(const uint8_t* lead);

class MusicCacheFile {
public:
    MusicCacheFile() = default;
    ~MusicCacheFile();
    MusicCacheFile(const MusicCacheFile&) = delete;
    MusicCacheFile& operator=(const MusicCacheFile&) = delete;
    // `skipMs` returns the silence the decoder still has to skip after a byte jump.
    bool openTrack(int index, const String& id, LikedTrack& track, uint32_t& rate, uint32_t& bytes,
                   uint32_t startMs, uint32_t& duration, uint32_t& skipMs);
    bool beginDownload(const LikedTrack& track, uint32_t duration, uint32_t maxBytes, uint64_t limit);
    bool openMatchingMp3(const String& id, uint32_t bytes, uint32_t startMs, uint32_t duration, uint32_t& skipMs);
    int read(uint8_t* buffer, size_t size);
    int readDownload(uint8_t* buffer, size_t size, uint32_t offset);
    bool append(const uint8_t* buffer, size_t size);
    bool completeDownload(uint64_t limit);

private:
    String destination;
    int downloadFd = -1;
    int playbackFd = -1;
    uint64_t downloadId = 0;
    uint32_t cursor = 0;
    uint32_t end = 0;
    uint32_t written = 0;
    uint32_t maxBytes = 0;
    uint32_t generation = 0;
    bool mounted = false;
    bool pending = false;
    bool persistent = false;
};

// Optional SD copy of the compressed network stream. The producer never waits for the card.
class MusicCacheWriter {
public:
    ~MusicCacheWriter();
    bool begin(const LikedTrack& track, uint32_t duration, uint32_t capacity, uint64_t limit);
    bool hasRoom(size_t bytes) const;
    void append(const uint8_t* data, size_t bytes);
    void finish(bool complete);
    bool failed() const;

private:
    struct Job;
    Job* job = nullptr;
};

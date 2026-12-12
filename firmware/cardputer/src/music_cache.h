#pragma once

#include "voice_audio.h"

bool listMusicCache(int offset, MusicList& list, bool useIndex = false);
bool trimMusicCache(uint64_t limit);
bool clearMusicCache();
uint32_t musicCacheUsedMB();
bool hasCachedMusic();
uint32_t cachedMusicBytes(const String& id);
#if MUSIC_ONLY
namespace lgfx { inline namespace v1 { class LGFXBase; } }
constexpr size_t MaxMusicCoverBytes = 6144;
bool hasMusicCover(const String& id);
bool storeMusicCover(const String& id, const std::vector<uint8_t>& image);
bool drawMusicCover(const String& id, lgfx::LGFXBase& display, int x, int y, int size);
#endif

// Resuming deeper than the threshold into a track jumps to an estimated byte position instead of
// decoding (or downloading) its whole beginning silently.
constexpr uint32_t MusicSeekThresholdMs = 8000;
constexpr uint32_t MusicSeekMarginMs = 3000;
// Byte offset to start an MP3 of `bytes` bytes at `startMs`, or 0 to read from the top.
uint32_t mp3SeekByte(uint32_t startMs, uint32_t durationMs, uint32_t tag, uint32_t bytes);
// Size of the ID3v2 tag described by the first ten file bytes (`lead`), 0 when there is none.
uint32_t mp3TagBytes(const uint8_t* lead);
uint32_t musicBufferedSeekLimit(uint32_t durationMs, uint32_t bytes, uint32_t total, uint32_t tagBytes = 0);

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
    bool seekDownload(uint32_t positionMs, uint32_t durationMs, uint32_t total, uint32_t& offset, uint32_t& skipMs);
    bool seekMp3(uint32_t positionMs, uint32_t durationMs, uint32_t& skipMs);
    bool seekPcm(uint32_t positionMs, uint32_t rate, uint32_t& remaining);
    bool append(const uint8_t* buffer, size_t size);
    bool completeDownload(uint64_t limit);

private:
    bool openPlayback(uint32_t position);

    String destination;
    int downloadFd = -1;
    int playbackFd = -1;
    uint64_t downloadId = 0;
    uint64_t downloadPlayed = 0;
    uint32_t cursor = 0;
    uint32_t end = 0;
    uint32_t written = 0;
    uint32_t maxBytes = 0;
    uint32_t generation = 0;
    bool mounted = false;
    bool pending = false;
    bool persistent = false;
};

#pragma once

#include <Arduino.h>
#include <memory>
#include <vector>

enum class ReplyAudioState { Idle, Loading, Playing, Finished, Failed, Cancelled };
enum class TrackReaction { Unknown, None, Like, Dislike };
enum class WaveAction { Off, Start, Resume, Skip, Finished };

enum class MusicFault { None, Connection, Interrupted, Timeout, InvalidAudio, Output, Cache, Provider, Decoder, Memory };
constexpr uint16_t MusicBitrates[] = {128, 192, 320};

struct LikedTrack {
    String id;
    String title;
    String artist;
    uint16_t bitrate = 0;
    uint16_t availableBitrates[3]{};
    int index = 0;
    int count = 0;
    TrackReaction reaction = TrackReaction::Unknown;
#if MUSIC_ONLY
    String coverUri;
#endif
};

struct MusicListItem {
    String id;
    String title;
    String artist;
    int index = 0;
    bool playable = true;
};

struct MusicList {
    std::vector<MusicListItem> items;
    int offset = 0;
    int total = 0;
    int pageSize = 0;
    bool artists = false;
};

bool requestReplyAudio(const String& id);
bool requestLiveVoice(std::unique_ptr<uint8_t[]>&& recording, size_t size);
void printLiveVoicePlaybackStatus();
bool requestMusicTrack(int index, const String& id, uint8_t quality, uint32_t startMs,
                       WaveAction wave = WaveAction::Off, uint32_t wavePlayedMs = 0);
void setMusicBass(uint8_t level);
void setMusicEqualizer(const int8_t* gains, size_t count);
bool requestOfflineMusic(int index, uint32_t startMs, const String& id = String());
void setMusicCacheSize(uint8_t units);
uint64_t musicCacheLimit();
void beginAudio();
LikedTrack likedTrack();
int likedTrackStatus();
MusicFault musicFault();
uint32_t musicElapsedMs();
uint32_t musicProgressPositionMs();
uint32_t musicDurationMs();
uint32_t musicSeekLimitMs();
bool requestMusicSeek(uint32_t positionMs);
struct MusicTransfer {
    uint32_t bytes;
    uint32_t total;
    bool cacheFailed;
};

MusicTransfer musicTransfer();
void setMusicPlaybackPaused(bool paused);
void cancelReplyAudio();
// Polled by the streaming helpers while they wait for the radio or run a list.
bool replyAudioCancelled();
bool musicReconnecting();
ReplyAudioState replyAudioState();
uint8_t replyAudioLevel();
uint8_t pcmLevel(const int16_t* pcm, size_t count, uint16_t reference);

#pragma once

#include <Arduino.h>
#include <vector>

// Plain data types shared between the Yandex Music client and the firmware that
// plays the tracks. Extracted verbatim from the Hermes M5Cardputer firmware's
// voice_audio.h so the client has no dependency on a particular player.

enum class TrackReaction { Unknown, None, Like, Dislike };
enum class WaveAction { Off, Start, Resume, Skip, Finished };

// Stream quality passed as an index into this table (0 = 128 kbps, 1 = 192, 2 = 320).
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
};

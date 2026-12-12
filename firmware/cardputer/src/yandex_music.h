#pragma once

#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include "voice_audio.h"

bool hasYandexToken();
bool saveYandexToken(const String& token);
bool clearYandexToken();
constexpr uint32_t YandexBrowseTimeoutMs = 13500;
int browseYandexMusic(bool search, const String& query, int offset, MusicList& list);
int browseYandexArtists(bool search, const String& query, MusicList& list);
int browseYandexArtistTracks(const String& artistId, int offset, MusicList& list);
int resolveYandexTrack(int index, const String& id, uint8_t quality, LikedTrack& track,
                       uint32_t& duration, String& mediaUrl);
struct YandexReactionResult {
    int status = 0;
    TrackReaction reaction = TrackReaction::Unknown;
    int likedCount = -1;
    int likedIndex = -1;
    int removedIndex = -1;
};
uint32_t yandexTokenRevision();
bool copyYandexLikesPage(int offset, MusicList& list);
void yandexDropLikesPageCache();
void yandexEnsureTlsHeadroom(bool releaseTracks = false);
void yandexReleasePlaybackCaches();
TrackReaction yandexTrackReaction(const String& id);
TrackReaction yandexTrackReactionCached(const String& id);
bool yandexTrackIdAt(int index, String& id, int* count = nullptr);
YandexReactionResult changeYandexReaction(const String& id, TrackReaction reaction, bool remove,
                                         uint32_t tokenRevision);
int resolveYandexWave(WaveAction action, uint32_t playedMs, uint8_t quality, LikedTrack& track,
                     uint32_t& duration, String& mediaUrl);
int openYandexMedia(WiFiClientSecure& client, HTTPClient& http, const String& url,
                    uint32_t offset = 0, String* finalUrl = nullptr);
int refreshYandexMediaUrl(const String& id, uint8_t quality, String& url);
// Checks a 206 answer: the body starts at `offset`, `length` is the size of the whole file.
int openYandexTrackMedia(WiFiClientSecure& client, HTTPClient& http, String& url,
                         const String& id, uint8_t quality, uint32_t offset = 0, String* finalUrl = nullptr);
bool mediaRangeStartsAt(HTTPClient& http, uint32_t offset, uint32_t& length);
#if MUSIC_ONLY
bool fetchYandexCover(const String& id, String uri, std::vector<uint8_t>& image);
#endif

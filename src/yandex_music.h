#pragma once

#include <HTTPClient.h>
#include <WiFiClientSecure.h>

#include "yandex_music_types.h"

// Cancellation hook, polled while the library waits on the network (My Wave page
// fetches, mostly). Return true to abort the current operation; the caller then
// gets HTTP 503. The library ships a weak default that never cancels, so define
// your own strong definition in the firmware to hook it up to a key press.
bool replyAudioCancelled();

bool hasYandexToken();
bool saveYandexToken(const String& token);
bool clearYandexToken();
int browseYandexMusic(bool search, const String& query, int offset, MusicList& list);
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
bool yandexLikesPageCached(int offset);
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

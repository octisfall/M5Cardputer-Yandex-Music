#pragma once

#include "yandex_music.h"
#include <mutex>

enum class MusicBrowseMode { None, Likes, Search, Offline, Reaction, LikesArtists, SearchArtists, ArtistTracks, Cover };

uint32_t requestMusicBrowse(MusicBrowseMode mode, const String& query, int offset);
void cancelMusicBrowse();
bool takeMusicBrowse(uint32_t request, MusicList& list, int& status);
bool requestMusicReaction(const String& id, TrackReaction reaction, bool remove = false);
bool takeMusicReaction(String& id, YandexReactionResult& result);
#if MUSIC_ONLY
void requestMusicCover(const String& id, const String& uri);
bool takeMusicCover(const String& id);
#endif

// The streaming task lends its transport to the browser while playback reads its local reserve.
std::mutex& musicTransport();
MusicBrowseMode pendingMusicBrowse();
// Set by the streaming task while it fills the card reserve before it can serve a list.
void setMusicBrowseBuffering(bool buffering);
bool musicBrowseBuffering();
void setMusicMediaActive(bool active);
bool musicMediaActive();
bool runMusicBrowse(MusicBrowseMode allowed, bool cachedLikesOnly = false);
bool tryMusicBrowse();

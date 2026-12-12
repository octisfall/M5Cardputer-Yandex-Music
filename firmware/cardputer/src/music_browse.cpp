#include "music_browse.h"
#include "diag_log.h"
#include "music_cache.h"
#include "network.h"
#include "yandex_music.h"

#include <atomic>
#include <utility>
#include <WiFi.h>

namespace {
struct BrowseRequest {
    MusicBrowseMode mode = MusicBrowseMode::None;
    String query;
    int offset = 0;
};
std::mutex browseLock;
std::mutex transport;
std::atomic<bool> browseBuffering{false};
std::atomic<bool> mediaActive{false};
BrowseRequest pending;
uint32_t revision = 0;
bool ready = false;
MusicList result;
int resultStatus = 0;

String reactionId;
TrackReaction reactionAction = TrackReaction::Unknown;
uint32_t reactionRevision = 0;
uint32_t reactionRequestedAt = 0;
bool reactionReady = false;
bool removeReaction = false;
YandexReactionResult reactionResult;
#if MUSIC_ONLY
String coverId, coverUri;
bool coverPending = false;
bool coverReady = false;
#endif
}

uint32_t requestMusicBrowse(MusicBrowseMode mode, const String& query, int offset) {
    std::lock_guard<std::mutex> lock(browseLock);
    pending.mode = mode;
    pending.query = query;
    pending.offset = offset;
    browseBuffering.store(false);
    ready = false;
    result = {};
    ++revision;
    wakeMusicNetwork();
    return revision;
}

void cancelMusicBrowse() {
    std::lock_guard<std::mutex> lock(browseLock);
    ++revision;
    pending = {};
    ready = false;
    result = {};
    browseBuffering.store(false);
}

bool takeMusicBrowse(uint32_t request, MusicList& list, int& status) {
    std::lock_guard<std::mutex> lock(browseLock);
    if (!ready || revision != request) {
        return false;
    }
    list = std::move(result);
    status = resultStatus;
    ready = false;
    return true;
}

bool requestMusicReaction(const String& id, TrackReaction reaction, bool remove) {
    std::lock_guard<std::mutex> lock(browseLock);
    if (!reactionId.isEmpty() || id.isEmpty()) {
        return false;
    }
    reactionId = id;
    reactionAction = reaction;
    removeReaction = remove;
    reactionRevision = yandexTokenRevision();
    reactionRequestedAt = millis();
    wakeMusicNetwork();
    return true;
}

bool takeMusicReaction(String& id, YandexReactionResult& result) {
    std::lock_guard<std::mutex> lock(browseLock);
    if (!reactionReady) {
        return false;
    }
    id = std::move(reactionId);
    reactionId = "";
    result = reactionResult;
    if (reactionRevision != yandexTokenRevision()) {
        result.status = 401;
    }
    reactionReady = false;
    return true;
}

MusicBrowseMode pendingMusicBrowse() {
    std::lock_guard<std::mutex> lock(browseLock);
    if (pending.mode == MusicBrowseMode::Offline) {
        return pending.mode;
    }
    if (reactionAction != TrackReaction::Unknown) {
        return MusicBrowseMode::Reaction;
    }
#if MUSIC_ONLY
    if (pending.mode == MusicBrowseMode::None && coverPending) {
        return MusicBrowseMode::Cover;
    }
#endif
    return pending.mode;
}

#if MUSIC_ONLY
void requestMusicCover(const String& id, const String& uri) {
    std::lock_guard<std::mutex> lock(browseLock);
    coverId = id;
    coverUri = uri;
    coverReady = false;
    coverPending = !id.isEmpty();
    if (coverPending) {
        wakeMusicNetwork();
    }
}

bool takeMusicCover(const String& id) {
    std::lock_guard<std::mutex> lock(browseLock);
    if (coverId != id || !coverReady) {
        return false;
    }
    coverReady = false;
    return true;
}
#endif

void setMusicBrowseBuffering(bool buffering) {
    browseBuffering.store(buffering);
}

bool musicBrowseBuffering() {
    return browseBuffering.load();
}

std::mutex& musicTransport() {
    return transport;
}

void setMusicMediaActive(bool active) {
    mediaActive.store(active);
}

bool musicMediaActive() {
    return mediaActive.load();
}

bool runMusicBrowse(MusicBrowseMode allowed, bool cachedLikesOnly) {
#if MUSIC_ONLY
    if (allowed == MusicBrowseMode::Cover) {
        String id, uri;
        {
            std::lock_guard<std::mutex> lock(browseLock);
            if (!coverPending) {
                return false;
            }
            id = coverId;
            uri = std::move(coverUri);
            coverPending = false;
        }
        bool saved = hasMusicCover(id);
        if (saved) {
            Serial.println("Music cover opened from microSD cache");
        } else if (WiFi.status() == WL_CONNECTED && !replyAudioCancelled()) {
            std::vector<uint8_t> image;
            saved = fetchYandexCover(id, std::move(uri), image) && storeMusicCover(id, image);
        }
        if (saved) {
            std::lock_guard<std::mutex> lock(browseLock);
            if (coverId == id) {
                coverReady = true;
            }
        }
        return true;
    }
#endif
    if (allowed == MusicBrowseMode::Reaction) {
        String id;
        TrackReaction action;
        uint32_t revision;
        bool remove;
        {
            std::lock_guard<std::mutex> lock(browseLock);
            if (reactionAction == TrackReaction::Unknown) {
                return false;
            }
            id = reactionId;
            action = reactionAction;
            revision = reactionRevision;
            remove = removeReaction;
            reactionAction = TrackReaction::Unknown;
        }
        YandexReactionResult response;
        const uint32_t started = millis();
        if (WiFi.status() == WL_CONNECTED) {
            response = changeYandexReaction(id, action, remove, revision);
        } else {
            response.status = 503;
        }
        diagLogf("REACTION ms=%u e2e=%u status=%d heap=%u max=%u", millis() - started,
                 millis() - reactionRequestedAt, response.status, ESP.getFreeHeap(), ESP.getMaxAllocHeap());
        Serial.printf("REACTION ms=%u e2e=%u status=%d heap=%u max=%u\n", millis() - started,
                      millis() - reactionRequestedAt, response.status, ESP.getFreeHeap(), ESP.getMaxAllocHeap());
        std::lock_guard<std::mutex> lock(browseLock);
        reactionResult = response;
        reactionReady = true;
        return true;
    }
    BrowseRequest request;
    MusicList list;
    uint32_t id;
    {
        std::lock_guard<std::mutex> lock(browseLock);
        if (pending.mode == MusicBrowseMode::None || pending.mode != allowed) {
            return false;
        }
        if (cachedLikesOnly && !copyYandexLikesPage(pending.offset, list)) {
            return false;
        }
        id = revision;
        request = std::move(pending);
        pending = {};
    }
    int status;
    const uint32_t started = millis();
    if (request.mode == MusicBrowseMode::Offline) {
        status = listMusicCache(request.offset, list, musicMediaActive()) ? 200 : 507;
    } else if (cachedLikesOnly) {
        status = 200;
    } else if (WiFi.status() != WL_CONNECTED) {
        status = 503;
    } else if (request.mode == MusicBrowseMode::SearchArtists) {
        status = browseYandexArtists(true, request.query, list);
    } else if (request.mode == MusicBrowseMode::LikesArtists) {
        status = browseYandexArtists(false, request.query, list);
    } else if (request.mode == MusicBrowseMode::ArtistTracks) {
        status = browseYandexArtistTracks(request.query, request.offset, list);
    } else {
        status = browseYandexMusic(request.mode == MusicBrowseMode::Search, request.query,
                                  request.offset, list);
    }
    if (request.mode == MusicBrowseMode::Likes || request.mode == MusicBrowseMode::Search) {
        Serial.printf("Music browse %s HTTP %d, %u tracks in %u ms, free heap %u\n",
                      request.mode == MusicBrowseMode::Search ? "search" : "likes", status,
                      unsigned(list.items.size()), millis() - started, ESP.getFreeHeap());
    }
    std::lock_guard<std::mutex> lock(browseLock);
    if (revision == id) {
        result = std::move(list);
        resultStatus = status;
        ready = true;
    }
    return true;
}

bool tryMusicBrowse() {
    const auto mode = pendingMusicBrowse();
    if (mode == MusicBrowseMode::None) {
        return false;
    }
    if (mode == MusicBrowseMode::Offline) {
        return runMusicBrowse(mode);
    }
    // While a track owns the radio, the download task lends it through serviceBrowse().
    if (mediaActive.load()) {
        return false;
    }
    std::unique_lock<std::mutex> lock(transport, std::try_to_lock);
    return lock.owns_lock() && runMusicBrowse(mode);
}

#include "yandex_music.h"
#include "music_cache.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <time.h>
#include <ArduinoJson.h>
#include <MD5Builder.h>
#include <Preferences.h>

#include "yandex_roots.h"

namespace {
constexpr char Api[] = "https://api.music.yandex.net";
constexpr char TokenNamespace[] = "yandex-music";
constexpr int PageSize = 12;
constexpr int SearchSize = 24;
constexpr uint32_t ReactionTtlMs = 30u * 60u * 1000u;
constexpr uint32_t LikesPageTtlMs = 30u * 60u * 1000u;
constexpr uint32_t ReactionRefreshTimeoutMs = 9000;

struct TrackDetails {
    LikedTrack track;
    uint32_t duration = 0;
};

std::vector<uint64_t> likes;
std::vector<uint64_t> dislikes;

constexpr char WaveSeed[] = "user:onyourwave";
constexpr char RotorSession[] = "/rotor/session/";
struct WaveItem {
    TrackDetails details;
    String key;
};

struct WaveSession {
    String id;
    String batch;
    String anchor;
    std::vector<WaveItem> pending;
    std::vector<String> recent;
    size_t next = 0;
    WaveItem current;
    bool started = false;
};
WaveSession wave;
std::vector<TrackDetails> visibleTracks;
std::mutex listLock;
MusicList likesPageList;
std::vector<TrackDetails> likesPageTracks;
uint32_t likesPageAt = 0;
uint32_t likesPageToken = 0;


String accountId;
String sessionToken;
std::atomic<uint32_t> tokenRevision{0};
uint32_t sessionRevision = 0;
uint32_t refreshAt = 0;
uint32_t refreshDislikesAt = 0;
uint32_t browseDeadline = 0;
uint32_t mediaRetryAt = 0;
struct BrowseWindow {
    BrowseWindow() { browseDeadline = millis() + YandexBrowseTimeoutMs; }
    ~BrowseWindow() { browseDeadline = 0; }
};

String readToken() {
    Preferences prefs;
    return prefs.begin(TokenNamespace, true) ? prefs.getString("token") : String();
}

bool startSession() {
    const uint32_t revision = tokenRevision.load();
    String token = readToken();
    if (revision != sessionRevision || token != sessionToken) {
        sessionRevision = revision;
        sessionToken = std::move(token);
        accountId = "";
        likes.clear();
        dislikes.clear();
        wave = {};
        mediaRetryAt = 0;
        visibleTracks.clear();
        refreshAt = refreshDislikesAt = 0;
    }
    return !sessionToken.isEmpty();
}

bool beginRequest(WiFiClientSecure& client, HTTPClient& http, const String& url, unsigned timeout = 0) {
    if (!url.startsWith("https://")) {
        return false;
    }
    client.setCACert(YandexTrustRoots);
    client.setHandshakeTimeout(timeout ? (timeout + 999) / 1000 : 5);
    http.useHTTP10(true);
    http.setConnectTimeout(timeout ? timeout : 5000);
    http.setTimeout(timeout ? timeout : 7000);
    return http.begin(client, url);
}

void logConnectionFailure(WiFiClientSecure& client, int status) {
    if (status < 0) {
        char error[80]{};
        const int tlsError = client.lastError(error, sizeof(error));
        if (tlsError < 0 && status == HTTPC_ERROR_CONNECTION_REFUSED) {
            Serial.printf("Direct music connection HTTP %d, TLS %s, free heap %u\n",
                          status, error, ESP.getFreeHeap());
        } else {
            Serial.printf("Direct music connection HTTP %d, %s, free heap %u\n",
                          status, HTTPClient::errorToString(status).c_str(), ESP.getFreeHeap());
        }
    }
}

bool beginApiRequest(WiFiClientSecure& client, HTTPClient& http, const String& path, unsigned timeout) {
    if (!beginRequest(client, http, String(Api) + path, timeout)) {
        return false;
    }
    http.addHeader("Authorization", "OAuth " + sessionToken);
    http.addHeader("X-Yandex-Music-Client", "YandexMusicAndroid/24023621");
    return true;
}

class YandexResponseClient : public WiFiClientSecure {
public:
    int read() override {
        const int byte = WiFiClientSecure::read();
        if (byte < 0) {
            delay(1);
        }
        return byte;
    }
};

int getJsonWithClient(const String& path, const JsonDocument& filter,
                      JsonDocument& result, const String& form, bool json, uint32_t* retryAt = nullptr) {
    int status = 502;
    for (int attempt = 0; attempt < (browseDeadline ? 2 : 1); ++attempt) {
        const int32_t remaining = static_cast<int32_t>(browseDeadline - millis());
        if (browseDeadline && remaining < 400) {
            break;
        }
        YandexResponseClient client;
        HTTPClient http;
        const unsigned timeout = browseDeadline ? std::min<int32_t>(remaining, 5000) : 0;
        if (!beginApiRequest(client, http, path, timeout)) {
            return 502;
        }
        if (retryAt) {
            const char* headers[] = {"Retry-After"};
            http.collectHeaders(headers, 1);
        }
        if (form.isEmpty()) {
            status = http.GET();
        } else {
            http.addHeader("Content-Type", json ? "application/json" : "application/x-www-form-urlencoded");
            status = http.POST(form);
        }
        if (status == 200) {
            if (filter.isNull()) {
                return 200;
            }
            // Stream's timeout applies to readBytes() independently of the socket.
            client.Stream::setTimeout(timeout ? timeout : 3500);
            const auto error = deserializeJson(result, http.getStream(), DeserializationOption::Filter(filter));
            if (!error) {
                return 200;
            }
            Serial.printf("Yandex Music response parsing: %s, free heap %u\n", error.c_str(), ESP.getFreeHeap());
            result.clear();
            status = 502;
        }
        if (status == 429 && retryAt) {
            const long seconds = http.header("Retry-After").toInt();
            *retryAt = millis() + (seconds > 0 ? std::min<long>(seconds, 86400) * 1000 : 15000);
        }
        logConnectionFailure(client, status);
        if (status > 0 && status != 502 && status != 503 && status != 504) {
            break;
        }
    }
    return status;
}

int getJson(const String& path, const JsonDocument& filter, JsonDocument& result,
            const String& form = String(), bool json = false) {
    return getJsonWithClient(path, filter, result, form, json);
}

String encode(const String& value) {
    constexpr char Hex[] = "0123456789ABCDEF";
    String result;
    result.reserve(value.length() * 3);
    for (uint8_t ch : value) {
        if ((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9')
            || ch == '-' || ch == '_' || ch == '.' || ch == '~') {
            result += char(ch);
        } else {
            result += '%';
            result += Hex[ch >> 4];
            result += Hex[ch & 15];
        }
    }
    return result;
}

String trackId(JsonVariantConst id) {
    String value = id.as<String>();
    const int colon = value.indexOf(':');
    if (colon >= 0) {
        value.remove(colon);
    }
    if (value.isEmpty() || value.length() > 16 || strspn(value.c_str(), "0123456789") != value.length()) {
        return {};
    }
    return value;
}

int ensureAccountId() {
    if (!accountId.isEmpty()) {
        return 200;
    }
    JsonDocument filter;
    filter["result"]["account"]["uid"] = true;
    JsonDocument result;
    const int status = getJson("/account/status", filter, result);
    if (status != 200) {
        return status;
    }
    accountId = trackId(result["result"]["account"]["uid"]);
    return accountId.isEmpty() ? 401 : 200;
}

int nextJsonToken(Stream& input) {
    char byte;
    while (input.readBytes(&byte, 1) == 1) {
        if (byte != ' ' && byte != '\r' && byte != '\n' && byte != '\t') {
            return uint8_t(byte);
        }
    }
    return -1;
}

class ReactionRow {
public:
    explicit ReactionRow(Stream& input) : input(input) {}

    int read() {
        char byte;
        return readBytes(&byte, 1) == 1 ? uint8_t(byte) : -1;
    }

    size_t readBytes(char* dst, size_t size) {
        if (!size) {
            return 0;
        }
        if (!prefix) {
            return input.readBytes(dst, size);
        }
        prefix = false;
        *dst = '{';
        return 1 + input.readBytes(dst + 1, size - 1);
    }

private:
    Stream& input;
    bool prefix = true;
};

bool readReactionIndex(Stream& input, std::vector<uint64_t>& ids, uint32_t deadline) {
    if (!input.find(R"("library")") || !input.find(R"("tracks")")
        || nextJsonToken(input) != ':' || nextJsonToken(input) != '[') {
        return false;
    }
    JsonDocument filter;
    filter["id"] = true;
    JsonDocument row;
    int token = nextJsonToken(input);
    while (token == '{' && static_cast<int32_t>(deadline - millis()) > 0) {
        ReactionRow item(input);
        if (deserializeJson(row, item, DeserializationOption::Filter(filter))) {
            return false;
        }
        const String id = trackId(row["id"]);
        if (!id.isEmpty()) {
            ids.push_back(strtoull(id.c_str(), nullptr, 10));
        }
        token = nextJsonToken(input);
        if (token != ',') {
            return token == ']';
        }
        token = nextJsonToken(input);
        if (token != '{') {
            return false;
        }
    }
    return token == ']';
}

bool retryableRead(int status) {
    return status < 0 || status == 502 || status == 503 || status == 504;
}

int refreshReactions(bool disliked) {
    auto& list = disliked ? dislikes : likes;
    auto& expires = disliked ? refreshDislikesAt : refreshAt;
    if (expires && static_cast<int32_t>(millis() - expires) < 0) {
        return 200;
    }
    const uint32_t started = millis();
    const int accountStatus = ensureAccountId();
    if (accountStatus != 200) {
        return accountStatus;
    }
    const String path = "/users/" + accountId + (disliked ? "/dislikes/tracks" : "/likes/tracks");
    const uint32_t deadline = browseDeadline ? browseDeadline : millis() + ReactionRefreshTimeoutMs;
    std::vector<uint64_t> ids;
    ids.reserve(std::max<size_t>(list.size(), 128));
    int status = 502;
    for (int attempt = 0; attempt < 2; ++attempt) {
        const int32_t remaining = static_cast<int32_t>(deadline - millis());
        if (remaining < 400) {
            break;
        }
        YandexResponseClient client;
        HTTPClient http;
        const auto timeout = std::min<int32_t>(remaining, attempt ? 5000 : 3500);
        if (!beginApiRequest(client, http, path, timeout)) {
            return 502;
        }
        status = http.GET();
        if (status == 200) {
            // Stream's timeout applies to find() and readBytes(), independently of the socket.
            client.Stream::setTimeout(timeout);
            ids.clear();
            if (readReactionIndex(client, ids, deadline)) {
                break;
            }
            Serial.printf("Music %s index incomplete after %u ms, ids=%u\n",
                          disliked ? "dislikes" : "likes", millis() - started, unsigned(ids.size()));
            status = 502;
        } else {
            logConnectionFailure(client, status);
            if (!retryableRead(status)) {
                return status;
            }
        }
    }
    if (sessionRevision != tokenRevision.load()) {
        return 401;
    }
    if (status != 200) {
        return status;
    }
    list.swap(ids);
    if (!disliked) {
        likesPageAt = 0;
    }
    expires = millis() + ReactionTtlMs;
    Serial.printf("Music %s index %u ids in %u ms, free heap %u\n", disliked ? "dislikes" : "likes",
                  unsigned(list.size()), millis() - started, ESP.getFreeHeap());
    return 200;
}

int refreshLikes() { return refreshReactions(false); }

void selectTrackFields(JsonObject filter) {
    filter["id"] = true;
    filter["title"] = true;
    filter["available"] = true;
    filter["durationMs"] = true;
    filter["artists"][0]["name"] = true;
#if MUSIC_ONLY
    filter["coverUri"] = true;
#endif
}

TrackDetails describe(JsonObjectConst row, bool includeUnavailable = false) {
    TrackDetails info;
    if (includeUnavailable || (row["available"] | false)) {
        info.track.id = trackId(row["id"]);
        info.track.title = row["title"] | "Трек без названия";
        for (JsonObjectConst artist : row["artists"].as<JsonArrayConst>()) {
            const char* name = artist["name"] | "";
            if (*name) {
                if (!info.track.artist.isEmpty()) {
                    info.track.artist += ", ";
                }
                info.track.artist += name;
            }
        }
        info.duration = row["durationMs"] | 0U;
#if MUSIC_ONLY
        const char* cover = row["coverUri"] | "";
        if (strlen(cover) <= 192) {
            info.track.coverUri = cover;
        }
#endif
    }
    return info;
}

int queryTracks(const String& form, JsonDocument& result) {
    JsonDocument filter;
    selectTrackFields(filter["result"][0].to<JsonObject>());
    return getJson("/tracks", filter, result, form + "&with-positions=False");
}

void addTrack(TrackDetails&& info, int index, MusicList& list, bool playable = true) {
    if (info.track.id.isEmpty()) {
        return;
    }
    MusicListItem item;
    item.id = info.track.id;
    item.title = info.track.title;
    item.artist = info.track.artist;
    item.index = index;
    item.playable = playable;
    list.items.push_back(std::move(item));
    if (playable) {
        std::lock_guard<std::mutex> lock(listLock);
        visibleTracks.push_back(std::move(info));
    }
}

String xmlValue(const String& xml, const char* key) {
    const String open = String("<") + key + ">";
    const int begin = xml.indexOf(open);
    if (begin < 0) {
        return {};
    }
    const int start = begin + open.length();
    const int end = xml.indexOf(String("</") + key + ">", start);
    return end >= start ? xml.substring(start, end) : String();
}

int getMediaUrl(const String& id, uint8_t quality, LikedTrack& track, String& mediaUrl) {
    if (mediaRetryAt && static_cast<int32_t>(millis() - mediaRetryAt) < 0) {
        return 429;
    }
    mediaRetryAt = 0;
    JsonDocument result;
    JsonDocument filter;
    JsonObject fields = filter["result"][0].to<JsonObject>();
    for (const char* key : {"codec", "preview", "direct", "bitrateInKbps", "downloadInfoUrl"}) {
        fields[key] = true;
    }
    const int status = getJsonWithClient("/tracks/" + id + "/download-info?direct=true",
                                         filter, result, String(), false, &mediaRetryAt);
    if (status != 200) {
        return status;
    }
    String location;
    bool locationDirect = false;
    int distance[] = {INT_MAX, INT_MAX, INT_MAX};
    for (JsonObjectConst row : result["result"].as<JsonArrayConst>()) {
        const char* codec = row["codec"] | "";
        const int kbps = row["bitrateInKbps"] | 0;
        const char* url = row["downloadInfoUrl"] | "";
        const bool direct = row["direct"] | false;
        if (strcmp(codec, "mp3") || (row["preview"] | true) || kbps <= 0 || kbps > 640 || !*url) {
            continue;
        }
        for (size_t i = 0; i < 3; ++i) {
            const int score = std::abs(kbps - MusicBitrates[i]);
            if (score < distance[i] || (score == distance[i] && kbps < track.availableBitrates[i])) {
                distance[i] = score;
                track.availableBitrates[i] = kbps;
                if (i == quality) {
                    location = url;
                    locationDirect = direct;
                }
            }
        }
    }
    if (location.isEmpty()) {
        return 409;
    }
    track.bitrate = track.availableBitrates[quality];
    if (locationDirect) {
        mediaUrl = location;
        return 200;
    }

    // Only the account API receives the token. The signed media request uses its URL alone.
    WiFiClientSecure client;
    HTTPClient http;
    const int xmlStatus = openYandexMedia(client, http, location);
    if (xmlStatus != 200) {
        if (xmlStatus == 429) {
            mediaRetryAt = millis() + 15000;
        }
        return xmlStatus;
    }
    if (http.getSize() > 4096) {
        return 502;
    }
    const String xml = http.getString();
    const String host = xmlValue(xml, "host");
    const String path = xmlValue(xml, "path");
    const String stamp = xmlValue(xml, "ts");
    const String signatureSeed = xmlValue(xml, "s");
    if (host.isEmpty() || strspn(host.c_str(), "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789.-") != host.length()
        || !path.startsWith("/") || stamp.isEmpty() || signatureSeed.isEmpty()) {
        return 502;
    }
    MD5Builder signature;
    signature.begin();
    signature.add(String("XGRlBW9FXlekgbPrRHuSiA") + path.substring(1) + signatureSeed);
    signature.calculate();
    mediaUrl = "https://" + host + "/get-mp3/" + signature.toString() + "/" + stamp + path;
    return 200;
}
}  // namespace

uint32_t yandexTokenRevision() {
    return tokenRevision.load();
}

bool copyYandexLikesPage(int offset, MusicList& list) {
    std::lock_guard<std::mutex> lock(listLock);
    const bool cached = likesPageAt && likesPageToken == tokenRevision.load()
        && static_cast<int32_t>(millis() - likesPageAt) < static_cast<int32_t>(LikesPageTtlMs)
        && offset / PageSize == likesPageList.offset / PageSize;
    if (cached) {
        list = likesPageList;
        visibleTracks = likesPageTracks;
    }
    return cached;
}

bool yandexTrackIdAt(int index, String& id, int* count) {
    if (index < 0 || index >= static_cast<int>(likes.size())) {
        return false;
    }
    id = String(static_cast<unsigned long long>(likes[index]));
    if (count) {
        *count = static_cast<int>(likes.size());
    }
    return true;
}

void yandexDropLikesPageCache() {
    std::lock_guard<std::mutex> lock(listLock);
    likesPageList = MusicList{};
    std::vector<TrackDetails>().swap(likesPageTracks);
    likesPageAt = 0;
    likesPageToken = 0;
}

void yandexEnsureTlsHeadroom(bool releaseTracks) {
    if (ESP.getMaxAllocHeap() >= 40u * 1024u) {
        return;
    }
    yandexDropLikesPageCache();
    if (releaseTracks) {
        std::lock_guard<std::mutex> lock(listLock);
        std::vector<TrackDetails>().swap(visibleTracks);
    }
    Serial.printf("Music freed TLS headroom, heap %u max %u\n",
                  ESP.getFreeHeap(), ESP.getMaxAllocHeap());
}

void yandexReleasePlaybackCaches() {
    {
        std::lock_guard<std::mutex> lock(listLock);
        std::vector<TrackDetails>().swap(visibleTracks);
    }
    yandexDropLikesPageCache();
    Serial.printf("Music released playback caches, heap %u max %u\n",
                  ESP.getFreeHeap(), ESP.getMaxAllocHeap());
}


TrackReaction yandexTrackReaction(const String& id) {
    const uint64_t key = strtoull(id.c_str(), nullptr, 10);
    if (!key || !startSession() || refreshLikes() != 200) {
        return TrackReaction::Unknown;
    }
    if (std::find(likes.begin(), likes.end(), key) != likes.end()) {
        return TrackReaction::Like;
    }
    if (refreshReactions(true) != 200) {
        return TrackReaction::Unknown;
    }
    return std::find(dislikes.begin(), dislikes.end(), key) != dislikes.end()
        ? TrackReaction::Dislike : TrackReaction::None;
}

TrackReaction yandexTrackReactionCached(const String& id) {
    const uint64_t key = strtoull(id.c_str(), nullptr, 10);
    if (!key || !startSession()) {
        return TrackReaction::Unknown;
    }
    if (!refreshAt || static_cast<int32_t>(millis() - refreshAt) >= 0) {
        return TrackReaction::Unknown;
    }
    if (std::find(likes.begin(), likes.end(), key) != likes.end()) {
        return TrackReaction::Like;
    }
    if (refreshDislikesAt && static_cast<int32_t>(millis() - refreshDislikesAt) < 0) {
        return std::find(dislikes.begin(), dislikes.end(), key) != dislikes.end()
            ? TrackReaction::Dislike : TrackReaction::None;
    }
    return TrackReaction::Unknown;
}

YandexReactionResult changeYandexReaction(const String& id, TrackReaction reaction, bool remove,
                                         uint32_t revision) {
    yandexEnsureTlsHeadroom(true);
    YandexReactionResult result;
    result.status = 401;
    if (revision != yandexTokenRevision() || !startSession()) {
        return result;
    }
    const uint64_t key = strtoull(id.c_str(), nullptr, 10);
    if (!key) {
        result.status = 409;
        return result;
    }
    BrowseWindow window;
    if (reaction == TrackReaction::None) {
        result.reaction = yandexTrackReaction(id);
        result.status = result.reaction == TrackReaction::Unknown ? 502 : 200;
        return result;
    }
    result.status = ensureAccountId();
    if (result.status != 200) {
        return result;
    }
    if (revision != yandexTokenRevision()) {
        result.status = 401;
        return result;
    }
    const auto like = std::find(likes.begin(), likes.end(), key);
    const int oldIndex = like == likes.end() ? -1 : like - likes.begin();
    const bool negative = reaction == TrackReaction::Dislike;
    WiFiClientSecure client;
    HTTPClient http;
    const String path = "/users/" + accountId + (negative ? "/dislikes/tracks/" : "/likes/tracks/")
        + (remove ? "remove" : "add-multiple");
    if (!beginApiRequest(client, http, path, 5000)) {
        result.status = 502;
        return result;
    }
    http.addHeader("Content-Type", "application/x-www-form-urlencoded");
    result.status = http.POST("track-ids=" + encode(id));
    Serial.printf("Music reaction %s %s HTTP %d\n", negative ? "dislike" : "like",
                  remove ? "remove" : "add", result.status);
    if (result.status < 200 || result.status >= 300) {
        logConnectionFailure(client, result.status);
        refreshAt = refreshDislikesAt = 0;
        return result;
    }
    result.status = 200;

    // Adding either reaction also removes its opposite in Yandex Music.
    if (refreshAt && (!remove || !negative)) {
        likes.erase(std::remove(likes.begin(), likes.end(), key), likes.end());
    }
    if (refreshDislikesAt && (!remove || negative)) {
        dislikes.erase(std::remove(dislikes.begin(), dislikes.end(), key), dislikes.end());
    }
    if (!remove && (negative ? refreshDislikesAt : refreshAt)) {
        auto& list = negative ? dislikes : likes;
        list.insert(list.begin(), key);
    }
    result.reaction = remove ? TrackReaction::None : reaction;
    {
        std::lock_guard<std::mutex> lock(listLock);
        likesPageAt = 0;
    }
    if (refreshAt) {
        result.likedIndex = result.reaction == TrackReaction::Like ? 0 : -1;
        result.removedIndex = result.likedIndex < 0 ? oldIndex : -1;
        result.likedCount = likes.size();
    }
    return result;
}

bool hasYandexToken() {
    return !readToken().isEmpty();
}

bool saveYandexToken(const String& token) {
    if (token.isEmpty() || token.length() > 384) {
        return false;
    }
    for (uint8_t ch : token) {
        if (ch <= 32 || ch > 126) {
            return false;
        }
    }
    Preferences prefs;
    if (!prefs.begin(TokenNamespace, false) || prefs.putString("token", token) != token.length()) {
        return false;
    }
    tokenRevision.fetch_add(1);
    {
        std::lock_guard<std::mutex> lock(listLock);
        likesPageAt = 0;
    }
    return true;
}

bool clearYandexToken() {
    Preferences prefs;
    if (!prefs.begin(TokenNamespace, false)) {
        return false;
    }
    const bool cleared = prefs.remove("token") || !prefs.isKey("token");
    prefs.end();
    if (cleared) {
        tokenRevision.fetch_add(1);
        std::lock_guard<std::mutex> lock(listLock);
        likesPageAt = 0;
    }
    return cleared;
}

int browseYandexMusic(bool search, const String& query, int offset, MusicList& list) {
    const BrowseWindow window;
    const uint32_t started = millis();
    if (!startSession()) {
        return 401;
    }
    if (!search && copyYandexLikesPage(offset, list)) {
        Serial.printf("Music likes page %d cached, free heap %u\n",
                      list.offset / PageSize + 1, ESP.getFreeHeap());
        return 200;
    }
    yandexEnsureTlsHeadroom(true);
    {
        std::lock_guard<std::mutex> lock(listLock);
        std::vector<TrackDetails>().swap(visibleTracks);
    }
    JsonDocument result;
    if (search) {
        JsonDocument filter;
        selectTrackFields(filter["result"]["tracks"]["results"][0].to<JsonObject>());
        const int status = getJson("/search?type=track&page=0&text=" + encode(query), filter, result);
        if (status != 200) {
            return status;
        }
        for (JsonObjectConst row : result["result"]["tracks"]["results"].as<JsonArrayConst>()) {
            addTrack(describe(row), -1, list);
            if (list.items.size() >= SearchSize) {
                break;
            }
        }
        list.total = list.items.size();
        list.pageSize = SearchSize;
        return 200;
    }

    const int status = refreshLikes();
    if (status != 200) {
        return status;
    }
    list.total = likes.size();
    list.pageSize = PageSize;
    list.offset = std::min(offset, std::max(0, list.total - 1) / PageSize * PageSize);
    const int end = std::min(list.total, list.offset + PageSize);
    if (end <= list.offset) {
        return 200;
    }
    String ids;
    for (int i = list.offset; i < end; ++i) {
        if (!ids.isEmpty()) {
            ids += '&';
        }
        ids += "track-ids=" + String(static_cast<unsigned long long>(likes[i]));
    }
    const int tracksStatus = queryTracks(ids, result);
    if (tracksStatus != 200) {
        return tracksStatus;
    }
    const JsonArrayConst tracks = result["result"].as<JsonArrayConst>();
    if (tracks.isNull()) {
        return 502;
    }
    list.items.reserve(end - list.offset);
    for (int index = list.offset; index < end; ++index) {
        MusicListItem item;
        item.index = index;
        item.id = String(static_cast<unsigned long long>(likes[index]));
        item.title = "Трек недоступен";
        item.playable = false;
        for (JsonObjectConst row : tracks) {
            if (trackId(row["id"]) == item.id) {
                const bool available = row["available"] | false;
                if (available) {
                    addTrack(describe(row), index, list);
                } else {
                    const auto description = describe(row, true);
                    item.title = description.track.title;
                    item.artist = description.track.artist;
                }
                break;
            }
        }
        if (list.items.empty() || list.items.back().index != index) {
            list.items.push_back(std::move(item));
        }
    }
    {
        std::lock_guard<std::mutex> lock(listLock);
        likesPageList = list;
        likesPageTracks = visibleTracks;
        likesPageAt = millis();
        likesPageToken = yandexTokenRevision();
    }
    Serial.printf("Music likes page %d: %u entries, %d total in %u ms, free heap %u\n",
                  list.offset / PageSize + 1, unsigned(list.items.size()), list.total,
                  millis() - started, ESP.getFreeHeap());
    return 200;
}

namespace {
void selectArtistFields(JsonObject filter) {
    filter["id"] = true;
    filter["name"] = true;
}

void addArtist(JsonObjectConst row, MusicList& list) {
    const String id = trackId(row["id"]);
    const char* name = row["name"] | "";
    if (id.isEmpty() || !*name) {
        return;
    }
    MusicListItem item;
    item.id = id;
    item.title = name;
    item.index = static_cast<int>(list.items.size());
    list.items.push_back(std::move(item));
}
}  // namespace

int browseYandexArtists(bool search, const String& query, MusicList& list) {
    const BrowseWindow window;
    const uint32_t started = millis();
    if (!startSession()) {
        return 401;
    }
    yandexEnsureTlsHeadroom(true);
    list.artists = true;
    JsonDocument result;
    JsonDocument filter;
    if (search) {
        selectArtistFields(filter["result"]["artists"]["results"][0].to<JsonObject>());
        const int status = getJson("/search?type=artist&page=0&text=" + encode(query), filter, result);
        if (status != 200) {
            return status;
        }
        const JsonObjectConst artists = result["result"]["artists"];
        for (JsonObjectConst row : artists["results"].as<JsonArrayConst>()) {
            addArtist(row, list);
            if (list.items.size() >= SearchSize) {
                break;
            }
        }
        list.total = static_cast<int>(list.items.size());
        list.pageSize = SearchSize;
        Serial.printf("Music search artists HTTP 200, %u artists in %u ms, free heap %u\n",
                      unsigned(list.items.size()), millis() - started, ESP.getFreeHeap());
        return 200;
    }
    const int accountStatus = ensureAccountId();
    if (accountStatus != 200) {
        return accountStatus;
    }
    JsonObject artist = filter["result"][0].to<JsonObject>();
    selectArtistFields(artist);
    selectArtistFields(artist["artist"].to<JsonObject>());
    const int status = getJson("/users/" + accountId + "/likes/artists", filter, result);
    if (status != 200) {
        return status;
    }
    const JsonArrayConst rows = result["result"].as<JsonArrayConst>();
    if (rows.isNull()) {
        return 502;
    }
    for (JsonObjectConst row : rows) {
        const JsonObjectConst nested = row["artist"];
        addArtist(nested.isNull() ? row : nested, list);
    }
    list.total = static_cast<int>(list.items.size());
    Serial.printf("Music liked artists HTTP 200, %d artists in %u ms, free heap %u\n",
                  list.total, millis() - started, ESP.getFreeHeap());
    return 200;
}

int browseYandexArtistTracks(const String& artistId, int offset, MusicList& list) {
    const BrowseWindow window;
    const uint32_t started = millis();
    if (!startSession() || artistId.isEmpty()) {
        return 401;
    }
    yandexEnsureTlsHeadroom(true);
    {
        std::lock_guard<std::mutex> lock(listLock);
        std::vector<TrackDetails>().swap(visibleTracks);
    }
    JsonDocument result;
    JsonDocument filter;
    selectTrackFields(filter["result"]["tracks"][0].to<JsonObject>());
    filter["result"]["pager"]["total"] = true;
    const int page = offset / PageSize;
    const int status = getJson("/artists/" + encode(artistId) + "/tracks?page=" + String(page)
                               + "&page-size=" + String(PageSize), filter, result);
    if (status != 200) {
        return status;
    }
    const JsonObjectConst pageData = result["result"];
    const JsonArrayConst tracks = pageData["tracks"].as<JsonArrayConst>();
    if (tracks.isNull()) {
        return 502;
    }
    list.offset = page * PageSize;
    list.pageSize = PageSize;
    list.total = pageData["pager"]["total"] | (list.offset + static_cast<int>(tracks.size()));
    int index = list.offset;
    // Keep Yandex's popularity order across pages, including unavailable tracks.
    for (JsonObjectConst row : tracks) {
        addTrack(describe(row, true), index++, list, row["available"] | false);
    }
    Serial.printf("Music artist %s tracks HTTP 200, %u tracks in %u ms, free heap %u\n",
                  artistId.c_str(), unsigned(list.items.size()), millis() - started, ESP.getFreeHeap());
    return 200;
}

int resolveYandexTrack(int index, const String& requestedId, uint8_t quality, LikedTrack& track,
                       uint32_t& duration, String& mediaUrl) {
    if (!startSession()) {
        return 401;
    }
    String id = requestedId;
    int count = 0;
    if (id.isEmpty()) {
        const int status = refreshLikes();
        if (status != 200) {
            if (!retryableRead(status) || index < 0 || size_t(index) >= likes.size()) {
                return status;
            }
            Serial.println("Music using last complete likes index");
        }
        if (likes.empty()) {
            return 422;
        }
        count = likes.size();
        index %= count;
        id = String(static_cast<unsigned long long>(likes[index]));
        track.count = count;
        track.index = index;
    }
    TrackDetails info;
    {
        std::lock_guard<std::mutex> lock(listLock);
        for (const auto& item : visibleTracks) {
            if (item.track.id == id) {
                info = item;
                break;
            }
        }
    }
    if (info.track.id.isEmpty()) {
        JsonDocument result;
        const int status = queryTracks("track-ids=" + encode(id), result);
        if (status != 200) {
            return status;
        }
        info = describe(result["result"][0]);
        if (info.track.id.isEmpty()) {
            return 409;
        }
    }
    const int status = getMediaUrl(id, quality, info.track, mediaUrl);
    if (status == 200) {
        track = std::move(info.track);
        track.count = count;
        track.index = index;
        duration = info.duration;
    }
    return status;
}

#if MUSIC_ONLY
bool fetchYandexCover(const String& id, String uri, std::vector<uint8_t>& image) {
    if (uri.isEmpty() && startSession()) {
        JsonDocument filter, result;
        filter["result"][0]["coverUri"] = true;
        browseDeadline = millis() + 2500;
        const int status = getJson("/tracks", filter, result, "track-ids=" + encode(id));
        browseDeadline = 0;
        if (status == 200) {
            uri = result["result"][0]["coverUri"] | "";
        }
    }
    if (uri.startsWith("https://")) {
        uri.remove(0, 8);
    } else if (uri.startsWith("http://")) {
        uri.remove(0, 7);
    } else if (uri.startsWith("//")) {
        uri.remove(0, 2);
    }
    const int path = uri.indexOf('/');
    const int sizeSeparator = uri.lastIndexOf('/');
    const String host = path > 0 ? uri.substring(0, path) : String();
    const bool yandexCdn = host.endsWith(".yandex.net") || host.endsWith(".yandex.ru")
        || host.endsWith(".yandex.com") || host.endsWith(".yastatic.net");
    if (uri.length() > 192 || !yandexCdn || sizeSeparator <= path
        || strspn(uri.c_str(), "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-._/") < size_t(sizeSeparator)) {
        Serial.printf("Music cover unavailable, URI length %u, host %.64s\n",
                      unsigned(uri.length()), host.c_str());
        return false;
    }
    uri.remove(sizeSeparator + 1);
    uri += "50x50";

    WiFiClientSecure client;
    HTTPClient http;
    if (!beginRequest(client, http, "https://" + uri, 2000)) {
        Serial.printf("Music cover request unavailable, host %.64s\n", host.c_str());
        return false;
    }
    http.addHeader("Accept", "image/jpeg, image/png;q=0.8");
    const int status = http.GET();
    const int size = http.getSize();
    if (status != 200 || size < 4 || size > static_cast<int>(MaxMusicCoverBytes)) {
        Serial.printf("Music cover HTTP %d, bytes %d, host %.64s\n", status, size, host.c_str());
        logConnectionFailure(client, status);
        return false;
    }
    image.resize(size);
    const uint32_t started = millis();
    size_t read = 0;
    while (read < image.size() && millis() - started < 1500 && !replyAudioCancelled()) {
        const int available = client.available();
        if (available > 0) {
            const int got = client.read(image.data() + read, std::min<size_t>(available, image.size() - read));
            if (got > 0) {
                read += got;
            }
        } else if (!client.connected()) {
            break;
        } else {
            delay(1);
        }
    }
    const bool isJpeg = image[0] == 0xff && image[1] == 0xd8;
    const bool isPng = image.size() >= 8 && !memcmp(image.data(), "\x89PNG\r\n\x1a\n", 8);
    if (read != image.size() || (!isJpeg && !isPng)) {
        Serial.printf("Music cover unsupported or incomplete, %u/%d bytes, signature %02X%02X\n",
                      unsigned(read), size, image[0], image[1]);
        image.clear();
        return false;
    }
    Serial.printf("Music cover ready, %s, %u bytes\n", isJpeg ? "JPEG" : "PNG", unsigned(image.size()));
    return true;
}
#endif

namespace {

int postWave(const String& path, const JsonDocument& body, const JsonDocument& filter, JsonDocument& result) {
    String payload;
    serializeJson(body, payload);
    return getJson(String(RotorSession) + path, filter, result, payload, true);
}

void waveFeedback(const char* type, const String& key, uint32_t playedMs = 0) {
    if (wave.id.isEmpty()) {
        return;
    }
    JsonDocument request;
    JsonObject event = request["event"].to<JsonObject>();
    event["type"] = type;
    const time_t now = time(nullptr);
    struct tm utc{};
    char timestamp[25];
    if (gmtime_r(&now, &utc) && strftime(timestamp, sizeof(timestamp), "%Y-%m-%dT%H:%M:%SZ", &utc)) {
        event["timestamp"] = timestamp;
    }
    if (!strcmp(type, "radioStarted")) {
        event["from"] = WaveSeed;
        request["from"] = WaveSeed;
    } else {
        event["trackId"] = key;
        if (!strcmp(type, "skip") || !strcmp(type, "trackFinished")) {
            event["totalPlayedSeconds"] = playedMs / 1000.0f;
        }
    }
    if (!wave.batch.isEmpty()) {
        request["batchId"] = wave.batch;
    }
    const JsonDocument filter;
    JsonDocument result;
    postWave(encode(wave.id) + "/feedback", request, filter, result);
}

void filterWave(JsonObject node) {
    node["radioSessionId"] = true;
    node["batchId"] = true;
    JsonObject track = node["sequence"][0]["track"].to<JsonObject>();
    selectTrackFields(track);
    track["albums"][0]["id"] = true;
}

int nextWaveBatch(bool start) {
    JsonDocument request;
    JsonArray queue = request["queue"].to<JsonArray>();
    if (!start && !wave.anchor.isEmpty()) {
        queue.add(wave.anchor);
    }
    if (start) {
        request["seeds"].to<JsonArray>().add(WaveSeed);
        request["includeTracksInResponse"] = true;
        request["includeWaveModel"] = false;
        request["interactive"] = true;
    }
    JsonDocument filter;
    filterWave(filter.to<JsonObject>());
    filterWave(filter["result"].to<JsonObject>());
    JsonDocument response;
    const int status = postWave(start ? String("new") : encode(wave.id) + "/tracks", request, filter, response);
    Serial.printf("Wave %s HTTP %d\n", start ? "session" : "next page", status);
    if (status != 200) {
        return status;
    }
    JsonObjectConst data = response["result"].as<JsonObjectConst>();
    if (data.isNull()) {
        data = response.as<JsonObjectConst>();
    }
    const JsonArrayConst tracks = data["sequence"];
    if (tracks.isNull()) {
        return 502;
    }
    if (start) {
        wave.id = data["radioSessionId"].as<String>();
        if (wave.id.isEmpty() || wave.id.length() > 160) {
            wave.id = "";
            return 502;
        }
    }
    wave.batch = data["batchId"].as<String>();
    wave.next = 0;
    wave.pending.clear();
    for (JsonObjectConst entry : tracks) {
        const JsonObjectConst row = entry["track"];
        TrackDetails details = describe(row);
        const String id = trackId(row["id"]);
        if (id.isEmpty()) {
            continue;
        }
        String key = id;
        const String album = trackId(row["albums"][0]["id"]);
        if (!album.isEmpty()) {
            key += ":" + album;
        }
        if (row["available"].isNull()) {
            details.track.id = id;
        }
        if (wave.pending.empty() && wave.anchor.isEmpty()) {
            wave.anchor = key;
        }
        if (!details.track.id.isEmpty()
            && std::find(wave.recent.begin(), wave.recent.end(), id) == wave.recent.end()
            && std::none_of(wave.pending.begin(), wave.pending.end(), [&](const WaveItem& item) {
                return item.details.track.id == id;
            })) {
            wave.pending.push_back({std::move(details), std::move(key)});
            if (wave.pending.size() >= 12) {
                break;
            }
        }
    }
    if (start) {
        waveFeedback("radioStarted", String());
    }
    return 200;
}

} // namespace

int resolveYandexWave(WaveAction action, uint32_t playedMs, uint8_t quality, LikedTrack& track,
                     uint32_t& duration, String& mediaUrl) {
    if (!startSession()) {
        return 401;
    }
    if (mediaRetryAt && static_cast<int32_t>(millis() - mediaRetryAt) < 0) {
        return 429;
    }
    const uint32_t waveStart = millis();
    if (action == WaveAction::Start) {
        wave = {};
    } else if (action == WaveAction::Skip || action == WaveAction::Finished) {
        // A skip event only improves the model; waiting for its TLS handshake
        // dominates the switch. Send it for real listens, drop it for fast skips.
        if (wave.started && playedMs >= 3000) {
            const uint32_t t = millis();
            waveFeedback(action == WaveAction::Skip ? "skip" : "trackFinished", wave.current.key, playedMs);
            Serial.printf("Wave feedback skip %u ms, heap %u\n", millis() - t, ESP.getFreeHeap());
        }
        wave.current = {};
        wave.started = false;
    }

    if (wave.current.key.isEmpty()) {
        for (uint8_t attempt = 0; wave.next >= wave.pending.size() && attempt < 3; ++attempt) {
            if (replyAudioCancelled()) {
                return 503;
            }
            const bool start = wave.id.isEmpty();
            const int status = nextWaveBatch(start);
            if (!start && (status == 400 || status == 404 || status == 410)) {
                wave.id = "";
                continue;
            }
            if (!attempt && (status < 0 || status == 502 || status == 503 || status == 504)) {
                delay(350);
                continue;
            }
            if (status != 200) {
                return status == 404 ? 502 : status;
            }
        }
        if (wave.next >= wave.pending.size()) {
            return 503;
        }
        Serial.printf("Wave batch ready %u ms, pending %u, heap %u\n", millis() - waveStart,
                      unsigned(wave.pending.size()), ESP.getFreeHeap());
        wave.current = std::move(wave.pending[wave.next++]);
        wave.anchor = wave.current.key;
        if (wave.recent.size() == 12) {
            wave.recent.erase(wave.recent.begin());
        }
        wave.recent.push_back(wave.current.details.track.id);
    }
    if (wave.current.details.track.title.isEmpty()) {
        JsonDocument response;
        const int status = queryTracks("track-ids=" + encode(wave.current.details.track.id), response);
        if (status != 200) {
            return status;
        }
        auto details = describe(response["result"][0]);
        if (details.track.id != wave.current.details.track.id) {
            return 409;
        }
        wave.current.details = std::move(details);
    }
    track = wave.current.details.track;
    duration = wave.current.details.duration;
    const uint32_t mediaStart = millis();
    const int status = getMediaUrl(track.id, quality, track, mediaUrl);
    Serial.printf("Wave media url %u ms, status %d, heap %u\n", millis() - mediaStart, status, ESP.getFreeHeap());
    if (status == 200 && !wave.started && !replyAudioCancelled()) {
        // trackStarted is analytics; do not spend a TLS round-trip before audio.
        wave.started = true;
    }
    Serial.printf("Wave resolve total %u ms, heap %u\n", millis() - waveStart, ESP.getFreeHeap());
    return status;
}

int openYandexMedia(WiFiClientSecure& client, HTTPClient& http, const String& url,
                    uint32_t offset, String* finalUrl) {
    String location = url;
    const char* headers[] = {"Location", "Content-Range"};
    http.collectHeaders(headers, 2);
    // The ESP32 HTTP client does not follow HTTP 308 automatically.
    for (int redirects = 0; redirects <= 3; ++redirects) {
        if (!beginRequest(client, http, location)) {
            return 502;
        }
        http.useHTTP10(false);
        if (offset) {
            http.addHeader("Range", "bytes=" + String(offset) + "-");
        }
        const int status = http.GET();
        if (status != 301 && status != 302 && status != 303 && status != 307 && status != 308) {
            if (finalUrl && (status == 200 || status == 206)) {
                *finalUrl = location;
            }
            logConnectionFailure(client, status);
            return status;
        }
        location = http.header("Location");
        http.end();
    }
    return 502;
}

int refreshYandexMediaUrl(const String& id, uint8_t quality, String& url) {
    if (!startSession()) {
        return 401;
    }
    LikedTrack track;
    return getMediaUrl(id, quality, track, url);
}

int openYandexTrackMedia(WiFiClientSecure& client, HTTPClient& http, String& url,
                         const String& id, uint8_t quality, uint32_t offset, String* finalUrl) {
    int status = openYandexMedia(client, http, url, offset, finalUrl);
    if (status != 401 && status != 403) {
        return status;
    }
    http.end();
    status = refreshYandexMediaUrl(id, quality, url);
    if (status != 200) {
        return status;
    }
    status = openYandexMedia(client, http, url, offset, finalUrl);
    if (status == 401 || status == 403) {
        http.end();
        return 410;
    }
    return status;
}

bool mediaRangeStartsAt(HTTPClient& http, uint32_t offset, uint32_t& length) {
    unsigned long first = 0;
    unsigned long last = 0;
    unsigned long size = 0;
    const String range = http.header("Content-Range");
    char extra;
    const int bodyBytes = http.getSize();
    if (sscanf(range.c_str(), "bytes %lu-%lu/%lu %c", &first, &last, &size, &extra) != 3
        || first != offset || first >= size || last != size - 1
        || (bodyBytes >= 0 && unsigned(bodyBytes) != size - first)) {
        return false;
    }
    length = size;
    return true;
}

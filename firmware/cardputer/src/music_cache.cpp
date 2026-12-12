#include "music_cache.h"
#include "diag_log.h"
#include "network.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstring>
#include <cstdlib>
#include <utility>
#include <mutex>
#include <new>
#include <fcntl.h>
#include <unistd.h>
#include <SD.h>
#if MUSIC_ONLY
#include <M5GFX.h>
#include <sys/stat.h>
#endif

namespace {

constexpr char Directory[] = "/hermes-music";
constexpr char Pending[] = "/hermes-music/download.part";
constexpr char ReplacementBackup[] = "/hermes-music/replacement.bak";
constexpr char LegacyPending[] = "/hermes-music/incomplete.part";
constexpr uint32_t Magic = 0x31434D48;
constexpr int PageSize = 12;
constexpr uint32_t Mp3 = 1;
constexpr uint32_t CacheCardFrequency = 10000000;
constexpr size_t DownloadWriteBlock = 8 * 1024;
constexpr uint32_t DownloadSyncBytes = 64 * 1024;
std::atomic<uint32_t> usedMB{0};
uint32_t cacheGeneration = 0;

struct Header {
    uint32_t magic = Magic;
    uint32_t rate = 0;
    uint32_t bytes = 0;
    uint32_t reserved = 0;
    uint64_t played = 0;
    uint64_t id = 0;
    char title[192]{};
    char artist[192]{};
};

struct Entry {
    uint64_t id;
    uint64_t played;
    uint32_t size;
    bool mp3;
#if MUSIC_ONLY
    uint16_t coverBytes;
#endif
};

std::mutex indexLock;
std::vector<Entry> cachedEntries;

class Card {
public:
    explicit Card(uint32_t frequency = CacheCardFrequency, uint32_t timeoutMs = UINT32_MAX) : locked(takeCard(timeoutMs)),
        ready(locked && mountCard(frequency)) {}
    ~Card() {
        if (locked) {
            unmountCard();
            releaseCard();
        }
    }
    explicit operator bool() const { return ready; }
private:
    bool locked;
    bool ready;
};

String fileName(uint64_t id, bool mp3) {
    char name[48];
    snprintf(name, sizeof(name), "%s/%llu.%s", Directory, static_cast<unsigned long long>(id), mp3 ? "mp3c" : "pcm");
    return String(name);
}

#if MUSIC_ONLY
constexpr char CoverPending[] = "/hermes-music/cover.part";
constexpr char CurrentCover[] = "/hermes-music/current.cover";
uint64_t currentCoverId = 0;

String coverName(uint64_t id) {
    char name[48];
    snprintf(name, sizeof(name), "%s/%llu.cover", Directory, static_cast<unsigned long long>(id));
    return String(name);
}

uint16_t coverFileSize(const String& path) {
    struct stat info{};
    return stat((String(CardMountPath) + path).c_str(), &info) == 0
        && S_ISREG(info.st_mode) && info.st_size >= 4 && info.st_size <= MaxMusicCoverBytes ? info.st_size : 0;
}

bool hasTrackFile(uint64_t id) {
    return SD.exists(fileName(id, true)) || SD.exists(fileName(id, false));
}

bool pendingTrackMatches(uint64_t id) {
    File file = SD.open(Pending);
    uint64_t pendingId = 0;
    return file && file.seek(offsetof(Header, id))
        && file.read(reinterpret_cast<uint8_t*>(&pendingId), sizeof(pendingId)) == sizeof(pendingId)
        && pendingId == id;
}

void removeCoverIfOrphan(uint64_t id) {
    if (!hasTrackFile(id)) {
        const String path = coverName(id);
        if (SD.exists(path)) {
            SD.remove(path);
        }
    }
}
#endif

uint64_t numericId(const char* text) {
    const size_t length = std::strlen(text);
    if (!length || length > 16 || std::strspn(text, "0123456789") != length) {
        return 0;
    }
    return std::strtoull(text, nullptr, 10);
}

bool readHeader(File& file, Header& header) {
    return file && file.read(reinterpret_cast<uint8_t*>(&header), sizeof(header)) == sizeof(header)
        && header.magic == Magic && header.bytes > 0 && header.bytes <= 1800U * 48000 * 2
        && (header.reserved == Mp3 || (header.reserved == 0 && header.rate >= 8000
                                      && header.rate <= 48000 && !(header.bytes & 1)))
        && header.title[sizeof(header.title) - 1] == 0 && header.artist[sizeof(header.artist) - 1] == 0
        && file.size() == sizeof(header) + header.bytes;
}

bool cachedMp3Header(const String& path, uint64_t id) {
    File file = SD.open(path);
    Header header;
    return readHeader(file, header) && header.id == id && header.reserved == Mp3;
}

bool recoverReplacement() {
    if (!SD.exists(ReplacementBackup)) {
        return true;
    }
    File backup = SD.open(ReplacementBackup);
    Header header;
    const bool valid = readHeader(backup, header) && header.id && header.reserved == Mp3;
    backup.close();
    if (!valid) {
        return false;
    }
    const String target = fileName(header.id, true);
    if (cachedMp3Header(target, header.id)) {
        return SD.remove(ReplacementBackup);
    }
    return (!SD.exists(target) || SD.remove(target)) && SD.rename(ReplacementBackup, target);
}

std::vector<Entry> scan(uint64_t& used, uint64_t& latest) {
    recoverReplacement();
    std::vector<Entry> entries;
    used = 0;
    latest = 0;
    File directory = SD.open(Directory);
    if (!directory || !directory.isDirectory()) {
        return entries;
    }
    for (;;) {
        File file = directory.openNextFile();
        if (!file) {
            break;
        }
        if (file.isDirectory()) {
            continue;
        }
        String name = file.name();
        const bool mp3 = name.endsWith(".mp3c");
        if (!mp3 && !name.endsWith(".pcm")) {
            continue;
        }
        name.remove(name.length() - (mp3 ? 5 : 4));
        const uint64_t id = numericId(name.c_str());
        Header header;
        if (id && readHeader(file, header) && header.id == id && (header.reserved == Mp3) == mp3) {
            const uint32_t size = file.size();
            used += size;
            latest = std::max(latest, header.played);
#if MUSIC_ONLY
            const uint16_t coverBytes = mp3 || !SD.exists(fileName(id, true)) ? coverFileSize(coverName(id)) : 0;
            used += coverBytes;
            entries.push_back({id, header.played, size, mp3, coverBytes});
#else
            entries.push_back({id, header.played, size, mp3});
#endif
        }
    }
    return entries;
}

bool oldestFirst(const Entry& left, const Entry& right) {
    return left.played == right.played ? left.id < right.id : left.played < right.played;
}

void publish(const std::vector<Entry>& entries, uint64_t used) {
    std::lock_guard<std::mutex> lock(indexLock);
    cachedEntries = entries;
    usedMB.store(used / 1000000);
}

void orderForOffline(std::vector<Entry>& entries) {
    std::sort(entries.begin(), entries.end(), [](const Entry& left, const Entry& right) {
        return left.id == right.id ? left.mp3 > right.mp3 : left.id > right.id;
    });
    entries.erase(std::unique(entries.begin(), entries.end(), [](const Entry& left, const Entry& right) {
        return left.id == right.id;
    }), entries.end());
}

bool makeRoom(std::vector<Entry>& entries, uint64_t& used, uint64_t incoming, uint64_t limit,
              uint64_t replacing = 0) {
    if (incoming > limit) {
        return false;
    }
    if (used <= limit - incoming) {
        return true;
    }
    std::sort(entries.begin(), entries.end(), oldestFirst);
    auto entry = entries.begin();
    while (entry != entries.end() && used > limit - incoming) {
        if (entry->id != replacing && SD.remove(fileName(entry->id, entry->mp3))) {
            used -= entry->size;
#if MUSIC_ONLY
            const uint64_t id = entry->id;
            const uint16_t coverBytes = entry->coverBytes;
            entry = entries.erase(entry);
            if (hasTrackFile(id)) {
                for (auto& sibling : entries) {
                    if (sibling.id == id) {
                        sibling.coverBytes += coverBytes;
                        break;
                    }
                }
            } else {
                used -= coverBytes;
                removeCoverIfOrphan(id);
            }
#else
            entry = entries.erase(entry);
#endif
        } else {
            ++entry;
        }
    }
    return used <= limit - incoming;
}

void touch(File& file, uint64_t played) {
    if (file.seek(offsetof(Header, played))) {
        file.write(reinterpret_cast<const uint8_t*>(&played), sizeof(played));
    }
}

void copyLabel(char* out, size_t size, const String& input) {
    size_t length = std::min(size - 1, size_t(input.length()));
    if (length < input.length()) {
        while (length && (uint8_t(input[length]) & 0xC0) == 0x80) {
            --length;
        }
    }
    std::memcpy(out, input.c_str(), length);
    out[length] = 0;
}

}  // namespace

uint32_t musicCacheUsedMB() {
    return usedMB.load();
}

bool hasCachedMusic() {
    std::lock_guard<std::mutex> lock(indexLock);
    return !cachedEntries.empty();
}

#if MUSIC_ONLY
bool hasMusicCover(const String& id) {
    const uint64_t key = numericId(id.c_str());
    Card card;
    return key && card && (coverFileSize(coverName(key))
        || (currentCoverId == key && coverFileSize(CurrentCover)));
}

bool storeMusicCover(const String& id, const std::vector<uint8_t>& image) {
    const uint64_t key = numericId(id.c_str());
    if (!key || image.size() < 4 || image.size() > MaxMusicCoverBytes) {
        return false;
    }
    Card card;
    if (!card || (!SD.exists(Directory) && !SD.mkdir(Directory))) {
        return false;
    }
    const bool paired = hasTrackFile(key) || pendingTrackMatches(key);
    const String target = paired ? coverName(key) : String(CurrentCover);
    if (coverFileSize(target) && (paired || currentCoverId == key)) {
        return true;
    }
    if (SD.exists(CoverPending)) {
        SD.remove(CoverPending);
    }
    File file = SD.open(CoverPending, FILE_WRITE);
    const size_t written = file ? file.write(image.data(), image.size()) : 0;
    file.close();
    if (written != image.size() || (SD.exists(target) && !SD.remove(target))
        || !SD.rename(CoverPending, target)) {
        SD.remove(CoverPending);
        return false;
    }
    if (paired) {
        std::lock_guard<std::mutex> lock(indexLock);
        auto entry = std::find_if(cachedEntries.begin(), cachedEntries.end(),
                                  [key](const Entry& track) { return track.id == key && track.mp3; });
        if (entry == cachedEntries.end()) {
            entry = std::find_if(cachedEntries.begin(), cachedEntries.end(),
                                 [key](const Entry& track) { return track.id == key; });
        }
        if (entry != cachedEntries.end()) {
            entry->coverBytes = written;
            uint64_t used = 0;
            for (const auto& track : cachedEntries) {
                used += track.size + track.coverBytes;
            }
            usedMB.store(used / 1000000);
        }
    } else {
        currentCoverId = key;
    }
    Serial.printf("Music cover saved to microSD, %u bytes\n", unsigned(written));
    return true;
}

bool drawMusicCover(const String& id, lgfx::LGFXBase& display, int x, int y, int size) {
    const uint64_t key = numericId(id.c_str());
    if (!key) {
        return false;
    }
    std::unique_ptr<uint8_t[]> image;
    size_t bytes = 0;
    const uint32_t started = micros();
    {
        Card card(CacheCardFrequency, 16);
        if (!card) {
            return false;
        }
        File file = SD.open(coverName(key));
        if (!file && currentCoverId == key) {
            file = SD.open(CurrentCover);
        }
        bytes = file.size();
        if (bytes < 4 || bytes > MaxMusicCoverBytes) {
            return false;
        }
        image.reset(new (std::nothrow) uint8_t[bytes]);
        if (!image || file.read(image.get(), bytes) != bytes) {
            return false;
        }
    }
    // Let audio read from the card while the UI decodes and pushes pixels to the display.
    const uint32_t decoding = micros();
    const float scale = size / 50.0f;
    bool drawn = false;
    if (image[0] == 0xff && image[1] == 0xd8) {
        drawn = display.drawJpg(image.get(), bytes, x, y, size, size, 0, 0, scale);
    } else if (bytes >= 8 && !memcmp(image.get(), "\x89PNG\r\n\x1a\n", 8)) {
        drawn = display.drawPng(image.get(), bytes, x, y, size, size, 0, 0, scale);
        display.releasePngMemory();
    }
    diagLogf("COVER bytes=%u read=%luus draw=%luus ok=%d", unsigned(bytes),
             static_cast<unsigned long>(decoding - started), static_cast<unsigned long>(micros() - decoding), drawn);
    return drawn;
}
#endif

uint32_t cachedMusicBytes(const String& id) {
    const uint64_t key = numericId(id.c_str());
    if (!key) {
        return 0;
    }
    std::lock_guard<std::mutex> lock(indexLock);
    uint32_t fallback = 0;
    for (const auto& entry : cachedEntries) {
        if (entry.id == key) {
            const uint32_t bytes = entry.size - sizeof(Header);
            if (entry.mp3) {
                return bytes;
            }
            fallback = bytes;
        }
    }
    return fallback;
}

namespace {
void removePending() {
    if (SD.exists(Pending)) {
#if MUSIC_ONLY
        File file = SD.open(Pending);
        uint64_t id = 0;
        if (file && file.seek(offsetof(Header, id))) {
            file.read(reinterpret_cast<uint8_t*>(&id), sizeof(id));
        }
        file.close();
#endif
        SD.remove(Pending);
#if MUSIC_ONLY
        if (id) {
            removeCoverIfOrphan(id);
        }
#endif
    }
    if (SD.exists(LegacyPending)) {
        SD.remove(LegacyPending);
    }
#if MUSIC_ONLY
    if (SD.exists(CoverPending)) {
        SD.remove(CoverPending);
    }
#endif
}
}

// "Off" (limit 0) only stops new downloads: the tracks already kept stay available offline.
bool trimMusicCache(uint64_t limit) {
    Card card;
    if (!card) {
        publish({}, 0);
        return false;
    }
    uint64_t used, latest;
    auto entries = scan(used, latest);
    const bool trimmed = !limit || makeRoom(entries, used, 0, limit);
    // Maintenance runs on the audio task between playback jobs.
    removePending();
    publish(entries, used);
    return trimmed;
}

bool clearMusicCache() {
    Card card;
    if (!card) {
        return false;
    }
    if (!recoverReplacement()) {
        return false;
    }
    ++cacheGeneration;
#if MUSIC_ONLY
    if (SD.exists(CurrentCover)) {
        SD.remove(CurrentCover);
    }
    currentCoverId = 0;
#endif
    uint64_t used, latest;
    bool removedAll = true;
    for (const auto& entry : scan(used, latest)) {
        if (!SD.remove(fileName(entry.id, entry.mp3))) {
            removedAll = false;
            continue;
        }
#if MUSIC_ONLY
        removeCoverIfOrphan(entry.id);
#endif
    }
    if (removedAll) {
        publish({}, 0);
    } else {
        const auto kept = scan(used, latest);
        publish(kept, used);
    }
    return removedAll;
}

bool listMusicCache(int offset, MusicList& list, bool useIndex) {
    Card card;
    if (!card) {
        if (!useIndex) {
            publish({}, 0);
        }
        return false;
    }
    std::vector<Entry> entries;
    if (useIndex) {
        std::lock_guard<std::mutex> lock(indexLock);
        entries = cachedEntries;
    } else {
        uint64_t used, latest;
        entries = scan(used, latest);
        publish(entries, used);
    }
    orderForOffline(entries);
    list.total = entries.size();
    list.pageSize = PageSize;
    list.offset = std::min(offset, std::max(0, list.total - 1) / PageSize * PageSize);
    for (int i = list.offset; i < std::min(list.total, list.offset + PageSize); ++i) {
        const auto& entry = entries[i];
        File file = SD.open(fileName(entry.id, entry.mp3));
        Header header;
        if (readHeader(file, header)) {
            MusicListItem item;
            item.id = String(static_cast<unsigned long long>(entry.id));
            item.title = header.title;
            item.artist = header.artist;
            item.index = i;
            list.items.push_back(std::move(item));
        }
    }
    return true;
}

MusicCacheFile::~MusicCacheFile() {
    if (mounted) {
        Card card;
        if (card) {
            if (downloadFd >= 0) {
                close(downloadFd);
            }
            if (playbackFd >= 0) {
                close(playbackFd);
            }
            if (pending) {
                SD.remove(Pending);
#if MUSIC_ONLY
                removeCoverIfOrphan(downloadId);
#endif
            }
            releaseMountedCard();
        }
    }
}

uint32_t mp3TagBytes(const uint8_t* lead) {
    if (memcmp(lead, "ID3", 3) || ((lead[6] | lead[7] | lead[8] | lead[9]) & 0x80)) {
        return 0;
    }
    const uint32_t size = (uint32_t(lead[6]) << 21) | (uint32_t(lead[7]) << 14) | (uint32_t(lead[8]) << 7)
        | lead[9];
    return 10 + size + ((lead[5] & 0x10) ? 10 : 0);
}

uint32_t mp3SeekByte(uint32_t startMs, uint32_t durationMs, uint32_t tag, uint32_t bytes) {
    // Constant bitrate is assumed: the position is exact for it and close enough for variable bitrate.
    if (startMs < MusicSeekThresholdMs || (startMs >= durationMs || durationMs - startMs <= MusicSeekMarginMs) || bytes <= tag + 4096) {
        return 0;
    }
    const uint64_t offset = tag + uint64_t(startMs - MusicSeekMarginMs) * (bytes - tag) / durationMs;
    return offset + 2048 < bytes ? offset : 0;
}

uint32_t musicBufferedSeekLimit(uint32_t durationMs, uint32_t bytes, uint32_t total, uint32_t tagBytes) {
    if (!durationMs || total <= tagBytes || bytes <= tagBytes) {
        return 0;
    }
    const uint32_t downloadedMs = uint64_t(std::min(bytes, total) - tagBytes) * durationMs / (total - tagBytes);
    const uint32_t reserveMs = bytes >= total ? 250 : 2000;
    return downloadedMs > reserveMs ? downloadedMs - reserveMs : 0;
}

static uint32_t seekCachedMp3(File& file, uint32_t bytes, uint32_t startMs, uint32_t duration, uint32_t& skipMs) {
    skipMs = startMs;
    if (!mp3SeekByte(startMs, duration, 0, bytes)) {
        return 0;
    }
    uint8_t lead[10]{};
    const uint32_t tag = file.seek(sizeof(Header)) && file.read(lead, sizeof(lead)) == sizeof(lead)
        ? mp3TagBytes(lead) : 0;
    const uint32_t offset = mp3SeekByte(startMs, duration, tag, bytes);
    if (offset) {
        skipMs = MusicSeekMarginMs;
    }
    return offset;
}

bool MusicCacheFile::openTrack(int index, const String& id, LikedTrack& track, uint32_t& rate, uint32_t& bytes,
                              uint32_t startMs, uint32_t& duration, uint32_t& skipMs) {
    skipMs = startMs;
    Card card;
    if (!card) {
        return false;
    }
    uint64_t used, latest;
    std::vector<Entry> entries;
    if (id.isEmpty()) {
        entries = scan(used, latest);
        publish(entries, used);
    } else {
        std::lock_guard<std::mutex> lock(indexLock);
        entries = cachedEntries;
        latest = 0;
        for (const auto& entry : entries) {
            latest = std::max(latest, entry.played);
        }
    }
    orderForOffline(entries);
    track.count = entries.size();
    if (!id.isEmpty()) {
        const uint64_t key = numericId(id.c_str());
        const auto match = std::find_if(entries.begin(), entries.end(), [key](const Entry& entry) {
            return entry.id == key;
        });
        if (match == entries.end()) {
            return false;
        }
        index = match - entries.begin();
    }
    if (index < 0 || size_t(index) >= entries.size()) {
        return false;
    }
    const auto& entry = entries[index];
    destination = fileName(entry.id, entry.mp3);
    File file = SD.open(destination, "r+");
    const bool writable = bool(file);
    if (!file) {
        file = SD.open(destination);
    }
    Header header;
    if (!readHeader(file, header) || header.id != entry.id) {
        return false;
    }
    rate = entry.mp3 ? 0 : header.rate;
    duration = entry.mp3 ? header.rate : uint64_t(header.bytes) * 500 / rate;
    const uint32_t skip = rate
        ? std::min<uint64_t>(header.bytes - 2, uint64_t(startMs) * rate / 1000 * 2)
        : seekCachedMp3(file, header.bytes, startMs, duration, skipMs);
    if (writable) {
        touch(file, latest + 1);
    }
    cursor = sizeof(header) + skip;
    end = sizeof(header) + header.bytes;
    bytes = header.bytes - skip;
    track.id = String(static_cast<unsigned long long>(entry.id));
    track.title = header.title;
    track.artist = header.artist;
    track.index = index;
    track.count = entries.size();
    generation = cacheGeneration;
    retainMountedCard();
    mounted = true;
    return true;
}

bool MusicCacheFile::beginDownload(const LikedTrack& track, uint32_t duration, uint32_t limitBytes,
                                   uint64_t limit) {
    const uint64_t id = numericId(track.id.c_str());
    if (!id || !limitBytes) {
        diagLogf("CACHE invalid metadata idLength=%u capacity=%u", unsigned(track.id.length()), limitBytes);
        return false;
    }
    Card card;
    if (!card) {
        diagLogf("CACHE card mount failed");
        return false;
    }
    if (!SD.exists(Directory) && !SD.mkdir(Directory)) {
        diagLogf("CACHE directory failed errno=%d", errno);
        return false;
    }
    // Refresh the index while the track is still loading. This also picks up a swapped card.
    uint64_t used, latest;
    const auto entries = scan(used, latest);
    publish(entries, used);
    destination = fileName(id, true);
    downloadId = id;
    downloadPlayed = latest + 1;
    generation = cacheGeneration;
    persistent = limit != 0;
    if (SD.exists(Pending) && !SD.remove(Pending)) {
        diagLogf("CACHE stale temporary file errno=%d", errno);
        return false;
    }
    Header header;
    header.id = id;
    header.rate = duration;
    header.bytes = limitBytes;
    header.reserved = Mp3;
    header.played = downloadPlayed;
    copyLabel(header.title, sizeof(header.title), track.title);
    copyLabel(header.artist, sizeof(header.artist), track.artist);
    char path[sizeof(CardMountPath) + sizeof(Pending) - 1];
    snprintf(path, sizeof(path), "%s%s", CardMountPath, Pending);
    const int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0666);
    if (fd < 0) {
        diagLogf("CACHE temporary file open failed errno=%d", errno);
        return false;
    }
    if (write(fd, &header, sizeof(header)) != sizeof(header)) {
        diagLogf("CACHE temporary header write failed errno=%d", errno);
        close(fd);
        SD.remove(Pending);
        return false;
    }
    downloadFd = fd;
    maxBytes = limitBytes;
    pending = true;
    retainMountedCard();
    mounted = true;
    return true;
}

int MusicCacheFile::read(uint8_t* buffer, size_t size) {
    if (!mounted || cursor >= end) {
        return 0;
    }
    Card card;
    if (!card || generation != cacheGeneration || !openPlayback(cursor)) {
        return -2;
    }
    const int received = ::read(playbackFd, buffer, std::min<size_t>(size, end - cursor));
    if (received <= 0) {
        return -2;
    }
    cursor += received;
    return received;
}

bool MusicCacheFile::openMatchingMp3(const String& id, uint32_t bytes, uint32_t startMs,
                                     uint32_t duration, uint32_t& skipMs) {
    const uint64_t key = numericId(id.c_str());
    if (!key || !bytes || cachedMusicBytes(id) != bytes) {
        return false;
    }
    Card card;
    if (!card) {
        return false;
    }
    destination = fileName(key, true);
    File file = SD.open(destination);
    Header header;
    if (!readHeader(file, header) || header.id != key || header.reserved != Mp3 || header.bytes != bytes) {
        return false;
    }
    const uint32_t offset = seekCachedMp3(file, bytes, startMs, duration ? duration : header.rate, skipMs);
    cursor = sizeof(header) + offset;
    end = sizeof(header) + bytes;
    generation = cacheGeneration;
    retainMountedCard();
    mounted = true;
    return true;
}

bool MusicCacheFile::append(const uint8_t* bytes, size_t count) {
    if (downloadFd < 0 || count > maxBytes - written) {
        return false;
    }
    const uint32_t previous = written;
    while (count) {
        // Let the read-ahead task take the card lock between writes.
        Card card;
        if (!card || generation != cacheGeneration) {
            return false;
        }
        const size_t block = std::min(count, DownloadWriteBlock);
        const auto sent = write(downloadFd, bytes, block);
        if (sent != static_cast<ssize_t>(block)) {
            diagLogf("CACHE write failed at %u: %d/%u errno=%d", written,
                     int(sent), unsigned(block), errno);
            return false;
        }
        written += block;
        bytes += block;
        count -= block;
    }
    const bool sync = previous / DownloadSyncBytes != written / DownloadSyncBytes;
    if (sync) {
        Card card;
        if (!card || generation != cacheGeneration) {
            return false;
        }
        if (fsync(downloadFd) != 0) {
            diagLogf("CACHE sync failed at %u errno=%d", written, errno);
            return false;
        }
    }
    return true;
}

int MusicCacheFile::readDownload(uint8_t* buffer, size_t size, uint32_t offset) {
    Card card;
    if (!card) {
        return -2;
    }
    if (offset >= written) {
        return 0;
    }
    size = std::min<size_t>(size, written - offset);
    const off_t position = sizeof(Header) + offset;
    if (downloadFd >= 0) {
        const auto received = pread(downloadFd, buffer, size, position);
        return received > 0 ? int(received) : -2;
    }
    if (!openPlayback(position)) {
        return -2;
    }
    const auto received = ::read(playbackFd, buffer, size);
    return received > 0 ? int(received) : -2;
}

bool MusicCacheFile::seekDownload(uint32_t positionMs, uint32_t durationMs, uint32_t total,
                                 uint32_t& offset, uint32_t& skipMs) {
    Card card;
    if (!card || generation != cacheGeneration) {
        return false;
    }
    const uint32_t header = sizeof(Header);
    if (downloadFd < 0 && !openPlayback(header)) {
        return false;
    }
    const int fd = downloadFd >= 0 ? downloadFd : playbackFd;
    offset = 0;
    skipMs = positionMs;
    if (mp3SeekByte(positionMs, durationMs, 0, total)) {
        uint8_t lead[10];
        const uint32_t tag = pread(fd, lead, sizeof(lead), header) == sizeof(lead) ? mp3TagBytes(lead) : 0;
        offset = mp3SeekByte(positionMs, durationMs, tag, total);
        if (offset) {
            skipMs = MusicSeekMarginMs;
        }
    }
    if (downloadFd >= 0) {
        return offset < written;
    }
    return lseek(playbackFd, header + offset, SEEK_SET) == header + offset;
}

bool MusicCacheFile::seekMp3(uint32_t positionMs, uint32_t durationMs, uint32_t& skipMs) {
    uint32_t offset;
    if (!seekDownload(positionMs, durationMs, end - sizeof(Header), offset, skipMs)) {
        return false;
    }
    cursor = sizeof(Header) + offset;
    return true;
}

bool MusicCacheFile::seekPcm(uint32_t positionMs, uint32_t rate, uint32_t& remaining) {
    Card card;
    if (!card || generation != cacheGeneration) {
        return false;
    }
    const uint32_t position = sizeof(Header) + uint64_t(positionMs) * rate / 1000 * 2;
    if (position >= end || !openPlayback(position) || lseek(playbackFd, position, SEEK_SET) != position) {
        return false;
    }
    cursor = position;
    remaining = end - cursor;
    return true;
}

bool MusicCacheFile::openPlayback(uint32_t position) {
    if (playbackFd >= 0) {
        return true;
    }
    const String path = String(CardMountPath) + (pending ? String(Pending) : destination);
    const int fd = open(path.c_str(), O_RDONLY);
    if (fd < 0) {
        return false;
    }
    if (lseek(fd, position, SEEK_SET) != position) {
        close(fd);
        return false;
    }
    playbackFd = fd;
    return true;
}

bool MusicCacheFile::completeDownload(uint64_t limit) {
    if (downloadFd < 0 || !written || !persistent || !limit) {
        return false;
    }
    Card card;
    if (!card) {
        return false;
    }
    if (generation != cacheGeneration) {
        return false;
    }
    if (lseek(downloadFd, offsetof(Header, bytes), SEEK_SET) != offsetof(Header, bytes)
        || write(downloadFd, &written, sizeof(written)) != sizeof(written)) {
        return false;
    }
    const int fd = downloadFd;
    downloadFd = -1;
    if (close(fd) != 0 || !recoverReplacement()) {
        return false;
    }

    const size_t fileBytes = sizeof(Header) + written;
    std::vector<Entry> entries;
    {
        std::lock_guard<std::mutex> lock(indexLock);
        entries = cachedEntries;
    }
    uint64_t used = 0;
    uint64_t oldSize = 0;
    for (const auto& entry : entries) {
        if (entry.id == downloadId) {
            oldSize += entry.size;
#if MUSIC_ONLY
            oldSize += entry.coverBytes;
#endif
        } else {
            used += entry.size;
        }
#if MUSIC_ONLY
        used += entry.id != downloadId ? entry.coverBytes : 0;
#endif
    }
#if MUSIC_ONLY
    const String cover = coverName(downloadId);
    if (currentCoverId == downloadId && !SD.exists(cover) && SD.rename(CurrentCover, cover)) {
        currentCoverId = 0;
    }
    const uint16_t coverBytes = coverFileSize(cover);
#else
    constexpr uint16_t coverBytes = 0;
#endif
    if (!makeRoom(entries, used, fileBytes + coverBytes, limit, downloadId)) {
        publish(entries, used + oldSize);
        return false;
    }
    publish(entries, used + oldSize);

    if (SD.exists(destination)) {
        const bool preserved = cachedMp3Header(destination, downloadId)
            ? SD.rename(destination, ReplacementBackup)
            : SD.remove(destination);
        if (!preserved) {
            return false;
        }
    }
    if (!SD.rename(Pending, destination)) {
        recoverReplacement();
        return false;
    }
    pending = false;
    recoverReplacement();
    const String legacy = fileName(downloadId, false);
    const bool legacyRemoved = !SD.exists(legacy) || SD.remove(legacy);
    entries.erase(std::remove_if(entries.begin(), entries.end(), [&](const Entry& entry) {
        if (entry.id != downloadId) {
            return false;
        }
        if (entry.mp3 || legacyRemoved) {
            return true;
        }
        used += entry.size;
        return false;
    }), entries.end());
#if MUSIC_ONLY
    entries.push_back({downloadId, downloadPlayed, uint32_t(fileBytes), true, coverBytes});
#else
    entries.push_back({downloadId, downloadPlayed, uint32_t(fileBytes), true});
#endif
    publish(entries, used + fileBytes + coverBytes);
    return true;
}

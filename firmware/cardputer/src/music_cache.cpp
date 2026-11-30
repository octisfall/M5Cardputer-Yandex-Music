#include "music_cache.h"
#include "diag_log.h"
#include "network.h"
#include "system_monitor.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstring>
#include <cstdlib>
#include <new>
#include <utility>
#include <mutex>
#include <fcntl.h>
#include <unistd.h>
#include <SD.h>
#include <freertos/stream_buffer.h>

namespace {

constexpr char Directory[] = "/hermes-music";
constexpr char Pending[] = "/hermes-music/download.part";
constexpr char ReplacementBackup[] = "/hermes-music/replacement.bak";
constexpr char LegacyPending[] = "/hermes-music/incomplete.part";
constexpr uint32_t Magic = 0x31434D48;
constexpr int PageSize = 12;
constexpr uint32_t Mp3 = 1;
constexpr uint32_t CacheCardFrequency = 10000000;
constexpr uint32_t DownloadSyncBytes = 64 * 1024;
std::atomic<uint32_t> usedMB{0};
std::atomic<bool> cacheWriterBusy{false};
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
};

std::mutex indexLock;
std::vector<Entry> cachedEntries;

class Card {
public:
    explicit Card(uint32_t frequency = CacheCardFrequency) : locked(takeCard(UINT32_MAX)),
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
    for (File file = directory.openNextFile(); file; file = directory.openNextFile()) {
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
            entries.push_back({id, header.played, size, mp3});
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
    std::sort(entries.begin(), entries.end(), oldestFirst);
    auto entry = entries.begin();
    while (entry != entries.end() && used > limit - incoming) {
        if (entry->id != replacing && SD.remove(fileName(entry->id, entry->mp3))) {
            used -= entry->size;
            entry = entries.erase(entry);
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
        SD.remove(Pending);
    }
    if (SD.exists(LegacyPending)) {
        SD.remove(LegacyPending);
    }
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
    if (!cacheWriterBusy.load()) {
        removePending();
    }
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
    uint64_t used, latest;
    std::vector<Entry> kept;
    for (const auto& entry : scan(used, latest)) {
        if (SD.remove(fileName(entry.id, entry.mp3))) {
            used -= entry.size;
        } else {
            kept.push_back(entry);
        }
    }
    publish(kept, used);
    return kept.empty();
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
    uint64_t latest = 0;
    {
        std::lock_guard<std::mutex> lock(indexLock);
        for (const auto& entry : cachedEntries) {
            latest = std::max(latest, entry.played);
        }
    }
    destination = fileName(id, true);
    downloadId = id;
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
    header.played = latest + 1;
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
    if (!card) {
        return -2;
    }
    File file = SD.open(destination);
    if (!file || !file.seek(cursor)) {
        return -2;
    }
    const int received = file.read(buffer, std::min<size_t>(size, end - cursor));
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
        // Let the read-ahead task take the card lock between sectors.
        Card card;
        if (!card || generation != cacheGeneration) {
            return false;
        }
        // Arduino SD uses a different SPI command for multi-sector writes.
        const size_t block = std::min<size_t>(count, 512);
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
    if (playbackFd < 0) {
        const String path = String(CardMountPath) + (pending ? String(Pending) : destination);
        const int fd = open(path.c_str(), O_RDONLY);
        if (fd < 0) {
            return -2;
        }
        if (lseek(fd, position, SEEK_SET) != position) {
            close(fd);
            return -2;
        }
        playbackFd = fd;
    }
    const auto received = ::read(playbackFd, buffer, size);
    return received > 0 ? int(received) : -2;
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
    uint64_t used, latest;
    auto entries = scan(used, latest);
    uint64_t oldSize = 0;
    for (const auto& entry : entries) {
        if (entry.id == downloadId) {
            oldSize += entry.size;
        }
    }
    used -= oldSize;
    if (!makeRoom(entries, used, fileBytes, limit, downloadId)) {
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
    if (SD.exists(legacy)) {
        SD.remove(legacy);
    }
    entries = scan(used, latest);
    publish(entries, used);
    return true;
}

struct MusicCacheWriter::Job {
    enum class State { Writing, Commit, Discard };
    static constexpr size_t QueueBytes = 6144;
    static constexpr uint32_t StackBytes = 6144;

    static void run(void* argument) {
        trackTaskStack(StackBytes);
        auto* job = static_cast<Job*>(argument);
        job->writeFile();
        cacheWriterBusy.store(false);
        job->release();
        untrackTaskStack();
        vTaskDelete(nullptr);
    }

    void writeFile() {
        MusicCacheFile file;
        if (state.load() == State::Discard) {
            return;
        }
        if (!file.beginDownload(track, duration, capacity, limit)) {
            state.store(State::Discard);
            return;
        }
        diagLogf("CACHE temporary file ready");
        // Keep each FatFs write within one SD sector to use the single-block SPI path.
        uint8_t block[512];
        uint32_t written = 0;
        while (state.load() != State::Discard) {
            // Sample completion before receiving: a commit publishes all prior sends.
            const auto beforeRead = state.load();
            const size_t count = xStreamBufferReceive(queue, block, sizeof(block), pdMS_TO_TICKS(30));
            if (count) {
                if (state.load() == State::Discard || !file.append(block, count)) {
                    state.store(State::Discard);
                    break;
                }
                written += count;
            } else if (beforeRead == State::Commit) {
                const bool saved = file.completeDownload(musicCacheLimit());
                diagLogf("CACHE completed bytes=%u saved=%d", written, int(saved));
                if (!saved) {
                    state.store(State::Discard);
                }
                break;
            }
        }
        if (state.load() == State::Discard) {
            diagLogf("CACHE dropped bytes=%u", written);
        }
    }

    void release() {
        if (references.fetch_sub(1) == 1) {
            vStreamBufferDelete(queue);
            delete this;
        }
    }

    LikedTrack track;
    uint32_t duration = 0;
    uint32_t capacity = 0;
    uint64_t limit = 0;
    StreamBufferHandle_t queue = nullptr;
    std::atomic<State> state{State::Writing};
    std::atomic<unsigned> references{2};
};

MusicCacheWriter::~MusicCacheWriter() {
    finish(false);
}

bool MusicCacheWriter::begin(const LikedTrack& track, uint32_t duration, uint32_t capacity, uint64_t limit) {
    // Reserve headroom for TLS records and Wi-Fi. Audio already owns its buffers.
    if (ESP.getFreeHeap() < 28u * 1024u || ESP.getMaxAllocHeap() < 8u * 1024u) {
        diagLogf("CACHE low heap=%u max=%u", ESP.getFreeHeap(), ESP.getMaxAllocHeap());
        return false;
    }
    if (cacheWriterBusy.exchange(true)) {
        diagLogf("CACHE writer busy");
        return false;
    }
    Job* next = new (std::nothrow) Job;
    if (next) {
        next->queue = xStreamBufferCreate(Job::QueueBytes, 1);
        if (next->queue) {
            next->track = track;
            next->duration = duration;
            next->capacity = capacity;
            next->limit = limit;
            if (xTaskCreate(Job::run, "hermes-cache", Job::StackBytes, next, 1, nullptr) == pdPASS) {
                job = next;
                return true;
            }
            vStreamBufferDelete(next->queue);
        }
        delete next;
    }
    cacheWriterBusy.store(false);
    diagLogf("CACHE could not start writer heap=%u max=%u", ESP.getFreeHeap(), ESP.getMaxAllocHeap());
    return false;
}

bool MusicCacheWriter::hasRoom(size_t bytes) const {
    return !job || job->state.load() != Job::State::Writing
        || xStreamBufferSpacesAvailable(job->queue) >= bytes;
}

void MusicCacheWriter::append(const uint8_t* data, size_t bytes) {
    if (!job || job->state.load() != Job::State::Writing) {
        return;
    }
    if (xStreamBufferSpacesAvailable(job->queue) < bytes) {
        job->state.store(Job::State::Discard);
        diagLogf("CACHE queue full");
        return;
    }
    xStreamBufferSend(job->queue, data, bytes, 0);
}

bool MusicCacheWriter::failed() const {
    return job && job->state.load() == Job::State::Discard;
}

void MusicCacheWriter::finish(bool complete) {
    if (!job) {
        return;
    }
    auto writing = Job::State::Writing;
    job->state.compare_exchange_strong(writing, complete ? Job::State::Commit : Job::State::Discard);
    job->release();
    job = nullptr;
}

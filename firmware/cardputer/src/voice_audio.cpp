#include "diag_log.h"
#include "voice_audio.h"
#include "mp3_stream.h"
#include "music_cache.h"
#include "music_browse.h"
#include "music_download.h"
#include "network.h"
#include "system_monitor.h"
#include "tls_roots.h"
#include "yandex_music.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <memory>
#include <new>
#include <utility>
#include <HTTPClient.h>
#include <M5Cardputer.h>
#include <WiFiClientSecure.h>

namespace {

constexpr char TtsUrl[] = "https://example.invalid/cardputer/v1/tts/";
constexpr char LiveVoiceUrl[] = "https://example.invalid/cardputer/v1/voice";
constexpr uint32_t ReadTimeoutMs = 5000;
constexpr size_t ChunkSamples = 1536;
constexpr size_t LiveVoiceChunkSamples = 3072;
constexpr size_t MusicChunkSamples = 2048;
#if MUSIC_ONLY
// The ESP32-S3 Wi-Fi and TCP/IP tasks run on core 0.
constexpr int MusicAudioCore = 1;
constexpr int MusicAudioPriority = 3;
#endif
constexpr size_t MeterSteps = 3;
constexpr uint8_t Channel = 0;
std::atomic<ReplyAudioState> state{ReplyAudioState::Idle};
std::atomic<bool> cancelled{false};
std::atomic<uint8_t> level{0};
char requestedId[17];
std::unique_ptr<uint8_t[]> liveRecording;
size_t liveRecordingSize = 0;
std::atomic<int> liveLastResult{-1};
std::atomic<uint32_t> liveLastGapCount{0};
std::atomic<uint32_t> liveLastMaxGap{0};
std::atomic<bool> liveLastFullyBuffered{false};
int requestedTrack = -1;
bool requestedOffline = false;
uint8_t directQuality = 0;
WaveAction requestedWave = WaveAction::Off;
uint32_t wavePlayedMs = 0;
std::atomic<uint8_t> musicBass{0};
String directTrackId;
TaskHandle_t audioTask = nullptr;
std::atomic<uint8_t> cacheUnits{3};
std::atomic<bool> cacheMaintenance{false};
uint32_t musicStartMs = 0;
LikedTrack track;
std::atomic<int> musicStatus{0};
std::atomic<MusicFault> fault{MusicFault::None};
std::atomic<uint32_t> musicElapsed{0};
std::atomic<uint32_t> musicDuration{0};
std::atomic<uint32_t> transferBytes{0};
std::atomic<uint32_t> transferTotal{0};
std::atomic<uint32_t> transferTagBytes{0};
std::atomic<bool> transferCacheFailed{false};
std::atomic<bool> musicPlaybackPaused{false};
std::atomic<bool> musicWaitingForWifi{false};
enum class SeekMode { Off, Cached, Download };
std::atomic<SeekMode> musicSeekMode{SeekMode::Off};
constexpr uint32_t NoMusicSeek = UINT32_MAX;
std::atomic<uint32_t> musicSeekTarget{NoMusicSeek};

bool readExact(WiFiClient& stream, uint8_t* bytes, size_t count) {
    uint32_t lastRead = millis();
    while (count && !cancelled.load()) {
        const int available = stream.available();
        const int got = available > 0 ? stream.read(bytes, std::min(count, size_t(available))) : 0;
        if (got > 0) {
            bytes += got;
            count -= got;
            lastRead = millis();
        } else if (!stream.connected() || millis() - lastRead >= ReadTimeoutMs) {
            return false;
        } else {
            delay(1);
        }
    }
    return count == 0;
}

uint32_t little32(const uint8_t* bytes) {
    return uint32_t(bytes[0]) | (uint32_t(bytes[1]) << 8)
        | (uint32_t(bytes[2]) << 16) | (uint32_t(bytes[3]) << 24);
}

struct PcmFormat {
    uint32_t rate = 0;
    uint32_t bytes = 0;
};

bool readWavHeader(WiFiClient& stream, PcmFormat& pcm, int contentLength) {
    uint8_t header[12];
    if (!readExact(stream, header, sizeof(header)) || memcmp(header, "RIFF", 4)
        || memcmp(header + 8, "WAVE", 4)) {
        return false;
    }
    const uint32_t riffSize = little32(header + 4);
    if (riffSize < 36 || (contentLength >= 0 && uint64_t(riffSize) + 8 > uint32_t(contentLength))) {
        return false;
    }
    uint32_t remaining = riffSize - 4;
    while (remaining >= 8 && readExact(stream, header, 8)) {
        remaining -= 8;
        const uint32_t size = little32(header + 4);
        if (uint64_t(size) + (size & 1) > remaining) {
            return false;
        }
        if (!memcmp(header, "data", 4)) {
            pcm.bytes = size;
            return pcm.rate != 0 && size != 0 && !(size & 1);
        }

        uint32_t skip = size + (size & 1);
        remaining -= skip;
        if (!memcmp(header, "fmt ", 4)) {
            uint8_t format[16];
            if (size < sizeof(format) || !readExact(stream, format, sizeof(format))
                || format[0] != 1 || format[1] != 0 || format[2] != 1 || format[3] != 0
                || format[12] != 2 || format[13] != 0 || format[14] != 16 || format[15] != 0) {
                return false;
            }
            pcm.rate = little32(format + 4);
            if (pcm.rate < 8000 || pcm.rate > 48000) {
                return false;
            }
            skip -= sizeof(format);
        }
        uint8_t scratch[128];
        while (skip) {
            const size_t amount = std::min<size_t>(skip, sizeof(scratch));
            if (!readExact(stream, scratch, amount)) {
                return false;
            }
            skip -= amount;
        }
    }
    return false;
}

int readPcm(WiFiClient& stream, uint8_t* buffer, size_t size) {
    const int available = stream.available();
    if (available > 0) {
        const int read = stream.read(buffer, std::min(size, size_t(available)));
        if (read > 0) {
            return read;
        }
    }
    return stream.connected() ? 0 : -1;
}

int readPcm(MusicCacheFile& stream, uint8_t* buffer, size_t size) {
    const int got = stream.read(buffer, size);
    return got ? got : -1;
}

int readPcm(Mp3Stream& stream, uint8_t* buffer, size_t size) {
    return stream.read(buffer, size);
}

template <class AudioInput>
uint32_t inputProgress(const AudioInput&) {
    return 0;
}

uint32_t inputProgress(const Mp3Stream& input) {
    return input.receivedBytes();
}

bool seekAudio(WiFiClient&, uint32_t, uint32_t, PcmFormat&) {
    return false;
}

bool seekAudio(MusicCacheFile& file, uint32_t position, uint32_t, PcmFormat& pcm) {
    return file.seekPcm(position, pcm.rate, pcm.bytes);
}

bool seekAudio(Mp3Stream& stream, uint32_t position, uint32_t duration, PcmFormat&) {
    return stream.seek(position, duration);
}

struct EqBand {
    float b0 = 1, b1 = 0, b2 = 0, a1 = 0, a2 = 0;
    float x1 = 0, x2 = 0, y1 = 0, y2 = 0;
};

constexpr size_t EqBandCount = 6;
constexpr float EqCenters[EqBandCount] = {63.0f, 160.0f, 400.0f, 1000.0f, 2500.0f, 6300.0f};
EqBand eqBands[EqBandCount];
int8_t eqGains[EqBandCount] = {0, 0, 0, 0, 0, 0};
float eqPreamp = 1.0f;

void setMusicEqualizerImpl(const int8_t* gains, size_t count) {
    int maxGain = 0;
    for (size_t i = 0; i < EqBandCount; ++i) {
        const int gain = i < count ? std::max<int>(-12, std::min<int>(12, gains[i])) : 0;
        eqGains[i] = gain;
        maxGain = std::max(maxGain, gain);
        EqBand& band = eqBands[i];
        band.x1 = band.x2 = band.y1 = band.y2 = 0;
        if (!gain) {
            band.b0 = 1; band.b1 = 0; band.b2 = 0; band.a1 = 0; band.a2 = 0;
            continue;
        }
        const float a = powf(10.0f, gain / 40.0f);
        const float w0 = 2.0f * PI * EqCenters[i] / 44100.0f;
        const float alpha = sinf(w0) / (2.0f * 1.1f);
        const float a0 = 1.0f + alpha / a;
        band.b0 = (1.0f + alpha * a) / a0;
        band.b1 = (-2.0f * cosf(w0)) / a0;
        band.b2 = (1.0f - alpha * a) / a0;
        band.a1 = (-2.0f * cosf(w0)) / a0;
        band.a2 = (1.0f - alpha / a) / a0;
    }
    eqPreamp = maxGain > 0 ? powf(10.0f, -maxGain / 20.0f) : 1.0f;
}

void applyEqualizer(int16_t* samples, size_t count) {
    bool active = false;
    for (size_t b = 0; b < EqBandCount; ++b) {
        active = active || eqGains[b] != 0;
    }
    if (!active) {
        return;
    }
    for (size_t i = 0; i < count; ++i) {
        float sample = samples[i] * eqPreamp;
        for (size_t b = 0; b < EqBandCount; ++b) {
            if (!eqGains[b]) {
                continue;
            }
            EqBand& band = eqBands[b];
            const float y = band.b0 * sample + band.b1 * band.x1 + band.b2 * band.x2
                          - band.a1 * band.y1 - band.a2 * band.y2;
            band.x2 = band.x1;
            band.x1 = sample;
            band.y2 = band.y1;
            band.y1 = y;
            sample = y;
        }
        samples[i] = static_cast<int16_t>(std::max(-32768.0f, std::min(32767.0f, sample)));
    }
}

class MusicOutput {
public:
    ~MusicOutput() {
        if (started) {
            M5Cardputer.Speaker.end();
        }
    }
    bool begin() {
        if (cancelled.load()) {
            return false;
        }
        pcm.reset(new (std::nothrow) int16_t[2 * MusicChunkSamples]);
        if (!pcm) {
            fault.store(MusicFault::Memory);
            diagLogf("OUTPUT PCM allocation failed heap=%u max=%u", ESP.getFreeHeap(), ESP.getMaxAllocHeap());
            return false;
        }
        started = M5Cardputer.Speaker.begin();
        if (!started) {
            fault.store(MusicFault::Output);
            diagLogf("OUTPUT speaker start failed heap=%u max=%u", ESP.getFreeHeap(), ESP.getMaxAllocHeap());
        }
        return started;
    }
    int16_t* samples() { return pcm.get(); }

private:
    std::unique_ptr<int16_t[]> pcm;
    bool started = false;
};

class ReplyMp3Source : public Mp3Source {
public:
    bool begin(WiFiClient& response, int length) {
        if (length <= 0) {
            return false;
        }
        constexpr size_t FullReplyLimit = 48 * 1024;
        constexpr size_t StreamingPrefill = 24 * 1024;
        constexpr size_t MinimumPrefill = 8 * 1024;
        constexpr size_t PlaybackReserve = 32 * 1024;
        const size_t bytes = length;
        const size_t freeHeap = ESP.getFreeHeap();
        capacity = bytes <= FullReplyLimit && freeHeap >= bytes + PlaybackReserve
            ? bytes : std::min(bytes, StreamingPrefill);
        buffer.reset(new (std::nothrow) uint8_t[capacity]);
        const size_t fallback = std::min(bytes, MinimumPrefill);
        if (!buffer && fallback < capacity) {
            capacity = fallback;
            buffer.reset(new (std::nothrow) uint8_t[capacity]);
        }
        if (!buffer || !readExact(response, buffer.get(), capacity)) {
            return false;
        }
        stream = &response;
        buffered = capacity;
        remaining = bytes - capacity;
        return true;
    }

    bool fullyBuffered() const { return stream && remaining == 0; }

    void pump() {
        if (!remaining || buffered == capacity) {
            return;
        }
        const int available = stream->available();
        if (available <= 0) {
            return;
        }
        const size_t end = (position + buffered) % capacity;
        const size_t room = std::min(capacity - end, capacity - buffered);
        const int count = stream->read(buffer.get() + end, std::min({room, remaining, size_t(available)}));
        if (count > 0) {
            buffered += count;
            remaining -= count;
        }
    }

    int read(uint8_t* dest, size_t size) override {
        if (!buffered) {
            pump();
            if (!buffered) {
                return !remaining ? -1 : (stream->connected() ? 0 : -2);
            }
        }
        const size_t count = std::min({size, buffered, capacity - position});
        memcpy(dest, buffer.get() + position, count);
        position = (position + count) % capacity;
        buffered -= count;
        return count;
    }

private:
    std::unique_ptr<uint8_t[]> buffer;
    WiFiClient* stream = nullptr;
    size_t capacity = 0;
    size_t buffered = 0;
    size_t position = 0;
    size_t remaining = 0;
};

struct VoicePlaybackStats {
    explicit VoicePlaybackStats(ReplyMp3Source& source) : source(source) {}
    ReplyMp3Source& source;
    uint32_t gaps = 0;
    uint32_t longestGapMs = 0;
};

template <bool Streamed = false, class AudioInput>
bool streamPcm(AudioInput& stream, PcmFormat pcm, MusicOutput* output = nullptr,
               MusicDownload* download = nullptr, VoicePlaybackStats* voiceStats = nullptr) {
    auto& speaker = M5Cardputer.Speaker;
    const bool music = output != nullptr;
    const size_t blockSamples = music ? MusicChunkSamples : (voiceStats ? LiveVoiceChunkSamples : ChunkSamples);
    std::unique_ptr<int16_t[]> voiceBuffers(music ? nullptr : new (std::nothrow) int16_t[2 * blockSamples]);
    if (!music && !voiceBuffers) {
        return false;
    }
    if (cancelled.load() || (!music && !speaker.begin())) {
        return false;
    }
    int16_t* pcmBuffers = music ? output->samples() : voiceBuffers.get();
    uint8_t envelopes[2][MeterSteps]{};
    size_t sampleCounts[2]{};
    uint32_t sampleStarts[2]{};
    uint32_t queuedSamples = 0;
    if (music && !Streamed) {
        musicDuration.store(musicStartMs + uint64_t(pcm.bytes / sizeof(int16_t)) * 1000 / pcm.rate);
    }
    uint32_t queued = 0;
    uint32_t playing = UINT32_MAX;
    uint32_t playingSince = 0;
    uint32_t gapStarted = 0;
    uint32_t lastProgress = millis();
    uint32_t downloaded = inputProgress(stream);
    size_t filled = 0;
    bool ok = true;
    bool more = Streamed;
    if (music && !download) {
        musicSeekMode.store(SeekMode::Cached);
    }
    while (!cancelled.load()) {
        if (voiceStats) {
            voiceStats->source.pump();
        }
        const bool paused = music && musicPlaybackPaused.load();
        if (download) {
            // Waiting for the radio or loading a list is not a stall of the stream.
            musicWaitingForWifi.store(download->reconnecting());
            if (download->reconnecting() || download->busyNow()) {
                lastProgress = millis();
            }
            transferBytes.store(download->received());
            transferTotal.store(download->total());
            transferTagBytes.store(download->tagBytes());
            transferCacheFailed.store(download->cacheFailed());
            musicSeekMode.store(download->canSeek() ? SeekMode::Download : SeekMode::Off);
        }
        uint32_t seek = music ? musicSeekTarget.load() : NoMusicSeek;
        if (seek != NoMusicSeek) {
            const uint32_t limit = musicSeekLimitMs();
            const uint32_t target = std::min(seek, limit);
            if (limit && seekAudio(stream, target, musicDuration.load(), pcm)) {
                speaker.stop(Channel);
                while (speaker.isPlaying(Channel) && !cancelled.load()) {
                    delay(2);
                }
                musicStartMs = target;
                musicElapsed.store(target);
                queued = queuedSamples = filled = 0;
                playing = UINT32_MAX;
                downloaded = 0;
                more = Streamed;
                lastProgress = millis();
            }
            // Keep the requested position visible until the actual position has been updated.
            musicSeekTarget.compare_exchange_strong(seek, NoMusicSeek);
        }
        const size_t pending = speaker.isPlaying(Channel);
        if (pending && pending <= queued) {
            const uint32_t active = queued - pending;
            if (active != playing) {
                playing = active;
                playingSince = millis();
            }
            const size_t index = active % 2;
            const size_t elapsed = std::min<size_t>(sampleCounts[index], (millis() - playingSince) * pcm.rate / 1000);
            if (music) {
                musicElapsed.store(musicStartMs + uint64_t(sampleStarts[index] + elapsed) * 1000 / pcm.rate);
            } else if (sampleCounts[index]) {
                const size_t step = std::min(MeterSteps - 1, elapsed * MeterSteps / sampleCounts[index]);
                level.store(envelopes[index][step]);
            }
        } else {
            if (voiceStats && queued && more && !gapStarted) {
                gapStarted = millis();
            }
            level.store(0);
            playing = UINT32_MAX;
            if (music) {
                musicElapsed.store(musicStartMs + uint64_t(queuedSamples) * 1000 / pcm.rate);
            }
            if (!pcm.bytes && !more) {
                break;
            }
        }

        if (paused) {
            // Keep the decoder and pending audio so playback resumes from the same position.
            lastProgress = millis();
            delay(8);
            continue;
        }

        if ((pcm.bytes || more) && pending < 2) {
            const size_t index = queued % 2;
            int16_t* const buffer = pcmBuffers + index * blockSamples;
            const size_t blockBytes = blockSamples * sizeof(int16_t);
            size_t want = Streamed ? blockBytes : std::min<size_t>(blockBytes, pcm.bytes);
            const uint32_t readStart = millis();
            const int got = readPcm(stream, reinterpret_cast<uint8_t*>(buffer) + filled, want - filled);
            const uint32_t received = inputProgress(stream);
            // A read that blocked for long did its own waiting (a list was loaded, the radio came back).
            if (millis() - readStart >= 500) {
                lastProgress = millis();
            }
            if (received != downloaded) {
                downloaded = received;
                lastProgress = millis();
            }
            if (got > 0) {
                filled += got;
                lastProgress = millis();
            } else if (Streamed && got == -1) {
                more = false;
                want = filled;
                lastProgress = millis();
            } else if (got < 0) {
                if (music) {
                    fault.store(download ? MusicFault::Interrupted : MusicFault::Cache);
                    Serial.printf("Music stream read %d, pending %u, filled %u, heap %u\n",
                                  got, unsigned(pending), unsigned(filled), ESP.getFreeHeap());
                    diagLogf("AUDIO read=%d pending=%u filled=%u", got, unsigned(pending), unsigned(filled));
                    diagLogSnapshot("AUDIO-READ");
                }
                ok = false;
                break;
            }
            if (filled && filled == want) {
                const size_t count = filled / sizeof(int16_t);
                sampleCounts[index] = count;
                sampleStarts[index] = queuedSamples;
                queuedSamples += count;
                if (!music) {
                    for (size_t step = 0; step < MeterSteps; ++step) {
                        const size_t first = step * count / MeterSteps;
                        const size_t end = (step + 1) * count / MeterSteps;
                        envelopes[index][step] = pcmLevel(buffer + first, end - first, 9000);
                    }
                }
                if (music) {
                    applyEqualizer(buffer, count);
                }
                if (!speaker.playRaw(buffer, count, pcm.rate, false, 1, Channel)) {
                    if (music) {
                        Serial.printf("Music output failed, pending %u, heap %u max %u\n",
                                      unsigned(pending), ESP.getFreeHeap(), ESP.getMaxAllocHeap());
                        fault.store(MusicFault::Output);
                        diagLogf("OUTPUT queue failed pending=%u heap=%u max=%u", unsigned(pending),
                                 ESP.getFreeHeap(), ESP.getMaxAllocHeap());
                    }
                    ok = false;
                    break;
                }
                state.store(ReplyAudioState::Playing);
                if (gapStarted) {
                    const uint32_t gap = millis() - gapStarted;
                    if (gap >= 12) {
                        ++voiceStats->gaps;
                        voiceStats->longestGapMs = std::max(voiceStats->longestGapMs, gap);
                    }
                    gapStarted = 0;
                }
                if (Streamed && !queued && download) {
                    Serial.printf("Direct MP3 playing at %u Hz\n", pcm.rate);
                }
                ++queued;
                if (!Streamed) {
                    pcm.bytes -= filled;
                }
                filled = 0;
            }
            if (voiceStats && got > 0) {
                continue;
            }
        }
        if (millis() - lastProgress >= ReadTimeoutMs) {
            if (music) {
                fault.store(download ? MusicFault::Timeout : MusicFault::Cache);
                Serial.printf("Music stream timeout, pending %u, filled %u, heap %u\n",
                              unsigned(pending), unsigned(filled), ESP.getFreeHeap());
                diagLogf("AUDIO timeout pending=%u filled=%u", unsigned(pending), unsigned(filled));
                diagLogSnapshot("AUDIO-TIMEOUT");
            }
            ok = false;
            break;
        }
        delay(2);
    }
    musicSeekMode.store(SeekMode::Off);
    musicSeekTarget.store(NoMusicSeek);
    musicWaitingForWifi.store(false);

    if (ok && !cancelled.load()) {
        // The last samples can still be in the I2S DMA queue after the slot is released.
        const auto config = speaker.config();
        const auto drainMs = config.dma_buf_count * config.dma_buf_len * 1000 / config.sample_rate + 1;
        const uint32_t start = millis();
        while (!cancelled.load() && millis() - start < drainMs) {
            delay(2);
        }
    }
    if (!music) {
        speaker.end();
    }
    return ok && pcm.bytes == 0 && !cancelled.load();
}

class CachedMp3 : public Mp3Source {
public:
    explicit CachedMp3(MusicCacheFile& file) : file(file) {}
    int read(uint8_t* dest, size_t size) override {
        const int count = file.read(dest, size);
        return count ? count : -1;
    }
    bool seek(uint32_t positionMs, uint32_t durationMs, uint32_t& skipMs) override {
        return file.seekMp3(positionMs, durationMs, skipMs);
    }
private:
    MusicCacheFile& file;
};

bool playMp3(Mp3Stream& stream, MusicOutput* output, MusicDownload* download = nullptr,
             VoicePlaybackStats* voiceStats = nullptr) {
    if (download) {
        const uint32_t prefillStart = millis();
        while (!cancelled.load() && !download->readyToDecode() && millis() - prefillStart < 2000) {
            delay(5);
        }
    }
    uint8_t unused = 0;
    uint32_t lastProgress = millis();
    uint32_t bytes = 0;
    while (!stream.rate() && !cancelled.load() && millis() - lastProgress < ReadTimeoutMs) {
        const uint32_t readStart = millis();
        if (stream.read(&unused, 0) < 0) {
            fault.store(download && download->interrupted() ? MusicFault::Interrupted
                                                            : MusicFault::Decoder);
            return false;
        }
        if (millis() - readStart >= 500 || (download && (download->reconnecting() || download->busyNow()))) {
            lastProgress = millis();
        }
        if (stream.receivedBytes() != bytes) {
            lastProgress = millis();
            bytes = stream.receivedBytes();
        }
        delay(2);
    }
    if (!stream.rate() || cancelled.load()) {
        fault.store(MusicFault::Timeout);
        return false;
    }
    if (download) {
        download->confirmMp3();
    }
    PcmFormat format;
    format.rate = stream.rate();
    return streamPcm<true>(stream, format, output, download, voiceStats);
}

bool playCached(MusicCacheFile& cached, PcmFormat format, uint32_t skipMs) {
    MusicOutput output;
    if (!output.begin()) {
        return false;
    }
    if (format.rate) {
        return streamPcm(cached, format, &output);
    }
    CachedMp3 source(cached);
    Mp3Stream stream(source, skipMs);
    if (!stream.ready()) {
        fault.store(MusicFault::Memory);
        return false;
    }
    return playMp3(stream, &output);
}

bool playOffline() {
    MusicCacheFile cached;
    PcmFormat format;
    uint32_t duration = 0;
    uint32_t skipMs = 0;
    if (!cached.openTrack(requestedTrack, directTrackId, track, format.rate, format.bytes, musicStartMs, duration,
                          skipMs)) {
        musicStatus.store(507);
        fault.store(MusicFault::Cache);
        return false;
    }
    musicStatus.store(200);
    musicDuration.store(duration);
    transferBytes.store(format.bytes);
    transferTotal.store(format.bytes);
    return playCached(cached, format, skipMs);
}

// Size of the ID3v2 tag that opens a media file, read from the first bytes of an open response.
uint32_t mediaTagBytes(HTTPClient& http) {
    WiFiClient* stream = http.getStreamPtr();
    uint8_t lead[10] = {};
    if (!stream) {
        return 0;
    }
    size_t got = 0;
    const uint32_t start = millis();
    while (got < sizeof(lead) && millis() - start < 2000 && !cancelled.load()) {
        if (stream->available() > 0) {
            const int count = stream->read(lead + got, sizeof(lead) - got);
            if (count <= 0) {
                break;
            }
            got += count;
        } else {
            delay(2);
        }
    }
    return got == sizeof(lead) ? mp3TagBytes(lead) : 0;
}


bool playVoice(const String& token) {
    if (token.isEmpty() || WiFi.status() != WL_CONNECTED || cancelled.load()) {
        return false;
    }
    std::lock_guard<std::mutex> transport(musicTransport());
    WiFiClientSecure client;
    client.setCACert(HermesTrustRoots);
    client.setHandshakeTimeout(5);
    HTTPClient http;
    http.useHTTP10(true);
    http.setConnectTimeout(5000);
    http.setTimeout(60000);
    if (!http.begin(client, String(TtsUrl) + requestedId)) {
        return false;
    }
    http.addHeader("Authorization", "Bearer " + token);
    const int status = http.GET();
    PcmFormat format;
    const bool ok = status == 200 && !cancelled.load()
        && readWavHeader(http.getStream(), format, http.getSize()) && streamPcm(http.getStream(), format);
    if (!ok && !cancelled.load()) {
        Serial.printf("Reply audio failed (HTTP %d), free heap: %u\n", status, ESP.getFreeHeap());
    }
    return ok;
}

class LiveVoiceClient : public WiFiClientSecure {
public:
    int available() override {
        if (cancelled.load()) {
            if (!closed) {
                stop();
                closed = true;
            }
            return 0;
        }
        return WiFiClientSecure::available();
    }

private:
    bool closed = false;
};

class LiveVoiceUpload final : public Stream {
public:
    LiveVoiceUpload(std::unique_ptr<uint8_t[]> data, size_t size)
        : buffer(std::move(data)), remaining(size) {}

    int available() override { return remaining; }
    int peek() override { return remaining ? buffer[offset] : -1; }
    int read() override {
        char byte;
        return readBytes(&byte, 1) == 1 ? uint8_t(byte) : -1;
    }
    size_t readBytes(char* dest, size_t size) override {
        const size_t count = std::min(size, remaining);
        if (count) {
            memcpy(dest, buffer.get() + offset, count);
            offset += count;
            remaining -= count;
            if (!remaining) {
                buffer.reset();
            }
        }
        return count;
    }
    size_t write(uint8_t) override { return 0; }

private:
    std::unique_ptr<uint8_t[]> buffer;
    size_t offset = 0;
    size_t remaining;
};

bool playLiveVoice(const String& token, std::unique_ptr<uint8_t[]> recording, size_t size) {
    if (token.isEmpty() || WiFi.status() != WL_CONNECTED || cancelled.load()) {
        return false;
    }
    std::lock_guard<std::mutex> transport(musicTransport());
    LiveVoiceClient client;
    client.setCACert(HermesTrustRoots);
    client.setHandshakeTimeout(5);
    HTTPClient http;
    http.useHTTP10(true);
    http.setConnectTimeout(5000);
    http.setTimeout(50000);
    if (!http.begin(client, LiveVoiceUrl)) {
        return false;
    }
    http.addHeader("Authorization", "Bearer " + token);
    http.addHeader("Content-Type", "audio/wav");
    http.addHeader("Accept", "audio/mpeg");
    const char* headers[] = {"Content-Type"};
    http.collectHeaders(headers, 1);
    int status;
    {
        LiveVoiceUpload upload(std::move(recording), size);
        status = http.sendRequest("POST", &upload, size);
    }
    if (status != 200 || cancelled.load() || !http.header("Content-Type").startsWith("audio/mpeg")) {
        if (!cancelled.load()) {
            Serial.printf("Live voice HTTP %d\n", status);
            liveLastResult.store(0);
        }
        return false;
    }
    ReplyMp3Source source;
    Mp3Stream decoder(source, 0);
    const bool ready = decoder.ready() && source.begin(http.getStream(), http.getSize());
    const bool fullyBuffered = ready && source.fullyBuffered();
    if (fullyBuffered) {
        http.end();
    }
    VoicePlaybackStats stats(source);
    const bool ok = ready && playMp3(decoder, nullptr, nullptr, &stats);
    if (!cancelled.load()) {
        liveLastGapCount.store(stats.gaps);
        liveLastMaxGap.store(stats.longestGapMs);
        liveLastFullyBuffered.store(fullyBuffered);
        liveLastResult.store(ok ? 1 : 0);
        Serial.printf("Live voice playback %s, full buffer %u, gaps %lu, longest %lu ms, stack %u\n",
                      ok ? "ok" : "failed", unsigned(fullyBuffered), static_cast<unsigned long>(stats.gaps),
                      static_cast<unsigned long>(stats.longestGapMs), unsigned(uxTaskGetStackHighWaterMark(nullptr)));
    }
    return ok;
}

class AudioBridgeLock {
public:
    AudioBridgeLock() { acquire(); }
    ~AudioBridgeLock() { release(); }
    explicit operator bool() const { return locked; }
    void acquire() {
        while (!locked && !cancelled.load()) {
            locked = takeBridgeIo(150);
        }
    }
    void release() {
        if (locked) {
            locked = false;
            releaseBridgeIo();
        }
    }
private:
    bool locked = false;
};

bool playDirect(AudioBridgeLock& bridge) {
    if (WiFi.status() != WL_CONNECTED) {
        fault.store(MusicFault::Connection);
        return false;
    }
    std::unique_lock<std::mutex> transport(musicTransport());
    const uint32_t startedAt = millis();
    diagLogf("PLAY start index=%d wave=%d heap=%u max=%u", requestedTrack, int(requestedWave),
             ESP.getFreeHeap(), ESP.getMaxAllocHeap());
    uint32_t duration = 0;
    bool cacheReadFailed = false;
    if (requestedWave == WaveAction::Off) {
        String cacheId = directTrackId;
        int likedCount = 0;
        if (cacheId.isEmpty() && !yandexTrackIdAt(requestedTrack, cacheId, &likedCount)) {
            cacheId = "";
        }
        if (!cacheId.isEmpty() && cachedMusicBytes(cacheId)) {
            MusicCacheFile cachedFile;
            LikedTrack cached;
            uint32_t rate = 0, bytes = 0, cachedDuration = 0, skip = 0;
            if (cachedFile.openTrack(requestedTrack, cacheId, cached, rate, bytes, musicStartMs,
                                     cachedDuration, skip)) {
                track = cached;
                track.index = requestedTrack;
                if (likedCount) {
                    track.count = likedCount;
                }
                duration = cachedDuration;
                musicDuration.store(duration);
                musicStatus.store(200);
                transferBytes.store(bytes);
                transferTotal.store(bytes);
                Serial.printf("Direct cached track %s, %u bytes, heap %u\n", cacheId.c_str(), bytes, ESP.getFreeHeap());
                transport.unlock();
                bridge.release();
                PcmFormat format;
                format.rate = rate;
                format.bytes = bytes;
                const bool ok = playCached(cachedFile, format, skip);
                const auto reason = fault.load();
                if (ok || cancelled.load() || (reason != MusicFault::Cache && reason != MusicFault::Decoder)) {
                    return ok;
                }
                cacheReadFailed = true;
                musicStartMs = musicElapsed.load();
                fault.store(MusicFault::None);
                transferBytes.store(0);
                transferTotal.store(0);
                diagLogf("CACHE falling back to network at %u ms", musicStartMs);
            }
        }
    }
    if (cacheReadFailed) {
        bridge.acquire();
        if (!bridge || cancelled.load()) {
            return false;
        }
        transport.lock();
    }
    String url;
    const int status = requestedWave == WaveAction::Off
        ? resolveYandexTrack(requestedTrack, directTrackId, directQuality, track, duration, url)
        : resolveYandexWave(requestedWave, wavePlayedMs, directQuality, track, duration, url);
    if (status == 200 && !cancelled.load()) {
        track.reaction = yandexTrackReactionCached(track.id);
    }
    Serial.printf("Direct lookup %u ms, status %d, heap %u\n", millis() - startedAt, status, ESP.getFreeHeap());
    musicStatus.store(status);
    if (status != 200 || cancelled.load()) {
        Serial.printf("Direct music track lookup HTTP %d, free heap %u\n", status, ESP.getFreeHeap());
        return false;
    }
    musicDuration.store(duration);
    // The track is resolved; release list caches before the media TLS handshake.
    yandexReleasePlaybackCaches();
    WiFiClientSecure client;
    HTTPClient http;
    String finalMediaUrl;
    MusicDownload download(client, http, url, finalMediaUrl, track.id, directQuality);
    Mp3Stream stream(download, 0);
    MusicOutput output;
    // Reserve the real-time path before TLS takes the largest free blocks.
    if (!stream.ready() || !download.reserve()) {
        fault.store(MusicFault::Memory);
        diagLogf("PLAY reserve failed heap=%u max=%u", ESP.getFreeHeap(), ESP.getMaxAllocHeap());
        return false;
    }
    if (!output.begin()) {
        return false;
    }
    const int mediaStatus = openYandexTrackMedia(client, http, url, track.id, directQuality, 0, &finalMediaUrl);
    musicStatus.store(mediaStatus);
    Serial.printf("Direct media open %u ms, status %d, heap %u max %u\n", millis() - startedAt, mediaStatus,
                  ESP.getFreeHeap(), ESP.getMaxAllocHeap());
    if (mediaStatus != 200 || cancelled.load()) {
        Serial.printf("Direct music HTTP %d, free heap %u\n", mediaStatus, ESP.getFreeHeap());
        return false;
    }
    MusicCacheFile cache;
    const int contentLength = http.getSize();
    uint32_t resumeMs = musicStartMs;
    if (!cacheReadFailed && contentLength > 0
        && cache.openMatchingMp3(track.id, contentLength, musicStartMs, duration, resumeMs)) {
        http.end();
        transport.unlock();
        bridge.release();
        transferBytes.store(contentLength);
        transferTotal.store(contentLength);
        CachedMp3 source(cache);
        stream.prepare(source, resumeMs);
        return playMp3(stream, &output);
    }
    uint32_t offset = 0;
    if (contentLength > 0 && mp3SeekByte(musicStartMs, duration, 0, contentLength)) {
        const uint32_t tag = mediaTagBytes(http);
        if (cancelled.load()) {
            return false;
        }
        offset = mp3SeekByte(musicStartMs, duration, tag, contentLength);
        // Probing for ID3 consumed bytes. Any fallback must start with a fresh response.
        http.end();
        if (offset) {
            uint32_t length = 0;
            const int seekStatus = openYandexTrackMedia(client, http, url, track.id, directQuality, offset, &finalMediaUrl);
            if (seekStatus == 206 && mediaRangeStartsAt(http, offset, length) && length == uint32_t(contentLength)) {
                resumeMs = MusicSeekMarginMs;
            } else {
                http.end();
                offset = 0;
            }
        }
        if (!offset) {
            const int status = openYandexTrackMedia(client, http, url, track.id, directQuality, 0, &finalMediaUrl);
            if (status != 200 || cancelled.load()) {
                musicStatus.store(status);
                Serial.printf("Direct music HTTP %d on seek fallback, free heap %u\n", status, ESP.getFreeHeap());
                return false;
            }
        }
    }
    const uint32_t length = contentLength > 0 ? uint32_t(contentLength) - offset : 0;
    if (!download.begin(track, duration, musicCacheLimit(), offset, length)) {
        fault.store(MusicFault::Memory);
        diagLogf("PLAY network task unavailable");
        return false;
    }
    stream.prepare(download, resumeMs);
    transferTotal.store(download.total());
    transferCacheFailed.store(download.cacheFailed());
    transport.unlock();
    const bool ok = playMp3(stream, &output, &download);
    download.stop(ok);
    transferBytes.store(download.received());
    transferTotal.store(download.total());
    transferCacheFailed.store(download.cacheFailed());
    Serial.printf("Direct MP3 received %u/%u bytes, cached %u, result %u, fault %u, heap %u\n",
                  download.received(), download.total(), cachedMusicBytes(track.id), static_cast<unsigned>(ok),
                  static_cast<unsigned>(fault.load()), ESP.getFreeHeap());
    diagLogf("PLAY end id=%s received=%u/%u ok=%d fault=%u", track.id.c_str(), download.received(),
             download.total(), ok ? 1 : 0, unsigned(fault.load()));
    return ok;
}

bool runAudioJob() {
    if (liveRecording) {
        auto recording = std::move(liveRecording);
        AudioBridgeLock bridge;
        return bridge && playLiveVoice(deviceToken(), std::move(recording), liveRecordingSize);
    }
    if (requestedOffline) {
        return !cancelled.load() && playOffline();
    }
    AudioBridgeLock bridge;
    if (!bridge || cancelled.load()) {
        return false;
    }
    return requestedTrack >= 0 ? playDirect(bridge) : playVoice(deviceToken());
}

}  // namespace

uint8_t pcmLevel(const int16_t* pcm, size_t count, uint16_t reference) {
    if (!count) {
        return 0;
    }
    uint64_t squares = 0;
    int32_t sum = 0;
    for (size_t i = 0; i < count; ++i) {
        const int32_t value = pcm[i];
        sum += value;
        squares += value * value;
    }
    const float mean = float(sum) / count;
    const float rms = sqrtf(std::max(0.0f, float(squares) / count - mean * mean));
    return static_cast<uint8_t>(std::min(28.0f, rms * 28 / reference));
}

static bool audioRequestBusy() {
    const auto current = state.load();
    return current == ReplyAudioState::Loading || current == ReplyAudioState::Playing;
}

static void startAudioRequest() {
    cancelled.store(false);
    musicPlaybackPaused.store(false);
    musicSeekMode.store(SeekMode::Off);
    musicSeekTarget.store(NoMusicSeek);
    transferTagBytes.store(0);
    level.store(0);
    fault.store(MusicFault::None);
    state.store(ReplyAudioState::Loading);
    if (audioTask) {
        xTaskNotifyGive(audioTask);
    }
}

bool requestReplyAudio(const String& id) {
    if (audioRequestBusy() || id.isEmpty() || id.length() >= sizeof(requestedId)) {
        return false;
    }
    id.toCharArray(requestedId, sizeof(requestedId));
    requestedTrack = -1;
    requestedOffline = false;
    startAudioRequest();
    return true;
}

bool requestLiveVoice(std::unique_ptr<uint8_t[]>&& recording, size_t size) {
    if (audioRequestBusy() || !audioTask || !recording || !size) {
        return false;
    }
    liveRecording = std::move(recording);
    liveRecordingSize = size;
    liveLastGapCount.store(0);
    liveLastMaxGap.store(0);
    liveLastFullyBuffered.store(false);
    liveLastResult.store(-1);
    startAudioRequest();
    return true;
}

void printLiveVoicePlaybackStatus() {
    const int result = liveLastResult.load();
    if (result >= 0) {
        Serial.printf("Live voice last result %s, full buffer %u, gaps %lu, longest %lu ms\n",
                      result ? "ok" : "failed", unsigned(liveLastFullyBuffered.load()),
                      static_cast<unsigned long>(liveLastGapCount.load()),
                      static_cast<unsigned long>(liveLastMaxGap.load()));
    }
}

bool requestMusicTrack(int index, const String& id, uint8_t quality, uint32_t startMs,
                       WaveAction wave, uint32_t playedMs) {
    if (audioRequestBusy() || index < 0 || quality >= 3) {
        return false;
    }
    requestedTrack = index;
    requestedOffline = false;
    directTrackId = id;
    directQuality = quality;
    requestedWave = wave;
    wavePlayedMs = playedMs;
    musicStartMs = startMs;
    track = {};
    musicStatus.store(0);
    transferBytes.store(0);
    transferTotal.store(0);
    transferCacheFailed.store(false);
    musicElapsed.store(startMs);
    if (!startMs) {
        musicDuration.store(0);
    }
    startAudioRequest();
    return true;
}

bool requestOfflineMusic(int index, uint32_t startMs, const String& id) {
    if (audioRequestBusy() || index < 0) {
        return false;
    }
    requestedTrack = index;
    requestedOffline = true;
    directTrackId = id;
    musicStartMs = startMs;
    track = {};
    musicStatus.store(0);
    transferBytes.store(0);
    transferTotal.store(0);
    transferCacheFailed.store(false);
    musicElapsed.store(startMs);
    if (!startMs) {
        musicDuration.store(0);
    }
    startAudioRequest();
    return true;
}

void setMusicBass(uint8_t level) {
    musicBass.store(std::min<uint8_t>(level, 3));
}

void setMusicEqualizer(const int8_t* gains, size_t count) {
    setMusicEqualizerImpl(gains, count);
}

uint64_t musicCacheLimit() {
    return uint64_t(cacheUnits.load()) * 500000000;
}

void setMusicCacheSize(uint8_t units) {
    cacheUnits.store(units);
    cacheMaintenance.store(true);
    if (audioTask) {
        xTaskNotifyGive(audioTask);
    }
}

LikedTrack likedTrack() {
    return track;
}

int likedTrackStatus() {
    return musicStatus.load();
}

MusicFault musicFault() {
    return fault.load();
}

uint32_t musicElapsedMs() {
    return musicElapsed.load();
}

uint32_t musicProgressPositionMs() {
    const uint32_t seek = musicSeekTarget.load();
    return seek == NoMusicSeek ? musicElapsedMs() : seek;
}

uint32_t musicSeekLimitMs() {
    const uint32_t duration = musicDuration.load();
    switch (musicSeekMode.load()) {
    case SeekMode::Cached:
        return musicBufferedSeekLimit(duration, 1, 1);
    case SeekMode::Download:
        return musicBufferedSeekLimit(duration, transferBytes.load(), transferTotal.load(), transferTagBytes.load());
    default:
        return 0;
    }
}

bool requestMusicSeek(uint32_t positionMs) {
    const uint32_t limit = musicSeekLimitMs();
    if (!limit || cancelled.load() || state.load() != ReplyAudioState::Playing) {
        return false;
    }
    musicSeekTarget.store(std::min(positionMs, limit));
    return true;
}

uint32_t musicDurationMs() {
    return musicDuration.load();
}

MusicTransfer musicTransfer() {
    return {transferBytes.load(), transferTotal.load(), transferCacheFailed.load()};
}

void setMusicPlaybackPaused(bool paused) {
    musicPlaybackPaused.store(paused);
}

void cancelReplyAudio() {
    cancelled.store(true);
}

bool replyAudioCancelled() {
    return cancelled.load();
}

bool musicReconnecting() {
    return musicWaitingForWifi.load();
}

ReplyAudioState replyAudioState() {
    return state.load();
}

uint8_t replyAudioLevel() {
    return level.load();
}

void beginAudio() {
    constexpr uint32_t AudioStackBytes = 24576;
    const auto run = [](void*) {
        trackTaskStack(AudioStackBytes);
        for (;;) {
            if (cacheMaintenance.exchange(false)) {
                trimMusicCache(musicCacheLimit());
            }
            if (state.load() == ReplyAudioState::Loading) {
                const bool ok = runAudioJob();
                level.store(0);
                state.store(cancelled.load() ? ReplyAudioState::Cancelled
                                             : (ok ? ReplyAudioState::Finished : ReplyAudioState::Failed));
            }
            ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        }
    };
#if MUSIC_ONLY
    auto& speaker = M5Cardputer.Speaker;
    auto config = speaker.config();
    config.task_pinned_core = MusicAudioCore;
    config.task_priority = MusicAudioPriority + 1;
    speaker.config(config);
    xTaskCreatePinnedToCore(run, "music-audio", AudioStackBytes, nullptr,
                            MusicAudioPriority, &audioTask, MusicAudioCore);
#else
    xTaskCreate(run, "hermes-audio", AudioStackBytes, nullptr, 1, &audioTask);
#endif
}

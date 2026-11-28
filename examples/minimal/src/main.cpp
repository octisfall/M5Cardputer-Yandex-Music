// Minimal example for the M5Cardputer-Yandex-Music library.
//
// 1. Put your Wi-Fi credentials in platformio.ini.
// 2. `pio run -t upload && pio device monitor`.
// 3. On first boot the sketch asks for a Yandex Music OAuth token on the serial
//    port. Get one with `python bridge/music.py token.txt` (see README), paste it,
//    and it is stored in NVS for next time.
//
// The sketch then lists your liked tracks, searches for a track, streams a few
// hundred kilobytes of MP3 from the CDN to show throughput, and starts My Wave.

#include <Arduino.h>
#include <HTTPClient.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <algorithm>

#include "yandex_music.h"

#ifndef WIFI_SSID
#define WIFI_SSID "your-network"
#endif
#ifndef WIFI_PASS
#define WIFI_PASS "your-password"
#endif

static constexpr uint8_t kQuality = 1;  // index into MusicBitrates: 0 = 128, 1 = 192, 2 = 320 kbps
static constexpr size_t kProbeBytes = 256 * 1024;  // how much of each stream to read

// Optional: override the library's weak cancellation hook. The library polls this
// while it waits on My Wave page fetches; return true to abort (caller gets 503).
// volatile bool g_cancel = false;
// bool replyAudioCancelled() { return g_cancel; }

static String readLine(uint32_t timeoutMs) {
    String line;
    const uint32_t started = millis();
    while (millis() - started < timeoutMs) {
        while (Serial.available()) {
            const int ch = Serial.read();
            if (ch == '\n') {
                line.trim();
                return line;
            }
            if (ch != '\r' && ch >= 32) {
                line += static_cast<char>(ch);
            }
        }
        delay(10);
    }
    line.trim();
    return line;
}

static void ensureToken() {
    if (hasYandexToken()) {
        Serial.println("Yandex Music token loaded from NVS.");
        return;
    }
    Serial.println("No Yandex Music token stored.");
    Serial.println("Run `python bridge/music.py token.txt` on your computer, then paste the token here:");
    while (true) {
        const String token = readLine(10 * 60 * 1000);
        if (token.isEmpty()) {
            continue;
        }
        if (saveYandexToken(token)) {
            Serial.println("Token stored in NVS.");
            return;
        }
        Serial.println("Token rejected (must be 1..384 printable ASCII characters). Try again:");
    }
}

static void printList(const MusicList& list) {
    Serial.printf("  %u items, offset %d, total %d, page size %d\n", unsigned(list.items.size()),
                  list.offset, list.total, list.pageSize);
    for (const MusicListItem& item : list.items) {
        Serial.printf("  [%d] %s - %s%s\n", item.index, item.artist.c_str(), item.title.c_str(),
                      item.playable ? "" : "  (unavailable)");
    }
}

// Reads up to kProbeBytes from an open HTTP body and reports throughput.
static void probeStream(HTTPClient& http, const char* label) {
    Stream* body = http.getStreamPtr();
    uint8_t buffer[2048];
    size_t total = 0;
    const uint32_t started = millis();
    while (total < kProbeBytes) {
        const size_t got = body->readBytes(buffer, std::min(sizeof(buffer), kProbeBytes - total));
        if (got == 0) {
            if (!http.connected() && !body->available()) {
                break;
            }
            delay(1);
            continue;
        }
        total += got;
    }
    const uint32_t elapsed = millis() - started;
    Serial.printf("  %s: read %u bytes in %u ms (%.1f KB/s)\n", label, unsigned(total), elapsed,
                  elapsed ? (total / 1024.0f) * 1000.0f / elapsed : 0.0f);
}

static void playResolved(const char* label, const LikedTrack& track, uint32_t duration, String url) {
    Serial.printf("%s: %s - %s  id=%s  duration=%u s\n", label, track.artist.c_str(),
                  track.title.c_str(), track.id.c_str(), unsigned(duration / 1000));
    WiFiClientSecure client;
    HTTPClient http;
    const int status = openYandexTrackMedia(client, http, url, track.id, kQuality, 0);
    if (status != 200 && status != 206) {
        Serial.printf("  media open failed: HTTP %d\n", status);
        http.end();
        return;
    }
    Serial.printf("  media HTTP %d, content length %d\n", status, http.getSize());
    probeStream(http, "stream");
    http.end();

    // Reactions are real changes to your Yandex Music account, so this is off by default:
    // changeYandexReaction(track.id, TrackReaction::Like, false, yandexTokenRevision());
}

void setup() {
    Serial.begin(115200);
    delay(2000);  // give the USB CDC port time to enumerate

    Serial.printf("\nM5Cardputer-Yandex-Music minimal example, free heap %u\n", ESP.getFreeHeap());
    WiFi.mode(WIFI_STA);
    WiFi.begin(WIFI_SSID, WIFI_PASS);
    Serial.print("Connecting to Wi-Fi");
    const uint32_t started = millis();
    while (WiFi.status() != WL_CONNECTED && millis() - started < 30000) {
        delay(250);
        Serial.print('.');
    }
    Serial.println();
    if (WiFi.status() != WL_CONNECTED) {
        Serial.println("Wi-Fi connection failed, check WIFI_SSID/WIFI_PASS in platformio.ini.");
        return;
    }
    Serial.printf("Connected, IP %s\n", WiFi.localIP().toString().c_str());
    // My Wave feedback events carry UTC timestamps; without SNTP they are simply wrong.
    configTime(0, 0, "pool.ntp.org", "time.nist.gov");

    ensureToken();

    Serial.println("\n== Liked tracks, page 1 ==");
    MusicList likes;
    int status = browseYandexMusic(false, "", 0, likes);
    Serial.printf("browseYandexMusic -> %d\n", status);
    if (status != 200) {
        Serial.println("Browse failed (401 = bad token, 403 = no Yandex Music subscription, 502 = network).");
        return;
    }
    printList(likes);

    Serial.println("\n== Search ==");
    MusicList search;
    status = browseYandexMusic(true, "Daft Punk", 0, search);
    Serial.printf("browseYandexMusic(search) -> %d\n", status);
    if (status == 200) {
        printList(search);
    }

    // Resolve and stream the first playable liked track.
    String probeId;
    for (const MusicListItem& item : likes.items) {
        if (item.playable) {
            probeId = item.id;
            break;
        }
    }
    if (!probeId.isEmpty()) {
        Serial.println("\n== Resolve + stream a liked track ==");
        LikedTrack track;
        uint32_t duration = 0;
        String url;
        status = resolveYandexTrack(0, probeId, kQuality, track, duration, url);
        Serial.printf("resolveYandexTrack -> %d\n", status);
        if (status == 200) {
            Serial.printf("  reaction cached for this track: %d\n", static_cast<int>(yandexTrackReactionCached(track.id)));
            playResolved("liked", track, duration, url);
        }
    }

    Serial.println("\n== My Wave ==");
    LikedTrack waveTrack;
    uint32_t waveDuration = 0;
    String waveUrl;
    status = resolveYandexWave(WaveAction::Start, 0, kQuality, waveTrack, waveDuration, waveUrl);
    Serial.printf("resolveYandexWave(Start) -> %d\n", status);
    if (status == 200) {
        playResolved("wave #1", waveTrack, waveDuration, waveUrl);
        // Move on to the next Wave track. playedMs feeds the radio model (skips under 3 s
        // are not reported, see resolveYandexWave).
        status = resolveYandexWave(WaveAction::Skip, 10000, kQuality, waveTrack, waveDuration, waveUrl);
        Serial.printf("resolveYandexWave(Skip) -> %d\n", status);
        if (status == 200) {
            playResolved("wave #2", waveTrack, waveDuration, waveUrl);
        }
    }

    Serial.printf("\nDone. Free heap %u, max free block %u\n", ESP.getFreeHeap(), ESP.getMaxAllocHeap());
}

void loop() {
    delay(1000);
}

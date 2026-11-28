# M5Cardputer-Yandex-Music

An unofficial Yandex Music client for M5Cardputer (ESP32, Arduino / PlatformIO): liked tracks, search,
My Wave, like/dislike reactions and direct MP3 streaming straight from the Yandex CDN,
entirely on the microcontroller. No phone, no cloud relay, no Python required at runtime.

Extracted from the author's Hermes M5Cardputer firmware (player v1.4) and packaged as a
reusable library so it can drop into any ESP32 Arduino project.

```
ESP32 ──TLS──▶ api.music.yandex.net        browse, search, My Wave (rotor), reactions, download info
ESP32 ──TLS──▶ *.yandex.net / CDN          signed MP3 URL, streamed with HTTP Range support
```

## Features

- **Token** — OAuth token stored in NVS (Preferences namespace `yandex-music`), survives reboots.
- **Liked tracks** — paged listing (12 per page) with a 30-minute page cache and availability marking.
- **Search** — up to 24 track results.
- **My Wave** (`user:onyourwave` radio) — start / resume / skip / finish with feedback events
  fed back into the radio model; fast skips (< 3 s) are deliberately not reported.
- **Reactions** — like / dislike add & remove, with cached lookups and list-index bookkeeping
  so a UI can update without re-fetching.
- **Streaming** — signed media URLs, HTTP 308 redirect following, Range requests, automatic
  URL refresh on expired signatures (401/403), 206-content-range validation.
- **Lean** — ArduinoJson streaming filters keep only the fields it needs; TLS headroom helpers
  free caches before handshakes on tight heaps.
- **Self-contained** — depends on the Arduino-ESP32 core and ArduinoJson 7 only; pinned
  GlobalSign Root R46 for Yandex endpoints; one optional cancellation hook.

## Requirements

- ESP32 (tested on ESP32-S3 / M5Cardputer with Arduino-ESP32 core 2.0.16; no PSRAM needed,
  the example fits in ~46 KB RAM).
- [PlatformIO](https://platformio.org/).
- A Yandex Music account; an active subscription is needed for full-track streaming.

## Install

In your `platformio.ini`:

```ini
lib_deps =
    https://github.com/octisfall/M5Cardputer-Yandex-Music.git
    bblanchon/ArduinoJson@^7.4.2
```

## Getting a token

The device never performs the OAuth dance itself; you paste a token once and it is stored in NVS.
The bundled `bridge/music.py` runs Yandex's device-code flow from your computer:

```bash
pip install -r bridge/requirements-music.txt     # yandex-music==3.2.2
python bridge/music.py token.txt
# Open https://oauth.yandex.ru/device and enter ABCD-EFGH
# Yandex Music linked.  -> token written to token.txt
```

Send it to the device any way you like — serial, a web form, your own bridge — and call:

```cpp
saveYandexToken(token);   // 1..384 printable ASCII chars, stored in NVS
```

The example sketch reads it from the serial port on first boot. `token.txt` is git-ignored;
treat the token like a password.

## Quick start

```cpp
#include <WiFi.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include "yandex_music.h"

constexpr uint8_t kQuality = 1;              // 0 = 128, 1 = 192, 2 = 320 kbps (MusicBitrates)

void playLikedTrack(size_t index) {
    LikedTrack track; uint32_t durationMs = 0; String url;
    if (resolveYandexTrack(index, "", kQuality, track, durationMs, url) != 200) return;

    WiFiClientSecure client; HTTPClient http;
    if (openYandexTrackMedia(client, http, url, track.id, kQuality, 0) != 200) { http.end(); return; }

    Stream* mp3 = http.getStreamPtr();       // feed this to your MP3 decoder
    uint8_t buf[1024];
    while (http.connected() || mp3->available()) {
        int n = mp3->readBytes(buf, sizeof(buf));
        if (n > 0) decoder.feed(buf, n);
    }
    http.end();
}
```

See [`examples/minimal`](examples/minimal) for a complete sketch: token entry over serial,
liked tracks, search, a stream throughput probe and a My Wave session.

```bash
cd examples/minimal
# edit platformio.ini: WIFI_SSID / WIFI_PASS
pio run -t upload && pio device monitor
```

## API

All functions return an HTTP-like status code: `200` on success, `401` when no token is stored
or Yandex rejected it, `403` when the account has no access, `409` when the track is
unavailable, `422` when there are no liked tracks, `429` when called too soon after a media
failure, `502` for network/TLS/JSON errors, `503` when cancelled or the radio is exhausted.

### Token

| Function | Notes |
|---|---|
| `bool hasYandexToken()` | |
| `bool saveYandexToken(const String& token)` | validates, writes NVS, bumps `yandexTokenRevision()`, invalidates the likes cache |
| `bool clearYandexToken()` | |
| `uint32_t yandexTokenRevision()` | changes whenever the token changes; pass to `changeYandexReaction` |

### Browse

| Function | Notes |
|---|---|
| `int browseYandexMusic(bool search, const String& query, int offset, MusicList& list)` | `search=false`: page of liked tracks (12 per page, `offset` clamped to the last page, 30 min cache). `search=true`: up to 24 results, `query` URL-encoded for you. Items with `playable=false` exist in the library but are not streamable. |
| `bool yandexLikesPageCached(int offset)` | |
| `void yandexDropLikesPageCache()` | |
| `bool yandexTrackIdAt(int index, String& id, int* count = nullptr)` | id of liked track `index` from the cached likes list |

### Resolve a playable track

| Function | Notes |
|---|---|
| `int resolveYandexTrack(int index, const String& id, uint8_t quality, LikedTrack& track, uint32_t& duration, String& mediaUrl)` | `id` empty → use liked track `index`. Fills `track` (title, artist, chosen `bitrate`, `availableBitrates`), `duration` in ms and the signed `mediaUrl`. |
| `int resolveYandexWave(WaveAction action, uint32_t playedMs, uint8_t quality, LikedTrack& track, uint32_t& duration, String& mediaUrl)` | `Start` begins a radio session, `Skip`/`Finished` advance it (`playedMs` is reported when ≥ 3000 ms), `Resume` continues with the pending batch. Prefetches up to 12 tracks per batch and retries transient failures once. |
| `int refreshYandexMediaUrl(const String& id, uint8_t quality, String& url)` | re-sign after expiry |

`quality` is an index into `MusicBitrates = {128, 192, 320}`; the nearest available bitrate is chosen.

### Stream

| Function | Notes |
|---|---|
| `int openYandexMedia(WiFiClientSecure& client, HTTPClient& http, const String& url, uint32_t offset = 0, String* finalUrl = nullptr)` | sets the CA, timeouts, follows up to 3 redirects (the ESP32 HTTPClient does not follow 308), adds `Range` when `offset` ≠ 0. On `200`/`206` the `http` body is ready: `http.getStreamPtr()`, then `http.end()`. |
| `int openYandexTrackMedia(WiFiClientSecure& client, HTTPClient& http, String& url, const String& id, uint8_t quality, uint32_t offset = 0, String* finalUrl = nullptr)` | same, but on `401`/`403` re-signs the URL and retries once; `url` is updated in place. |
| `bool mediaRangeStartsAt(HTTPClient& http, uint32_t offset, uint32_t& length)` | validates a `206`: body starts at `offset`, `length` receives the whole-file size. |

### Reactions

| Function | Notes |
|---|---|
| `TrackReaction yandexTrackReaction(const String& id)` | authoritative, hits the network |
| `TrackReaction yandexTrackReactionCached(const String& id)` | no network; `Unknown` if caches expired |
| `YandexReactionResult changeYandexReaction(const String& id, TrackReaction reaction, bool remove, uint32_t tokenRevision)` | `Like`/`Dislike` add or remove; `None` only queries. Result carries `reaction`, `likedIndex`, `removedIndex`, `likedCount` so a liked-list UI can move the row without re-fetching. The revision guard aborts with `401` if the token changed meanwhile. |

### Memory

TLS handshakes need a contiguous heap block. Before a request the library calls
`yandexEnsureTlsHeadroom()` which drops the likes-page cache (and optionally the visible-track
details) unless the largest free block is ≥ 40 KB. Call `yandexReleasePlaybackCaches()` when
playback ends to give the heap back.

### Cancellation hook

`bool replyAudioCancelled()` is polled while the library waits on the network (mainly My Wave
page fetches). The library ships a **weak** default that never cancels; define a strong version
in your firmware to return `true` from a key press — the pending call then returns `503`.

```cpp
volatile bool g_cancel = false;
bool replyAudioCancelled() { return g_cancel; }
```

### Notes

- Call the API from one task (the originating firmware runs it on a worker task; the UI only
  polls the hook). Internal list state is mutex-protected, sessions are not.
- My Wave feedback events carry UTC timestamps — run SNTP (`configTime`) or they are wrong.
- Diagnostics go to `Serial` with `Music` / `Wave` / `Yandex Music` prefixes.
- `MusicList`, `LikedTrack`, `TrackReaction`, `WaveAction` and `MusicBitrates` live in
  `yandex_music_types.h`, so the client has no dependency on any particular player.

## Bridge (`bridge/`)

`music.py` is the companion Python module from the Hermes firmware's desktop bridge:

- `python bridge/music.py <token_file>` — device-code login, writes the token (shown above).
- `class Music(token_file)` — `browse(query, offset)` mirrors the device's listing;
  `track(index, id, bitrate)` returns a direct link; `play(quality)` transcodes via `ffmpeg`
  to 16-bit mono PCM WAV (16 / 24 / 32 kHz for `low` / `normal` / `high`) for devices that
  cannot decode MP3 themselves; `pairing()` starts a login and returns the URL + code to show.

## Disclaimer

This is an unofficial, community client. It is not affiliated with, endorsed by or supported
by Yandex. "Yandex Music" and "Yandex" are trademarks of Yandex LLC. The client talks to the
private Yandex Music web API, which may change without notice and whose use may be governed by
the Yandex Music terms of service. Streaming requires an active Yandex Music subscription;
the token grants access to your account — keep it private.

## License

[MIT](LICENSE)

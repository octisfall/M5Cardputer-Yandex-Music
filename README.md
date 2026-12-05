<img src="docs/logo.png" width="56" align="right">

# M5Cardputer-Yandex-Music

Unofficial Yandex Music client for M5Cardputer / ESP32 (Arduino, PlatformIO): liked tracks, search,
My Wave and like/dislike — MP3 streamed straight from the Yandex CDN on the microcontroller.
Extracted from the author's Hermes M5Cardputer firmware and packaged as a reusable library.

![Cardputer screens showing playback, liked tracks, My Wave, offline playback, search and artist results](docs/screens.png)

<sub>240×135 screen renders generated from the Cardputer firmware’s drawing code using sample tracks.</sub>

## Standalone Cardputer firmware

Build the complete player with the `music` PlatformIO profile in [firmware/cardputer](firmware/cardputer).
See the [build and launcher instructions](firmware/cardputer/docs/STANDALONE.md) for the
`yandex` slot, keyboard controls, and FAT32 microSD cache.

- Press `F` to search. `Tab` switches between English and Russian while typing, and between tracks and artists in the results or liked library. Press `Enter` on an artist to open their tracks.
- Press `,` or `/` to skip, or hold either key to seek. `R` likes a track and `D` dislikes it. The progress bar shows how much audio has downloaded to microSD.
- Press `I` to show key hints, or open `S` → **Токен Яндекса** to configure your account.

## Features

- OAuth token kept in NVS; liked tracks (pages of 12, cached 30 min), search (24 results), My Wave radio.
- Like / dislike with list bookkeeping; My Wave feedback (skips under 3 s are not reported).
- Signed media URLs, HTTP 308 redirects, Range requests, automatic URL refresh on expiry.
- ArduinoJson streaming filters; TLS headroom helpers for tight heaps.
- Depends only on Arduino-ESP32 and ArduinoJson 7; one optional cancellation hook.

## Install

ESP32 with Arduino-ESP32 (tested on ESP32-S3 / M5Cardputer, core 2.0.16 — the example fits in ~46 KB RAM,
no PSRAM), PlatformIO, a Yandex Music account. In your `platformio.ini`:

```ini
lib_deps =
    https://github.com/octisfall/M5Cardputer-Yandex-Music.git
    bblanchon/ArduinoJson@^7.4.2
```

## Token

The device never runs the OAuth dance — paste a token once, it is stored in NVS:

```bash
pip install -r bridge/requirements-music.txt   # yandex-music==3.2.2
python bridge/music.py token.txt               # device-code login → token.txt
```

```cpp
saveYandexToken(token);   // 1..384 printable ASCII chars
```

`token.txt` is git-ignored. Treat the token like a password.

## Quick start

```cpp
#include "yandex_music.h"

LikedTrack track; uint32_t durationMs = 0; String url;
// liked track #0 at 192 kbps (MusicBitrates = {128, 192, 320})
if (resolveYandexTrack(0, "", 1, track, durationMs, url) != 200) return;

WiFiClientSecure client; HTTPClient http;
if (openYandexTrackMedia(client, http, url, track.id, 1) == 200) {
    Stream* mp3 = http.getStreamPtr();   // feed this to your MP3 decoder
    // ...
    http.end();
}
```

A complete sketch — token entry over serial, liked tracks, search, a stream throughput probe and a
My Wave session — lives in [`examples/minimal`](examples/minimal):

```bash
cd examples/minimal            # set WIFI_SSID / WIFI_PASS in platformio.ini
pio run -t upload && pio device monitor
```

## API

Every call returns an HTTP-like status: `200` ok, `401` no / bad token, `403` no access, `409` track
unavailable, `422` no liked tracks, `429` too soon, `502` network / TLS / JSON, `503` cancelled.
Full reference — browse, resolve, stream, reactions, memory, cancellation hook, bridge:
[docs/API.md](docs/API.md).

## Disclaimer

Unofficial community client, not affiliated with Yandex. It talks to the private Yandex Music web API,
which may change without notice. Streaming requires an active Yandex Music subscription.

## License

[MIT](LICENSE)

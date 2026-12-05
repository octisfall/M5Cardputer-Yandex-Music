# API reference

All functions return an HTTP-like status code: `200` on success, `401` when no token is stored
or Yandex rejected it, `403` when the account has no access, `409` when the track is
unavailable, `422` when there are no liked tracks, `429` when called too soon after a media
failure, `502` for network/TLS/JSON errors, `503` when cancelled or the radio is exhausted.

`MusicList`, `LikedTrack`, `TrackReaction`, `WaveAction` and `MusicBitrates` live in
`yandex_music_types.h`, so the client has no dependency on any particular player.

## Token

| Function | Notes |
|---|---|
| `bool hasYandexToken()` | |
| `bool saveYandexToken(const String& token)` | validates, writes NVS, bumps `yandexTokenRevision()`, invalidates the likes cache |
| `bool clearYandexToken()` | |
| `uint32_t yandexTokenRevision()` | changes whenever the token changes; pass to `changeYandexReaction` |

## Browse

| Function | Notes |
|---|---|
| `int browseYandexMusic(bool search, const String& query, int offset, MusicList& list)` | `search=false`: page of liked tracks (12 per page, `offset` clamped to the last page, 30 min cache). `search=true`: up to 24 results, `query` URL-encoded for you. Items with `playable=false` exist in the library but are not streamable. |
| `bool yandexLikesPageCached(int offset)` | |
| `void yandexDropLikesPageCache()` | |
| `bool yandexTrackIdAt(int index, String& id, int* count = nullptr)` | id of liked track `index` from the cached likes list |

## Resolve a playable track

| Function | Notes |
|---|---|
| `int resolveYandexTrack(int index, const String& id, uint8_t quality, LikedTrack& track, uint32_t& duration, String& mediaUrl)` | `id` empty → use liked track `index`. Fills `track` (title, artist, chosen `bitrate`, `availableBitrates`), `duration` in ms and the signed `mediaUrl`. |
| `int resolveYandexWave(WaveAction action, uint32_t playedMs, uint8_t quality, LikedTrack& track, uint32_t& duration, String& mediaUrl)` | `Start` begins a radio session, `Skip`/`Finished` advance it (`playedMs` is reported when ≥ 3000 ms), `Resume` continues with the pending batch. Prefetches up to 12 tracks per batch and retries transient failures once. |
| `int refreshYandexMediaUrl(const String& id, uint8_t quality, String& url)` | re-sign after expiry |

`quality` is an index into `MusicBitrates = {128, 192, 320}`; the nearest available bitrate is chosen.

## Stream

| Function | Notes |
|---|---|
| `int openYandexMedia(WiFiClientSecure& client, HTTPClient& http, const String& url, uint32_t offset = 0, String* finalUrl = nullptr)` | sets the CA, timeouts, follows up to 3 redirects (the ESP32 HTTPClient does not follow 308), adds `Range` when `offset` ≠ 0. On `200`/`206` the `http` body is ready: `http.getStreamPtr()`, then `http.end()`. |
| `int openYandexTrackMedia(WiFiClientSecure& client, HTTPClient& http, String& url, const String& id, uint8_t quality, uint32_t offset = 0, String* finalUrl = nullptr)` | same, but on `401`/`403` re-signs the URL and retries once; `url` is updated in place. |
| `bool mediaRangeStartsAt(HTTPClient& http, uint32_t offset, uint32_t& length)` | validates a `206`: body starts at `offset`, `length` receives the whole-file size. |

## Reactions

| Function | Notes |
|---|---|
| `TrackReaction yandexTrackReaction(const String& id)` | authoritative, hits the network |
| `TrackReaction yandexTrackReactionCached(const String& id)` | no network; `Unknown` if caches expired |
| `YandexReactionResult changeYandexReaction(const String& id, TrackReaction reaction, bool remove, uint32_t tokenRevision)` | `Like`/`Dislike` add or remove; `None` only queries. Result carries `reaction`, `likedIndex`, `removedIndex`, `likedCount` so a liked-list UI can move the row without re-fetching. The revision guard aborts with `401` if the token changed meanwhile. |

## Memory

TLS handshakes need a contiguous heap block. Before a request the library calls
`yandexEnsureTlsHeadroom()` which drops the likes-page cache (and optionally the visible-track
details) unless the largest free block is ≥ 40 KB. Call `yandexReleasePlaybackCaches()` when
playback ends to give the heap back.

## Cancellation hook

`bool replyAudioCancelled()` is polled while the library waits on the network (mainly My Wave
page fetches). The library ships a **weak** default that never cancels; define a strong version
in your firmware to return `true` from a key press — the pending call then returns `503`.

```cpp
volatile bool g_cancel = false;
bool replyAudioCancelled() { return g_cancel; }
```

## Notes

- Call the API from one task (the originating firmware runs it on a worker task; the UI only
  polls the hook). Internal list state is mutex-protected, sessions are not.
- My Wave feedback events carry UTC timestamps — run SNTP (`configTime`) or they are wrong.
- Diagnostics go to `Serial` with `Music` / `Wave` / `Yandex Music` prefixes.

## Bridge (`bridge/`)

`music.py` is the companion Python module from the Hermes firmware's desktop bridge:

- `python bridge/music.py <token_file>` — device-code login, writes the token.
- `class Music(token_file)` — `browse(query, offset)` mirrors the device's listing;
  `track(index, id, bitrate)` returns a direct link; `play(quality)` transcodes via `ffmpeg`
  to 16-bit mono PCM WAV (16 / 24 / 32 kHz for `low` / `normal` / `high`) for devices that
  cannot decode MP3 themselves; `pairing()` starts a login and returns the URL + code to show.

## Screen renders

`docs/screens.png` combines six 240×135 renders from the standalone firmware with sample data. It shows online playback, liked tracks, My Wave (purple), offline playback (red), Cyrillic search input and artist results. The gray part of the playback bar shows the downloaded portion of the track.

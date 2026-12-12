<img src="docs/logo.png" width="56" align="right">

# Yandex Music for M5Cardputer

**English** · [Русский](README.ru.md) · [Download v0.1.1](https://github.com/octisfall/M5Cardputer-Yandex-Music/releases/tag/v0.1.1)

Play your favorites, search for artists or start My Wave from the Cardputer keyboard. Audio streams directly over Wi-Fi. With a FAT32 microSD card, the player saves tracks and covers for offline listening. No companion server is required.

![Player](https://github.com/octisfall/M5Cardputer-Yandex-Music/releases/download/v0.1.0/01-player.png)
![Favorites](https://github.com/octisfall/M5Cardputer-Yandex-Music/releases/download/v0.1.0/02-favorites.png)
![Settings](https://github.com/octisfall/M5Cardputer-Yandex-Music/releases/download/v0.1.0/04-settings-en.png)

*Screen renders with sample tracks, shown at twice the device resolution.*

## Install with M5Launcher

You need a Cardputer or Cardputer ADV with M5Launcher (tested with 3.0.0) and an active Yandex Music subscription for streaming.

Version 0.1.1 keeps Cyrillic and Latin characters in a smaller font file. For CJK ideographs U+3400–U+9FFF, use [v0.1.0](https://github.com/octisfall/M5Cardputer-Yandex-Music/releases/tag/v0.1.0).

1. Copy [Yandex-Music-0.1.1.bin](https://github.com/octisfall/M5Cardputer-Yandex-Music/releases/download/v0.1.1/Yandex-Music-0.1.1.bin) to a FAT32 microSD card. The release includes SHA256SUMS for verification.
2. Open **SD** in M5Launcher and select the file. Create a separate app slot of at least `0x1A0000` bytes or update the existing Yandex Music slot. Choosing another app's slot will overwrite it.
3. Launch the player. Press **Esc**, move with `;` and `.`, then press **Enter** on **Wi-Fi**. Select your network and enter the password. **Language** switches between English and Russian.

## Link your account

If **Esc → Yandex token** already shows **Set**, try **4** to open favorites. Otherwise, run these commands from the repository root on your computer with Python 3 in a virtual environment.

```sh
python -m pip install -r bridge/requirements-music.txt
python bridge/music.py token.txt
```

Open the URL printed by the script and enter the pairing code. Once authorized, the script saves the **access token** in `token.txt`.

- Enter the file contents under **Esc → Yandex token** and press **Enter**. Alternatively, send `YANDEX <access_token>` over USB serial at 115200 baud with an LF line ending. Wait for `Yandex token stored`.
- Treat the token like a password. Keep it out of screenshots and logs. The device saves it in NVS. Press **Tab** in the token editor to remove it. Delete the local file when you no longer need it.

## Keyboard

| Keys | Action |
| --- | --- |
| `1` / `2` | Toggle My Wave / open downloads |
| `3` / `4` / `5` | Search / favorites / cycle quality (128, 192, 320 kbps) |
| `Tab` | Switch input language while typing, or switch tracks and artists in results and favorites |
| `Enter` | Open an artist, play a selection or pause/resume playback |
| `,` / `/` | Tap for previous/next track. Hold to seek and release to apply |
| `;` / `.` | Raise/lower volume in the player, move up/down in lists |
| `R` / `D` | Like / dislike the current track |
| `H` / `I` / `Esc` | Player / key hints / settings |

**Offline playback.** In **Esc → Cache size**, choose a nonzero limit with `,` or `/`. Play a track online and wait for the cache checkmark. Press **2** to find completed tracks. Older tracks and covers are removed as the cache fills. Pressing **Enter** twice on **Cache size** clears the cache.

## Build and development

[Build the standalone firmware](firmware/cardputer/docs/STANDALONE.md) · [Arduino library and example](docs/LIBRARY.md) · [API](docs/API.md) · [MIT license](LICENSE)

This independent project uses a private Yandex Music API that can change without notice. It is not affiliated with Yandex.

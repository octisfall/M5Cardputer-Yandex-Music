# Standalone firmware · Отдельная прошивка

[Installation and controls](../../../README.md) · [Установка и управление](../../../README.ru.md)

## PlatformIO

From the repository root, build the standalone player with the following commands.
Выполните из корня репозитория для сборки отдельного плеера.

```sh
cd firmware/cardputer
pio run -e music
```

Install `.pio/build/music/firmware.bin` with M5Launcher in a separate `0x1A0000` byte slot.
The `music` profile defines `MUSIC_ONLY=1` and checks the image size. A direct upload can replace the launcher.
Send `LAUNCHER` over USB serial (115200, LF) to return to the menu.

Установите `.pio/build/music/firmware.bin` через M5Launcher в отдельный раздел размером `0x1A0000` байт.
Профиль `music` задаёт `MUSIC_ONLY=1` и проверяет размер прошивки. Прямая загрузка на плату может перезаписать лаунчер.
Команда `LAUNCHER` по USB (115200, LF) возвращает в меню.

## Verify v0.1.1 · Проверка v0.1.1

Build from `firmware/cardputer` with the release path mappings. The font test checks the actual image.
Выполните из `firmware/cardputer` для сборки с путями релиза и проверки шрифта в готовом образе.

```sh
PLATFORMIO_BUILD_FLAGS="-fmacro-prefix-map=$HOME/.platformio=/pio -fmacro-prefix-map=$PWD=/player" pio run -e music
python3 tests/compact_fonts_test.py
shasum -a 256 .pio/build/music/firmware.bin
```

SHA-256 · 1 394 848 bytes / байт

```text
62c90d1831bc133ba1f857348c67716e12ffa4f07237be8b7c4e8c0b34589006
```

The compact font omits U+3400–U+9FFF. Include the [/efont/ license](EFONT-LICENSE.txt) with redistributed images.
Компактный шрифт исключает диапазон U+3400–U+9FFF. При распространении образа приложите [лицензию /efont/](EFONT-LICENSE.txt).

## microSD cache

The player streams into `/hermes-music/download.part` while decoding buffered audio. Completed tracks use `<id>.mp3c` with adjacent `<id>.cover` files. Interrupted downloads are discarded. The SD and TLS build scripts patch local build copies and leave the SDK intact.

## Кэш на microSD

В `env:music` исходник `src/vendor/fatfs/vfs_fat.c` из ESP-IDF v4.4.7 предоставляет
`esp_vfs_fat_register()` и `esp_vfs_fat_unregister_path()` при линковке. PlatformIO
собирает его из репозитория штатной командой, с заголовками и ядром FatFs из SDK.
При монтировании создаются состояние тома и три слота дескрипторов. Объект `FIL`
с буфером сектора выделяется при открытии файла и освобождается при его закрытии.

Плеер читает из сети блоками до 16 КиБ и пишет в открытый
`/hermes-music/download.part` порциями до 8 КиБ. Скрипт `tools/patch_sd_spi.py` добавляет
ожидание готовности карты после многосекторной записи SPI. Фоновая задача читает уже записанные данные с карты
в буфер декодера, пока загрузка идёт с опережением. После полной загрузки плеер записывает
итоговый размер в заголовок, закрывает файл и переименовывает его в `<id>.mp3c`.
При прерывании загрузки временный файл удаляется.

Список офлайн-треков во время загрузки использует готовый индекс microSD. Для лайков
плеер показывает сохранённую в памяти страницу сразу или ждёт запас аудио перед
сетевым запросом. Скрипт `tools/patch_music_tls.py` подставляет исправление
`WiFiClientSecure` при сборке этого профиля, сохраняя исходники SDK на месте.

## Установка через лончер

Лончер показывает в меню только те приложения, которые ставил сам (имя приложения хранится
в его NVS по метке раздела), поэтому просто записать образ через esptool недостаточно.
Варианты:

1. **Серийная консоль лончера** (`tools/launcher_install.py`, нужен pyserial):

   ```
   CARDPUTER_PORT=/dev/cu.usbmodem101 python tools/launcher_install.py \
       .pio/build/music/firmware.bin "Yandex Music" 0x1A0000 25 --no-reset
   ```

   Устройство должно находиться в меню лончера (при включении нажмите любую клавишу во время
   заставки). Скрипт дополняет образ `0xFF` до размера слота, отдаёт команду
   `flash firmware "Yandex Music" <размер>`, ждёт `READY <размер>` и только потом льёт данные
   кусками по 2048 байт, проверяя `ACK n/<размер>` на каждый кусок. Обновление уже
   установленного плеера — добавьте `--overwrite` (команда `flash overwrite` переиспользует слот `yandex`).

   Без `--no-reset` скрипт сам сбрасывает чип по линии RTS USB-Serial-JTAG, но такой сброс
   грузит текущее приложение напрямую, без заставки лончера — на Cardputer используйте
   `--no-reset` и включайте меню вручную.

2. **Меню лончера**: положите `.bin` на SD-карту → лончер → SD → выбрать файл → выбрать
   раздел (или создать новый).

3. **Веб-интерфейс лончера** (устройство и компьютер в одной Wi-Fi сети): страница лончера →
   загрузка файла `.bin`.

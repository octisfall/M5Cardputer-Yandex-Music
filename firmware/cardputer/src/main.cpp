#include <algorithm>
#include <cstring>
#include <memory>
#include <new>
#include <utility>
#include <vector>

#include <ArduinoJson.h>
#include <M5Cardputer.h>
#include <lgfx/utility/lgfx_qrcode.h>
#include <Preferences.h>
#include <SD.h>
#include <SPI.h>
#include <esp_heap_caps.h>
#include <esp_system.h>
#if MUSIC_ONLY
#include <esp_sleep.h>
#endif
#include <esp_spi_flash.h>
#include <esp_ota_ops.h>
#include <esp_partition.h>
#include <sys/time.h>
#include <time.h>

#include "diag_log.h"
#include "ima_adpcm.h"
#include "music_logo.h"
#include "music_browse.h"
#include "music_cache.h"
#include "network.h"
#include "system_monitor.h"
#include "tls_pool.h"
#include "voice_audio.h"
#include "wireless_disk.h"
#include "yandex_music.h"

namespace {

constexpr uint32_t SampleRate = 16000;
constexpr uint32_t MaxSamples = SampleRate * 60;
constexpr uint32_t CodecWarmupMs = 1000;
// M5GFX 0.3.0 uses rotation zero for the Cardputer's 240 × 135 landscape display.
constexpr uint8_t DisplayRotation = 0;
constexpr size_t BlockSamples = 512;
constexpr char Recordings[] = "/hermes";
constexpr int SdClock = 40;
constexpr int SdMiso = 39;
constexpr int SdMosi = 14;
constexpr size_t MeterBars = 15;

struct Theme {
    const char* name;
    uint32_t background;
    uint32_t panel;
    uint32_t heading;
    uint32_t text;
    uint32_t accent;
    uint32_t signal;
};

constexpr Theme Themes[] = {
    {"Ледник", 0xDCEBFF, 0xF9FCFF, 0x0D316A, 0x355478, 0x1257DF, 0xBF2449},
    {"Полночь", 0x101C2C, 0x1C2D41, 0xF1F6FC, 0xCEE0F1, 0x68E4C4, 0xFF956C},
    {"Закат", 0x2D1829, 0x49243D, 0xFFF1DB, 0xFFD8C4, 0xFFB870, 0xFF82A6},
};
constexpr Theme MusicTheme{nullptr, 0x101010, 0x242420, MusicLogoYellow, 0xC9C565, MusicLogoYellow, 0xF33E50};
constexpr Theme WaveTheme{nullptr, 0x180E2B, 0x2E1850, 0xF5E9FF, 0xCFB7E8, 0xCE94FF, 0xFF769F};

// Playing a downloaded track switches the player to a red skin.
constexpr Theme CachedMusicTheme{nullptr, 0x140A0C, 0x2A1418, 0xFFB4BA, 0xDFA2A8, 0xF33E50, 0xFF9FA8};
constexpr size_t ThemeCount = sizeof(Themes) / sizeof(Themes[0]);

struct WavHeader {
    char riff[4] = {'R', 'I', 'F', 'F'};
    uint32_t riffBytes;
    char wave[4] = {'W', 'A', 'V', 'E'};
    char format[4] = {'f', 'm', 't', ' '};
    uint32_t formatBytes = 16;
    uint16_t encoding = 1;
    uint16_t channels = 1;
    uint32_t sampleRate = SampleRate;
    uint32_t bytesPerSecond = SampleRate * sizeof(int16_t);
    uint16_t bytesPerSample = sizeof(int16_t);
    uint16_t bitsPerSample = 16;
    char data[4] = {'d', 'a', 't', 'a'};
    uint32_t dataBytes;
};

static_assert(sizeof(WavHeader) == 44, "WAV header must be 44 bytes");

File recording;
char temporaryPath[40];
char savedPath[40];
int16_t samples[ImaAdpcmBlockSamples];
uint8_t voiceAdpcmStep = 0;
std::unique_ptr<uint8_t[]> voiceRecording;
uint32_t savedSamples = 0;
bool capturing = false;
bool keyWasDown = false;
bool draining = false;
uint32_t lastCaptureAt = 0;
uint32_t micStartedAt = 0;
bool warmingUp = false;
bool micReady = false;
enum class Page { Home, History, Notifications, Settings, Themes, Wifi, NetworkName, Password, Reply, TextInput, Phrases, Help, Shade, Voice, Music, Monitor, WirelessDisk };
Page page = Page::Home;
DiskState shownDiskState = DiskState::Closed;
Page wifiBackPage = Page::Home;
constexpr int ScreenCount = 4;
int screenIndex = 0;
int replyBackScreen = 0;
std::vector<String> historyIds;
std::vector<String> historyPreviews;
int historySelection = 0;
bool historyLoaded = false;
bool historyDirty = true;
std::vector<String> eventTexts;
std::vector<uint32_t> eventIds;
std::vector<bool> eventRead;
int notificationSelection = 0;
int unreadEvents = 0;
const char* homeNotice = "";
WifiScan nearbyWifi{};
String savedWifi[MaxKnownNetworks];
size_t savedWifiCount = 0;
size_t wifiSelection = 0;
bool listSavedWifi = false;
bool scanningWifi = false;
String currentWifi;
String pendingWifi;
String failedWifi;
const char* wifiMessage = "";
uint32_t nextWifiDisplay = 0;
uint32_t wifiAttemptedAt = 0;
String wifiName;
String wifiInput;
String messageInput;
int phraseSelection = 0;
String latestReply;
String latestTranscript;
String latestNoteId;
String currentSessionId;
int replyOffset = 0;
size_t replyZoomAnchor = SIZE_MAX;
struct ReplyFontSize {
    const lgfx::IFont* font;
    uint8_t pixels;
};

constexpr ReplyFontSize ReplyFonts[] = {
#if !MUSIC_ONLY
    {&fonts::efontJA_10, 10},
#endif
    {&fonts::efontJA_12, 12},
#if !MUSIC_ONLY
    {&fonts::efontJA_14, 14},
#endif
};
constexpr int ReplyFontCount = sizeof(ReplyFonts) / sizeof(ReplyFonts[0]);
#if MUSIC_ONLY
int replyFont = 0;
#else
int replyFont = 1;
#endif
ConnectionState connection = ConnectionState::Offline;
String serialLine;
uint8_t themeIndex = 0;
int shadeSelection = 0;
uint8_t brightnessPct = 80;
uint8_t volumeLevel = 8;
bool silentMode = false;
uint8_t meter[MeterBars]{};
uint32_t lastMeterDraw = 0;
int settingsSelection = 0;
int themeSelection = 0;
int batteryLevel = -1;
uint32_t lastBatteryCheck = 0;
Preferences preferences;
LovyanGFX* drawTarget = nullptr;
uint32_t spaceDownAt = 0;
uint32_t lastSpaceTap = 0;
bool spaceHoldStarted = false;
bool recordMicRequested = false;
int recordHoldProgress = 0;
int spaceTapCount = 0;
uint32_t doubleTapDeadline = 0;
const char* voiceNotice = "";
bool voicePlayingReply = false;
bool replyingFromText = false;
bool textFollowUp = false;
LikedTrack currentTrack;
String lastMusicId;
bool musicReopenPending = false;
enum class MusicView { Player, Library, SearchInput, SearchResults, OfflineList, CacheSettings, Equalizer, TokenInput, ArtistTracks };
MusicView musicView = MusicView::Player;
bool musicKeyHints = false;
MusicView cacheBackView = MusicView::Player;
bool offlineMode = false;
bool waveMode = false;
bool waveNeedsStart = false;
bool trackRemovedFromLikes = false;
int8_t musicEq[6] = {0, 0, 0, 0, 0, 0};
uint8_t musicEqSelection = 0;
uint8_t musicSettingsSelection = 0;
#if MUSIC_ONLY
constexpr int MusicWifiSetting = 3;
constexpr int MusicLanguageSetting = 4;
constexpr int MusicSettingsCount = 5;
constexpr bool PlayThroughFavorites = true;
constexpr char MusicWaveKey = '1', MusicOfflineKey = '2', MusicSearchKey = '3', MusicLikesKey = '4', MusicQualityKey = '5';
bool favoritesWaitingForWifi = false;
constexpr int MusicCoverX = 11, MusicCoverY = 52, MusicCoverSize = 36;
String musicCoverId;
bool musicCoverReady = false;
bool musicCoverRequestedOnline = false;
bool musicCoverOnPanel = false;
bool musicRussian = false;
#else
constexpr int MusicSettingsCount = 3;
constexpr bool PlayThroughFavorites = false;
constexpr char MusicWaveKey = 'w', MusicOfflineKey = 'c', MusicSearchKey = 'f', MusicLikesKey = 'l', MusicQualityKey = 'q';
#endif
const char* musicText(const char* english, const char* russian) {
#if MUSIC_ONLY
    return musicRussian ? russian : english;
#else
    return russian;
#endif
}
uint8_t musicBassLevel = 0;
String pendingReactionTrack;
bool pendingReactionRead = false;
bool likeKeyWasDown = false;
bool dislikeKeyWasDown = false;
bool waveKeyWasDown = false;
WaveAction queuedWave = WaveAction::Resume;
uint32_t queuedWavePlayedMs = 0;
String yandexTokenInput;
bool musicProgressVisible = true;
constexpr uint8_t CacheChoices[] = {0, 1, 2, 3, 4, 6, 8, 12, 16};
constexpr uint8_t DefaultCacheUnits = 3;
uint8_t musicCacheUnits = DefaultCacheUnits;
uint32_t shownCacheUsedMB = 0;
MusicList musicList;
std::vector<MusicListItem> musicQueue;
uint8_t musicQuality = 0;
int musicSelection = 0;
bool selectLastOnBrowse = false;
bool musicBrowsing = false;
uint32_t musicBrowseRequest = 0;
uint32_t musicBrowseStarted = 0;
constexpr uint32_t MusicBrowseTimeoutMs = 15000;
const char* browseNotice = "";
bool browseBufferingShown = false;
const char* reconnectingNotice() { return musicText("Reconnecting…", "Переподключаюсь…"); }
const char* browseError = "";
bool russianMusicSearch = false;
String musicQuery;
bool musicArtistsTab = false;
MusicList musicSearchTabs[2];
uint32_t musicSearchToken = 0;
String musicArtistId;
String musicArtistName;
MusicView musicArtistBackView = MusicView::Library;
int musicSearchCaretX = 17;
uint32_t musicSearchBlinkAt = 0;
bool musicSearchCaretVisible = true;
uint32_t lastMusicTick = 0;
bool shownCurrentTrackCached = false;
int musicSeekDirection = 0;
uint32_t musicSeekRepeatAt = 0;
uint32_t musicSeekPreviewMs = 0;
bool musicSeekHeld = false;
bool musicSeekMoved = false;
uint32_t musicResumeMs = 0;
bool cacheClearArmed = false;
uint32_t cacheClearArmedAt = 0;
bool musicPaused = false;
bool resumeMusicAfterRecording = false;
String musicResumeNoteId;
int musicCursor = 0;
bool musicRequested = false;
int queuedTrack = -1;
String queuedMusicId;
uint32_t queuedMusicResumeMs = 0;
ReplyAudioState shownMusicState = ReplyAudioState::Idle;
const char* musicNotice = "";
const char* musicError = "";
int musicSkipped = 0;
constexpr int MaxMusicSkips = 3;
uint8_t voiceMicLevel = 0;
uint32_t lastVoiceDraw = 0;
constexpr int VoiceOrbSize = 68;
int voiceRadius = -1;
uint32_t voiceColor = 0;
bool voiceFilled = false;
const char* voiceStatus = nullptr;
int voiceVolume = -1;
int voiceVolumeDirection = 0;
uint32_t nextVoiceVolumeStep = 0;
bool volumeDirty = false;
uint32_t volumeChangedAt = 0;
bool brightnessDirty = false;
uint32_t brightnessChangedAt = 0;
enum class LevelOverlay { None, Brightness, Volume };
LevelOverlay levelOverlay = LevelOverlay::None;
LevelOverlay shownLevelOverlay = LevelOverlay::None;
int shownLevelValue = 0;
uint32_t levelOverlayUntil = 0;
int levelRepeat = 0;
bool levelArrowLatched = false;
uint32_t nextLevelRepeat = 0;
int lastClockMinute = -1;
int lastSavedHour = -1;
constexpr uint32_t RecordHoldMs = 1000;
constexpr uint32_t VoiceHoldMs = 80;
constexpr uint32_t MinRecordSamples = SampleRate * 3 / 2;
constexpr uint32_t MinVoiceSamples = ImaAdpcmBlockSamples * 5;
constexpr uint32_t MaxVoiceSamples = SampleRate * 8 / ImaAdpcmBlockSamples * ImaAdpcmBlockSamples;
constexpr size_t VoiceRecordingBytes = sizeof(ImaAdpcmWavHeader)
    + MaxVoiceSamples / ImaAdpcmBlockSamples * ImaAdpcmBlockBytes;
constexpr size_t MaxHistoryNotes = 20;
uint32_t lastHomeStatsCheck = 0;
bool homeQueueDirty = false;
bool homeWidgetsVisible = false;
bool awaitingReply = false;
bool replyReady = false;
int convStage = 0;

int drawReplySegment(const String& text, int y, int& row, uint32_t color, int maxRows = 1000000);
void showReply();
String clockText();
String sanitizeEmoji(const String& text);
void drawVoice();
void clearMusicBrowse();
void showMusic();
#if MUSIC_ONLY
void openFavoriteTracks();
#endif
void applyVolume();
bool prepareMic();
void stopMic();
bool audioBusy();
String newSessionId();
void writeSessionFile(const String& notePath, const String& session);

void resetReplyScroll() {
    replyOffset = 0;
    replyZoomAnchor = SIZE_MAX;
}

constexpr uint32_t RecordDot = 0xE6444E;
constexpr uint32_t RecordOrb = 0xE52D46;
constexpr uint32_t ReplyOrb = 0x2278F6;
// On the indexed frame, drawing colors are palette slots. The palette stores
// the same RGB colors as the LCD, including the theme swatches.
constexpr Theme FrameColors{nullptr, 0, 1, 2, 3, 4, 5};
constexpr uint32_t FirstSwatch = 6;
constexpr uint32_t MusicTrackGray = 0x686868;
constexpr uint32_t SwitchGreen = 0x4CD964;
constexpr uint32_t RecordDotIndex = FirstSwatch + ThemeCount;
constexpr uint32_t RecordOrbIndex = RecordDotIndex + 1;
constexpr uint32_t ReplyOrbIndex = RecordOrbIndex + 1;
constexpr uint32_t MusicLogoIndex = ReplyOrbIndex + 1;
constexpr uint32_t MusicBackdropIndex = MusicLogoIndex + 1;
constexpr uint32_t QrWhiteIndex = MusicBackdropIndex + 1;
constexpr uint32_t QrBlackIndex = QrWhiteIndex + 1;
static_assert(QrBlackIndex < 16, "UI palette must fit in four bits");

LGFX_Sprite* frameBuffer = nullptr;
uint32_t framesPresented = 0;
struct ScreenRegion {
    int left;
    int top;
    int right;
    int bottom;
};
ScreenRegion dirtyRegion{};

const Theme& activeTheme() {
#if MUSIC_ONLY
    if (page == Page::Wifi || page == Page::NetworkName
        || page == Page::Password || (page == Page::Music && musicView != MusicView::Player)) {
        return MusicTheme;
    }
#endif
    if (page != Page::Music) {
        return Themes[themeIndex];
    }
    if (waveMode && musicView != MusicView::Library && musicView != MusicView::OfflineList
        && musicView != MusicView::SearchInput && musicView != MusicView::SearchResults) {
        return WaveTheme;
    }
    return offlineMode && musicView == MusicView::Player ? CachedMusicTheme : MusicTheme;
}

const Theme& themeColors() {
    return frameBuffer ? FrameColors : activeTheme();
}

uint32_t uiColor(uint32_t index, uint32_t rgb) {
    return frameBuffer ? index : rgb;
}

void updateFramePalette(bool dimmed = false) {
    if (!frameBuffer) {
        return;
    }
    const auto& theme = activeTheme();
    const auto setColor = [dimmed](size_t index, uint32_t color) {
        if (dimmed) {
            color = (color & 0xfefefe) >> 1;
        }
        frameBuffer->setPaletteColor(index, color);
    };
    const uint32_t colors[] = {theme.background, theme.panel, theme.heading,
                               theme.text, theme.accent, theme.signal};
    for (size_t i = 0; i < sizeof(colors) / sizeof(colors[0]); ++i) {
        setColor(i, colors[i]);
    }
    for (size_t i = 0; i < ThemeCount; ++i) {
        setColor(FirstSwatch + i, Themes[i].accent);
    }
    if (page == Page::Music || page == Page::Shade || page == Page::Voice) {
        setColor(FirstSwatch, MusicTrackGray);
    }
    if (page == Page::Shade) {
        setColor(FirstSwatch + 1, SwitchGreen);
    }
    setColor(RecordDotIndex, RecordDot);
    setColor(RecordOrbIndex, RecordOrb);
    setColor(ReplyOrbIndex, ReplyOrb);
    setColor(MusicLogoIndex, MusicLogoYellow);
    setColor(MusicBackdropIndex, MusicTheme.background);
    setColor(QrWhiteIndex, 0xFFFFFF);
    setColor(QrBlackIndex, 0x000000);
}

void invalidate(int x, int y, int width, int height) {
    if (!frameBuffer) {
        return;
    }
    const int right = std::min(x + width, static_cast<int>(frameBuffer->width()));
    const int bottom = std::min(y + height, static_cast<int>(frameBuffer->height()));
    if (dirtyRegion.right == dirtyRegion.left) {
        dirtyRegion = {x, y, right, bottom};
    } else {
        dirtyRegion.left = std::min(dirtyRegion.left, x);
        dirtyRegion.top = std::min(dirtyRegion.top, y);
        dirtyRegion.right = std::max(dirtyRegion.right, right);
        dirtyRegion.bottom = std::max(dirtyRegion.bottom, bottom);
    }
}

constexpr int LevelBarWidth = 7;
constexpr int LevelBarHeight = 50;
constexpr int LevelBarRight = 14;

void drawLevelBar(LovyanGFX& display, int x, int y, int width, int height, int percent, bool vertical = false) {
    const uint32_t track = display.hasPalette() ? FirstSwatch : MusicTrackGray;
    const uint32_t accent = display.hasPalette() ? FrameColors.accent : activeTheme().accent;
    display.fillRoundRect(x, y, width, height, 3, track);
    const int length = (vertical ? height : width) * percent / 100;
    if (length > 0) {
        display.fillRoundRect(x, vertical ? y + height - length : y,
                              vertical ? width : length, vertical ? length : height,
                              std::min(3, length / 2), accent);
    }
}

void paintLevelOverlay(bool icon, bool meter, int percent) {
    auto& display = M5Cardputer.Display;
    const auto& theme = activeTheme();
    const int x = display.width() / 2;
    const int y = display.height() / 2;
    const uint32_t accent = theme.accent;
    display.startWrite();
    if (icon) {
        display.fillCircle(x, y, 24, theme.panel);
    }
    if (icon && levelOverlay == LevelOverlay::Brightness) {
        display.drawCircle(x, y - 5, 8, accent);
        display.drawLine(x - 5, y + 1, x - 3, y + 9, accent);
        display.drawLine(x + 5, y + 1, x + 3, y + 9, accent);
        display.drawFastHLine(x - 3, y + 9, 7, accent);
        display.drawFastHLine(x - 2, y + 12, 5, accent);
        display.drawFastVLine(x, y - 19, 3, accent);
        display.drawFastHLine(x - 15, y - 5, 3, accent);
        display.drawFastHLine(x + 13, y - 5, 3, accent);
        display.drawLine(x - 11, y - 15, x - 9, y - 13, accent);
        display.drawLine(x + 11, y - 15, x + 9, y - 13, accent);
    } else if (icon) {
        display.fillRect(x - 14, y - 5, 8, 11, accent);
        display.fillTriangle(x - 8, y - 5, x + 1, y - 12, x + 1, y + 12, accent);
        display.fillTriangle(x - 8, y - 5, x + 1, y + 12, x - 8, y + 5, accent);
        display.drawLine(x + 5, y - 5, x + 8, y - 2, accent);
        display.drawFastVLine(x + 8, y - 2, 5, accent);
        display.drawLine(x + 8, y + 2, x + 5, y + 5, accent);
        display.drawLine(x + 9, y - 10, x + 13, y - 5, accent);
        display.drawFastVLine(x + 13, y - 5, 11, accent);
        display.drawLine(x + 13, y + 5, x + 9, y + 10, accent);
    }
    if (meter) {
        drawLevelBar(display, display.width() - LevelBarRight, y + 31 - LevelBarHeight,
                     LevelBarWidth, LevelBarHeight, percent, true);
    }
    display.endWrite();
}

void presentFrame() {
    if (!frameBuffer) {
        return;
    }
    auto& display = M5Cardputer.Display;
    const bool overlay = levelOverlay != LevelOverlay::None;
    const bool wasOverlay = shownLevelOverlay != LevelOverlay::None;
    const bool modeChanged = levelOverlay != shownLevelOverlay;
    const int value = levelOverlay == LevelOverlay::Brightness ? brightnessPct : volumeLevel * 10;
    if (overlay != wasOverlay) {
        dirtyRegion = {0, 0, display.width(), display.height()};
    }
    const bool background = dirtyRegion.right > dirtyRegion.left;
#if MUSIC_ONLY
    bool retryCover = false;
#endif
    const auto overlaps = [background](int left, int top, int right, int bottom) {
        return background && dirtyRegion.left < right && dirtyRegion.right > left
            && dirtyRegion.top < bottom && dirtyRegion.bottom > top;
    };
    const int centerX = display.width() / 2;
    const int centerY = display.height() / 2;
    const bool icon = modeChanged || overlaps(centerX - 24, centerY - 24, centerX + 25, centerY + 25);
    const int meterX = display.width() - LevelBarRight;
    const bool meter = modeChanged || shownLevelValue != value
        || overlaps(meterX, centerY + 31 - LevelBarHeight, meterX + LevelBarWidth, centerY + 31);
    const bool hud = overlay && (icon || meter);
    if (!background && !hud) {
        return;
    }
    display.waitDisplay();
    if (background) {
        if (overlay) {
            updateFramePalette(true);
        }
#if MUSIC_ONLY
        const bool coverShown = page == Page::Music && musicView == MusicView::Player && !musicKeyHints
            && (!musicRequested || replyAudioState() != ReplyAudioState::Loading)
            && musicCoverReady && musicCoverId == currentTrack.id;
        const bool coverOverlaps = overlaps(MusicCoverX, MusicCoverY, MusicCoverX + MusicCoverSize, MusicCoverY + MusicCoverSize);
#endif
        const auto pushFrame = [&](int left, int top, int right, int bottom) {
            display.setClipRect(left, top, right - left, bottom - top);
            frameBuffer->pushSprite(0, 0);
            display.waitDMA();
        };
#if MUSIC_ONLY
        if (musicCoverOnPanel && coverShown && coverOverlaps) {
            // The sprite holds a placeholder here: push around the cover so no redraw blanks it.
            const int left = std::max(dirtyRegion.left, MusicCoverX);
            const int top = std::max(dirtyRegion.top, MusicCoverY);
            const int right = std::min(dirtyRegion.right, MusicCoverX + MusicCoverSize);
            const int bottom = std::min(dirtyRegion.bottom, MusicCoverY + MusicCoverSize);
            if (top > dirtyRegion.top) {
                pushFrame(dirtyRegion.left, dirtyRegion.top, dirtyRegion.right, top);
            }
            if (bottom < dirtyRegion.bottom) {
                pushFrame(dirtyRegion.left, bottom, dirtyRegion.right, dirtyRegion.bottom);
            }
            if (left > dirtyRegion.left) {
                pushFrame(dirtyRegion.left, top, left, bottom);
            }
            if (right < dirtyRegion.right) {
                pushFrame(right, top, dirtyRegion.right, bottom);
            }
        } else
#endif
        {
            pushFrame(dirtyRegion.left, dirtyRegion.top, dirtyRegion.right, dirtyRegion.bottom);
#if MUSIC_ONLY
            if (coverOverlaps) {
                musicCoverOnPanel = false;
            }
#endif
        }
        display.clearClipRect();
#if MUSIC_ONLY
        if (!overlay && coverShown && coverOverlaps && !musicCoverOnPanel) {
            if (drawMusicCover(musicCoverId, display, MusicCoverX, MusicCoverY, MusicCoverSize)) {
                musicCoverOnPanel = true;
                display.startWrite();
                const uint32_t panel = activeTheme().panel;
                constexpr int right = MusicCoverX + MusicCoverSize - 1;
                constexpr int bottom = MusicCoverY + MusicCoverSize - 1;
                display.drawPixel(MusicCoverX, MusicCoverY, panel);
                display.drawPixel(right, MusicCoverY, panel);
                display.drawPixel(MusicCoverX, bottom, panel);
                display.drawPixel(right, bottom, panel);
                display.endWrite();
            } else {
                // Card busy: the next frame retries, so the placeholder does not stay for good.
                retryCover = true;
            }
        }
#endif
        if (overlay) {
            updateFramePalette();
        }
    }
    if (hud) {
        paintLevelOverlay(icon, meter, value);
    }
    shownLevelOverlay = levelOverlay;
    shownLevelValue = value;
    dirtyRegion = {};
    ++framesPresented;
#if MUSIC_ONLY
    if (retryCover) {
        invalidate(MusicCoverX, MusicCoverY, MusicCoverSize, MusicCoverSize);
    }
#endif
}

bool hasUnicode(const char* value) {
    return std::any_of(value, value + std::strlen(value), [](unsigned char ch) { return ch >= 0x80; });
}

void drawText(const char* value, int x, int y, int width, float maxSize, uint32_t color) {
    auto& display = *drawTarget;
    const bool useUnicodeFont = display.getFont() == &fonts::Font0 && hasUnicode(value);
    if (useUnicodeFont) {
        display.setFont(&fonts::efontJA_12);
        y -= 2;
    }
    display.setTextSize(1);
    display.setTextColor(color);
    if (maxSize >= 2 && display.textWidth(value) * 2 <= width) {
        display.setTextSize(2);
    }
    if (display.textWidth(value) <= width) {
        display.drawString(value, x, y);
    } else {
        String label(value);
        do {
            size_t end = label.length() - 1;
            while (end > 0 && (static_cast<uint8_t>(label[end]) & 0xC0) == 0x80) {
                --end;
            }
            label.remove(end);
        } while (!label.isEmpty() && display.textWidth(label + "...") > width);
        label += "...";
        display.drawString(label, x, y);
    }
    if (useUnicodeFont) {
        display.setFont(&fonts::Font0);
    }
}

void drawBattery() {
    auto& display = *drawTarget;
    const auto& theme = themeColors();
    const int x = display.width() - 42;
    display.fillRect(x - 2, 3, 46, 11, theme.background);
    display.drawRect(x, 5, 12, 7, theme.text);
    display.fillRect(x + 12, 7, 2, 3, theme.text);
    invalidate(x - 2, 3, 46, 11);
    if (batteryLevel >= 0) {
        const int fill = std::max(0, std::min(10, batteryLevel / 10));
        if (fill > 0) {
            display.fillRect(x + 1, 6, fill, 5, batteryLevel <= 20 ? theme.signal : theme.accent);
        }
        char label[8];
        snprintf(label, sizeof(label), "%d", batteryLevel);
        drawText(label, x + 16, 5, 26, 1, theme.text);
    } else {
        drawText("--", x + 16, 5, 26, 1, theme.text);
    }
}

void drawSmallMusicLogo(int left, int top, uint32_t color) {
    constexpr int stride = (MusicLogoSize + 7) / 8;
    for (int y = 0; y < MusicLogoSize; y += 2) {
        for (int x = 0; x < MusicLogoSize; x += 2) {
            if (MusicLogoMask[y * stride + x / 8] & (0x80 >> (x % 8))) {
                drawTarget->drawPixel(left + x / 2, top + y / 2, color);
            }
        }
    }
}

void drawStatusBar() {
    auto& display = *drawTarget;
    const auto& theme = themeColors();
    display.startWrite();
    display.fillRect(0, 0, display.width(), 16, theme.background);
    const bool online = !currentWifi.isEmpty();
    const bool sharing = page == Page::WirelessDisk && wirelessDiskState() == DiskState::Ready;
    for (int i = 0; i < 3; ++i) {
        const int height = 4 + i * 3;
        display.fillRect(7 + i * 4, 13 - height, 3, height, (online || sharing) ? theme.accent : theme.text);
    }
    String status;
    if (sharing) {
        status = "Обмен файлами";
    } else if (page != Page::Voice && connection == ConnectionState::Sending) {
        status = "Отправляю…";
    } else if (page != Page::Voice && connection == ConnectionState::Waiting) {
        status = "Думаю…";
    } else {
#if MUSIC_ONLY
        status = online ? currentWifi : musicText("Offline", "Нет сети");
#else
        status = online ? (bridgePaired() ? currentWifi : "Нет ключа") : "Нет сети";
#endif
    }
    const bool backgroundMusic = page != Page::Music && musicRequested && !musicPaused
        && replyAudioState() == ReplyAudioState::Playing;
    drawText(status.c_str(), 24, 5, display.width() - (backgroundMusic ? 136 : 120),
             1, online ? theme.heading : theme.text);
    if (backgroundMusic) {
        const int logo = display.width() - 111;
        display.fillRoundRect(logo - 1, 0, 16, 16, 2, uiColor(MusicBackdropIndex, MusicTheme.background));
        drawSmallMusicLogo(logo, 1, uiColor(MusicLogoIndex, MusicLogoYellow));
    }
    drawText(clockText().c_str(), display.width() - 94, 5, 30, 1, online ? theme.heading : theme.text);
    if (unreadEvents > 0) {
        const int bellX = display.width() - 60;
        const uint32_t red = uiColor(RecordDotIndex, RecordDot);
        display.fillRoundRect(bellX - 2, 4, 5, 6, 2, red);
        display.drawFastHLine(bellX - 3, 10, 7, red);
        display.drawPixel(bellX, 12, red);
    }
    const int dotX = display.width() - 50;
    if (capturing) {
        display.fillCircle(dotX, 8, 4, uiColor(RecordDotIndex, RecordDot));
    } else {
        display.drawCircle(dotX, 8, 4, uiColor(RecordDotIndex, RecordDot));
    }
    drawBattery();
    display.endWrite();
    invalidate(0, 0, display.width(), 16);
}

void pageFrame(const char* title) {
    homeWidgetsVisible = false;
    auto& display = *drawTarget;
    const auto& theme = themeColors();
    display.startWrite();
    updateFramePalette();
    display.fillScreen(theme.background);
    invalidate(0, 0, display.width(), display.height());
    display.fillRoundRect(3, 19, display.width() - 6, display.height() - 22, 6, theme.panel);
    display.setTextDatum(textdatum_t::top_left);
    display.setFont(&fonts::Font0);
    drawStatusBar();
    if (title && *title) {
        drawText(title, 8, 24, display.width() - 16, 1, theme.heading);
    }
    display.endWrite();
}

void screen(const char* title, const char* message, bool highlight = false, int titleY = 45) {
    homeWidgetsVisible = false;
    auto& display = *drawTarget;
    const auto& theme = themeColors();
    display.startWrite();
    updateFramePalette();
    display.fillScreen(theme.background);
    invalidate(0, 0, display.width(), display.height());
    display.fillRoundRect(3, 19, display.width() - 6, display.height() - 22, 6, theme.panel);
    display.setTextDatum(textdatum_t::top_left);
    display.setFont(&fonts::Font0);
    drawStatusBar();
    drawText(title, 8, titleY, display.width() - 16, 2, highlight ? theme.signal : theme.heading);
    if (message && *message) {
        drawText(message, 8, titleY + 24, display.width() - 16, 1, theme.text);
    }
    display.endWrite();
    Serial.printf("%s | %s\n", title, message ? message : "");
}

void drawMeter() {
    auto& display = *drawTarget;
    const auto& theme = themeColors();
    const int width = display.width() - 16;
    const int stride = width / MeterBars;
    const int y = (display.height() + 52) / 2;
    constexpr int height = 33;
    display.fillRect(8, y - 16, width, height, theme.panel);
    for (size_t i = 0; i < MeterBars; ++i) {
        const int barHeight = 3 + meter[i];
        display.fillRoundRect(8 + i * stride, y - barHeight / 2, stride - 2, barHeight, 2, theme.accent);
    }
    invalidate(8, y - 16, width, height);
}

void updateMeter() {
    if (page == Page::Voice) {
        voiceMicLevel = std::max<int>(pcmLevel(samples, ImaAdpcmBlockSamples, 3500), voiceMicLevel * 3 / 4);
        return;
    }
    for (size_t bar = 0; bar < MeterBars; ++bar) {
        int peak = 0;
        for (size_t i = bar * BlockSamples / MeterBars; i < (bar + 1) * BlockSamples / MeterBars; ++i) {
            const int sample = samples[i];
            peak = std::max(peak, sample < 0 ? -sample : sample);
        }
        meter[bar] = std::max(std::min(28, peak / 240), meter[bar] * 3 / 4);
    }
    if (millis() - lastMeterDraw >= 65) {
        lastMeterDraw = millis();
        drawMeter();
    }
}

void drawScreenDots() {
    auto& display = *drawTarget;
    const auto& theme = themeColors();
    const int startX = display.width() / 2 - ScreenCount * 4 + 4;
    for (int i = 0; i < ScreenCount; ++i) {
        const int x = startX + i * 8;
        display.fillCircle(x, 128, 2, theme.panel);
        display.fillCircle(x, 128, i == screenIndex ? 2 : 1, i == screenIndex ? theme.accent : theme.text);
    }
}

struct HomeStats {
    unsigned pending = 0;
    uint64_t totalBytes = 0;
    uint64_t freeBytes = UINT64_MAX;
};

HomeStats homeStatsCache;
bool homeStatsLoaded = false;

HomeStats gatherHomeStats() {
    HomeStats stats;
    if (!takeCard()) {
        return stats;
    }
    if (mountCard()) {
        File directory = SD.open(Recordings);
        if (directory && directory.isDirectory()) {
            for (File entry = directory.openNextFile(); entry; entry = directory.openNextFile()) {
                const String name = entry.name();
                if (!entry.isDirectory() && name.endsWith(VoiceWavSuffix)) {
                    if (!name.endsWith(SentVoiceWavSuffix)) {
                        ++stats.pending;
                    }
                } else if (!entry.isDirectory() && name.endsWith(".wav")) {
                    const String id = name.substring(0, name.length() - 4);
                    if (!SD.exists(String(Recordings) + "/" + id + ".txt")) {
                        ++stats.pending;
                    }
                } else if (!entry.isDirectory() && name.endsWith(".msg")) {
                    const String id = name.substring(0, name.length() - 4);
                    if (!SD.exists(String(Recordings) + "/" + id + ".txt")) {
                        ++stats.pending;
                    }
                }
                entry.close();
            }
        }
        directory.close();
        stats.totalBytes = SD.totalBytes();
        stats.freeBytes = stats.totalBytes - std::min(stats.totalBytes, SD.usedBytes());
        unmountCard();
    }
    releaseCard();
    return stats;
}

bool refreshHomeStats() {
    const HomeStats fresh = gatherHomeStats();
    if (fresh.freeBytes == UINT64_MAX) {
        return false;
    }
    homeStatsCache = fresh;
    homeStatsLoaded = true;
    homeQueueDirty = false;
    return true;
}

String formatBytes(uint64_t bytes) {
    if (bytes >= 1073741824ULL) {
        return String(static_cast<double>(bytes) / 1073741824.0, 1) + " ГБ";
    }
    return String(static_cast<unsigned long>(bytes / 1048576)) + " МБ";
}

String clockText() {
    const time_t now = time(nullptr);
    if (now < 1700000000) {
        return "--:--";
    }
    tm parts{};
    localtime_r(&now, &parts);
    char label[6];
    snprintf(label, sizeof(label), "%02d:%02d", parts.tm_hour, parts.tm_min);
    return String(label);
}

void drawWidget(int x, int y, int w, int h, const char* label, const String& value, int fill = 0) {
    auto& display = *drawTarget;
    const auto& theme = themeColors();
    display.fillRoundRect(x, y, w, h, 4, theme.background);
    drawText(label, x + 6, y + 3, w - 12, 1, theme.text);
    drawText(value.c_str(), x + 6, y + 14, w - 12, 2, theme.heading);
    if (fill > 0) {
        display.setClipRect(x, y, fill, h);
        display.fillRoundRect(x, y, w, h, 4, theme.accent);
        drawText(label, x + 6, y + 3, w - 12, 1, theme.panel);
        drawText(value.c_str(), x + 6, y + 14, w - 12, 2, theme.panel);
        display.clearClipRect();
    }
}

constexpr int RecordProgressSteps = 20;

void drawRecordWidget() {
    auto& display = *drawTarget;
    constexpr int x = 82;
    constexpr int y = 24;
    constexpr int height = 32;
    const int width = display.width() - x - 8;
    display.startWrite();
    drawWidget(x, y, width, height, "Запись", "SPACE", width * recordHoldProgress / RecordProgressSteps);
    display.endWrite();
    invalidate(x, y, width, height);
}

void drawQueueWidget() {
    drawWidget(8, 24, 70, 32, "В очереди", String(homeStatsCache.pending));
    invalidate(8, 24, 70, 32);
}

void drawHomeNotice() {
    auto& display = *drawTarget;
    const auto& theme = themeColors();
    invalidate(8, 108, display.width() - 16, 16);
    display.fillRect(8, 108, display.width() - 16, 16, theme.panel);
    drawText("1", 8, 112, 7, 1, theme.text);
    display.fillRoundRect(18, 108, 16, 16, 3, uiColor(MusicBackdropIndex, MusicTheme.background));
    drawSmallMusicLogo(19, 109, uiColor(MusicLogoIndex, MusicLogoYellow));
    drawText("2", 43, 112, 7, 1, theme.text);
    display.drawRoundRect(53, 108, 16, 16, 3, theme.accent);
    display.drawRect(58, 114, 6, 7, theme.accent);
    display.drawRect(59, 111, 4, 4, theme.accent);
    if (homeNotice && *homeNotice) {
        drawText(homeNotice, 75, 112, display.width() - 83, 1, theme.accent);
    }
}

void drawDiskQr(const char* payload, int x, int y) {
    constexpr int Version = 4;
    constexpr int Scale = 2;
    constexpr int Quiet = 4;
    uint8_t bits[((Version * 4 + 17) * (Version * 4 + 17) + 7) / 8];
    QRCode qr{};
    if (lgfx_qrcode_initText(&qr, bits, Version, 0, payload) != 0) {
        return;
    }
    auto& display = *drawTarget;
    const int width = (qr.size + 2 * Quiet) * Scale;
    display.fillRect(x, y, width, width, uiColor(QrWhiteIndex, 0xFFFFFF));
    const auto black = uiColor(QrBlackIndex, 0x000000);
    display.startWrite();
    for (int row = 0; row < qr.size; ++row) {
        for (int column = 0; column < qr.size; ++column) {
            if (lgfx_qrcode_getModule(&qr, column, row)) {
                display.fillRect(x + (column + Quiet) * Scale, y + (row + Quiet) * Scale,
                                 Scale, Scale, black);
            }
        }
    }
    display.endWrite();
}

void showWirelessDisk() {
    shownDiskState = wirelessDiskState();
    if (shownDiskState != DiskState::Ready) {
        const char* message = "Запускаю Wi-Fi…";
        if (shownDiskState == DiskState::NoCard) {
            message = "Проверь microSD";
        } else if (shownDiskState == DiskState::Failed) {
            message = "Ошибка запуска Wi-Fi";
        } else if (shownDiskState == DiskState::Stopping) {
            message = "Выключаю Wi-Fi…";
        }
        screen("Беспроводной диск", message);
        return;
    }
    pageFrame(nullptr);
    const auto& theme = themeColors();
    drawText("1  Сеть Wi-Fi", 19, 19, 103, 1, theme.heading);
    drawText("2  Файлы", 139, 19, 103, 1, theme.heading);
    char payload[64];
    snprintf(payload, sizeof(payload), "WIFI:T:WPA;S:%s;P:%s;;", wirelessDiskName(), wirelessDiskPassword());
    drawDiskQr(payload, 19, 29);
    drawDiskQr(DiskUrl, 139, 29);
    drawText(wirelessDiskName(), 9, 111, 125, 1, theme.text);
    drawText(wirelessDiskPassword(), 9, 121, 125, 1, theme.text);
    drawText(DiskHost, 139, 111, 96, 1, theme.text);
    drawText("U / Esc  Выход", 139, 121, 96, 1, theme.text);
}

void enterWirelessDisk() {
    cancelReplyAudio();
    musicRequested = false;
    resumeMusicAfterRecording = false;
    musicResumeNoteId = "";
    clearMusicBrowse();
    queuedTrack = -1;
    musicPaused = false;
    musicResumeMs = 0;
    page = Page::WirelessDisk;
    openWirelessDisk();
    showWirelessDisk();
}

void showHome() {
    pageFrame(nullptr);
    auto& display = *drawTarget;
    const auto& theme = themeColors();
    const int width = display.width();
    if (!homeStatsLoaded || homeQueueDirty) {
        refreshHomeStats();
    }
    display.startWrite();
    drawQueueWidget();
    drawRecordWidget();
    display.fillRoundRect(8, 60, width - 16, 46, 4, theme.background);
    if (replyReady) {
        display.fillCircle(18, 67, 3, theme.accent);
        drawText("Новый ответ · нажми вниз", 26, 64, width - 40, 1, theme.accent);
    } else if (!latestReply.isEmpty()) {
        drawText("Последний ответ", 14, 64, width - 28, 1, theme.text);
    }
    if (!latestReply.isEmpty()) {
        display.setFont(&fonts::efontJA_12);
        display.setTextSize(1);
        int row = 0;
        const int savedOffset = replyOffset;
        replyOffset = 0;
        drawReplySegment(sanitizeEmoji(latestReply), 78, row, theme.heading, 2);
        replyOffset = savedOffset;
        display.setFont(&fonts::Font0);
    } else {
        drawText("SPACE: держи 1 с для записи", 14, 74, width - 28, 1, theme.heading);
        drawText("2 раза — текст, 3 — голос", 14, 88, width - 28, 1, theme.text);
    }
    display.endWrite();
    drawHomeNotice();
    drawScreenDots();
    homeWidgetsVisible = true;
    Serial.printf("%s | %s\n", currentWifi.isEmpty() ? "Offline recorder" : "Voice notes", homeNotice);
}

constexpr const char* SettingsLabels[] = {"Сети Wi-Fi", "Цветовая тема", "Монитор системы", "Справка"};
constexpr int SettingsItems = sizeof(SettingsLabels) / sizeof(SettingsLabels[0]);

constexpr const char* QuickPhrases[] = {
    "Что у меня сегодня по задачам?",
    "Какие расходы за этот месяц?",
    "Сколько денег на счетах?",
    "Какая сейчас погода?",
    "Добавь задачу: купить молоко",
};
constexpr int QuickPhraseCount = 5;

void drawSettingsRow(int i) {
    auto& display = *drawTarget;
    const auto& theme = themeColors();
    const int y = 40 + i * 18;
    const bool selected = i == settingsSelection;
    invalidate(6, y - 2, display.width() - 12, 17);
    display.fillRect(6, y - 2, display.width() - 12, 17, theme.panel);
    if (selected) {
        display.fillRoundRect(6, y - 2, display.width() - 12, 16, 4, theme.background);
    }
    drawText(SettingsLabels[i], 14, y, display.width() - 28, 1, selected ? theme.accent : theme.heading);
}

void showSettings() {
    settingsSelection = 0;
    pageFrame("Настройки");
    for (int i = 0; i < SettingsItems; ++i) {
        drawSettingsRow(i);
    }
    drawScreenDots();
    Serial.println("Settings");
}

struct MonitorHistory {
    static constexpr int Capacity = 48;
    uint8_t values[Capacity]{};
    int next = 0;
    int count = 0;

    void push(uint8_t value) {
        values[next] = value;
        next = (next + 1) % Capacity;
        count = std::min(count + 1, int(Capacity));
    }

    uint8_t at(int i) const {
        return values[(next - count + i + Capacity) % Capacity];
    }
};

enum class MonitorTab { CPU, RAM, Storage };
constexpr int MonitorBodyTop = 42;
constexpr int MonitorDetailTop = 139;
constexpr int MonitorLineHeight = 12;
MonitorTab monitorTab = MonitorTab::CPU;
bool monitorRunning = false;
MonitorHistory cpuHistory;
MonitorHistory heapHistory;
CpuSample cpuSample;
RamDetails ramDetails;
FlashLayout flashLayout;
bool monitorFlashLoaded = false;
int monitorTaskOffset = 0;
int monitorRamScroll = 0;
int monitorStorageScroll = 0;
int monitorScrollDirection = 0;
uint32_t monitorHeap = 0;
uint32_t monitorHeapFree = 0;
uint32_t monitorHeapMin = 0;
uint32_t monitorHeapLargest = 0;
uint32_t nextMonitorSample = 0;
uint32_t nextMonitorScroll = 0;
uint32_t nextRamDetailsSample = 0;
uint32_t nextStorageSample = 0;
size_t monitorLogBytes = 0;
size_t monitorOldLogBytes = 0;

void drawMonitorGraph(const MonitorHistory& history, int y, int height) {
    if (y + height <= MonitorBodyTop) {
        return;
    }
    auto& display = *drawTarget;
    const auto& theme = themeColors();
    const int x = 10;
    const int width = display.width() - 20;
    display.fillRoundRect(x, y, width, height, 3, theme.background);
    for (int line = 1; line < 4; ++line) {
        display.drawFastHLine(x + 2, y + line * (height - 1) / 4, width - 4, theme.panel);
    }
    int previousX = 0;
    int previousY = 0;
    for (int i = 0; i < history.count; ++i) {
        const int pointX = x + 2 + (MonitorHistory::Capacity - history.count + i) * (width - 5)
            / (MonitorHistory::Capacity - 1);
        const int pointY = y + height - 3 - history.at(i) * (height - 5) / 100;
        if (i) {
            display.drawLine(previousX, previousY, pointX, pointY, theme.accent);
        }
        display.drawPixel(pointX, pointY, theme.accent);
        previousX = pointX;
        previousY = pointY;
    }
}

void drawMonitorCpu() {
    const auto& theme = themeColors();
    const int width = drawTarget->width();
    char summary[42];
    if (cpuSample.available) {
        snprintf(summary, sizeof(summary), "ЦП %u%%   0: %u%%  1: %u%%",
                 cpuSample.load, cpuSample.core[0], cpuSample.core[1]);
    } else {
        snprintf(summary, sizeof(summary), "Замер нагрузки…");
    }
    drawText(summary, 11, 43, width - 22, 1, theme.heading);
    drawMonitorGraph(cpuHistory, 55, 33);
    constexpr int Rows = 3;
    for (int row = 0; row < Rows && size_t(monitorTaskOffset + row) < cpuSample.taskCount; ++row) {
        const auto& task = cpuSample.tasks[monitorTaskOffset + row];
        const int y = 95 + row * 11;
        char percent[8];
        snprintf(percent, sizeof(percent), "%u%%", task.load);
        drawText(task.name, 12, y, width - 60, 1, theme.text);
        drawText(percent, width - 42, y, 30, 1, theme.accent);
    }
}

String heapKiB(uint32_t bytes) {
    return String(bytes / 1024) + " КиБ";
}

String monitorBytes(uint32_t bytes) {
    if (bytes < 1024) {
        return String(bytes) + " B";
    }
    return String(bytes / 1024.0f, 1) + " КиБ";
}

int monitorBodyBottom() {
    return drawTarget->height() - 6;
}

int monitorScrollLimit(int detailRows) {
    return std::max(0, MonitorDetailTop + detailRows * MonitorLineHeight - monitorBodyBottom());
}

int ramDetailRows() {
    return 5 + ramDetails.stackCount;
}

int storageDetailRows() {
    return 3 + flashLayout.count * 2 + (monitorLogBytes || monitorOldLogBytes)
        + (monitorLogBytes > 0) + (monitorOldLogBytes > 0);
}

bool monitorDetailVisible(int row, int scroll) {
    const int y = MonitorDetailTop + row * MonitorLineHeight - scroll;
    return y + MonitorLineHeight > MonitorBodyTop && y < monitorBodyBottom();
}

void drawMonitorDetail(int row, int scroll, const char* label, const String& value, bool heading = false) {
    if (!monitorDetailVisible(row, scroll)) {
        return;
    }
    const int y = MonitorDetailTop + row * MonitorLineHeight - scroll;
    const auto& theme = themeColors();
    const int right = drawTarget->width() - 16;
    drawTarget->setTextSize(1);
    const bool unicode = hasUnicode(value.c_str());
    if (unicode) {
        drawTarget->setFont(&fonts::efontJA_12);
    }
    const int valueWidth = drawTarget->textWidth(value);
    if (unicode) {
        drawTarget->setFont(&fonts::Font0);
    }
    drawText(label, 11, y, right - 11 - (valueWidth ? valueWidth + 6 : 0), 1,
             heading ? theme.heading : theme.text);
    if (valueWidth) {
        drawText(value.c_str(), right - valueWidth, y, valueWidth, 1, theme.accent);
    }
}

void drawMonitorScrollbar(int scroll, int limit) {
    if (!limit) {
        return;
    }
    const auto& theme = themeColors();
    const int x = drawTarget->width() - 8;
    const int height = monitorBodyBottom() - MonitorBodyTop;
    const int thumb = std::max(8, height * height / (height + limit));
    drawTarget->drawFastVLine(x, MonitorBodyTop, height, theme.background);
    drawTarget->drawFastVLine(x, MonitorBodyTop + scroll * (height - thumb) / limit, thumb, theme.accent);
}

void drawMonitorRam() {
    const auto& theme = themeColors();
    const int width = drawTarget->width();
    const int scroll = monitorRamScroll;
    if (scroll < MonitorDetailTop - MonitorBodyTop) {
        const String used = "В куче " + heapKiB(monitorHeap - monitorHeapFree) + " / " + heapKiB(monitorHeap);
        drawText(used.c_str(), 11, 43 - scroll, width - 22, 1, theme.heading);
        drawMonitorGraph(heapHistory, 55 - scroll, 45);
        const String low = "Свободно " + heapKiB(monitorHeapFree) + "  Мин. " + heapKiB(monitorHeapMin);
        const String block = "Крупнейший блок " + heapKiB(monitorHeapLargest);
        drawText(low.c_str(), 11, 107 - scroll, width - 22, 1, theme.text);
        drawText(block.c_str(), 11, 119 - scroll, width - 22, 1, theme.text);
    }
    if (scroll) {
        drawMonitorDetail(0, scroll, "Статическая DRAM", monitorBytes(ramDetails.staticData));
        drawMonitorDetail(1, scroll, "PSRAM занято / всего", ramDetails.psramTotal
            ? heapKiB(ramDetails.psramUsed) + " / " + heapKiB(ramDetails.psramTotal) : String("Нет"));
        drawMonitorDetail(2, scroll, "Буфер экрана", frameBuffer
            ? monitorBytes((width + 1) / 2 * drawTarget->height()) : String("Напрямую"));
        drawMonitorDetail(3, scroll, "Показано задач",
                          String(ramDetails.stackCount) + " / " + String(ramDetails.totalTasks));
        drawMonitorDetail(4, scroll, "Стеки задач", "Пик / резерв", true);
        for (size_t i = 0; i < ramDetails.stackCount; ++i) {
            if (monitorDetailVisible(5 + i, scroll)) {
                const auto& task = ramDetails.stacks[i];
                drawMonitorDetail(5 + i, scroll, task.name,
                                  monitorBytes(task.peak) + " / " + monitorBytes(task.reserved));
            }
        }
    }
    drawMonitorScrollbar(scroll, monitorScrollLimit(ramDetailRows()));
}

void drawMonitorStorage() {
    auto& display = *drawTarget;
    const auto& theme = themeColors();
    const int x = 10;
    const int width = display.width() - 20;
    const int scroll = monitorStorageScroll;
    const uint32_t unassigned = flashLayout.total - std::min(flashLayout.total, flashLayout.assigned);
    if (scroll < MonitorDetailTop - MonitorBodyTop) {
        const String flash = "Флеш " + String(flashLayout.total / 1048576) + " МБ / "
            + String(double(unassigned) / 1048576, 2) + " МБ свободно";
        drawText(flash.c_str(), x, 44 - scroll, width, 1, theme.heading);
        display.fillRoundRect(x, 56 - scroll, width, 10, 2, theme.background);
        if (flashLayout.total) {
            const int prefix = uint64_t(flashLayout.bootArea) * width / flashLayout.total;
            display.fillRect(x, 56 - scroll, prefix, 10, theme.text);
            for (size_t i = 0; i < flashLayout.count; ++i) {
                const auto& segment = flashLayout.segments[i];
                const int left = uint64_t(segment.offset) * width / flashLayout.total;
                const int right = uint64_t(segment.offset + segment.size) * width / flashLayout.total;
                const uint32_t color = segment.runningApp ? theme.accent
                    : (segment.kind == FlashKind::App ? theme.heading : theme.text);
                display.fillRect(x + left, 56 - scroll, std::max(1, right - left - 1), 10, color);
            }
        }
        const String app = "Прошивка Гермеса " + heapKiB(flashLayout.appImage);
        drawText(app.c_str(), x, 72 - scroll, width, 1, theme.text);

        const uint64_t sdTotal = homeStatsCache.totalBytes;
        if (sdTotal && homeStatsCache.freeBytes != UINT64_MAX) {
            const uint64_t sdUsed = sdTotal - std::min(sdTotal, homeStatsCache.freeBytes);
            const String sd = "microSD " + formatBytes(sdUsed) + " / " + formatBytes(sdTotal);
            drawText(sd.c_str(), x, 94 - scroll, width, 1, theme.heading);
            display.fillRoundRect(x, 108 - scroll, width, 10, 2, theme.background);
            const int occupied = sdUsed * width / sdTotal;
            if (occupied) {
                display.fillRoundRect(x, 108 - scroll, occupied, 10, 2, theme.accent);
            }
        } else {
            drawText("Нет данных microSD", x, 96 - scroll, width, 1, theme.text);
        }
    }

    if (!scroll) {
        drawMonitorScrollbar(0, monitorScrollLimit(storageDetailRows()));
        return;
    }
    int row = 0;
    drawMonitorDetail(row++, scroll, "Встроенная память", "Резерв", true);
    drawMonitorDetail(row++, scroll, "Загрузчик и разметка", heapKiB(flashLayout.bootArea));
    for (size_t i = 0; i < flashLayout.count; ++i) {
        const auto& segment = flashLayout.segments[i];
        if (monitorDetailVisible(row, scroll)) {
            char title[38];
            snprintf(title, sizeof(title), "%s%s", segment.label, segment.runningApp ? " (активен)" : "");
            drawMonitorDetail(row, scroll, title, heapKiB(segment.size), true);
        }
        if (!monitorDetailVisible(++row, scroll)) {
            ++row;
            continue;
        }
        const char* description = "Раздел данных";
        String usage;
        switch (segment.kind) {
        case FlashKind::App:
            description = segment.usageKnown ? "  Образ прошивки"
                : (segment.hasImageHeader ? "  Размер неизвестен" : "  Нет заголовка образа");
            if (segment.usageKnown) {
                usage = monitorBytes(segment.used);
            }
            break;
        case FlashKind::Nvs:
            description = segment.usageKnown ? "  Занято записей NVS" : "  Настройки (NVS)";
            if (segment.usageKnown) {
                usage = String(segment.used) + " / " + String(segment.capacity);
            }
            break;
        case FlashKind::Ota: description = "  Выбор раздела загрузки"; break;
        case FlashKind::Spiffs:
            description = segment.usageKnown ? "  Занято / всего" : "  Файловая система недоступна";
            if (segment.usageKnown) {
                usage = heapKiB(segment.used) + " / " + heapKiB(segment.capacity);
            }
            break;
        case FlashKind::CoreDump:
            description = segment.usageKnown ? "  Дамп сбоя" : "  Дамп сбоя недоступен";
            if (segment.usageKnown) {
                usage = monitorBytes(segment.used);
            }
            break;
        case FlashKind::Other: break;
        }
        drawMonitorDetail(row++, scroll, description, usage);
    }
    drawMonitorDetail(row++, scroll, "Вне разделов", heapKiB(unassigned));
    if (monitorLogBytes || monitorOldLogBytes) {
        drawMonitorDetail(row++, scroll, "Диагностические файлы", "", true);
    }
    if (monitorLogBytes) {
        drawMonitorDetail(row++, scroll, "  hermes.log", monitorBytes(monitorLogBytes));
    }
    if (monitorOldLogBytes) {
        drawMonitorDetail(row++, scroll, "  hermes.old", monitorBytes(monitorOldLogBytes));
    }
    drawMonitorScrollbar(scroll, monitorScrollLimit(storageDetailRows()));
}

void drawMonitorBody() {
    auto& display = *drawTarget;
    const auto& theme = themeColors();
    const int width = display.width() - 12;
    const int height = monitorBodyBottom() - MonitorBodyTop;
    display.startWrite();
    display.setClipRect(6, MonitorBodyTop, width, height);
    display.fillRect(6, MonitorBodyTop, width, height, theme.panel);
    display.setTextDatum(textdatum_t::top_left);
    display.setFont(&fonts::Font0);
    switch (monitorTab) {
    case MonitorTab::CPU: drawMonitorCpu(); break;
    case MonitorTab::RAM: drawMonitorRam(); break;
    case MonitorTab::Storage: drawMonitorStorage(); break;
    }
    display.clearClipRect();
    display.endWrite();
    invalidate(6, MonitorBodyTop, width, height);
}

void drawMonitorTabs() {
    auto& display = *drawTarget;
    const auto& theme = themeColors();
    constexpr const char* labels[] = {"ЦП", "ОЗУ", "Память"};
    const int cell = (display.width() - 14) / 3;
    display.startWrite();
    display.fillRect(7, 22, 3 * cell, 15, theme.panel);
    for (int i = 0; i < 3; ++i) {
        const int x = 7 + i * cell;
        const bool selected = i == int(monitorTab);
        if (selected) {
            display.fillRoundRect(x, 22, cell - 2, 15, 3, theme.background);
            display.drawFastHLine(x + 4, 36, cell - 10, theme.accent);
        }
        drawText(labels[i], x + 8, 26, cell - 14, 1, selected ? theme.accent : theme.text);
    }
    display.endWrite();
    invalidate(7, 22, 3 * cell, 15);
}

void sampleMonitorRam() {
    multi_heap_info_t heap{};
    heap_caps_get_info(&heap, MALLOC_CAP_INTERNAL);
    monitorHeap = heap.total_allocated_bytes + heap.total_free_bytes;
    monitorHeapFree = heap.total_free_bytes;
    monitorHeapMin = heap.minimum_free_bytes;
    monitorHeapLargest = heap.largest_free_block;
    if (monitorHeap) {
        heapHistory.push((monitorHeap - monitorHeapFree) * 100 / monitorHeap);
    }
}

void sampleMonitorRamDetails() {
    collectRamDetails(ramDetails);
    monitorRamScroll = std::min(monitorRamScroll, monitorScrollLimit(ramDetailRows()));
}

bool sampleMonitorFlashUsage() {
    const bool changed = updateFlashUsage(flashLayout);
    size_t logBytes, oldLogBytes;
    diagLogFileSizes(logBytes, oldLogBytes);
    const bool logsChanged = logBytes != monitorLogBytes || oldLogBytes != monitorOldLogBytes;
    monitorLogBytes = logBytes;
    monitorOldLogBytes = oldLogBytes;
    monitorStorageScroll = std::min(monitorStorageScroll, monitorScrollLimit(storageDetailRows()));
    return changed || logsChanged;
}

void switchMonitorTab(int step) {
    if (monitorTab == MonitorTab::CPU) {
        endCpuMonitor();
    }
    monitorTab = static_cast<MonitorTab>((int(monitorTab) + step + 3) % 3);
    const uint32_t now = millis();
    nextMonitorSample = now + 1000;
    switch (monitorTab) {
    case MonitorTab::CPU:
        beginCpuMonitor();
        break;
    case MonitorTab::RAM:
        sampleMonitorRam();
        sampleMonitorRamDetails();
        nextRamDetailsSample = now + 2000;
        break;
    case MonitorTab::Storage:
        if (!monitorFlashLoaded) {
            flashLayout = readFlashLayout();
            monitorFlashLoaded = true;
        }
        sampleMonitorFlashUsage();
        nextStorageSample = now + 3000;
        break;
    }
    drawMonitorTabs();
    drawMonitorBody();
}

void openMonitor() {
    monitorTab = MonitorTab::CPU;
    monitorTaskOffset = 0;
    monitorRamScroll = 0;
    monitorStorageScroll = 0;
    cpuHistory = {};
    heapHistory = {};
    cpuSample = {};
    monitorScrollDirection = 0;
    beginCpuMonitor();
    monitorRunning = true;
    nextMonitorSample = millis() + 1000;
    page = Page::Monitor;
    pageFrame(nullptr);
    drawMonitorTabs();
    drawMonitorBody();
}

void updateMonitorScroll() {
    auto& keyboard = M5Cardputer.Keyboard;
    const int direction = keyboard.isKeyPressed(';') ? -1 : (keyboard.isKeyPressed('.') ? 1 : 0);
    if (!direction) {
        monitorScrollDirection = 0;
        return;
    }
    const uint32_t now = millis();
    const bool newPress = direction != monitorScrollDirection;
    if (!newPress && static_cast<int32_t>(now - nextMonitorScroll) < 0) {
        return;
    }
    monitorScrollDirection = direction;
    nextMonitorScroll = now + (newPress ? 280 : 100);
    int* offset = &monitorTaskOffset;
    int maximum = std::max(0, int(cpuSample.taskCount) - 3);
    int step = direction;
    if (monitorTab == MonitorTab::RAM) {
        offset = &monitorRamScroll;
        maximum = monitorScrollLimit(ramDetailRows());
        step *= MonitorLineHeight;
    } else if (monitorTab == MonitorTab::Storage) {
        offset = &monitorStorageScroll;
        maximum = monitorScrollLimit(storageDetailRows());
        step *= MonitorLineHeight;
    }
    const int next = std::max(0, std::min(maximum, *offset + step));
    if (next != *offset) {
        *offset = next;
        drawMonitorBody();
    }
}

void updateMonitor() {
    const uint32_t now = millis();
    if (static_cast<int32_t>(now - nextMonitorSample) < 0) {
        return;
    }
    nextMonitorSample = now + 1000;
    if (monitorTab == MonitorTab::CPU) {
        collectCpuSample(cpuSample);
        if (cpuSample.available) {
            cpuHistory.push(cpuSample.load);
        }
        monitorTaskOffset = std::min(monitorTaskOffset, std::max(0, int(cpuSample.taskCount) - 3));
        drawMonitorBody();
    } else if (monitorTab == MonitorTab::RAM) {
        sampleMonitorRam();
        const bool summaryVisible = monitorRamScroll < MonitorDetailTop - MonitorBodyTop;
        if (monitorRamScroll && static_cast<int32_t>(now - nextRamDetailsSample) >= 0) {
            nextRamDetailsSample = now + 2000;
            sampleMonitorRamDetails();
            drawMonitorBody();
        } else if (summaryVisible) {
            drawMonitorBody();
        }
    } else if (static_cast<int32_t>(now - nextStorageSample) >= 0) {
        nextStorageSample = now + 3000;
        if (sampleMonitorFlashUsage() && monitorStorageScroll) {
            drawMonitorBody();
        }
    }
}

String truncateUtf8(const String& text, size_t maxBytes) {
    if (text.length() <= maxBytes) {
        return text;
    }
    size_t end = maxBytes;
    while (end > 0 && (static_cast<uint8_t>(text[end]) & 0xC0) == 0x80) {
        --end;
    }
    return text.substring(0, end);
}

bool loadHistory() {
    if (!takeCard()) {
        return false;
    }
    bool ok = false;
    if (mountCard()) {
        std::vector<std::pair<String, String>> notes;
        File directory = SD.open(Recordings);
        if (directory && directory.isDirectory()) {
            for (File entry = directory.openNextFile(); entry; entry = directory.openNextFile()) {
                const String name = entry.name();
                if (!entry.isDirectory() && name.endsWith(".txt")) {
                    const String id = name.substring(0, name.length() - 4);
                    if (id.length() == 16) {
                        File file = SD.open(entry.path(), FILE_READ);
                        String preview;
                        if (file && file.size() < 24000) {
                            const String content = file.readString();
                            JsonDocument document;
                            if (!deserializeJson(document, content) && document["a"].is<const char*>()) {
                                preview = document["q"] | "";
                                if (preview.isEmpty()) {
                                    preview = document["a"] | "";
                                }
                            } else {
                                preview = content;
                            }
                        }
                        if (file) {
                            file.close();
                        }
                        preview.replace('\n', ' ');
                        notes.emplace_back(id, truncateUtf8(preview, 60));
                    }
                }
                entry.close();
            }
        }
        directory.close();
        std::sort(notes.begin(), notes.end(),
                  [](const std::pair<String, String>& left, const std::pair<String, String>& right) {
                      return left.first > right.first;
                  });
        while (notes.size() > MaxHistoryNotes) {
            const String id = notes.back().first;
            SD.remove(String(Recordings) + "/" + id + ".txt");
            SD.remove(String(Recordings) + "/" + id + ".wav");
            SD.remove(String(Recordings) + "/" + id + ".msg");
            SD.remove(String(Recordings) + "/" + id + ".ses");
            notes.pop_back();
        }
        unmountCard();
        historyIds.clear();
        historyPreviews.clear();
        for (const auto& note : notes) {
            historyIds.push_back(note.first);
            historyPreviews.push_back(note.second);
        }
        ok = true;
    }
    releaseCard();
    return ok;
}

constexpr size_t HistoryVisibleRows = 5;

void drawHistoryRow(size_t i, size_t first) {
    auto& display = *drawTarget;
    const auto& theme = themeColors();
    const int y = 40 + static_cast<int>(i - first) * 16;
    const bool selected = i == static_cast<size_t>(historySelection);
    invalidate(6, y - 2, display.width() - 12, 15);
    display.fillRect(6, y - 2, display.width() - 12, 15, theme.panel);
    if (selected) {
        display.fillRoundRect(6, y - 2, display.width() - 12, 14, 3, theme.background);
    }
    const unsigned long number = strtoul(historyIds[i].substring(0, 8).c_str(), nullptr, 16);
    const String label = String(number) + ". " + historyPreviews[i];
    display.setFont(&fonts::efontJA_12);
    display.setTextSize(1);
    drawText(label.c_str(), 14, y, display.width() - 28, 1, selected ? theme.accent : theme.heading);
    display.setFont(&fonts::Font0);
}

void drawHistoryRows() {
    auto& display = *drawTarget;
    const auto& theme = themeColors();
    display.startWrite();
    invalidate(6, 38, display.width() - 12, HistoryVisibleRows * 16 + 2);
    display.fillRect(6, 38, display.width() - 12, HistoryVisibleRows * 16 + 2, theme.panel);
    const size_t count = historyIds.size();
    const size_t first = historySelection / HistoryVisibleRows * HistoryVisibleRows;
    for (size_t i = first; i < std::min(count, first + HistoryVisibleRows); ++i) {
        drawHistoryRow(i, first);
    }
    display.endWrite();
}

void moveHistorySelection(int delta) {
    const size_t count = historyIds.size();
    if (!count) {
        return;
    }
    const size_t previous = historySelection;
    const size_t previousFirst = previous / HistoryVisibleRows * HistoryVisibleRows;
    historySelection = (historySelection + delta + count) % count;
    const size_t first = historySelection / HistoryVisibleRows * HistoryVisibleRows;
    if (first == previousFirst) {
        auto& display = *drawTarget;
        display.startWrite();
        drawHistoryRow(previous, first);
        drawHistoryRow(historySelection, first);
        display.endWrite();
    } else {
        drawHistoryRows();
    }
}

void showHistory() {
    if (historyDirty || !historyLoaded) {
        if (loadHistory()) {
            historyLoaded = true;
            historyDirty = false;
        }
    }
    historySelection = 0;
    pageFrame("История");
    auto& display = *drawTarget;
    const auto& theme = themeColors();
    if (historyIds.empty()) {
        drawText("Сохранённых заметок пока нет", 8, 50, display.width() - 16, 1, theme.text);
    } else {
        drawHistoryRows();
    }
    drawScreenDots();
    Serial.println("History");
}

bool loadNoteFields(const String& id, String& transcript, String& reply, String& session) {
    bool loaded = false;
    if (takeCard()) {
        if (mountCard()) {
            File file = SD.open(String(Recordings) + "/" + id + ".txt", FILE_READ);
            if (file && file.size() < 24000) {
                const String content = file.readString();
                JsonDocument document;
                if (!deserializeJson(document, content) && document["a"].is<const char*>()) {
                    transcript = document["q"] | "";
                    reply = document["a"] | "";
                    session = document["s"] | "";
                } else {
                    transcript = "";
                    reply = content;
                    session = "";
                }
                loaded = true;
            }
            if (file) {
                file.close();
            }
            unmountCard();
        }
        releaseCard();
    }
    return loaded;
}

void openHistoryNote() {
    if (historyIds.empty()) {
        return;
    }
    const String id = historyIds[historySelection];
    latestNoteId = id;
    String transcript;
    String reply;
    String session;
    if (loadNoteFields(id, transcript, reply, session)) {
        latestTranscript = transcript;
        latestReply = reply;
        currentSessionId = session;
    }
    resetReplyScroll();
    replyBackScreen = 1;
    page = Page::Reply;
    showReply();
}

void loadEvents() {
    eventTexts.clear();
    eventIds.clear();
    eventRead.clear();
    unreadEvents = 0;
    if (!takeCard()) {
        return;
    }
    if (mountCard()) {
        File file = SD.open("/hermes/events.json", FILE_READ);
        if (file) {
            JsonDocument document;
            if (!deserializeJson(document, file.readString())) {
                JsonArrayConst arr = document.as<JsonArrayConst>();
                for (int i = static_cast<int>(arr.size()) - 1; i >= 0; --i) {
                    JsonObjectConst entry = arr[i];
                    const char* text = entry["text"] | "";
                    if (isBridgeTestNotification(text)) {
                        continue;
                    }
                    eventIds.push_back(entry["id"] | uint32_t{0});
                    eventTexts.push_back(truncateUtf8(String(text), 60));
                    const bool read = entry["read"] | false;
                    eventRead.push_back(read);
                    if (!read) {
                        ++unreadEvents;
                    }
                }
            }
            file.close();
        }
        unmountCard();
    }
    releaseCard();
}

constexpr size_t NotificationVisibleRows = 5;

void drawNotificationRow(size_t i, size_t first) {
    auto& display = *drawTarget;
    const auto& theme = themeColors();
    const int y = 40 + static_cast<int>(i - first) * 16;
    const bool selected = i == static_cast<size_t>(notificationSelection);
    invalidate(6, y - 2, display.width() - 12, 15);
    display.fillRect(6, y - 2, display.width() - 12, 15, theme.panel);
    if (selected) {
        display.fillRoundRect(6, y - 2, display.width() - 12, 14, 3, theme.background);
    }
    if (!eventRead[i]) {
        display.fillCircle(11, y + 4, 2, theme.signal);
    }
    display.setFont(&fonts::efontJA_12);
    display.setTextSize(1);
    drawText(eventTexts[i].c_str(), 18, y, display.width() - 34, 1, selected ? theme.accent : theme.heading);
    display.setFont(&fonts::Font0);
}

void drawNotificationRows() {
    auto& display = *drawTarget;
    const auto& theme = themeColors();
    display.startWrite();
    invalidate(6, 38, display.width() - 12, NotificationVisibleRows * 16 + 2);
    display.fillRect(6, 38, display.width() - 12, NotificationVisibleRows * 16 + 2, theme.panel);
    const size_t count = eventTexts.size();
    const size_t first = notificationSelection / NotificationVisibleRows * NotificationVisibleRows;
    for (size_t i = first; i < std::min(count, first + NotificationVisibleRows); ++i) {
        drawNotificationRow(i, first);
    }
    display.endWrite();
}

void moveNotificationSelection(int delta) {
    const size_t count = eventTexts.size();
    if (!count) {
        return;
    }
    const size_t previous = notificationSelection;
    const size_t previousFirst = previous / NotificationVisibleRows * NotificationVisibleRows;
    notificationSelection = (notificationSelection + delta + count) % count;
    const size_t first = notificationSelection / NotificationVisibleRows * NotificationVisibleRows;
    auto& display = *drawTarget;
    display.startWrite();
    if (first == previousFirst) {
        drawNotificationRow(previous, first);
        drawNotificationRow(notificationSelection, first);
    } else {
        display.endWrite();
        drawNotificationRows();
        return;
    }
    display.endWrite();
}

void openNotification() {
    if (eventTexts.empty()) {
        return;
    }
    const size_t index = notificationSelection;
    if (takeCard()) {
        if (mountCard()) {
            JsonDocument document;
            File file = SD.open("/hermes/events.json", FILE_READ);
            if (file) {
                deserializeJson(document, file.readString());
                file.close();
            }
            JsonArray arr = document.as<JsonArray>();
            for (JsonObject entry : arr) {
                if ((entry["id"] | uint32_t{0}) != eventIds[index]) {
                    continue;
                }
                entry["read"] = true;
                File out = SD.open("/hermes/events.json", FILE_WRITE);
                if (out) {
                    serializeJson(document, out);
                    out.close();
                }
                break;
            }
            unmountCard();
        }
        releaseCard();
    }
    if (!eventRead[index]) {
        eventRead[index] = true;
        --unreadEvents;
    }
    latestReply = eventTexts[index];
    latestTranscript = "";
    latestNoteId = "";
    currentSessionId = "";
    resetReplyScroll();
    replyBackScreen = 2;
    page = Page::Reply;
    showReply();
    drawStatusBar();
}

void showNotifications() {
    loadEvents();
    notificationSelection = 0;
    pageFrame("Уведомления");
    auto& display = *drawTarget;
    const auto& theme = themeColors();
    if (eventTexts.empty()) {
        drawText("Уведомлений пока нет", 8, 50, display.width() - 16, 1, theme.text);
    } else {
        drawNotificationRows();
    }
    drawScreenDots();
    Serial.println("Notifications");
}

void showScreen(int index) {
#if MUSIC_ONLY
    (void)index;
    page = Page::Music;
    musicView = MusicView::Player;
    showMusic();
    return;
#endif
    screenIndex = ((index % ScreenCount) + ScreenCount) % ScreenCount;
    switch (screenIndex) {
    case 0:
        page = Page::Home;
        showHome();
        break;
    case 1:
        page = Page::History;
        showHistory();
        break;
    case 2:
        page = Page::Notifications;
        showNotifications();
        break;
    default:
        page = Page::Settings;
        showSettings();
        break;
    }
}


void findBeep() {
    if (silentMode || audioBusy()) {
        return;
    }
    stopMic();
    auto& speaker = M5Cardputer.Speaker;
    applyVolume();
    speaker.tone(2093, 110);
    delay(150);
    speaker.tone(2637, 110);
    delay(150);
    speaker.tone(2093, 220);
    delay(240);
    speaker.end();
}

void drawThemeRow(size_t i) {
    auto& display = *drawTarget;
    const auto& theme = themeColors();
    const int y = 40 + static_cast<int>(i) * 18;
    const bool selected = static_cast<int>(i) == themeSelection;
    invalidate(6, y - 2, display.width() - 12, 17);
    display.fillRect(6, y - 2, display.width() - 12, 17, theme.panel);
    if (selected) {
        display.fillRoundRect(6, y - 2, display.width() - 12, 16, 4, theme.background);
    }
    display.fillRoundRect(14, y, 14, 9, 2, uiColor(FirstSwatch + i, Themes[i].accent));
    drawText(Themes[i].name, 36, y, display.width() - 70, 1, selected ? theme.accent : theme.heading);
    if (i == themeIndex) {
        display.fillCircle(display.width() - 18, y + 4, 3, theme.accent);
    }
}

void showThemes() {
    pageFrame("Цветовая тема");
    for (size_t i = 0; i < ThemeCount; ++i) {
        drawThemeRow(i);
    }
    Serial.println("Color theme");
}

size_t wifiListCount() {
    return listSavedWifi ? savedWifiCount : nearbyWifi.count;
}

String wifiListName(size_t index) {
    return listSavedWifi ? savedWifi[index] : String(nearbyWifi.entries[index].name);
}

constexpr size_t WifiVisibleRows = 5;

void drawWifiRow(size_t i, size_t first) {
    auto& display = *drawTarget;
    const auto& theme = themeColors();
    const int y = 48 + static_cast<int>(i - first) * 14;
    const bool selected = i == wifiSelection;
    invalidate(6, y - 2, display.width() - 12, 13);
    display.fillRect(6, y - 2, display.width() - 12, 13, theme.panel);
    if (selected) {
        display.fillRoundRect(6, y - 2, display.width() - 12, 12, 3, theme.background);
    }
    const String name = wifiListName(i);
    drawText(name.c_str(), 14, y, display.width() - 56, 1, selected ? theme.accent : theme.heading);
    if (name == currentWifi) {
        drawText(musicText("On", "Вкл."), display.width() - 36, y, 24, 1, theme.accent);
    }
}

void drawWifiRows() {
    auto& display = *drawTarget;
    const auto& theme = themeColors();
    invalidate(6, 46, display.width() - 12, WifiVisibleRows * 14 + 2);
    display.fillRect(6, 46, display.width() - 12, WifiVisibleRows * 14 + 2, theme.panel);
    const size_t count = wifiListCount();
    const size_t first = wifiSelection / WifiVisibleRows * WifiVisibleRows;
    for (size_t i = first; i < std::min(count, first + WifiVisibleRows); ++i) {
        drawWifiRow(i, first);
    }
}

void moveWifiSelection(int delta) {
    const size_t count = wifiListCount();
    const size_t previous = wifiSelection;
    const size_t previousFirst = previous / WifiVisibleRows * WifiVisibleRows;
    wifiSelection = (wifiSelection + delta + count) % count;
    const size_t first = wifiSelection / WifiVisibleRows * WifiVisibleRows;
    if (first == previousFirst) {
        drawWifiRow(previous, first);
        drawWifiRow(wifiSelection, first);
    } else {
        drawWifiRows();
    }
}

void showWifi() {
    const char* title = listSavedWifi ? musicText("Saved networks", "Сохранённые сети") : musicText("Nearby networks", "Сети поблизости");
    pageFrame(title);
    auto& display = *drawTarget;
    const auto& theme = themeColors();
    const size_t count = wifiListCount();
    wifiSelection = count ? std::min(wifiSelection, count - 1) : 0;
    const bool overrideList = !pendingWifi.isEmpty();
    const String status = overrideList ? musicText("Connecting…", "Подключаюсь…") : String(wifiMessage);
    const char* message = !status.isEmpty() ? status.c_str()
                          : scanningWifi    ? musicText("Scanning…", "Ищу сети…")
                          : count == 0      ? musicText("No networks", "Сетей нет")
                                            : "";
    display.fillRect(8, 36, display.width() - 16, 10, theme.panel);
    if (*message) {
        drawText(message, 8, 36, display.width() - 16, 1, theme.accent);
    }
    drawWifiRows();
    Serial.printf("%s | %s\n", title, message);
}

void openWifi() {
    wifiBackPage = page;
    page = Page::Wifi;
    listSavedWifi = false;
    wifiSelection = 0;
    wifiMessage = "";
    scanningWifi = true;
    savedWifiCount = savedWifiNames(savedWifi);
    requestWifiScan();
    showWifi();
}

void drawWifiInput() {
    auto& display = *drawTarget;
    const auto& theme = themeColors();
    const int capacity = std::max(3L, (display.width() - 16L) / 6L);
    const int start = std::max(0, static_cast<int>(wifiInput.length()) - capacity);
    invalidate(8, 62, display.width() - 16, 14);
    display.fillRect(8, 62, display.width() - 16, 14, theme.panel);
    String visible = wifiInput.substring(start);
    visible += '|';
    drawText(visible.c_str(), 8, 64, display.width() - 16, 1, theme.accent);
}

void showWifiEntry() {
    const bool password = page == Page::Password;
    pageFrame(password ? musicText("Wi-Fi password", "Пароль Wi-Fi") : musicText("Network name", "Имя сети"));
    auto& display = *drawTarget;
    const auto& theme = themeColors();
    if (password) {
        drawText(wifiName.c_str(), 8, 42, display.width() - 16, 1, theme.text);
    }
    drawWifiInput();
    Serial.println(password ? "Wi-Fi password" : "Network name");
}

void connectSelectedWifi(const String& name) {
    if (connectSavedWifi(name)) {
        pendingWifi = name;
        wifiAttemptedAt = millis();
        wifiMessage = "";
    } else {
        wifiMessage = musicText("Connection failed", "Ошибка подключения");
    }
    showWifi();
}

void storeWifi(const String& name, const String& password) {
    page = Page::Wifi;
    failedWifi = "";
    if (!saveKnownNetwork(name, password)) {
        wifiMessage = musicText("Save failed · K: networks", "Не сохранено · K — список сетей");
        showWifi();
        return;
    }
    savedWifiCount = savedWifiNames(savedWifi);
    connectSelectedWifi(name);
}

void editWifi() {
    const auto keys = M5Cardputer.Keyboard.keysState();
    if (keys.enter) {
        if (page == Page::NetworkName && !wifiInput.isEmpty()) {
            wifiName = wifiInput;
            wifiInput = "";
            page = Page::Password;
            showWifiEntry();
            return;
        } else if (page == Page::Password) {
            storeWifi(wifiName, wifiInput);
            wifiInput = "";
            return;
        }
    } else if (keys.del && !wifiInput.isEmpty()) {
        wifiInput.remove(wifiInput.length() - 1);
    } else {
        const unsigned limit = page == Page::Password ? 64 : 32;
        for (char ch : keys.word) {
            if (ch >= 32 && ch <= 126 && wifiInput.length() < limit) {
                wifiInput += ch;
            }
        }
    }
    drawWifiInput();
}

size_t wrapTextLine(const String& text, size_t start, size_t& end, int maxWidth) {
    auto& display = *drawTarget;
    end = start;
    size_t lastSpace = start;
    while (end < text.length() && text[end] != '\n') {
        size_t next = end + 1;
        while (next < text.length() && (static_cast<uint8_t>(text[next]) & 0xC0) == 0x80) {
            ++next;
        }
        if (end > start && display.textWidth(text.substring(start, next)) > maxWidth) {
            if (lastSpace > start) {
                end = lastSpace;
            }
            break;
        }
        if (text[end] == ' ') {
            lastSpace = end;
        }
        end = next;
    }
    size_t next = end;
    while (next < text.length() && (text[next] == ' ' || text[next] == '\n')) {
        ++next;
    }
    return next;
}

int replyLineHeight() {
    return drawTarget->fontHeight() - 1;
}

int drawReplySegment(const String& text, int y, int& row, uint32_t color, int maxRows) {
    auto& display = *drawTarget;
    display.setTextColor(color);
    const bool preview = page != Page::Reply;
    const int glyphHeight = display.fontHeight();
    const int lineHeight = preview ? glyphHeight + 2 : replyLineHeight();
    size_t start = 0;
    while (start < text.length() && y + glyphHeight <= display.height() - 6 && row < maxRows) {
        size_t end;
        const size_t next = wrapTextLine(text, start, end, display.width() - 16);
        if (row++ >= replyOffset) {
            display.drawString(text.substring(start, end), 8, y);
            y += lineHeight;
        }
        start = next;
    }
    return y;
}

String sanitizeEmoji(const String& text) {
    String out;
    out.reserve(text.length());
    size_t i = 0;
    while (i < text.length()) {
        const uint8_t b0 = static_cast<uint8_t>(text[i]);
        uint32_t cp = b0;
        size_t len = 1;
        if (b0 >= 0xF0) { cp = b0 & 0x07; len = 4; }
        else if (b0 >= 0xE0) { cp = b0 & 0x0F; len = 3; }
        else if (b0 >= 0xC0) { cp = b0 & 0x1F; len = 2; }
        for (size_t k = 1; k < len && i + k < text.length(); ++k) {
            cp = (cp << 6) | (static_cast<uint8_t>(text[i + k]) & 0x3F);
        }
        const char* repl = nullptr;
        switch (cp) {
            case 0x1F60A: case 0x1F642: case 0x1F600: case 0x1F603: case 0x1F604: repl = ":)"; break;
            case 0x1F602: case 0x1F923: repl = ":D"; break;
            case 0x1F609: repl = ";)"; break;
            case 0x1F60D: case 0x1F970: case 0x2764: repl = "<3"; break;
            case 0x1F60E: repl = "8)"; break;
            case 0x1F914: repl = ":?"; break;
            case 0x1F605: repl = ":')"; break;
            case 0x1F62D: repl = ":''("; break;
            case 0x1F622: case 0x1F641: case 0x2639: repl = ":("; break;
            case 0x1F621: case 0x1F620: repl = ">:("; break;
            case 0x1F44D: repl = "(y)"; break;
            case 0x1F44E: repl = "(n)"; break;
            case 0x1F44C: repl = "(ок)"; break;
            case 0x1F64F: repl = "(спасибо)"; break;
            case 0x1F389: case 0x1F38A: repl = "(!)"; break;
            case 0x2705: case 0x2714: repl = "(v)"; break;
            case 0x274C: case 0x2716: repl = "(x)"; break;
            case 0x2B50: case 0x2728: repl = "(*)"; break;
            case 0x1F525: repl = "(огонь)"; break;
            case 0x1F4A1: repl = "(идея)"; break;
            case 0x26A0: case 0x2757: repl = "!"; break;
            case 0x2753: repl = "?"; break;
            case 0x1F680: repl = "(ракета)"; break;
            default: break;
        }
        if (repl) {
            out += repl;
        } else if (cp >= 0x1F000 || (cp >= 0x2600 && cp <= 0x27BF) || (cp >= 0x2B00 && cp <= 0x2BFF)
                   || (cp >= 0x2190 && cp <= 0x21FF) || cp == 0xFE0F || cp == 0x200D || cp == 0x20E3) {
            // неизвестный эмодзи или модификатор — пропускаем, чтобы не было квадратов
        } else {
            out += text.substring(i, i + len);
        }
        i += len;
    }
    return out;
}

String replyTranscript() {
    const String text = sanitizeEmoji(latestTranscript);
    return text.isEmpty() ? text : "Вы: " + text;
}

void setReplyFont() {
    drawTarget->setFont(ReplyFonts[replyFont].font);
    drawTarget->setTextSize(1);
}

// Convert between wrapped rows and byte positions so zoom preserves the reading position.
struct ReplyLayoutPosition {
    int row = 0;
    size_t byte = 0;
};

ReplyLayoutPosition findReplyPosition(const String& transcript, const String& reply, int targetRow,
                                      size_t targetByte = SIZE_MAX) {
    ReplyLayoutPosition position;
    size_t base = 0;
    const String* sections[] = {&transcript, &reply};
    for (const String* text : sections) {
        size_t start = 0;
        while (start < text->length()) {
            size_t end;
            const size_t next = wrapTextLine(*text, start, end, drawTarget->width() - 16);
            if (position.row == targetRow || base + next > targetByte) {
                position.byte = base + start;
                return position;
            }
            ++position.row;
            start = next;
        }
        base += text->length();
    }
    position.byte = base;
    return position;
}

constexpr int ReplyBodyTop = 38;
constexpr int ReplySectionGap = 3;

int replyMaxOffset(const String& transcript, const String& reply) {
    const int total = findReplyPosition(transcript, reply, -1).row;
    const int pixels = drawTarget->height() - 6 - ReplyBodyTop;
    const int gap = transcript.isEmpty() || reply.isEmpty() ? 0 : ReplySectionGap;
    const int visible = 1 + (pixels - gap - drawTarget->fontHeight()) / replyLineHeight();
    return std::max(0, total - visible);
}

void moveReply(int delta) {
    auto& display = *drawTarget;
    setReplyFont();
    const String transcript = replyTranscript();
    const String reply = sanitizeEmoji(latestReply);
    replyOffset = std::max(0, std::min(replyOffset + delta, replyMaxOffset(transcript, reply)));
    replyZoomAnchor = SIZE_MAX;
    display.setFont(&fonts::Font0);
    display.setTextSize(1);
}

void drawReplyBody(int yStart) {
    auto& display = *drawTarget;
    const auto& theme = themeColors();
    setReplyFont();
    int row = 0;
    int y = yStart;
    const String transcript = replyTranscript();
    const String reply = sanitizeEmoji(latestReply);
    if (!transcript.isEmpty()) {
        y = drawReplySegment(transcript, y, row, theme.text);
        if (y != yStart) {
            y += ReplySectionGap;
        }
    }
    drawReplySegment(reply, y, row, theme.heading);
    display.setFont(&fonts::Font0);
    display.setTextSize(1);
}

void drawReplyText() {
    auto& display = *drawTarget;
    const auto& theme = themeColors();
    const int zoomX = display.width() - 85;
    display.fillRect(zoomX, 22, 77, 12, theme.panel);
    drawText("Ctrl +/-", zoomX, 24, 48, 1, theme.text);
    for (int i = 0; i < ReplyFontCount; ++i) {
        const int x = zoomX + 55 + i * 8;
        if (i == replyFont) {
            display.fillCircle(x, 27, 2, theme.accent);
        } else {
            display.drawCircle(x, 27, 2, theme.text);
        }
    }
    invalidate(zoomX, 22, 77, 12);
    invalidate(8, 36, display.width() - 16, display.height() - 42);
    display.fillRect(8, 36, display.width() - 16, display.height() - 42, theme.panel);
    if (latestReply.isEmpty() && latestTranscript.isEmpty()) {
        if (awaitingReply) {
            display.setFont(&fonts::efontJA_12);
            display.setTextSize(1);
            display.setTextColor(theme.text);
            const char* status = convStage == 0 ? "Распознаю речь" : "Думаю";
            display.drawString(status, (display.width() - display.textWidth(status)) / 2, 66);
            display.setFont(&fonts::Font0);
        } else {
            drawText("Ответов пока нет", 8, 48, display.width() - 16, 1, theme.text);
        }
        return;
    }
    drawReplyBody(ReplyBodyTop);
}

void zoomReply(int delta) {
    const int nextFont = std::max(0, std::min(ReplyFontCount - 1, replyFont + delta));
    if (nextFont == replyFont) {
        return;
    }
    const String transcript = replyTranscript();
    const String reply = sanitizeEmoji(latestReply);
    if (replyZoomAnchor == SIZE_MAX) {
        setReplyFont();
        replyZoomAnchor = findReplyPosition(transcript, reply, replyOffset).byte;
    }
    replyFont = nextFont;
    setReplyFont();
    replyOffset = std::min(findReplyPosition(transcript, reply, -1, replyZoomAnchor).row,
                           replyMaxOffset(transcript, reply));
    drawTarget->setFont(&fonts::Font0);
    drawTarget->setTextSize(1);
    preferences.putUChar("chatFontPx", ReplyFonts[replyFont].pixels);
    drawReplyText();
}

void showReply() {
    pageFrame("Гермес");
    drawReplyText();
    Serial.println("Hermes reply");
}

bool loadSavedReply() {
    if (!takeCard()) {
        return false;
    }
    String newestId;
    if (mountCard()) {
        File directory = SD.open(Recordings);
        if (directory && directory.isDirectory()) {
            for (File entry = directory.openNextFile(); entry; entry = directory.openNextFile()) {
                if (!entry.isDirectory()) {
                    const String path = entry.path();
                    if (path.endsWith(".txt")) {
                        const int slash = path.lastIndexOf('/');
                        const String name = slash >= 0 ? path.substring(slash + 1) : path;
                        if (name.length() == 20) {
                            const String id = name.substring(0, 16);
                            if (id > newestId) {
                                newestId = id;
                            }
                        }
                    }
                }
                entry.close();
            }
        }
        directory.close();
        unmountCard();
    }
    releaseCard();
    if (newestId.isEmpty()) {
        return false;
    }
    String transcript;
    String reply;
    String session;
    if (!loadNoteFields(newestId, transcript, reply, session)) {
        return false;
    }
    latestTranscript = transcript;
    latestReply = reply;
    latestNoteId = newestId;
    currentSessionId = session;
    return !latestReply.isEmpty();
}


void queueTextNote(const String& text) {
    const bool continueSession = textFollowUp && !currentSessionId.isEmpty();
    textFollowUp = false;
    if (!continueSession) {
        currentSessionId = newSessionId();
    }
    if (!takeCard()) {
        return;
    }
    bool saved = false;
    if (mountCard()) {
        if (!SD.exists(Recordings)) {
            SD.mkdir(Recordings);
        }
        const uint32_t sequence = preferences.getUInt("sequence", 0) + 1;
        preferences.putUInt("sequence", sequence);
        char path[48];
        snprintf(path, sizeof(path), "%s/%08lx%08lx.msg", Recordings,
                 static_cast<unsigned long>(sequence), static_cast<unsigned long>(esp_random()));
        File file = SD.open(path, FILE_WRITE);
        if (file) {
            saved = file.print(text) == text.length();
            file.close();
            writeSessionFile(String(path), currentSessionId);
        }
        unmountCard();
    }
    releaseCard();
    if (saved) {
        homeQueueDirty = true;
        wakeNetwork();
    }
}

void drawMessageInput() {
    auto& display = *drawTarget;
    const auto& theme = themeColors();
    invalidate(8, 44, display.width() - 16, 40);
    display.fillRect(8, 44, display.width() - 16, 40, theme.panel);
    display.setFont(&fonts::efontJA_12);
    display.setTextSize(1);
    const size_t capacity = 28;
    size_t start = messageInput.length() > capacity ? messageInput.length() - capacity : 0;
    while (start < messageInput.length() && (static_cast<uint8_t>(messageInput[start]) & 0xC0) == 0x80) {
        ++start;
    }
    const String visible = messageInput.substring(start) + "|";
    drawText(visible.c_str(), 12, 56, display.width() - 24, 1, theme.accent);
    display.setFont(&fonts::Font0);
}

void showTextInput() {
    pageFrame("Сообщение");
    drawMessageInput();
    Serial.println("Message");
}

void editMessage() {
    const auto keys = M5Cardputer.Keyboard.keysState();
    if (keys.enter) {
        if (!messageInput.isEmpty()) {
            queueTextNote(messageInput);
            messageInput = "";
            homeNotice = "В очереди";
            showScreen(0);
        }
        return;
    }
    if (keys.del) {
        size_t end = messageInput.length();
        if (end > 0) {
            --end;
            while (end > 0 && (static_cast<uint8_t>(messageInput[end]) & 0xC0) == 0x80) {
                --end;
            }
            messageInput.remove(end);
        }
    } else {
        for (char ch : keys.word) {
            if (ch >= 32 && ch <= 126 && messageInput.length() < 200) {
                messageInput += ch;
            }
        }
    }
    drawMessageInput();
}

void drawPhraseRow(int i) {
    auto& display = *drawTarget;
    const auto& theme = themeColors();
    const int y = 40 + i * 18;
    const bool selected = i == phraseSelection;
    invalidate(6, y - 2, display.width() - 12, 17);
    display.fillRect(6, y - 2, display.width() - 12, 17, theme.panel);
    if (selected) {
        display.fillRoundRect(6, y - 2, display.width() - 12, 16, 4, theme.background);
    }
    display.setFont(&fonts::efontJA_12);
    display.setTextSize(1);
    drawText(QuickPhrases[i], 14, y, display.width() - 28, 1, selected ? theme.accent : theme.heading);
    display.setFont(&fonts::Font0);
}

void showPhrases() {
    phraseSelection = 0;
    pageFrame("Быстрые фразы");
    for (int i = 0; i < QuickPhraseCount; ++i) {
        drawPhraseRow(i);
    }
    Serial.println("Quick phrases");
}

void movePhraseSelection(int delta) {
    const int previous = phraseSelection;
    phraseSelection = (phraseSelection + delta + QuickPhraseCount) % QuickPhraseCount;
    auto& display = *drawTarget;
    display.startWrite();
    drawPhraseRow(previous);
    drawPhraseRow(phraseSelection);
    display.endWrite();
}

constexpr const char* HelpLines[] = {
    "SPACE зажать - запись голоса",
    "SPACE 2 раза - ввод текста",
    "T - набрать сообщение",
    "P - быстрые фразы",
    "B - писк (найти устройство)",
    "W - настройки Wi-Fi",
    ", / - листать экраны",
    ". (вниз) - ответ Гермеса",
    "; (вверх) - быстрые настройки",
    "ENTER - открыть ответ",
    "V - озвучить ответ",
    "T в ответе - продолжить диалог",
    "Ctrl +/- в чате - размер текста",
    "3x SPACE - голосовой режим",
    "В голосе: ; громче . тише",
    "Ctrl + вверх/вниз - яркость",
    "Opt + вверх/вниз - громкость",
    "Esc - назад / шторка (главная)",
};
constexpr int HelpLineCount = sizeof(HelpLines) / sizeof(HelpLines[0]);
constexpr size_t HelpVisibleRows = 5;
int helpSelection = 0;

void drawHelpRow(size_t i, size_t first) {
    auto& display = *drawTarget;
    const auto& theme = themeColors();
    const int y = 40 + static_cast<int>(i - first) * 16;
    const bool selected = i == static_cast<size_t>(helpSelection);
    invalidate(6, y - 2, display.width() - 12, 15);
    display.fillRect(6, y - 2, display.width() - 12, 15, theme.panel);
    if (selected) {
        display.fillRoundRect(6, y - 2, display.width() - 12, 14, 3, theme.background);
    }
    display.setFont(&fonts::efontJA_12);
    display.setTextSize(1);
    drawText(HelpLines[i], 14, y, display.width() - 28, 1, selected ? theme.accent : theme.heading);
    display.setFont(&fonts::Font0);
}

void drawHelpRows() {
    auto& display = *drawTarget;
    const auto& theme = themeColors();
    display.startWrite();
    invalidate(6, 38, display.width() - 12, HelpVisibleRows * 16 + 2);
    display.fillRect(6, 38, display.width() - 12, HelpVisibleRows * 16 + 2, theme.panel);
    const size_t count = HelpLineCount;
    const size_t first = helpSelection / HelpVisibleRows * HelpVisibleRows;
    for (size_t i = first; i < std::min(count, first + HelpVisibleRows); ++i) {
        drawHelpRow(i, first);
    }
    display.endWrite();
}

void moveHelpSelection(int delta) {
    const size_t previous = helpSelection;
    const size_t previousFirst = previous / HelpVisibleRows * HelpVisibleRows;
    helpSelection = (helpSelection + delta + HelpLineCount) % HelpLineCount;
    const size_t first = helpSelection / HelpVisibleRows * HelpVisibleRows;
    auto& display = *drawTarget;
    display.startWrite();
    if (first == previousFirst) {
        drawHelpRow(previous, first);
        drawHelpRow(helpSelection, first);
    } else {
        display.endWrite();
        drawHelpRows();
        return;
    }
    display.endWrite();
}

void showHelp() {
    helpSelection = 0;
    pageFrame("Клавиши");
    drawHelpRows();
    Serial.println("Help");
}

constexpr const char* ShadeLabels[] = {"Яркость", "Громкость", "Wi-Fi", "Без звука", "Тема"};
constexpr int ShadeItems = sizeof(ShadeLabels) / sizeof(ShadeLabels[0]);

void applyBrightness() {
    M5Cardputer.Display.setBrightness(static_cast<uint8_t>(brightnessPct * 255 / 100));
}

void applyVolume() {
    M5Cardputer.Speaker.setVolume(static_cast<uint8_t>(volumeLevel * 255 / 10));
}

void setVolumeLevel(int level) {
    level = std::max(0, std::min(10, level));
    if (level == volumeLevel) {
        return;
    }
    volumeLevel = level;
    applyVolume();
    volumeChangedAt = millis();
    volumeDirty = true;
}

String musicTime(uint32_t ms) {
    const unsigned long seconds = ms / 1000;
    char label[16];
    snprintf(label, sizeof(label), "%lu:%02lu", seconds / 60, seconds % 60);
    return String(label);
}

String musicBytes(uint32_t bytes) {
    if (bytes < 1000000) {
        return String((bytes + 500) / 1000) + " КБ";
    }
    return String(bytes / 1000000.0, 1) + " МБ";
}

void drawCachedIcon(int x, int y, uint32_t color) {
    auto& display = *drawTarget;
    display.drawLine(x, y + 4, x + 3, y + 7, color);
    display.drawLine(x + 3, y + 7, x + 9, y + 1, color);
}

int drawMusicLabel(const String& title, int x, int y, int width, float maxSize, uint32_t color, bool cached = false) {
    auto& display = *drawTarget;
    display.setFont(&fonts::efontJA_12);
    display.setTextSize(1);
    const int available = width - (cached ? 12 : 0);
    const int measure = std::max(1, int(display.textWidth(title)));
    display.setTextSize(std::max(1.0f, std::min(maxSize, float(available) / measure)));
    String label = title;
    if (display.textWidth(label) > available) {
        do {
            size_t end = label.length() - 1;
            while (end && (uint8_t(label[end]) & 0xC0) == 0x80) {
                --end;
            }
            label.remove(end);
        } while (!label.isEmpty() && display.textWidth(label + "...") > available);
        label += "...";
    }
    display.setTextColor(color);
    display.drawString(label, x, y);
    const int endX = x + int(display.textWidth(label));
    display.setFont(&fonts::Font0);
    display.setTextSize(1);
    return endX;
}

#if MUSIC_ONLY
void drawMusicTitle(String title, int x, int y, int width, bool cached) {
    auto& display = *drawTarget;
    const auto& theme = themeColors();
    title.replace('\n', ' ');
    title.replace('\r', ' ');
    title.trim();
    display.setFont(&fonts::efontJA_12);
    display.setTextSize(1);
    float maxSize = 1.8f;
    if (display.textWidth(title) > width - (cached ? 12 : 0)) {
        size_t end;
        const size_t next = wrapTextLine(title, 0, end, width - (cached ? 12 : 0));
        display.setTextColor(theme.heading);
        display.drawString(title.substring(0, end), x, y);
        title.remove(0, next);
        y += 16;
        maxSize = 1;
    }
    const int titleEnd = drawMusicLabel(title, x, y, width, maxSize, theme.heading, cached);
    if (cached) {
        drawCachedIcon(titleEnd + 4, y + 6, theme.accent);
    }
}
#endif

bool musicLoadingNow() {
    return musicRequested && replyAudioState() == ReplyAudioState::Loading;
}

void drawMusicLoadingDots() {
    auto& display = *drawTarget;
    const auto& theme = themeColors();
    const uint32_t phase = millis() / 300;
    for (int i = 0; i < 3; ++i) {
        const uint32_t color = ((phase + i) % 3) == 0 ? theme.accent : theme.text;
        display.fillCircle(16 + i * 10, 65, 2, color);
    }
    invalidate(14, 63, 32, 6);
}

uint32_t playerProgressPositionMs() {
    return musicSeekHeld ? musicSeekPreviewMs : musicProgressPositionMs();
}

void drawMusicProgress() {
    auto& display = *drawTarget;
    const auto& theme = themeColors();
    const int left = 8;
    const int right = display.width() - 8;
    const int y = 104;
    const int width = right - left;
    const auto bar = [width](uint32_t done, uint32_t total) {
        return total ? int(uint64_t(std::min(done, total)) * width / total) : 0;
    };
    display.fillRect(left - 3, y - 2, width + 7, 7, theme.background);
    display.fillRect(left, y, width, 3, theme.panel);
    const uint32_t duration = musicProgressVisible ? musicDurationMs() : 0;
    const int played = bar(playerProgressPositionMs(), duration);
    const auto transfer = musicTransfer();
    const int downloaded = musicProgressVisible ? bar(transfer.bytes, transfer.total) : 0;
    display.fillRect(left, y, downloaded, 3, uiColor(FirstSwatch, MusicTrackGray));
    display.fillRect(left, y, played, 3, theme.accent);
    display.fillCircle(left + played, y + 1, 3, theme.accent);
    invalidate(left - 3, y - 2, width + 7, 7);
}

void drawMusicVolume() {
    auto& display = *drawTarget;
    const auto& theme = themeColors();
    const int x = display.width() - LevelBarRight;
    constexpr int Bottom = 94;
    if (musicKeyHints) {
        drawText(";", x - 1, Bottom - LevelBarHeight + 2, 12, 1, theme.accent);
        drawText(".", x, Bottom - 12, 12, 1, theme.accent);
        invalidate(x - 3, Bottom - LevelBarHeight - 5, 13, LevelBarHeight + 9);
        return;
    }
    drawLevelBar(display, x, Bottom - LevelBarHeight, LevelBarWidth, LevelBarHeight, volumeLevel * 10, true);
    invalidate(x - 3, Bottom - LevelBarHeight - 5, 13, LevelBarHeight + 9);
}

void drawMusicPlayerBar() {
    auto& display = *drawTarget;
    const auto& theme = themeColors();
    const int width = display.width();
    display.fillRoundRect(0, 101, width, 135 - 101, 8, theme.background);

    const int center = width / 2;
    constexpr int y = 120;
    if (musicKeyHints) {
        drawText(",", 82, 114, 20, 1, theme.text);
        drawText("/", 152, 114, 20, 1, theme.text);
        drawText("D", 18, 114, 20, 1, theme.text);
        drawText("R", 215, 114, 20, 1, theme.text);
        display.drawFastHLine(116, 118, 8, theme.text);
        display.drawLine(116, 118, 119, 115, theme.text);
        display.drawLine(116, 118, 119, 121, theme.text);
        drawMusicProgress();
        return;
    }
    display.fillRect(center - 44, y - 6, 2, 13, theme.text);
    display.fillTriangle(center - 28, y - 6, center - 28, y + 6, center - 39, y, theme.text);
    display.fillCircle(center, y, 10, theme.accent);
    if (musicRequested && !musicPaused) {
        display.fillRect(center - 4, y - 4, 3, 9, theme.background);
        display.fillRect(center + 2, y - 4, 3, 9, theme.background);
    } else {
        // The triangle's center of area aligns with the center of the button.
        display.fillTriangle(center - 3, y - 5, center - 3, y + 5, center + 6, y, theme.background);
    }
    display.fillTriangle(center + 28, y - 6, center + 28, y + 6, center + 39, y, theme.text);
    display.fillRect(center + 43, y - 6, 2, 13, theme.text);

    const auto reaction = currentTrack.reaction;
    const bool enabled = !currentTrack.id.isEmpty() && pendingReactionTrack.isEmpty()
        && reaction != TrackReaction::Unknown;
    constexpr uint16_t Outline[] = {0x18C, 0x252, 0x421, 0x401, 0x202, 0x104, 0x088, 0x050, 0x020};
    constexpr uint16_t Filled[] = {0x18C, 0x3DE, 0x7FF, 0x7FF, 0x3FE, 0x1FC, 0x0F8, 0x070, 0x020};
    const uint32_t dislikeColor = enabled && reaction == TrackReaction::Dislike
        ? theme.signal : theme.text;
    for (size_t row = 0; row < 9; ++row) {
        for (int x = 0; x < 11; ++x) {
            if (Outline[row] & (1 << x)) {
                display.drawPixel(16 + x, 114 + row, dislikeColor);
            }
        }
    }
    display.drawLine(15, 123, 28, 113, theme.background);
    display.drawLine(15, 122, 28, 112, theme.text);
    const uint32_t likeColor = enabled && reaction == TrackReaction::Like
        ? theme.accent : theme.text;
    const auto& likeMask = reaction == TrackReaction::Like ? Filled : Outline;
    for (size_t row = 0; row < 9; ++row) {
        for (int x = 0; x < 11; ++x) {
            if (likeMask[row] & (1 << x)) {
                display.drawPixel(213 + x, 114 + row, likeColor);
            }
        }
    }
    drawMusicProgress();
}

void drawMusicSearchCaret() {
    const auto& theme = themeColors();
    drawTarget->drawFastVLine(musicSearchCaretX, 58, 12,
                             musicSearchCaretVisible ? theme.accent : theme.background);
    invalidate(musicSearchCaretX, 58, 1, 12);
}

void drawMusicToolbar() {
    auto& display = *drawTarget;
    const auto& theme = themeColors();
    display.drawBitmap(8, 19, MusicLogoMask, MusicLogoSize, MusicLogoSize, theme.accent);
#if MUSIC_ONLY
    constexpr int BadgeWidth = 24;
    constexpr int BadgeStep = BadgeWidth + 4;
    constexpr int left = 8 + MusicLogoSize + 2;
    const int right = display.width() - 4 - BadgeWidth;
    const struct { int x; int w; } TopBadges[] = {
        {left, BadgeWidth}, {left + BadgeStep, BadgeWidth}, {left + 2 * BadgeStep, BadgeWidth},
        {left + 3 * BadgeStep, BadgeWidth}, {left + 4 * BadgeStep, BadgeWidth}, {right, BadgeWidth},
    };
#else
    static constexpr struct { int x; int w; } TopBadges[] = {
        {44, 26}, {74, 24}, {102, 24}, {130, 24},
        {158, 28}, {190, 22},
        {216, 20},
    };
#endif
    for (const auto& badge : TopBadges) {
        display.fillRoundRect(badge.x, 21, badge.w, 15, 3, theme.background);
    }
    const uint32_t selectedInk = uiColor(QrWhiteIndex, 0xFFFFFF);
    const uint32_t waveInk = waveMode && musicView == MusicView::Player ? selectedInk : theme.accent;
    const uint32_t downloadInk = musicView == MusicView::OfflineList ? selectedInk : theme.accent;
    const uint32_t searchInk = musicView == MusicView::SearchResults || musicView == MusicView::SearchInput
        ? selectedInk : theme.accent;
    const uint32_t likesInk = musicView == MusicView::Library ? selectedInk : theme.accent;
#if !MUSIC_ONLY
    if (musicKeyHints) {
        static constexpr struct { const char* key; int x; } HintKeys[] = {
            {"W", 55}, {"C", 84}, {"F", 112}, {"L", 140}, {"Q", 170}, {"S", 199},
        };
        for (const auto& hint : HintKeys) {
            drawText(hint.key, hint.x, 26, 10, 1, theme.accent);
        }
    } else
#endif
    {
        constexpr int Heights[] = {4, 9, 12, 9, 4};
        for (int i = 0; i < 5; ++i) {
            const int height = Heights[i];
            display.fillRect(TopBadges[0].x + 7 + i * 3, 28 - height / 2, 1, height, waveInk);
        }
        const int download = TopBadges[1].x + 12;
        const int search = TopBadges[2].x + 11;
        const int likes = TopBadges[3].x + 12;
        display.drawFastVLine(download, 22, 7, downloadInk);
        display.drawLine(download - 4, 26, download, 30, downloadInk);
        display.drawLine(download + 4, 26, download, 30, downloadInk);
        display.drawFastHLine(download - 5, 33, 11, downloadInk);
        display.drawFastVLine(download - 5, 31, 3, downloadInk);
        display.drawFastVLine(download + 5, 31, 3, downloadInk);
        display.drawCircle(search, 26, 4, searchInk);
        display.drawLine(search + 3, 29, search + 7, 33, searchInk);
        display.fillCircle(likes - 3, 25, 3, likesInk);
        display.fillCircle(likes + 3, 25, 3, likesInk);
        display.fillTriangle(likes - 6, 26, likes + 6, 26, likes, 32, likesInk);
        display.setFont(&fonts::TomThumb);
        display.setTextSize(1);
        display.setTextColor(theme.accent);
#if MUSIC_ONLY
        const char shortcuts[] = {MusicWaveKey, MusicOfflineKey, MusicSearchKey, MusicLikesKey, MusicQualityKey};
        for (size_t i = 0; i < sizeof(shortcuts); ++i) {
            const char label[] = {shortcuts[i], '\0'};
            display.drawString(label, TopBadges[i].x + 1, 23);
        }
        display.drawString(String(MusicBitrates[musicQuality]), TopBadges[4].x + 7, 26);
        display.setFont(&fonts::Font0);
#else
        const String qualityLabel = String(MusicBitrates[musicQuality]) + "k";
        display.drawString(qualityLabel, 164, 23);
        display.setFont(&fonts::Font0);
        for (int i = 0; i < 3; ++i) {
            const int cx = 166 + i * 6;
            if (i == musicQuality) {
                display.fillCircle(cx, 32, 1, theme.accent);
            } else {
                display.drawCircle(cx, 32, 1, theme.text);
            }
        }
        const uint32_t settingsInk = musicView == MusicView::CacheSettings ? selectedInk : theme.accent;
        for (int i = 0; i < 3; ++i) {
            display.drawFastHLine(193, 23 + i * 4, 17, settingsInk);
        }
        display.drawFastVLine(200, 21, 4, settingsInk);
        display.drawFastVLine(206, 25, 4, settingsInk);
        display.drawFastVLine(196, 29, 4, settingsInk);
#endif
    }
#if MUSIC_ONLY
    drawText("i?", TopBadges[5].x + 6, 25, 16, 1, musicKeyHints ? selectedInk : theme.accent);
#else
    if (musicKeyHints) {
        drawText("I", 224, 26, 10, 1, theme.accent);
    } else {
        drawText("i?", 220, 25, 16, 1, theme.accent);
    }
#endif
}

#if MUSIC_ONLY
void drawMusicTabHint(int x) {
    auto& display = *drawTarget;
    const auto& theme = themeColors();
    display.fillRoundRect(x, 37, 32, 12, 3, theme.background);
    display.setFont(&fonts::TomThumb);
    drawText("Tab", x + 3, 39, 17, 1, theme.accent);
    display.setFont(&fonts::Font0);
    const int icon = x + 24;
    if (musicArtistsTab) {
        display.fillEllipse(icon - 1, 45, 3, 2, theme.accent);
        display.drawFastVLine(icon + 1, 39, 6, theme.accent);
        display.drawLine(icon + 1, 39, icon + 4, 41, theme.accent);
    } else {
        display.fillCircle(icon, 40, 2, theme.accent);
        display.fillRoundRect(icon - 4, 43, 9, 4, 2, theme.accent);
    }
}
#endif

void showMusic() {
    if (page != Page::Music) {
        return;
    }
    const auto& theme = themeColors();
    auto& display = *drawTarget;
    const int width = display.width();
    const bool listView = musicView == MusicView::Library || musicView == MusicView::SearchResults
        || musicView == MusicView::OfflineList || musicView == MusicView::ArtistTracks;
    const char* visibleError = listView ? browseError : musicError;
    pageFrame(nullptr);
    display.startWrite();
#if MUSIC_ONLY
    if (musicView != MusicView::CacheSettings) {
        drawMusicToolbar();
    }
#else
    drawMusicToolbar();
#endif
    if (musicView == MusicView::TokenInput) {
        drawText(musicText("Yandex Music token", "Токен Яндекс Музыки"), 14, 49, width - 28, 1, theme.text);
        display.fillRoundRect(11, 64, width - 22, 27, 5, theme.background);
        String masked;
        for (size_t i = 0; i < std::min<size_t>(yandexTokenInput.length(), 28); ++i) {
            masked += '*';
        }
        masked += '|';
        drawText(masked.c_str(), 17, 73, width - 34, 1, theme.heading);
        drawText(*musicError ? musicError : musicText("Enter: Save · Tab: Back", "Enter — сохранить, Tab — выйти"), 14, 113, width - 28, 1, theme.accent);
    } else if (musicView == MusicView::CacheSettings) {
        shownCacheUsedMB = musicCacheUsedMB();
        const String limit = musicCacheUnits ? String(musicCacheUnits / 2)
            + (musicCacheUnits % 2 ? musicText(".5 GB", ",5 ГБ") : musicText(" GB", " ГБ"))
            : String(musicText("Off", "Выкл."));
#if MUSIC_ONLY
        display.drawBitmap(13, 23, MusicLogoMask, MusicLogoSize, MusicLogoSize, theme.accent);
        drawText(musicText("Yandex Music", "Яндекс Музыка"), 52, 27, width - 62, 1.65, theme.heading);
        drawText(musicText("Version 0.1.1", "Версия 0.1.1"), 52, 43, width - 62, 1, theme.text);
        drawText("Created by Octisfall", 52, 54, width - 62, 1, theme.text);
#else
        drawText(musicText("Settings", "Настройки"), 14, 49, width - 28, 1, theme.text);
#endif
        const auto drawValue = [&](const char* value, int y) {
            display.setTextDatum(textdatum_t::top_right);
            drawText(value, width - 16, y, width / 2 - 16, 1, theme.accent);
            display.setTextDatum(textdatum_t::top_left);
        };
        for (int row = 0; row < MusicSettingsCount; ++row) {
#if MUSIC_ONLY
            const int y = 65 + row * 12;
            constexpr int rowHeight = 12;
#else
            const int y = 63 + row * 17;
            constexpr int rowHeight = 15;
#endif
            if (musicSettingsSelection == row) {
                display.fillRoundRect(10, y - 3, width - 20, rowHeight, 4, theme.background);
                display.fillRect(10, y, 2, 9, theme.accent);
            }
            if (row == 0) {
                drawText(musicText("Cache size", "Размер кэша"), 16, y, 92, 1, theme.heading);
                const String choice = "< " + limit + " >";
                drawValue(choice.c_str(), y);
            } else if (row == 1) {
                drawText(musicText("Equalizer", "Эквалайзер"), 16, y, 92, 1, theme.heading);
                bool flat = true;
                for (int8_t gain : musicEq) {
                    flat = flat && gain == 0;
                }
                drawValue(flat ? musicText("Flat", "Ровный") : musicText("Custom", "Свой"), y);
            } else if (row == 2) {
                drawText(musicText("Yandex token", "Токен Яндекса"), 16, y, 100, 1, theme.heading);
                drawValue(hasYandexToken() ? musicText("Set", "Есть") : musicText("Missing", "Нет"), y);
#if MUSIC_ONLY
            } else if (row == MusicWifiSetting) {
                drawText("Wi-Fi", 16, y, 50, 1, theme.heading);
                drawValue(currentWifi.isEmpty() ? musicText("Disconnected", "Нет сети") : currentWifi.c_str(), y);
            } else {
                drawText(musicText("Language", "Язык"), 16, y, 90, 1, theme.heading);
                drawValue(musicText("< English >", "< Русский >"), y);
#endif
            }
        }
        if (cacheClearArmed) {
#if MUSIC_ONLY
            drawText(musicText("Enter again to clear cache", "Ещё Enter — очистить кэш"), 14, 123, width - 28, 1, theme.accent);
#else
            drawText(musicText("Enter again to clear cache", "Ещё Enter — очистить кэш"), 14, 113, width - 28, 1, theme.accent);
        } else if (musicSettingsSelection == 0) {
            drawText(musicText("Arrows: Size · Enter: Clear", "Стрелки — размер, Enter — очистить"), 14, 113, width - 28, 1, theme.text);
        } else if (musicSettingsSelection == 1) {
            drawText(musicText("Enter: Open equalizer", "Enter — открыть эквалайзер"), 14, 113, width - 28, 1, theme.accent);
        } else {
            drawText(musicText("Enter: Edit token", "Enter — изменить токен"), 14, 113, width - 28, 1, theme.accent);
#endif
        }
    } else if (musicView == MusicView::Equalizer) {
        drawText(musicText("Equalizer", "Эквалайзер"), 12, 47, width - 24, 1, theme.heading);
        const String gain = musicEq[musicEqSelection] > 0
            ? String("+") + musicEq[musicEqSelection] + musicText(" dB", " дБ")
            : String(musicEq[musicEqSelection]) + musicText(" dB", " дБ");
        drawText(gain.c_str(), width - 74, 47, 62, 1, theme.accent);
        constexpr int BarBase = 83;
        constexpr int BarMax = 18;
        for (int i = 0; i < 6; ++i) {
            const int x = 15 + i * 36;
            const int h = abs(musicEq[i]) * BarMax / 12;
            display.drawFastVLine(x + 11, BarBase - BarMax - 2, BarMax * 2 + 4,
                                  i == musicEqSelection ? theme.accent : theme.text);
            display.fillRect(x + 3, BarBase, 17, 1, theme.text);
            if (musicEq[i] >= 0) {
                display.fillRect(x + 3, BarBase - h, 17, h, i == musicEqSelection ? theme.accent : theme.heading);
            } else {
                display.fillRect(x + 3, BarBase + 1, 17, h, i == musicEqSelection ? theme.accent : theme.heading);
            }
            const char* labels[] = {"63", "160", "400", "1k", "2.5k", "6k"};
            drawText(labels[i], x - 1, 110, 30, 1,
                     i == musicEqSelection ? theme.accent : theme.text);
        }
        drawText(musicText("Arrows: Band · ;/.: Gain · R: Reset", "Стрелки — полоса, ;/. — усиление, R — сброс"), 12, 122, width - 24, 1, theme.text);
    } else if (musicView == MusicView::SearchInput) {
        drawText(musicText("Find tracks or artists", "Найти трек или исполнителя"), 51, 39, width - 63, 1, theme.text);
        display.fillRoundRect(11, 52, width - 22, 27, 5, theme.background);
        display.setFont(&fonts::efontJA_12);
        const char* query = musicQuery.c_str();
        while (display.textWidth(query) > width - 36) {
            do {
                ++query;
            } while ((uint8_t(*query) & 0xC0) == 0x80);
        }
        display.setTextColor(theme.heading);
        display.drawString(query, 17, 58);
        musicSearchCaretX = 18 + display.textWidth(query);
        display.setFont(&fonts::Font0);
        drawMusicSearchCaret();
        drawText(russianMusicSearch ? musicText("Tab: RU", "Tab: РУС") : musicText("Tab: EN", "Tab: АНГ"),
                 12, 114, width - 24, 1, theme.accent);
    } else if (musicView != MusicView::Player) {
        constexpr int VisibleRows = 6;
        const int first = std::max(0, musicSelection - VisibleRows + 1);
        const int count = static_cast<int>(musicList.items.size());
        const char* listTitle = musicView == MusicView::OfflineList ? musicText("Downloads", "Скачанное")
            : musicView == MusicView::ArtistTracks ? musicArtistName.c_str()
            : musicView == MusicView::Library ? (musicArtistsTab ? musicText("Favorite artists", "Любимые исполнители") : musicText("Favorite tracks", "Любимые треки"))
            : (musicArtistsTab ? musicText("Artists", "Исполнители") : musicText("Results", "Результаты"));
        int titleRight = width - 8;
        display.setFont(&fonts::Font0);
        display.setTextSize(1);
#if MUSIC_ONLY
        if (musicView == MusicView::Library || musicView == MusicView::SearchResults) {
            drawMusicTabHint(width - 36);
            titleRight = width - 41;
        }
        String favoritesTitle;
        if (musicView == MusicView::Library && !musicArtistsTab && musicList.pageSize > 0) {
            favoritesTitle = String(listTitle) + " (" + musicList.total + musicText(")", " шт.)");
            listTitle = favoritesTitle.c_str();
        }
        drawText(listTitle, 43, 39, titleRight - 43, 1, theme.text);
#else
        if (musicView == MusicView::Library || musicView == MusicView::SearchResults) {
            const int tabWidth = display.textWidth("Tab");
            titleRight -= tabWidth;
            drawText("Tab", titleRight, 39, tabWidth, 1, theme.accent);
            titleRight -= 8;
        }
        if (musicView == MusicView::Library && !musicArtistsTab && musicList.total > 0) {
            const String totalLabel = String(musicList.total);
            const int totalWidth = display.textWidth(totalLabel);
            titleRight -= totalWidth;
            drawText(totalLabel.c_str(), titleRight, 39, totalWidth, 1, theme.accent);
            titleRight -= 8;
        }
        drawText(listTitle, 51, 39, titleRight - 51, 1, theme.text);
#endif
        for (int i = first; i < std::min(first + VisibleRows, count); ++i) {
            const int y = 52 + (i - first) * 13;
            const auto& item = musicList.items[i];
            const bool playing = !musicList.artists && musicRequested && item.id == currentTrack.id;
            if (i == musicSelection) {
                display.fillRoundRect(10, y - 1, width - 20, 12, 3, theme.background);
                display.fillRect(10, y + 1, 2, 8, theme.accent);
            }
            if (playing) {
                display.fillTriangle(13, y + 1, 13, y + 8, 18, y + 4, theme.accent);
            }
            String label = item.artist.isEmpty() ? item.title : item.title + " / " + item.artist;
            if (!item.playable) {
                if (item.title == "Трек недоступен") {
                    label = musicText("Track unavailable", "Трек недоступен");
                } else {
                    label = String("- ") + label;
                }
            }
            const bool cached = !musicList.artists && item.playable && cachedMusicBytes(item.id) > 0;
            if (cached) {
                drawCachedIcon(width - 24, y, theme.accent);
            }
            const int labelX = playing ? 21 : 17;
            drawText(label.c_str(), labelX, y, width - (cached ? 28 : 15) - labelX, 1,
                     !item.playable ? theme.text : (i == musicSelection ? theme.accent : theme.heading));
        }
        if (!count) {
            drawText(browseNotice, 12, 70, width - 24, 1, theme.accent);
        }
    } else {
        if (musicLoadingNow()) {
            drawMusicLoadingDots();
        } else {
            if (waveMode) {
                drawText(musicText("My Wave", "Моя волна"), 52, 39, width - 64, 1, theme.heading);
            } else if (offlineMode) {
                drawText(musicText("Offline", "Офлайн"), 52, 39, width - 123, 1, theme.text);
#if MUSIC_ONLY
            } else if (musicQueue.empty()) {
                drawText(musicText("Favorite tracks", "Любимые треки"), 52, 39, width - 64, 1, theme.text);
#endif
            }
            const bool cached = cachedMusicBytes(currentTrack.id) > 0;
            shownCurrentTrackCached = cached;
#if MUSIC_ONLY
            const int titleX = MusicCoverX + MusicCoverSize + 6;
            const int artistX = 11, artistY = 88;
            if (!currentTrack.id.isEmpty()) {
                display.fillRoundRect(MusicCoverX, MusicCoverY, MusicCoverSize, MusicCoverSize, 4, theme.background);
                display.fillEllipse(27, 76, 4, 2, theme.text);
                display.drawFastVLine(30, 63, 13, theme.text);
                display.drawLine(30, 63, 35, 66, theme.text);
            }
            drawMusicTitle(currentTrack.title == "Трек без названия" ? String(musicText("Untitled track", "Трек без названия"))
                                                                   : currentTrack.title,
                           titleX, 55, width - titleX - 33, cached);
#else
            const int titleX = 14, artistX = 14, artistY = 85;
            const int titleEnd = drawMusicLabel(currentTrack.title, titleX, 55, width - titleX - 33, 1.8f,
                                                theme.heading, cached);
            if (cached) {
                drawCachedIcon(titleEnd + 4, 61, theme.accent);
            }
#endif
            if (!pendingReactionRead && !pendingReactionTrack.isEmpty() && pendingReactionTrack == currentTrack.id) {
                drawText(musicText("Saving reaction…", "Сохраняю реакцию…"), artistX, artistY + 1, width - artistX - 33, 1, theme.accent);
            } else if (*musicNotice) {
                drawText(musicNotice, artistX, artistY + 1, width - artistX - 33, 1, theme.accent);
            } else {
                drawMusicLabel(currentTrack.artist, artistX, artistY, width - artistX - 33, 1.2f, theme.text);
            }
        }
        drawMusicPlayerBar();
        drawMusicVolume();
    }
    if (*visibleError && musicView != MusicView::CacheSettings && musicView != MusicView::SearchInput
        && musicView != MusicView::TokenInput && musicView != MusicView::Equalizer) {
        display.fillRoundRect(8, 118, width - 16, 12, 2, theme.background);
        display.fillRect(8, 119, 2, 9, theme.signal);
        drawText(visibleError, 13, 120, width - 24, 1, theme.heading);
    }
#if MUSIC_ONLY
    if (musicKeyHints && (musicView == MusicView::Player || listView)) {
        display.fillRoundRect(9, 47, width - 18, 49, 5, theme.background);
        drawText(musicText("1  My Wave     2  Downloads", "1  Моя волна     2  Скачано"), 15, 54, width - 30, 1, theme.heading);
        drawText(musicText("3  Search       4  Favorites", "3  Поиск         4  Лайки"), 15, 68, width - 30, 1, theme.heading);
        drawText(musicText("5  Quality      Esc  Settings", "5  Качество      Esc  Настройки"), 15, 82, width - 30, 1, theme.heading);
    }
#endif
    display.endWrite();
}

bool canUseMusic() {
    if (!hasYandexToken()) {
        musicView = MusicView::TokenInput;
        yandexTokenInput = "";
        return false;
    }
    if (currentWifi.isEmpty()) {
        musicError = musicText("Connect to Wi-Fi", "Подключись к Wi-Fi");
        return false;
    }
    return true;
}

void startMusic(int index, uint32_t resumeMs = 0, const String& selectedId = String(), bool skipping = false,
                WaveAction waveAction = WaveAction::Resume, uint32_t playedMs = 0) {
    musicReopenPending = false;
    musicSeekDirection = 0;
    musicSeekHeld = false;
    resumeMusicAfterRecording = false;
    musicResumeNoteId = "";
    musicError = "";
    if (!skipping) {
        musicSkipped = 0;
    }
    if (offlineMode || canUseMusic()) {
        if (silentMode || volumeLevel == 0) {
            musicNotice = silentMode ? musicText("Silent mode is on", "Включён тихий режим") : musicText("Volume is zero", "Громкость на нуле");
        } else if (audioBusy()) {
            musicNotice = musicText("Audio is busy", "Звук занят");
        } else {
            stopMic();
            applyVolume();
            musicCursor = index;
            String id = selectedId;
            if (id.isEmpty() && !waveMode && !offlineMode && !musicQueue.empty()
                && index >= 0 && size_t(index) < musicQueue.size()) {
                id = musicQueue[index].id;
            }
            if (!waveMode && (id.isEmpty() || id != currentTrack.id)) {
                trackRemovedFromLikes = false;
            }
            const auto wave = waveMode ? (waveNeedsStart ? WaveAction::Start : waveAction) : WaveAction::Off;
            musicRequested = offlineMode ? requestOfflineMusic(index, resumeMs, id)
                : requestMusicTrack(index, id, musicQuality, resumeMs, wave, playedMs);
            if (musicRequested && wave == WaveAction::Start) {
                waveNeedsStart = false;
            }
            musicProgressVisible = true;
            musicPaused = false;
            musicResumeMs = resumeMs;
            shownMusicState = ReplyAudioState::Loading;
            musicNotice = "";
        }
    }
    showMusic();
}

void switchMusicTrack(int next, uint32_t resume = 0, const String& id = String(),
                      WaveAction wave = WaveAction::Resume, uint32_t playedMs = 0) {
    if (musicRequested && audioBusy()) {
        queuedTrack = next;
        queuedMusicId = id;
        queuedMusicResumeMs = resume;
        queuedWave = wave;
        queuedWavePlayedMs = playedMs;
        cancelReplyAudio();
        musicNotice = musicText("Switching…", "Переключаю…");
        showMusic();
    } else {
        startMusic(next, resume, id, false, wave, playedMs);
    }
}

void toggleMyWave() {
#if !MUSIC_ONLY
    if (waveMode && musicView != MusicView::Player) {
        clearMusicBrowse();
        musicView = MusicView::Player;
        showMusic();
        return;
    }
#endif
    if (!waveMode && !canUseMusic()) {
        showMusic();
        return;
    }
    clearMusicBrowse();
    waveMode = !waveMode;
    waveNeedsStart = waveMode;
    offlineMode = false;
    musicQueue.clear();
    currentTrack = {};
    musicCursor = 0;
    musicResumeMs = 0;
    musicPaused = false;
    musicProgressVisible = false;
    musicError = "";
    musicNotice = "";
    musicView = MusicView::Player;
    trackRemovedFromLikes = false;
    if (waveMode) {
        switchMusicTrack(0);
    } else {
        if (musicRequested) {
            cancelReplyAudio();
        }
        musicRequested = false;
        queuedTrack = -1;
#if MUSIC_ONLY
        openFavoriteTracks();
#else
        showMusic();
#endif
    }
}

int musicTrackCount() {
    return offlineMode || musicQueue.empty() ? currentTrack.count : static_cast<int>(musicQueue.size());
}

void changeTrack(int step) {
    musicPaused = false;
    musicResumeMs = 0;
    if (waveMode) {
        switchMusicTrack(0, 0, String(), step > 0 ? WaveAction::Skip : WaveAction::Resume, musicElapsedMs());
        return;
    }
    const int count = musicTrackCount();
    const int from = queuedTrack >= 0 ? queuedTrack : musicCursor;
    const int delta = queuedTrack < 0 && trackRemovedFromLikes && step > 0 ? 0 : step;
    const int next = count > 0 ? ((from + delta) % count + count) % count
                               : std::max(0, from + delta);
    switchMusicTrack(next);
}

void updateMusicSeekKeys() {
    auto& keyboard = M5Cardputer.Keyboard;
    const auto& keys = keyboard.keysState();
    if (page != Page::Music || musicView != MusicView::Player || capturing || keys.shift || keys.ctrl || keys.opt) {
        musicSeekDirection = 0;
        musicSeekHeld = false;
        return;
    }
    const bool back = keyboard.isKeyPressed(',');
    const bool forward = keyboard.isKeyPressed('/');
    const int direction = int(forward) - int(back);
    if (back && forward) {
        return;
    }
    if (!direction) {
        if (musicSeekDirection) {
            const int released = musicSeekDirection;
            musicSeekDirection = 0;
            if (musicSeekHeld) {
                musicSeekHeld = false;
                const uint32_t elapsed = musicProgressPositionMs();
                if (musicSeekMoved && (released < 0 ? musicSeekPreviewMs < elapsed : musicSeekPreviewMs > elapsed)) {
                    requestMusicSeek(musicSeekPreviewMs);
                }
                drawMusicProgress();
            } else {
                changeTrack(released);
            }
        }
        return;
    }
    const uint32_t now = millis();
    if (musicSeekDirection != direction) {
        musicSeekDirection = direction;
        musicSeekRepeatAt = now + 450;
        musicSeekHeld = false;
        return;
    }
    if (static_cast<int32_t>(now - musicSeekRepeatAt) < 0) {
        return;
    }
    musicSeekRepeatAt = now + 250;
    if (!musicSeekHeld) {
        musicSeekHeld = true;
        musicSeekMoved = false;
        musicSeekPreviewMs = musicProgressPositionMs();
    }
    const uint32_t limit = musicSeekLimitMs();
    if (limit) {
        constexpr int32_t StepMs = 5000;
        const int32_t target = std::max<int32_t>(0, int32_t(musicSeekPreviewMs) + direction * StepMs);
        if (direction < 0 || musicSeekPreviewMs < limit) {
            const uint32_t next = std::min<uint32_t>(target, limit);
            musicSeekMoved = musicSeekMoved || next != musicSeekPreviewMs;
            musicSeekPreviewMs = next;
        }
        drawMusicProgress();
    }
}

void changeMusicQuality() {
    musicQuality = (musicQuality + 1) % 3;
    preferences.putUChar("musicQuality", musicQuality);
    const bool sameVersion = queuedTrack < 0 && replyAudioState() == ReplyAudioState::Playing
        && currentTrack.bitrate && currentTrack.bitrate == currentTrack.availableBitrates[musicQuality];
    if (!sameVersion && !offlineMode && musicView == MusicView::Player && musicRequested && audioBusy() && !musicPaused) {
        if (queuedTrack < 0) {
            queuedTrack = musicCursor;
            queuedMusicId = currentTrack.id;
            queuedMusicResumeMs = musicElapsedMs();
            queuedWave = WaveAction::Resume;
            queuedWavePlayedMs = 0;
        }
        cancelReplyAudio();
        musicNotice = musicText("Changing quality…", "Меняю качество…");
    }
    showMusic();
}

void clearMusicBrowse() {
#if MUSIC_ONLY
    favoritesWaitingForWifi = false;
#endif
    if (musicBrowsing) {
        cancelMusicBrowse();
    }
    musicBrowsing = false;
    musicBrowseStarted = 0;
    browseNotice = "";
    browseError = "";
}

void clearMusicSearchTabs() {
    for (auto& tab : musicSearchTabs) {
        tab = {};
    }
}

void saveMusicSearchTab() {
    if (!musicBrowsing && musicList.pageSize > 0 && musicList.artists == musicArtistsTab
        && musicSearchToken == yandexTokenRevision()) {
        musicSearchTabs[musicArtistsTab] = std::move(musicList);
    }
}

void beginMusicBrowse(int offset, bool keepPage = false, bool selectLast = false) {
#if MUSIC_ONLY
    favoritesWaitingForWifi = false;
#endif
    MusicBrowseMode mode = MusicBrowseMode::Likes;
    if (musicView == MusicView::OfflineList) {
        mode = MusicBrowseMode::Offline;
    } else if (musicView == MusicView::SearchResults) {
        mode = musicArtistsTab ? MusicBrowseMode::SearchArtists : MusicBrowseMode::Search;
    } else if (musicView == MusicView::Library) {
        mode = musicArtistsTab ? MusicBrowseMode::LikesArtists : MusicBrowseMode::Likes;
    } else if (musicView == MusicView::ArtistTracks) {
        mode = MusicBrowseMode::ArtistTracks;
    }
    if (musicView == MusicView::SearchResults && musicSearchToken == yandexTokenRevision()) {
        auto& tab = musicSearchTabs[musicArtistsTab];
        if (tab.pageSize > 0) {
            clearMusicBrowse();
            musicList = std::move(tab);
            tab = {};
            musicSelection = 0;
            if (musicList.items.empty()) {
                browseNotice = musicArtistsTab ? musicText("No artists found", "Исполнители не найдены") : musicText("No tracks found", "Треки не найдены");
            }
            showMusic();
            return;
        }
    } else if (musicView != MusicView::ArtistTracks || musicArtistBackView != MusicView::SearchResults) {
        clearMusicSearchTabs();
    }
    if (!keepPage) {
        musicList = {};
        musicSelection = 0;
    }
    if (mode != MusicBrowseMode::Offline && !hasYandexToken()) {
        clearMusicBrowse();
        musicView = MusicView::TokenInput;
        yandexTokenInput = "";
        musicError = "";
    } else if (mode != MusicBrowseMode::Offline && WiFi.status() != WL_CONNECTED) {
        clearMusicBrowse();
#if MUSIC_ONLY
        if (mode == MusicBrowseMode::Likes || mode == MusicBrowseMode::LikesArtists) {
            favoritesWaitingForWifi = true;
            browseNotice = musicText("Waiting for Wi-Fi…", "Жду Wi-Fi…");
        } else
#endif
        {
            browseError = musicText("Connect to Wi-Fi", "Подключись к Wi-Fi");
        }
    } else {
        String browseQuery;
        if (mode == MusicBrowseMode::Search || mode == MusicBrowseMode::SearchArtists) {
            browseQuery = musicQuery;
        } else if (mode == MusicBrowseMode::ArtistTracks) {
            browseQuery = musicArtistId;
        }
        musicBrowseRequest = requestMusicBrowse(mode, browseQuery, offset);
        musicBrowsing = true;
        musicBrowseStarted = millis();
        selectLastOnBrowse = selectLast;
        browseNotice = musicText("Loading…", "Загружаю…");
        browseBufferingShown = false;
        browseError = "";
        diagLogf("BROWSE start mode=%d offset=%d heap=%u", int(mode), offset, ESP.getFreeHeap());
    }
    showMusic();
}

#if MUSIC_ONLY
void openFavoriteTracks() {
    page = Page::Music;
    musicArtistsTab = false;
    musicView = MusicView::Library;
    beginMusicBrowse(0);
}
#endif

bool pagingMusicList() {
    return (musicView == MusicView::Library || musicView == MusicView::OfflineList
            || musicView == MusicView::ArtistTracks)
        && !musicList.artists && musicList.pageSize > 0;
}

void moveMusicPage(int step, bool selectLast = false) {
    const int offset = musicList.offset + step * musicList.pageSize;
    if (offset >= 0 && offset < musicList.total) {
        beginMusicBrowse(offset, true, selectLast);
    }
}

void leaveOfflineMusic() {
    clearMusicBrowse();
    musicView = MusicView::Player;
    showMusic();
}

void openOfflineMusic() {
    musicView = MusicView::OfflineList;
    beginMusicBrowse(0);
}

void openMusicPlayer() {
    clearMusicBrowse();
    page = Page::Music;
    if (!offlineMode && !hasYandexToken()) {
        yandexTokenInput = "";
        musicView = MusicView::TokenInput;
    } else if (offlineMode && !musicRequested && WiFi.status() != WL_CONNECTED) {
        openOfflineMusic();
        return;
    } else {
        musicView = MusicView::Player;
    }
    showMusic();
}

void enterMusicPlayer() {
    clearMusicBrowse();
    page = Page::Music;
    musicView = MusicView::Player;
    musicError = "";
    if (musicRequested) {
        showMusic();
        return;
    }
    if (lastMusicId.isEmpty()) {
#if MUSIC_ONLY
        musicNotice = musicText("4: Favorite tracks", "4: Любимые треки");
#else
        musicNotice = musicText("L: Favorites", "L: Мне нравится");
#endif
        openMusicPlayer();
        return;
    }
    const bool cached = cachedMusicBytes(lastMusicId) > 0;
    offlineMode = cached && (offlineMode || currentWifi.isEmpty() || !hasYandexToken());
    if (!offlineMode && !hasYandexToken()) {
        openMusicPlayer();
        return;
    }
    if (audioBusy() || (!offlineMode && currentWifi.isEmpty())) {
        musicReopenPending = true;
        musicNotice = audioBusy() ? musicText("Loading…", "Загружаю…") : musicText("Waiting for Wi-Fi…", "Жду Wi-Fi…");
        showMusic();
        return;
    }
    if (offlineMode) {
        waveMode = false;
    }
    if (currentTrack.id != lastMusicId) {
        waveMode = false;
        musicResumeMs = 0;
    }
    startMusic(musicCursor, musicResumeMs, lastMusicId);
}

void forgetLastMusicTrack() {
    lastMusicId = "";
    musicReopenPending = false;
    musicResumeMs = 0;
    preferences.remove("musicLastId");
}

void playMusicSelection() {
    const auto& item = musicList.items[musicSelection];
    if (musicList.artists) {
        musicArtistId = item.id;
        musicArtistName = item.title;
        musicArtistBackView = musicView;
        if (musicView == MusicView::SearchResults) {
            saveMusicSearchTab();
        }
        musicView = MusicView::ArtistTracks;
        beginMusicBrowse(0);
        return;
    }
    if (!item.playable) {
        browseError = musicText("Track unavailable", "Трек недоступен");
        showMusic();
        return;
    }
    const bool queueList = musicView == MusicView::SearchResults || musicView == MusicView::ArtistTracks;
    int index = item.index;
    waveMode = false;
    waveNeedsStart = false;
    trackRemovedFromLikes = false;
    offlineMode = musicView == MusicView::OfflineList;
    const String id = offlineMode ? item.id : String();
    musicQueue.clear();
    if (queueList) {
        for (const auto& track : musicList.items) {
            if (track.playable) {
                if (&track == &item) {
                    index = static_cast<int>(musicQueue.size());
                }
                musicQueue.push_back(track);
            }
        }
    }
    clearMusicBrowse();
    // Stay in the list so the playing track is marked with a triangle; Escape returns to the player.
    switchMusicTrack(index, 0, id);
}

void pauseMusic(bool releaseAudio = false) {
    const uint32_t duration = musicDurationMs();
    const uint32_t end = duration > 250 ? duration - 250 : 0;
    musicResumeMs = std::min(musicElapsedMs(), end);
    musicPaused = true;
    queuedTrack = -1;
    if (releaseAudio) {
        cancelReplyAudio();
    } else {
        setMusicPlaybackPaused(true);
    }
    musicNotice = "";
    if (page == Page::Music) {
        showMusic();
    }
}

void resumeMusic() {
    musicPaused = false;
    musicResumeMs = 0;
    setMusicPlaybackPaused(false);
    showMusic();
}

const char* musicErrorNotice() {
    switch (musicFault()) {
    case MusicFault::Connection: return musicText("Connection error", "Ошибка соединения");
    case MusicFault::Interrupted: return musicText("Stream interrupted", "Поток прерван");
    case MusicFault::Timeout: return musicText("Request timed out", "Нет ответа, время вышло");
    case MusicFault::InvalidAudio: return musicText("Invalid audio data", "Ошибка аудиоданных");
    case MusicFault::Output: return musicText("Audio output unavailable", "Аудиовыход недоступен");
    case MusicFault::Cache: return musicText("Cannot read track from microSD", "Трек не читается с microSD");
    case MusicFault::Provider: return musicText("Yandex Music did not respond", "Яндекс Музыка не ответила");
    case MusicFault::Decoder: return musicText("Cannot decode MP3", "Ошибка чтения MP3");
    case MusicFault::Memory: return musicText("Not enough memory for audio", "Мало памяти для музыки");
    case MusicFault::None: break;
    }
    switch (likedTrackStatus()) {
    case 401: return musicText("A: Replace Yandex token", "A — заменить токен Яндекса");
    case 403: return musicText("A: Replace Yandex token", "A — заменить токен Яндекса");
    case 404: return musicText("Track unavailable", "Трек недоступен");
    case 409: return musicText("Track unavailable", "Трек недоступен");
    case 422: return musicText("No favorite tracks yet", "Нет понравившихся треков");
    case 429: return musicText("Rate limit · Try again later", "Лимит Яндекса · попробуй позже");
    case 503: return musicText("Music service unavailable", "Сервис музыки недоступен");
    case 502: return musicText("Yandex Music did not respond", "Яндекс Музыка не ответила");
    case 507: return musicText("Check microSD and cache", "Проверь microSD и кэш");
    case 410: return musicText("Link rejected · Press Enter", "Ссылка отклонена · нажми Enter");
    default: return musicText("Could not load music", "Не удалось загрузить музыку");
    }
}

void updateMusicReaction() {
    String id;
    YandexReactionResult result;
    if (!takeMusicReaction(id, result)) {
        return;
    }
    const bool readOnly = pendingReactionRead;
    pendingReactionTrack = "";
    pendingReactionRead = false;
    if (id != currentTrack.id) {
        return;
    }
    if (result.status != 200) {
        if (readOnly) {
            showMusic();
            return;
        }
        musicError = result.status == 401 || result.status == 403
            ? musicText("A: Check Yandex token", "A — проверить токен Яндекса") : musicText("Reaction could not be saved", "Реакция не сохранена");
    } else {
        currentTrack.reaction = result.reaction;
        if (!readOnly) {
            musicError = "";
        }
        if (!waveMode && !offlineMode && musicQueue.empty() && result.likedCount >= 0) {
            currentTrack.count = result.likedCount;
            if (result.likedIndex >= 0 || result.removedIndex >= 0) {
                trackRemovedFromLikes = result.removedIndex >= 0;
                musicCursor = trackRemovedFromLikes ? result.removedIndex : result.likedIndex;
            }
        }
    }
    showMusic();
}

void toggleMusicReaction(bool dislike) {
    if (currentTrack.id.isEmpty() || !pendingReactionTrack.isEmpty() || queuedTrack >= 0
        || (musicRequested && replyAudioState() != ReplyAudioState::Playing)) {
        return;
    }
    const TrackReaction reaction = dislike ? TrackReaction::Dislike : TrackReaction::Like;
    const bool remove = currentTrack.reaction == reaction;
    if (!hasYandexToken()) {
        musicError = musicText("A: Enter Yandex token", "A — указать токен Яндекса");
    } else if (WiFi.status() != WL_CONNECTED) {
        musicError = musicText("Connect to Wi-Fi", "Подключись к Wi-Fi");
    } else if (requestMusicReaction(currentTrack.id, reaction, remove)) {
        pendingReactionTrack = currentTrack.id;
        musicError = "";
    }
    showMusic();
}

void updateMusic() {
    updateMusicReaction();
    if (page == Page::Music && musicView == MusicView::SearchInput && millis() - musicSearchBlinkAt >= 500) {
        musicSearchBlinkAt = millis();
        musicSearchCaretVisible = !musicSearchCaretVisible;
        drawMusicSearchCaret();
    }
    if (musicReopenPending) {
        if (page != Page::Music || musicView != MusicView::Player) {
            musicReopenPending = false;
        } else if (!audioBusy() && (!currentWifi.isEmpty() || cachedMusicBytes(lastMusicId))) {
            enterMusicPlayer();
        }
    }
    if (cacheClearArmed && millis() - cacheClearArmedAt >= 5000) {
        cacheClearArmed = false;
        if (page == Page::Music && musicView == MusicView::CacheSettings) {
            showMusic();
        }
    }
    if (page == Page::Music && musicView == MusicView::CacheSettings && shownCacheUsedMB != musicCacheUsedMB()) {
        showMusic();
    }
    if (musicBrowsing && page == Page::Music && browseBufferingShown != musicBrowseBuffering()) {
        browseBufferingShown = !browseBufferingShown;
        if (!browseBufferingShown) {
            musicBrowseStarted = millis();
        }
        browseNotice = browseBufferingShown ? musicText("Buffering…", "Буферизация…") : musicText("Loading…", "Загружаю…");
        showMusic();
    }
    const auto state = replyAudioState();
#if MUSIC_ONLY
    if (state == ReplyAudioState::Playing && shownMusicState == state && !currentTrack.id.isEmpty()) {
        const bool online = WiFi.status() == WL_CONNECTED;
        if (musicCoverId != currentTrack.id || (!musicCoverReady && online && !musicCoverRequestedOnline)) {
            musicCoverId = currentTrack.id;
            musicCoverReady = false;
            musicCoverRequestedOnline = online;
            requestMusicCover(musicCoverId, currentTrack.coverUri);
        }
        if (takeMusicCover(currentTrack.id)) {
            musicCoverReady = true;
            if (page == Page::Music && musicView == MusicView::Player && !musicKeyHints) {
                invalidate(MusicCoverX, MusicCoverY, MusicCoverSize, MusicCoverSize);
            }
        }
    }
#endif
    int browseStatus;
    MusicList newPage;
    if (musicBrowsing && takeMusicBrowse(musicBrowseRequest, newPage, browseStatus)) {
        musicBrowsing = false;
        musicBrowseStarted = 0;
        browseNotice = "";
        browseBufferingShown = false;
        diagLogf("BROWSE done status=%d items=%u total=%d heap=%u", browseStatus,
                 unsigned(newPage.items.size()), newPage.total, ESP.getFreeHeap());
        if (browseStatus == 200) {
            musicList = std::move(newPage);
            musicSelection = selectLastOnBrowse && !musicList.items.empty() ? int(musicList.items.size()) - 1 : 0;
        }
        if (browseStatus == 200 && musicList.items.empty()) {
            browseNotice = musicView == MusicView::OfflineList ? musicText("No downloads", "Нет скачанных треков")
                : musicList.artists ? musicText("No artists found", "Исполнители не найдены")
                : ((musicView == MusicView::SearchResults || musicView == MusicView::ArtistTracks) ? musicText("No tracks found", "Треки не найдены")
                : (musicList.total == 0 ? musicText("No favorite tracks yet", "Нет понравившихся треков") : musicText("No tracks on this page", "На странице нет треков")));
        } else if (browseStatus != 200) {
            switch (browseStatus) {
            case 401: case 403: browseError = musicText("A: Replace Yandex token", "A — заменить токен Яндекса"); break;
            case 507: browseError = musicText("Could not read microSD", "Не удалось прочитать microSD"); break;
            case 503: browseError = musicText("Music service unavailable", "Сервис музыки недоступен"); break;
            default: browseError = musicText("Could not load list · Try again", "Список не загрузился · повтори"); break;
            }
        }
        showMusic();
    }
    if (musicBrowsing && !browseBufferingShown && musicBrowseStarted
        && millis() - musicBrowseStarted >= MusicBrowseTimeoutMs) {
        cancelMusicBrowse();
        musicBrowsing = false;
        musicBrowseRequest = 0;
        musicBrowseStarted = 0;
        browseNotice = "";
        browseBufferingShown = false;
        browseError = musicText("Could not load list · Try again", "Список не загрузился · повтори");
        showMusic();
    }
    if (!musicRequested) {
        return;
    }
    if (state == ReplyAudioState::Finished && queuedTrack < 0 && !waveMode && !offlineMode
        && musicQueue.empty() && !pendingReactionTrack.isEmpty() && pendingReactionTrack == currentTrack.id) {
        return;
    }
    if (musicLoadingNow() && page == Page::Music && musicView == MusicView::Player) {
        static uint32_t lastLoadingDots = 0;
        if (millis() - lastLoadingDots >= 300) {
            lastLoadingDots = millis();
            drawMusicLoadingDots();
            drawMusicProgress();
        }
    }
    if (state == shownMusicState) {
        if (page == Page::Music && state == ReplyAudioState::Playing && musicView == MusicView::Player
            && millis() - lastMusicTick >= 500) {
            lastMusicTick = millis();
            const bool waiting = musicReconnecting();
            const bool noticeChanged = waiting != (musicNotice == reconnectingNotice());
            const bool cached = cachedMusicBytes(currentTrack.id) > 0;
            if (noticeChanged) {
                musicNotice = waiting ? reconnectingNotice() : "";
            }
            if (noticeChanged || cached != shownCurrentTrackCached) {
                showMusic();
            } else {
                drawMusicProgress();
            }
        }
        return;
    }
    shownMusicState = state;
    if (state == ReplyAudioState::Loading) {
        if (page == Page::Music) {
            showMusic();
        } else {
            drawStatusBar();
        }
        return;
    }
    if (state == ReplyAudioState::Playing || state == ReplyAudioState::Finished) {
        const auto playing = likedTrack();
        if (playing.id != currentTrack.id) {
            trackRemovedFromLikes = false;
        }
        if (state == ReplyAudioState::Playing || playing.id != currentTrack.id) {
            const int oldCount = currentTrack.count;
            currentTrack = playing;
            if (!waveMode && musicQueue.empty()) {
                if (offlineMode || currentTrack.count) {
                    musicCursor = currentTrack.index;
                } else {
                    currentTrack.count = oldCount;
                }
            }
        }
    }
    if (state == ReplyAudioState::Playing) {
        if (!currentTrack.id.isEmpty() && currentTrack.id != lastMusicId) {
            lastMusicId = currentTrack.id;
            preferences.putString("musicLastId", lastMusicId);
        }
        if (offlineMode && currentTrack.reaction == TrackReaction::Unknown && pendingReactionTrack.isEmpty()
            && WiFi.status() == WL_CONNECTED && hasYandexToken()
            && requestMusicReaction(currentTrack.id, TrackReaction::None)) {
            pendingReactionTrack = currentTrack.id;
            pendingReactionRead = true;
        }
        if (!musicPaused) {
            musicResumeMs = 0;
        }
        musicNotice = "";
    } else {
        musicRequested = false;
        if (queuedTrack >= 0) {
            const int next = queuedTrack;
            queuedTrack = -1;
            const uint32_t resume = queuedMusicResumeMs;
            queuedMusicResumeMs = 0;
            const String cachedId = std::move(queuedMusicId);
            queuedMusicId = "";
            startMusic(next, resume, cachedId, false, queuedWave, queuedWavePlayedMs);
            return;
        }
        const int next = musicCursor + (trackRemovedFromLikes ? 0 : 1);
        const bool hasNext = waveMode || offlineMode
            || ((PlayThroughFavorites || !musicQueue.empty()) && next < musicTrackCount());
        if (state == ReplyAudioState::Finished && hasNext) {
            const uint32_t played = musicElapsedMs();
            startMusic(waveMode ? 0 : next, 0, String(), false, WaveAction::Finished, played);
            return;
        }
        if (state == ReplyAudioState::Failed) {
            const auto fault = musicFault();
            diagLogf("FAULT fault=%u status=%d elapsed=%lu/%lu heap=%u max=%u", unsigned(fault),
                     likedTrackStatus(), static_cast<unsigned long>(musicElapsedMs()),
                     static_cast<unsigned long>(musicDurationMs()), ESP.getFreeHeap(), ESP.getMaxAllocHeap());
            diagLogSnapshot("FAULT-SNAP");
            diagLogRequestFlush();
            musicError = musicErrorNotice();
            const uint32_t duration = musicDurationMs();
            if (!offlineMode && duration > 250 && (fault == MusicFault::Connection || fault == MusicFault::Timeout
                                                   || fault == MusicFault::Interrupted)) {
                musicResumeMs = std::min(musicElapsedMs(), duration - 250);
            }
            // A track that is unavailable or unreadable must not stop the queue: step over it.
            if (likedTrack().count) {
                currentTrack.count = likedTrack().count;
            }
            const int status = likedTrackStatus();
            const bool trackFault = fault == MusicFault::Decoder || status == 404 || status == 409 || status == 507;
            const bool canSkip = PlayThroughFavorites ? hasNext : (waveMode || offlineMode || !musicQueue.empty());
            if (trackFault && musicSkipped < MaxMusicSkips && canSkip) {
                ++musicSkipped;
                startMusic(waveMode ? 0 : next, 0, String(), true, WaveAction::Skip, musicElapsedMs());
                return;
            }
        }
        musicNotice = "";
    }
    showMusic();
    if (page != Page::Music) {
        drawStatusBar();
    }
}

void editMusicSearch() {
    const auto& keys = M5Cardputer.Keyboard.keysState();
    if (keys.enter) {
        musicQuery.trim();
        if (!musicQuery.isEmpty()) {
            clearMusicSearchTabs();
            musicSearchToken = yandexTokenRevision();
            musicArtistsTab = false;
            musicView = MusicView::SearchResults;
            beginMusicBrowse(0);
        }
        return;
    }
    if (keys.tab) {
        russianMusicSearch = !russianMusicSearch;
    } else if (keys.del) {
        if (!musicQuery.isEmpty()) {
            size_t last = musicQuery.length() - 1;
            while (last && (uint8_t(musicQuery[last]) & 0xC0) == 0x80) {
                --last;
            }
            musicQuery.remove(last);
        }
    } else {
        constexpr char Latin[] = "qwertyuiop[]asdfghjkl;'zxcvbnm,.";
        constexpr const char* Cyrillic[] = {
            "й", "ц", "у", "к", "е", "н", "г", "ш", "щ", "з", "х", "ъ",
            "ф", "ы", "в", "а", "п", "р", "о", "л", "д", "ж", "э",
            "я", "ч", "с", "м", "и", "т", "ь", "б", "ю",
        };
        static_assert(sizeof(Latin) - 1 == sizeof(Cyrillic) / sizeof(Cyrillic[0]), "Search keyboard layout");
        for (unsigned char ch : keys.word) {
            if (ch < 32 || ch > 126 || musicQuery.length() >= 78) {
                continue;
            }
            const char lowercase = ch >= 'A' && ch <= 'Z' ? ch - 'A' + 'a' : ch;
            const char* mapped = russianMusicSearch ? std::strchr(Latin, lowercase) : nullptr;
            if (mapped) {
                musicQuery += Cyrillic[mapped - Latin];
            } else {
                musicQuery += char(ch);
            }
        }
    }
    musicSearchBlinkAt = millis();
    musicSearchCaretVisible = true;
    showMusic();
}

void handleMusicKeys() {
    auto& keyboard = M5Cardputer.Keyboard;
    const auto& keys = keyboard.keysState();
    const auto shortcutPressed = [&](char key) {
#if MUSIC_ONLY
        return std::find(keys.word.begin(), keys.word.end(), key) != keys.word.end();
#else
        return keyboard.isKeyPressed(key);
#endif
    };
    if (musicView == MusicView::TokenInput) {
        musicError = "";
        if (keys.enter) {
            if (saveYandexToken(yandexTokenInput)) {
                forgetLastMusicTrack();
                yandexTokenInput = "";
                musicView = MusicView::CacheSettings;
                musicSettingsSelection = 2;
            } else {
                musicError = musicText("Check your token", "Проверь токен");
            }
        } else if (keys.tab) {
            if (clearYandexToken()) {
                forgetLastMusicTrack();
                if (!offlineMode) {
                    if (musicRequested) {
                        cancelReplyAudio();
                    }
                    musicRequested = false;
                    queuedTrack = -1;
                    musicQueue.clear();
                    waveMode = false;
                    waveNeedsStart = false;
                    currentTrack = {};
                    musicPaused = false;
                    musicResumeMs = 0;
                    musicResumeNoteId = "";
                    resumeMusicAfterRecording = false;
                }
                clearMusicBrowse();
                yandexTokenInput = "";
                musicView = MusicView::Player;
                musicNotice = musicText("Token removed", "Токен удалён");
            } else {
                musicError = musicText("Could not remove token", "Не удалось удалить токен");
            }
        } else if (keys.del && !yandexTokenInput.isEmpty()) {
            yandexTokenInput.remove(yandexTokenInput.length() - 1);
        } else {
            for (uint8_t ch : keys.word) {
                if (ch > 32 && ch <= 126 && yandexTokenInput.length() < 384) {
                    yandexTokenInput += char(ch);
                }
            }
        }
        showMusic();
        return;
    }
    if (musicView == MusicView::SearchInput) {
        editMusicSearch();
        return;
    }
    if (keyboard.isKeyPressed('h')) {
#if !MUSIC_ONLY
        if (musicRequested) {
            cancelReplyAudio();
        }
        musicRequested = false;
#endif
        clearMusicBrowse();
        clearMusicSearchTabs();
#if !MUSIC_ONLY
        yandexReleasePlaybackCaches();
        tlsPoolRelease();
#endif
        showScreen(0);
        return;
    }
    static bool hintKeyWasDown = false;
    const bool hintDown = shortcutPressed('i');
    const bool hintPressed = hintDown && !hintKeyWasDown;
    hintKeyWasDown = hintDown;
    if (hintPressed) {
        musicKeyHints = !musicKeyHints;
        showMusic();
        return;
    }
    if (musicKeyHints && std::any_of(keys.word.begin(), keys.word.end(), [](char key) {
#if MUSIC_ONLY
            return key && std::strchr("12345rdRD,/.;", key);
#else
            return key && std::strchr("wcflqsrdWCFLQSRD,/.;", key);
#endif
        })) {
        musicKeyHints = false;
        showMusic();
    }
    if (musicView == MusicView::Equalizer) {
        if (keyboard.isKeyPressed('e')) {
            musicView = MusicView::CacheSettings;
            showMusic();
            return;
        }
        const bool left = keyboard.isKeyPressed(',');
        const bool right = keyboard.isKeyPressed('/');
        if (left || right) {
            musicEqSelection = (musicEqSelection + (right ? 1 : 5)) % 6;
            showMusic();
        } else if (keyboard.isKeyPressed(';') || keyboard.isKeyPressed('.')) {
            const int step = keyboard.isKeyPressed(';') ? 3 : -3;
            musicEq[musicEqSelection] = std::max<int8_t>(-12, std::min<int8_t>(12, musicEq[musicEqSelection] + step));
            setMusicEqualizer(musicEq, 6);
            preferences.putBytes("musicEq", musicEq, sizeof(musicEq));
            showMusic();
        } else if (keyboard.isKeyPressed('r') || keyboard.isKeyPressed('R')) {
            for (auto& gain : musicEq) {
                gain = 0;
            }
            setMusicEqualizer(musicEq, 6);
            preferences.putBytes("musicEq", musicEq, sizeof(musicEq));
            showMusic();
        }
        return;
    }
    if (musicView == MusicView::CacheSettings) {
        if (keyboard.isKeyPressed('e')) {
            cacheClearArmed = false;
            musicView = MusicView::Equalizer;
            showMusic();
            return;
        }
        if (keyboard.isKeyPressed(';') || keyboard.isKeyPressed('.')) {
            cacheClearArmed = false;
            musicSettingsSelection = keyboard.isKeyPressed(';')
                ? std::max(0, musicSettingsSelection - 1)
                : std::min(MusicSettingsCount - 1, musicSettingsSelection + 1);
            showMusic();
            return;
        }
        const bool left = keyboard.isKeyPressed(',');
        const bool right = keyboard.isKeyPressed('/');
#if MUSIC_ONLY
        if (musicSettingsSelection == MusicLanguageSetting && (left || right || keyboard.keysState().enter)) {
            musicRussian = left ? false : right ? true : !musicRussian;
            russianMusicSearch = musicRussian;
            preferences.putBool("musicRussian", musicRussian);
            musicNotice = musicReconnecting() ? reconnectingNotice() : "";
            musicError = browseError = browseNotice = "";
            showMusic();
            return;
        }
#endif
        if ((left || right) && musicSettingsSelection == 0) {
            cacheClearArmed = false;
            const auto first = std::begin(CacheChoices);
            const auto last = std::end(CacheChoices);
            const auto selected = std::lower_bound(first, last, musicCacheUnits);
            const int size = last - first;
            const int next = std::max(0, std::min(size - 1, int(selected - first) + (left ? -1 : 1)));
            musicCacheUnits = CacheChoices[next];
            preferences.putUChar("cacheSize", musicCacheUnits);
            setMusicCacheSize(musicCacheUnits);
            showMusic();
        } else if (keyboard.keysState().enter) {
#if MUSIC_ONLY
            if (musicSettingsSelection == MusicWifiSetting) {
                openWifi();
                return;
            }
#endif
            if (musicSettingsSelection == 2) {
                yandexTokenInput = "";
                musicView = MusicView::TokenInput;
                showMusic();
                return;
            }
            if (musicSettingsSelection == 1) {
                musicView = MusicView::Equalizer;
                showMusic();
                return;
            }
            // Deleting every offline track takes a second Enter, so the key cannot do it by accident.
            if (cacheClearArmed) {
                cacheClearArmed = false;
                clearMusicCache();
            } else if (hasCachedMusic()) {
                cacheClearArmed = true;
                cacheClearArmedAt = millis();
            }
            showMusic();
        }
        return;
    }
    if (shortcutPressed(MusicWaveKey) && !waveKeyWasDown) {
        toggleMyWave();
        return;
    }
#if !MUSIC_ONLY
    if (keyboard.isKeyPressed('s')) {
        cacheBackView = musicView;
        musicView = MusicView::CacheSettings;
        showMusic();
        return;
    }
#endif
    if (shortcutPressed(MusicOfflineKey)) {
        if (musicView == MusicView::OfflineList) {
            leaveOfflineMusic();
        } else {
            openOfflineMusic();
        }
        return;
    }
    if (shortcutPressed(MusicSearchKey)) {
        clearMusicBrowse();
        musicSearchBlinkAt = millis();
        musicSearchCaretVisible = true;
        musicView = MusicView::SearchInput;
        showMusic();
    } else if (shortcutPressed(MusicLikesKey)) {
#if MUSIC_ONLY
        openFavoriteTracks();
#else
        musicArtistsTab = false;
        musicView = MusicView::Library;
        beginMusicBrowse(0);
#endif
    } else if (shortcutPressed(MusicQualityKey)) {
        changeMusicQuality();
    } else if (keys.tab && (musicView == MusicView::Library || musicView == MusicView::SearchResults)) {
        if (musicView == MusicView::SearchResults) {
            saveMusicSearchTab();
        }
        musicArtistsTab = !musicArtistsTab;
        beginMusicBrowse(0);
    } else if (musicView == MusicView::Player) {
        const bool plainKey = !keys.shift && !keys.ctrl && !keys.opt;
        const bool dislike = plainKey && !dislikeKeyWasDown
            && (keyboard.isKeyPressed('d') || keyboard.isKeyPressed('D'));
        const bool like = plainKey && !likeKeyWasDown
            && (keyboard.isKeyPressed('r') || keyboard.isKeyPressed('R'));
        if (dislike || like) {
            toggleMusicReaction(dislike);
        } else if (keys.enter) {
            if (musicRequested && audioBusy()) {
                if (musicPaused) {
                    resumeMusic();
                } else {
                    pauseMusic();
                }
            } else {
                startMusic(musicCursor, musicResumeMs,
                           musicResumeMs || trackRemovedFromLikes ? currentTrack.id : String());
            }
        } else if (keyboard.isKeyPressed(';') || keyboard.isKeyPressed('.')) {
            setVolumeLevel(volumeLevel + (keyboard.isKeyPressed(';') ? 1 : -1));
            showMusic();
        }
    } else if (!musicBrowsing) {
        const int count = static_cast<int>(musicList.items.size());
        if (count && (keyboard.isKeyPressed(';') || keyboard.isKeyPressed('.'))) {
            const int step = keyboard.isKeyPressed(';') ? -1 : 1;
            const int next = musicSelection + step;
            if (pagingMusicList() && (next < 0 || next >= count)) {
                moveMusicPage(step, step < 0);
            } else {
                browseError = "";
                musicSelection = (next + count) % count;
                showMusic();
            }
        } else if (pagingMusicList() && (keyboard.isKeyPressed(',') || keyboard.isKeyPressed('/'))) {
            moveMusicPage(keyboard.isKeyPressed(',') ? -1 : 1);
        } else if (keys.enter && count) {
            playMusicSelection();
        }
    }
}

void updateVoiceVolume() {
    auto& keyboard = M5Cardputer.Keyboard;
    bool quieter = false;
    bool louder = false;
    for (const auto& key : keyboard.keyList()) {
        const char base = keyboard.getKeyValue(key).value_first;
        quieter |= base == '.' || base == ',';
        louder |= base == ';' || base == '/';
    }
    const int direction = static_cast<int>(louder) - static_cast<int>(quieter);
    const uint32_t now = millis();
    if (direction && (direction != voiceVolumeDirection
                      || static_cast<int32_t>(now - nextVoiceVolumeStep) >= 0)) {
        setVolumeLevel(volumeLevel + direction);
        nextVoiceVolumeStep = now + (direction != voiceVolumeDirection ? 320 : 90);
    }
    voiceVolumeDirection = direction;
}

void drawShadeSwitch(int x, int y, bool enabled) {
    auto& display = *drawTarget;
    const auto gray = uiColor(FirstSwatch, MusicTrackGray);
    if (enabled) {
        display.fillRoundRect(x, y, 33, 14, 7, uiColor(FirstSwatch + 1, SwitchGreen));
    } else {
        display.drawRoundRect(x, y, 33, 14, 7, gray);
    }
    const int thumb = x + (enabled ? 25 : 7);
    display.fillCircle(thumb, y + 7, 5, uiColor(QrWhiteIndex, 0xFFFFFF));
    if (!enabled) {
        display.drawCircle(thumb, y + 7, 5, gray);
    }
}

void drawShadeRow(int i) {
    auto& display = *drawTarget;
    const auto& theme = themeColors();
    const int y = 38 + i * 18;
    const bool selected = i == shadeSelection;
    invalidate(6, y - 2, display.width() - 12, 18);
    display.fillRect(6, y - 2, display.width() - 12, 18, theme.panel);
    if (selected) {
        display.fillRoundRect(6, y - 2, display.width() - 12, 17, 4, theme.background);
    }
    drawText(ShadeLabels[i], 14, y, 110, 1, selected ? theme.accent : theme.heading);
    if (i == 0 || i == 1) {
        const int percent = i == 0 ? brightnessPct : volumeLevel * 10;
        const int width = display.width() - 152;
        drawLevelBar(display, 130, y + 2, width, LevelBarWidth, percent);
    } else if (i == 2 || i == 3) {
        drawShadeSwitch(display.width() - 55, y - 1, i == 2 ? wifiEnabled() : silentMode);
    } else {
        drawText(Themes[themeIndex].name, 130, y, display.width() - 144, 1, selected ? theme.accent : theme.text);
    }
}

bool handleLevelShortcuts() {
    const uint32_t now = millis();
    if (levelOverlay != LevelOverlay::None && static_cast<int32_t>(now - levelOverlayUntil) >= 0) {
        levelOverlay = LevelOverlay::None;
    }
    auto& keyboard = M5Cardputer.Keyboard;
    const auto& keys = keyboard.keysState();
    const bool modifier = keys.ctrl || keys.opt;
    if (!modifier && !levelArrowLatched) {
        levelRepeat = 0;
        return false;
    }
    bool up = false;
    bool down = false;
    for (const auto& key : keyboard.keyList()) {
        const char base = keyboard.getKeyValue(key).value_first;
        up |= base == ';';
        down |= base == '.';
    }
    levelArrowLatched = up || down;
    if (!modifier) {
        levelRepeat = 0;
        return levelArrowLatched;
    }
    const int direction = int(up) - int(down);
    const int command = keys.ctrl ? direction : direction * 2;
    if (command && (command != levelRepeat || static_cast<int32_t>(now - nextLevelRepeat) >= 0)) {
        const bool brightness = keys.ctrl;
        if (brightness) {
            const uint8_t value = std::max(10, std::min(100, brightnessPct + direction * 10));
            if (value != brightnessPct) {
                brightnessPct = value;
                applyBrightness();
                brightnessDirty = true;
                brightnessChangedAt = now;
            }
        } else {
            setVolumeLevel(volumeLevel + direction);
        }
        if (page == Page::Shade) {
            drawShadeRow(brightness ? 0 : 1);
        } else if (!brightness && page == Page::Music && musicView == MusicView::Player) {
            drawMusicVolume();
        }
        levelOverlay = brightness ? LevelOverlay::Brightness : LevelOverlay::Volume;
        levelOverlayUntil = now + 1250;
        nextLevelRepeat = now + (command == levelRepeat ? 130 : 475);
    }
    levelRepeat = command;
    return levelArrowLatched;
}

void redrawShade() {
    pageFrame("Быстрые настройки");
    for (int i = 0; i < ShadeItems; ++i) {
        drawShadeRow(i);
    }
}

void showShade() {
    shadeSelection = 0;
    redrawShade();
    Serial.println("Shade");
}

bool audioBusy() {
    const auto state = replyAudioState();
    return state == ReplyAudioState::Loading || state == ReplyAudioState::Playing;
}

void drawVoice() {
    auto& display = *drawTarget;
    const auto& theme = themeColors();
    const int width = display.width();
    const int height = display.height();
    constexpr int orbSize = VoiceOrbSize;
    const int x = (width - orbSize) / 2;
    const int y = (height - orbSize) / 2;
    constexpr int center = orbSize / 2;
    const auto audio = replyAudioState();

    const char* status = "Зажми пробел и говори";
    int radius = 22;
    uint32_t color = theme.accent;
    bool filled = false;

    if (capturing && !warmingUp) {
        color = uiColor(RecordOrbIndex, RecordOrb);
        filled = true;
        radius = 16 + voiceMicLevel * 16 / 28;
        status = "Слушаю";
    } else if (voicePlayingReply && audio == ReplyAudioState::Playing) {
        color = uiColor(ReplyOrbIndex, ReplyOrb);
        filled = true;
        radius = 16 + replyAudioLevel() * 16 / 28;
        status = "Гермес говорит";
    } else if (voicePlayingReply && audio == ReplyAudioState::Loading) {
        status = "Готовлю озвучку";
    } else if (*voiceNotice) {
        status = voiceNotice;
    }

    if (voiceRadius != radius || voiceColor != color || voiceFilled != filled) {
        display.fillRect(x, y, orbSize, orbSize, theme.panel);
        if (filled) {
            display.fillCircle(x + center, y + center, radius, color);
        } else {
            display.drawCircle(x + center, y + center, radius, color);
        }
        invalidate(x, y, orbSize, orbSize);
        voiceRadius = radius;
        voiceColor = color;
        voiceFilled = filled;
    }
    if (voiceStatus != status) {
        const int statusY = height - 24;
        const int captionWidth = width - 12;
        display.fillRect(6, statusY, captionWidth, 14, theme.panel);
        display.setFont(&fonts::efontJA_12);
        drawText(status, std::max(6, (width - display.textWidth(status)) / 2),
                 statusY, captionWidth, 1, theme.text);
        display.setFont(&fonts::Font0);
        invalidate(6, statusY, captionWidth, 14);
        voiceStatus = status;
    }
    if (voiceVolume != volumeLevel) {
        const int barX = width - LevelBarRight;
        const int barY = y + 62 - LevelBarHeight;
        drawLevelBar(display, barX, barY, LevelBarWidth, LevelBarHeight, volumeLevel * 10, true);
        invalidate(barX, barY, LevelBarWidth, LevelBarHeight);
        voiceVolume = volumeLevel;
    }
    lastVoiceDraw = millis();
}

void enterVoiceMode() {
    voiceNotice = "";
    voicePlayingReply = false;
    if (!audioBusy()) {
        prepareMic();
    }
    page = Page::Voice;
    voiceRadius = -1;
    voiceStatus = nullptr;
    voiceVolume = -1;
    voiceVolumeDirection = 0;
    pageFrame("Голосовой режим");
    drawVoice();
    Serial.printf("Voice mode | free RAM: %u, largest block: %u\n",
                  ESP.getFreeHeap(), ESP.getMaxAllocHeap());
}

void exitVoiceMode() {
    if (voicePlayingReply) {
        cancelReplyAudio();
    }
    voicePlayingReply = false;
    musicResumeNoteId = "";
    stopMic();
    showScreen(0);
}

bool playReplyAudio(const String& id) {
    // Music keeps the speaker until the audio task confirms the stop; the reply stays in the history.
    if (silentMode || volumeLevel == 0 || audioBusy() || musicRequested || id.isEmpty()) {
        return false;
    }
    stopMic();
    applyVolume();
    return requestReplyAudio(id);
}

void updateReplyAudio() {
    if ((!voicePlayingReply && !replyingFromText) || audioBusy()) {
        return;
    }
    const bool failed = replyAudioState() == ReplyAudioState::Failed;
    if (voicePlayingReply) {
        voicePlayingReply = false;
        voiceNotice = failed ? "Не удалось получить ответ" : "";
        if (page == Page::Voice) {
            prepareMic();
            drawVoice();
        }
    }
    if (replyingFromText) {
        replyingFromText = false;
        if (failed && page == Page::Reply) {
            Serial.println("Reply audio unavailable");
        }
    }
}

void rebootToLauncher() {
    const esp_partition_t* launcher = esp_partition_find_first(
        ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_ANY, "app0");
    if (launcher != nullptr) {
        const esp_err_t err = esp_ota_set_boot_partition(launcher);
        Serial.printf("Launcher boot set: %s (sub=%u addr=%#lx)\n",
                      esp_err_to_name(err), launcher->subtype,
                      static_cast<unsigned long>(launcher->address));
    } else {
        Serial.println("Launcher partition not found");
    }
    delay(300);
    esp_restart();
}

#if MUSIC_ONLY
// The launcher's bootloader opens the launcher menu after a deep-sleep wake, so a short
// timer sleep is the way back out of the standalone player.
void exitToLauncher() {
    cancelReplyAudio();
    musicRequested = false;
    Serial.println("Returning to launcher");
    M5Cardputer.Display.setBrightness(0);
    delay(150);
    esp_sleep_enable_timer_wakeup(200000);
    esp_deep_sleep_start();
}
#endif

void goBack() {
    switch (page) {
    case Page::WirelessDisk:
        closeWirelessDisk();
        if (wirelessDiskState() == DiskState::Closed) {
            showScreen(0);
        } else {
            showWirelessDisk();
        }
        break;
    case Page::TextInput:
    case Page::Phrases: {
        const bool backToReply = textFollowUp;
        textFollowUp = false;
        messageInput = "";
        if (backToReply) {
            page = Page::Reply;
            showReply();
        } else {
            showScreen(0);
        }
        break;
    }
    case Page::NetworkName:
    case Page::Password:
        wifiInput = "";
        page = Page::Wifi;
        showWifi();
        break;
    case Page::Wifi:
#if MUSIC_ONLY
        if (wifiBackPage == Page::Music) {
            page = Page::Music;
            showMusic();
            break;
        }
#endif
        showScreen(wifiBackPage == Page::Settings ? 3 : 0);
        break;
    case Page::Themes:
        showScreen(3);
        break;
    case Page::Help:
        showScreen(3);
        break;
    case Page::Monitor:
        endCpuMonitor();
        monitorRunning = false;
        showScreen(3);
        break;
    case Page::Shade:
        showScreen(0);
        break;
    case Page::Reply:
        showScreen(0);
        break;
    default:
        showScreen(0);
        break;
    }
}

bool isSavedWifi(const String& name) {
    return std::find(savedWifi, savedWifi + savedWifiCount, name) != savedWifi + savedWifiCount;
}

void beginPassword(const String& name) {
    wifiName = name;
    wifiInput = "";
    page = Page::Password;
    showWifiEntry();
}

void handleWifiKeys() {
    auto& keyboard = M5Cardputer.Keyboard;
    const auto pressed = [&keyboard](char key) {
        return keyboard.isKeyPressed(key);
    };
    const size_t count = wifiListCount();
    if (pressed('k')) {
        listSavedWifi = !listSavedWifi;
        wifiSelection = 0;
        wifiMessage = "";
    } else if (pressed('s')) {
        listSavedWifi = false;
        scanningWifi = true;
        wifiMessage = "";
        requestWifiScan();
    } else if (pressed('a')) {
        wifiInput = "";
        page = Page::NetworkName;
        showWifiEntry();
        return;
    } else if (count && pressed(';')) {
        moveWifiSelection(-1);
        return;
    } else if (count && pressed('.')) {
        moveWifiSelection(1);
        return;
    } else if (count && listSavedWifi && pressed('e')) {
        beginPassword(wifiListName(wifiSelection));
        return;
    } else if (count && listSavedWifi && pressed('f')) {
        wifiMessage = forgetKnownNetwork(wifiListName(wifiSelection)) ? musicText("Network removed", "Сеть удалена") : musicText("Could not remove network", "Не удалось удалить сеть");
        savedWifiCount = savedWifiNames(savedWifi);
    } else if (count && keyboard.keysState().enter) {
        const String name = wifiListName(wifiSelection);
        if (isSavedWifi(name)) {
            if (name == failedWifi) {
                beginPassword(name);
            } else {
                connectSelectedWifi(name);
            }
        } else if (nearbyWifi.entries[wifiSelection].secured) {
            beginPassword(name);
        } else {
            storeWifi(name, "");
        }
        return;
    } else {
        return;
    }
    showWifi();
}

void handleUiKeys(bool backButton, bool escapeKey) {
    auto& keyboard = M5Cardputer.Keyboard;
    const bool editing = page == Page::NetworkName || page == Page::Password || page == Page::TextInput
        || (page == Page::Music && (musicView == MusicView::SearchInput || musicView == MusicView::TokenInput));
    const auto& keys = keyboard.keysState();
    if (backButton || escapeKey || (!editing && keys.del)) {
        if (page == Page::Voice) {
            exitVoiceMode();
        } else if (page == Page::Music) {
            if (musicView == MusicView::Equalizer) {
                musicView = MusicView::CacheSettings;
                showMusic();
                return;
            }
            if (musicView == MusicView::CacheSettings) {
                cacheClearArmed = false;
                musicView = cacheBackView;
                showMusic();
                return;
            }
#if MUSIC_ONLY
            if (escapeKey || (backButton && musicView == MusicView::Player) || musicView == MusicView::TokenInput) {
                musicKeyHints = false;
                if (musicView == MusicView::TokenInput) {
                    yandexTokenInput = "";
                    musicSettingsSelection = 2;
                } else {
                    cacheBackView = musicView;
                }
                musicView = MusicView::CacheSettings;
                showMusic();
                return;
            }
#endif
            if (musicView == MusicView::ArtistTracks) {
                musicView = musicArtistBackView;
                musicArtistsTab = true;
                beginMusicBrowse(0);
                return;
            }
            if (musicView != MusicView::Player) {
                clearMusicBrowse();
                clearMusicSearchTabs();
                musicView = MusicView::Player;
                yandexTokenInput = "";
                showMusic();
                return;
            }
#if !MUSIC_ONLY
            if (musicRequested) {
                if (currentTrack.id == lastMusicId && replyAudioState() == ReplyAudioState::Playing) {
                    musicResumeMs = musicElapsedMs();
                }
                cancelReplyAudio();
            }
            musicRequested = false;
            resumeMusicAfterRecording = false;
            musicResumeNoteId = "";
            queuedTrack = -1;
            musicPaused = false;
            musicReopenPending = false;
            musicNotice = "";
            musicError = "";
            clearMusicBrowse();
            clearMusicSearchTabs();
            yandexReleasePlaybackCaches();
            tlsPoolRelease();
            showScreen(0);
#endif
        } else if (page == Page::Home && (backButton || escapeKey)) {
            page = Page::Shade;
            showShade();
        } else {
            goBack();
        }
        return;
    }
    const bool topLevel = page == Page::Home || page == Page::History
        || page == Page::Notifications || page == Page::Settings;
    if (topLevel && keyboard.isKeyPressed(',')) {
        showScreen(screenIndex - 1);
        return;
    }
    if (topLevel && keyboard.isKeyPressed('/')) {
        showScreen(screenIndex + 1);
        return;
    }
    switch (page) {
    case Page::Home:
        if ((keys.enter || keyboard.isKeyPressed('.')) && !latestReply.isEmpty()) {
            replyBackScreen = 0;
            resetReplyScroll();
            replyReady = false;
            page = Page::Reply;
            showReply();
        } else if (keyboard.isKeyPressed('2') || keyboard.isKeyPressed('u')) {
            enterWirelessDisk();
        } else if (keyboard.isKeyPressed('1') || keyboard.isKeyPressed('m') || keyboard.isKeyPressed('d')) {
            enterMusicPlayer();
        } else if (keyboard.isKeyPressed('w')) {
            openWifi();
        } else if (keyboard.isKeyPressed('t')) {
            messageInput = "";
            textFollowUp = false;
            page = Page::TextInput;
            showTextInput();
        } else if (keyboard.isKeyPressed('p')) {
            page = Page::Phrases;
            showPhrases();
        } else if (keyboard.isKeyPressed('b')) {
            findBeep();
        } else if (keyboard.isKeyPressed(';')) {
            page = Page::Shade;
            showShade();
        }
        break;
    case Page::Music:
        handleMusicKeys();
        break;
    case Page::WirelessDisk:
        if (keyboard.isKeyPressed('u')) {
            goBack();
        }
        break;
    case Page::TextInput:
        editMessage();
        break;
    case Page::Phrases:
        if (keyboard.isKeyPressed(';') || keyboard.isKeyPressed('.')) {
            movePhraseSelection(keyboard.isKeyPressed(';') ? -1 : 1);
        } else if (keys.enter) {
            queueTextNote(QuickPhrases[phraseSelection]);
            homeNotice = "В очереди";
            showScreen(0);
        }
        break;
    case Page::History:
        if (keyboard.isKeyPressed(';') || keyboard.isKeyPressed('.')) {
            moveHistorySelection(keyboard.isKeyPressed(';') ? -1 : 1);
        } else if (keys.enter) {
            openHistoryNote();
        }
        break;
    case Page::Notifications:
        if (keyboard.isKeyPressed(';') || keyboard.isKeyPressed('.')) {
            moveNotificationSelection(keyboard.isKeyPressed(';') ? -1 : 1);
        } else if (keys.enter) {
            openNotification();
        }
        break;
    case Page::Settings:
        if (keyboard.isKeyPressed(';') || keyboard.isKeyPressed('.')) {
            const int direction = keyboard.isKeyPressed(';') ? -1 : 1;
            const int previous = settingsSelection;
            settingsSelection = (settingsSelection + direction + SettingsItems) % SettingsItems;
            drawSettingsRow(previous);
            drawSettingsRow(settingsSelection);
        } else if (keys.enter) {
            if (settingsSelection == 0) {
                openWifi();
            } else if (settingsSelection == 1) {
                themeSelection = themeIndex;
                page = Page::Themes;
                showThemes();
            } else if (settingsSelection == 2) {
                openMonitor();
            } else {
                page = Page::Help;
                showHelp();
            }
        }
        break;
    case Page::Monitor:
        if (keys.tab || keyboard.isKeyPressed(',') || keyboard.isKeyPressed('/')) {
            switchMonitorTab(keyboard.isKeyPressed(',') ? -1 : 1);
        }
        break;
    case Page::Themes:
        if (keyboard.isKeyPressed(';') || keyboard.isKeyPressed('.')) {
            const int direction = keyboard.isKeyPressed(';') ? -1 : 1;
            const int previous = themeSelection;
            themeSelection = (themeSelection + direction + ThemeCount) % ThemeCount;
            drawThemeRow(previous);
            drawThemeRow(themeSelection);
        } else if (keys.enter) {
            themeIndex = themeSelection;
            preferences.putUChar("theme", themeIndex);
            showThemes();
        } else {
            for (size_t i = 0; i < ThemeCount; ++i) {
                if (keyboard.isKeyPressed('1' + i)) {
                    themeIndex = i;
                    themeSelection = i;
                    preferences.putUChar("theme", themeIndex);
                    showThemes();
                    break;
                }
            }
        }
        break;
    case Page::Wifi:
        handleWifiKeys();
        break;
    case Page::NetworkName:
    case Page::Password:
        editWifi();
        break;
    case Page::Shade:
        if (keyboard.isKeyPressed(';') || keyboard.isKeyPressed('.')) {
            const int previous = shadeSelection;
            shadeSelection = (shadeSelection + (keyboard.isKeyPressed(';') ? -1 : 1) + ShadeItems) % ShadeItems;
            drawShadeRow(previous);
            drawShadeRow(shadeSelection);
        } else if (shadeSelection == 0 && (keyboard.isKeyPressed(',') || keyboard.isKeyPressed('/'))) {
            brightnessPct = std::max(10, std::min(100, brightnessPct + (keyboard.isKeyPressed(',') ? -10 : 10)));
            applyBrightness();
            preferences.putUChar("bright", brightnessPct);
            drawShadeRow(0);
        } else if (shadeSelection == 1 && (keyboard.isKeyPressed(',') || keyboard.isKeyPressed('/'))) {
            setVolumeLevel(volumeLevel + (keyboard.isKeyPressed(',') ? -1 : 1));
            drawShadeRow(1);
        } else if (shadeSelection == 4 && (keyboard.isKeyPressed(',') || keyboard.isKeyPressed('/'))) {
            themeIndex = (themeIndex + (keyboard.isKeyPressed(',') ? -1 : 1) + ThemeCount) % ThemeCount;
            preferences.putUChar("theme", themeIndex);
            redrawShade();
        } else if (keys.enter) {
            if (shadeSelection == 0) {
                brightnessPct = brightnessPct >= 100 ? 10 : std::min(100, brightnessPct + 20);
                applyBrightness();
                preferences.putUChar("bright", brightnessPct);
                drawShadeRow(0);
            } else if (shadeSelection == 1) {
                setVolumeLevel((volumeLevel + 1) % 11);
                drawShadeRow(1);
            } else if (shadeSelection == 2) {
                setWifiEnabled(!wifiEnabled());
                drawShadeRow(2);
            } else if (shadeSelection == 3) {
                silentMode = !silentMode;
                preferences.putUChar("silent", silentMode ? 1 : 0);
                drawShadeRow(3);
            } else if (shadeSelection == 4) {
                themeIndex = (themeIndex + 1) % ThemeCount;
                preferences.putUChar("theme", themeIndex);
                redrawShade();
            }
        }
        break;
    case Page::Help:
        if (keyboard.isKeyPressed(';') || keyboard.isKeyPressed('.')) {
            moveHelpSelection(keyboard.isKeyPressed(';') ? -1 : 1);
        }
        break;
    case Page::Voice:
        if (keys.enter && voicePlayingReply) {
            cancelReplyAudio();
            voicePlayingReply = false;
            voiceNotice = "Озвучка прервана";
            drawVoice();
        }
        break;
    case Page::Reply:
        if (keys.ctrl && (keyboard.isKeyPressed('+') || keyboard.isKeyPressed('_')
                         || keyboard.isKeyPressed('=') || keyboard.isKeyPressed('-'))) {
            zoomReply(keyboard.isKeyPressed('+') || keyboard.isKeyPressed('=') ? 1 : -1);
        } else if (keyboard.isKeyPressed(';') || keyboard.isKeyPressed('.')) {
            const int delta = keyboard.isKeyPressed(';') ? -1 : 1;
            moveReply(delta);
            drawReplyText();
        } else if (keyboard.isKeyPressed('v')) {
            replyingFromText = playReplyAudio(latestNoteId) || replyingFromText;
        } else if (keys.enter && replyingFromText) {
            cancelReplyAudio();
        } else if (keyboard.isKeyPressed('t')) {
            messageInput = "";
            textFollowUp = true;
            page = Page::TextInput;
            showTextInput();
        } else if (keyboard.isKeyPressed('r')) {
            goBack();
        }
        break;
    }
}

void updateWifiDisplay() {
    const bool scanComplete = getWifiScan(nearbyWifi);
    if (scanComplete) {
        scanningWifi = false;
    }
    if (static_cast<int32_t>(millis() - nextWifiDisplay) < 0 && !scanComplete) {
        return;
    }
    nextWifiDisplay = millis() + 500;
    const String connected = connectedWifiName();
    const bool changed = connected != currentWifi;
    currentWifi = connected;
    if (changed) {
        drawStatusBar();
    }
    bool attemptFinished = false;
    if (!pendingWifi.isEmpty() && (currentWifi == pendingWifi || millis() - wifiAttemptedAt > 22000)) {
        const bool ok = currentWifi == pendingWifi;
        wifiMessage = ok ? musicText("Connected", "Подключено") : musicText("Failed · Enter: password", "Ошибка · Enter — ввести пароль");
        failedWifi = ok ? "" : pendingWifi;
        pendingWifi = "";
        attemptFinished = true;
    }
    if (!failedWifi.isEmpty() && currentWifi == failedWifi) {
        failedWifi = "";
    }
    if (page == Page::Wifi && (changed || scanComplete || attemptFinished)) {
        showWifi();
    }
#if MUSIC_ONLY
    if (favoritesWaitingForWifi && !currentWifi.isEmpty() && page == Page::Music && musicView == MusicView::Library) {
        favoritesWaitingForWifi = false;
        beginMusicBrowse(0);
    } else if (changed && page == Page::Music && musicView == MusicView::CacheSettings) {
        showMusic();
    }
#endif
}

String newSessionId() {
    char buf[17];
    snprintf(buf, sizeof(buf), "%08lx%08lx",
             static_cast<unsigned long>(esp_random()), static_cast<unsigned long>(esp_random()));
    return String(buf);
}

void writeSessionFile(const String& notePath, const String& session) {
    const String sesPath = notePath.substring(0, notePath.length() - 4) + ".ses";
    File file = SD.open(sesPath, FILE_WRITE);
    if (file) {
        file.print(session);
        file.close();
    }
}

bool writeHeader(uint32_t sampleCount) {
    const uint32_t sampleBytes = sampleCount * sizeof(int16_t);
    WavHeader header;
    header.riffBytes = sampleBytes + sizeof(WavHeader) - 8;
    header.dataBytes = sampleBytes;
    return recording.seek(0)
        && recording.write(reinterpret_cast<const uint8_t*>(&header), sizeof(header)) == sizeof(header);
}

bool prepareMic() {
    if (!micReady) {
        auto config = M5Cardputer.Mic.config();
        config.sample_rate = SampleRate;
        M5Cardputer.Mic.config(config);
        micReady = M5Cardputer.Mic.begin();
        micStartedAt = millis();
    }
    return micReady;
}

bool micWarmingUp() {
    return M5.getBoard() == m5::board_t::board_M5CardputerADV
        && millis() - micStartedAt < CodecWarmupMs;
}

void stopMic() {
    recordMicRequested = false;
    if (micReady) {
        M5Cardputer.Mic.end();
        micReady = false;
    }
}

void recordingError(const char* message, const char* title, const char* detail) {
    if (page == Page::Voice) {
        voiceNotice = message;
        Serial.printf("Voice recording: %s\n", title);
        drawVoice();
    } else {
        screen(title, detail, true);
    }
}

void finishRecording(bool usable) {
    const bool voice = page == Page::Voice;
    stopMic();
    capturing = false;
    draining = false;
    warmingUp = false;
    if (voice) {
        if (usable && savedSamples >= MinVoiceSamples) {
            ImaAdpcmWavHeader header;
            header.sampleRate = SampleRate;
            header.bytesPerSecond = SampleRate * ImaAdpcmBlockBytes / ImaAdpcmBlockSamples;
            header.sampleCount = savedSamples;
            header.dataBytes = savedSamples / ImaAdpcmBlockSamples * ImaAdpcmBlockBytes;
            header.riffBytes = header.dataBytes + sizeof(header) - 8;
            memcpy(voiceRecording.get(), &header, sizeof(header));
            const size_t size = sizeof(header) + header.dataBytes;
            if (VoiceRecordingBytes - size >= 4096) {
                std::unique_ptr<uint8_t[]> compact(new (std::nothrow) uint8_t[size]);
                if (compact) {
                    memcpy(compact.get(), voiceRecording.get(), size);
                    voiceRecording.swap(compact);
                }
            }
            voicePlayingReply = requestLiveVoice(std::move(voiceRecording), size);
            voiceNotice = voicePlayingReply ? "" : "Аудио занято";
        } else {
            voiceNotice = usable ? "Слишком короткая запись" : "Не удалось записать";
        }
        voiceRecording.reset();
        if (!voicePlayingReply) {
            prepareMic();
        }
        drawStatusBar();
        drawVoice();
        return;
    }
    const bool longEnough = savedSamples >= MinRecordSamples;
    const bool written = usable && longEnough && writeHeader(savedSamples);
    recording.close();
    bool savedOk = false;
    if (written && !SD.exists(savedPath) && SD.rename(temporaryPath, savedPath)) {
        savedOk = true;
        writeSessionFile(savedPath, currentSessionId);
        Serial.printf("Saved to microSD | %s\n", savedPath);
    } else if (usable && !longEnough) {
        SD.remove(temporaryPath);
        homeNotice = "Меньше 1,5 с";
    } else {
        SD.remove(temporaryPath);
        homeNotice = "Ошибка записи microSD";
    }
    unmountCard();
    releaseCard();
    drawStatusBar();
    if (savedOk) {
        homeQueueDirty = true;
        const String noteId = String(savedPath).substring(strlen(Recordings) + 1,
                                                         strlen(savedPath) - 4);
        if (resumeMusicAfterRecording) {
            musicResumeNoteId = noteId;
        }
        latestReply = "";
        latestTranscript = "";
        resetReplyScroll();
        convStage = 0;
        awaitingReply = true;
        replyReady = false;
        page = Page::Reply;
        showReply();
        wakeNetwork();
    } else {
        showHome();
    }
}

bool startRecording() {
    const bool voice = page == Page::Voice;
    if (voice) {
        if (WiFi.status() != WL_CONNECTED || !bridgePaired()) {
            voiceNotice = "Нет связи с Гермесом";
        } else if (silentMode || volumeLevel == 0) {
            voiceNotice = "Включи звук";
        } else if (!prepareMic()) {
            voiceNotice = "Микрофон недоступен";
        } else {
            voiceRecording.reset(new (std::nothrow) uint8_t[VoiceRecordingBytes]);
            if (voiceRecording) {
                savedSamples = 0;
                voiceAdpcmStep = 0;
                voiceMicLevel = 0;
                voiceNotice = "";
                warmingUp = micWarmingUp();
                capturing = true;
                drawStatusBar();
            } else {
                voiceNotice = "Мало памяти для записи";
            }
        }
        drawVoice();
        return true;
    }
    if (!takeCard()) {
        recordingError("microSD занята · подержи пробел", "microSD занята", "Отпусти SPACE и попробуй ещё раз");
        return true;
    }
    if (!mountCard()) {
        releaseCard();
        recordingError("Вставь microSD", "Вставь microSD", "Затем снова зажми SPACE");
        return true;
    }
    if (!SD.exists(Recordings) && !SD.mkdir(Recordings)) {
        unmountCard();
        releaseCard();
        recordingError("Ошибка microSD", "Ошибка записи microSD", "Проверь карту памяти");
        return true;
    }

    if (!(page == Page::Reply && !currentSessionId.isEmpty())) {
        currentSessionId = newSessionId();
    }
    uint32_t sequence = preferences.getUInt("sequence", 0) + 1;
    preferences.putUInt("sequence", sequence);
    do {
        const auto id = static_cast<unsigned long>(esp_random());
        snprintf(temporaryPath, sizeof(temporaryPath), "%s/%08lx%08lx.part", Recordings,
                 static_cast<unsigned long>(sequence), id);
        snprintf(savedPath, sizeof(savedPath), "%s/%08lx%08lx.wav", Recordings,
                 static_cast<unsigned long>(sequence), id);
    } while (SD.exists(temporaryPath) || SD.exists(savedPath));

    recording = SD.open(temporaryPath, FILE_WRITE);
    savedSamples = 0;
    if (!recording || !writeHeader(0)) {
        recording.close();
        SD.remove(temporaryPath);
        unmountCard();
        releaseCard();
        recordingError("Ошибка microSD", "Ошибка записи microSD", "Проверь карту памяти");
        return true;
    }
    if (!prepareMic()) {
        recording.close();
        SD.remove(temporaryPath);
        unmountCard();
        releaseCard();
        recordingError("Микрофон недоступен", "Ошибка микрофона", "Снова зажми SPACE");
        return true;
    }

    capturing = true;
    homeNotice = "";
    std::fill_n(meter, MeterBars, 0);
    warmingUp = micWarmingUp();
    return true;
}

void captureBlock(bool keyDown) {
    const bool voice = page == Page::Voice;
    const size_t blockSamples = voice ? ImaAdpcmBlockSamples : BlockSamples;
    if (warmingUp) {
        if (!keyDown) {
            finishRecording(true);
            return;
        }
        if (micWarmingUp()) {
            return;
        }
        warmingUp = false;
        if (page == Page::Voice) {
            drawVoice();
        }
    }
    if (draining) {
        if (M5Cardputer.Mic.isRecording()) {
            if (millis() - lastCaptureAt > 1000) {
                finishRecording(false);
            }
            return;
        }
        if (voice) {
            const size_t offset = sizeof(ImaAdpcmWavHeader)
                + savedSamples / ImaAdpcmBlockSamples * ImaAdpcmBlockBytes;
            encodeImaAdpcmBlock(samples, voiceRecording.get() + offset, voiceAdpcmStep);
        } else if (recording.write(reinterpret_cast<const uint8_t*>(samples), blockSamples * sizeof(int16_t))
                   != blockSamples * sizeof(int16_t)) {
            finishRecording(false);
            return;
        }
        savedSamples += blockSamples;
        draining = false;
        updateMeter();
    }

    if (!keyDown || savedSamples + blockSamples > (voice ? MaxVoiceSamples : MaxSamples)) {
        finishRecording(true);
    } else if (M5Cardputer.Mic.record(samples, blockSamples, SampleRate)) {
        lastCaptureAt = millis();
        draining = true;
        if (savedSamples == 0 && page != Page::Voice) {
            screen("Запись", "Отпусти SPACE для сохранения", true);
        }
    } else {
        finishRecording(false);
    }
}

void reportStatus() {
    Serial.printf("Boot reset reason: %d\n", int(esp_reset_reason()));
    Serial.printf("RAM: %u bytes free, %u largest block, %u minimum free; PSRAM: %u bytes\n",
                  ESP.getFreeHeap(), ESP.getMaxAllocHeap(), ESP.getMinFreeHeap(), ESP.getPsramSize());
    const esp_partition_t* app = esp_ota_get_running_partition();
    Serial.printf("Flash: %u bytes chip; %u bytes Hermes image; %lu bytes app partition\n",
                  ESP.getFlashChipSize(), ESP.getSketchSize(),
                  static_cast<unsigned long>(app ? app->size : 0));
    Serial.printf("Display: %s, %lu frame updates; volume %u/10\n",
                  frameBuffer ? "4-bit framebuffer" : "direct",
                  static_cast<unsigned long>(framesPresented), volumeLevel);
    Serial.printf("WiFi: %d dBm, channel %d, tx %d\n", WiFi.RSSI(), WiFi.channel(), WiFi.getTxPower());
    Serial.printf("Audio: state %u busy %d silent %d elapsed %lu/%lu notice %s error %s\n",
                  static_cast<unsigned>(replyAudioState()), audioBusy() ? 1 : 0, silentMode ? 1 : 0,
                  static_cast<unsigned long>(musicElapsedMs()), static_cast<unsigned long>(musicDurationMs()),
                  musicNotice, musicError);
    printLiveVoicePlaybackStatus();
    Serial.printf("Cardputer AUX: %s\n",
                  M5.getBoard() == m5::board_t::board_M5CardputerADV ? "3.5mm" : "unavailable");
    if (!takeCard()) {
        Serial.println("Hermes recorder: microSD busy");
        return;
    }
    if (!mountCard()) {
        releaseCard();
        Serial.println("Hermes recorder: microSD unavailable");
        return;
    }
    unsigned recordings = 0;
    File directory = SD.open(Recordings);
    if (directory && directory.isDirectory()) {
        for (File entry = directory.openNextFile(); entry; entry = directory.openNextFile()) {
            if (!entry.isDirectory() && String(entry.name()).endsWith(".wav")) {
                ++recordings;
            }
            entry.close();
        }
    }
    directory.close();
    unmountCard();
    releaseCard();
    Serial.printf("Hermes recorder: microSD ready, WAV files: %u, screen: %dx%d\n",
                  recordings, M5Cardputer.Display.width(), M5Cardputer.Display.height());
}

void walkCard(const char* path, int depth) {
    File directory = SD.open(path);
    if (!directory || !directory.isDirectory()) {
        return;
    }
    for (File entry = directory.openNextFile(); entry; entry = directory.openNextFile()) {
        String full(path);
        if (!full.endsWith("/")) {
            full += "/";
        }
        full += entry.name();
        if (entry.isDirectory()) {
            Serial.printf("DIR   %s/\n", full.c_str());
            if (depth < 4) {
                walkCard(full.c_str(), depth + 1);
            }
        } else {
            Serial.printf("FILE  %10lu  %s\n", static_cast<unsigned long>(entry.size()), full.c_str());
        }
        entry.close();
    }
    directory.close();
}

void listCard() {
    if (!takeCard()) {
        Serial.println("DIR: card busy");
        return;
    }
    if (!mountCard()) {
        releaseCard();
        Serial.println("DIR: no card");
        return;
    }
    walkCard("/", 0);
    Serial.printf("CARD  total=%llu used=%llu\n",
                  static_cast<unsigned long long>(SD.totalBytes()),
                  static_cast<unsigned long long>(SD.usedBytes()));
    unmountCard();
    releaseCard();
}

bool removeCardPath(const String& path) {
    File entry = SD.open(path);
    if (!entry) {
        return false;
    }
    const bool directory = entry.isDirectory();
    entry.close();
    if (!directory) {
        return SD.remove(path);
    }
    std::vector<String> children;
    File dir = SD.open(path);
    for (File child = dir.openNextFile(); child; child = dir.openNextFile()) {
        String full(path);
        if (!full.endsWith("/")) {
            full += "/";
        }
        full += child.name();
        children.push_back(full);
        child.close();
    }
    dir.close();
    for (const String& child : children) {
        if (!removeCardPath(child)) {
            return false;
        }
    }
    return SD.rmdir(path);
}

void dumpFlash(uint32_t addr, uint32_t size, const String& path) {
    if (!takeCard()) {
        Serial.println("Dump: card busy");
        return;
    }
    if (!mountCard()) {
        releaseCard();
        Serial.println("Dump: no card");
        return;
    }
    File file = SD.open(path, FILE_WRITE);
    if (!file) {
        unmountCard();
        releaseCard();
        Serial.println("Dump: open failed");
        return;
    }
    static uint8_t buffer[4096];
    uint32_t done = 0;
    bool ok = true;
    while (done < size) {
        const uint32_t chunk = std::min<uint32_t>(sizeof(buffer), size - done);
        if (spi_flash_read(addr + done, buffer, chunk) != ESP_OK) {
            ok = false;
            break;
        }
        if (file.write(buffer, chunk) != chunk) {
            ok = false;
            break;
        }
        done += chunk;
    }
    file.close();
    unmountCard();
    releaseCard();
    Serial.println(ok ? "Dumped" : "Dump failed");
}

void cleanJunk() {
    if (!takeCard()) {
        Serial.println("CLEAN: card busy");
        return;
    }
    unsigned removed = 0;
    if (mountCard()) {
        std::vector<String> targets;
        File directory = SD.open(Recordings);
        if (directory && directory.isDirectory()) {
            for (File entry = directory.openNextFile(); entry; entry = directory.openNextFile()) {
                const String name = entry.name();
                if (!entry.isDirectory()) {
                    const bool part = name.endsWith(".part");
                    const bool tinyWav = name.endsWith(".wav") && !name.endsWith(VoiceWavSuffix)
                        && entry.size() < 5000;
                    if (part || tinyWav) {
                        targets.push_back(String(Recordings) + "/" + name);
                        if (tinyWav) {
                            const String id = name.substring(0, name.length() - 4);
                            targets.push_back(String(Recordings) + "/" + id + ".txt");
                            targets.push_back(String(Recordings) + "/" + id + ".msg");
                        }
                    }
                }
                entry.close();
            }
        }
        directory.close();
        for (const String& path : targets) {
            if (SD.exists(path) && SD.remove(path)) {
                ++removed;
            }
        }
        unmountCard();
    }
    releaseCard();
    Serial.printf("CLEAN: removed %u junk files\n", removed);
}

void checkSerial() {
    while (Serial.available()) {
        const char ch = Serial.read();
        if (serialLine.isEmpty() && ch == '?') {
            reportStatus();
        } else if (ch == '\n') {
            serialLine.trim();
            if (serialLine.startsWith("TOKEN ")) {
                Serial.println(saveBridgeToken(serialLine.substring(6)) ? "Token stored" : "Token invalid");
            } else if (serialLine.startsWith("YANDEX ")) {
                const bool saved = saveYandexToken(serialLine.substring(7));
                Serial.println(saved ? "Yandex token stored" : "Yandex token invalid");
                if (saved) {
                    forgetLastMusicTrack();
                }
                if (saved && page == Page::Music && musicView == MusicView::TokenInput) {
                    yandexTokenInput = "";
                    musicError = "";
                    musicView = MusicView::Player;
                    showMusic();
                }
            } else if (serialLine == "DIR") {
                listCard();
            } else if (serialLine.startsWith("DEL ")) {
                const String path = serialLine.substring(4);
                if (path.startsWith("/hermes")) {
                    Serial.println("Recordings are protected");
                } else if (!takeCard()) {
                    Serial.println("Delete failed");
                } else {
                    bool removed = false;
                    if (mountCard()) {
                        removed = removeCardPath(path);
                        unmountCard();
                    }
                    releaseCard();
                    Serial.println(removed ? "Deleted" : "Delete failed");
                }
            } else if (serialLine == "LAUNCHER") {
#if MUSIC_ONLY
                exitToLauncher();
#else
                Serial.println("Rebooting to launcher");
                rebootToLauncher();
#endif
            } else if (serialLine == "BOOTREC") {
                const esp_partition_t* rec = esp_partition_find_first(
                    ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_OTA_0, "hermes");
                Serial.println(rec ? esp_err_to_name(esp_ota_set_boot_partition(rec)) : "hermes not found");
            } else if (serialLine == "CLEAN") {
                cleanJunk();
            } else if (serialLine == "CFG") {
                if (takeCard()) {
                    if (mountCard()) {
                        File f = SD.open("/config.conf", FILE_READ);
                        if (f) {
                            Serial.println(f.readString());
                            f.close();
                        } else {
                            Serial.println("no config.conf");
                        }
                        unmountCard();
                    }
                    releaseCard();
                }
            } else if (serialLine.startsWith("DUMP ")) {
                const int a = serialLine.indexOf(' ', 5);
                const int b = serialLine.indexOf(' ', a + 1);
                if (a > 0 && b > a) {
                    const uint32_t addr = strtoul(serialLine.substring(5, a).c_str(), nullptr, 16);
                    const uint32_t size = strtoul(serialLine.substring(a + 1, b).c_str(), nullptr, 16);
                    dumpFlash(addr, size, serialLine.substring(b + 1));
                }
            } else if (serialLine == "MB") {
                openMusicPlayer();
                musicView = MusicView::Library;
                beginMusicBrowse(0);
            } else if (serialLine == "MC") {
                openMusicPlayer();
                openOfflineMusic();
            } else if (serialLine == "MP") {
                openMusicPlayer();
                startMusic(0);
            } else if (serialLine == "MOPEN") {
                enterMusicPlayer();
            } else if (serialLine == "M2") {
                openMusicPlayer();
                musicView = MusicView::Library;
                beginMusicBrowse(12);
            } else if (serialLine == "M3") {
                openMusicPlayer();
                musicView = MusicView::Library;
                beginMusicBrowse(24);
            } else if (serialLine == "MX") {
                yandexDropLikesPageCache();
                Serial.printf("Music page cache dropped, heap %u max %u\n", ESP.getFreeHeap(), ESP.getMaxAllocHeap());
            } else if (serialLine == "MN") {
                openMusicPlayer();
                changeTrack(1);
            } else if (serialLine == "MPREV") {
                openMusicPlayer();
                changeTrack(-1);
            } else if (serialLine == "MSTOP") {
                queuedTrack = -1;
                if (musicRequested) {
                    musicRequested = false;
                    cancelReplyAudio();
                    musicNotice = "";
                    showMusic();
                }
            } else if (serialLine == "MR") {
                toggleMusicReaction(false);
            } else if (serialLine == "MW") {
                openMusicPlayer();
                if (!waveMode) {
                    toggleMyWave();
                } else {
                    waveNeedsStart = true;
                    startMusic(0, 0, String(), false, WaveAction::Start);
                }
            } else if (serialLine.startsWith("MT ")) {
                const int index = serialLine.substring(3).toInt();
                openMusicPlayer();
                waveMode = false;
                offlineMode = false;
                startMusic(index);
            } else if (serialLine == "LOG") {
                diagLogDump();
            } else if (serialLine == "LOGS") {
                diagLogStatus();
            } else if (serialLine == "LOGC") {
                diagLogClear();
            } else if (serialLine == "MS") {
                openMusicPlayer();
                musicView = MusicView::CacheSettings;
                showMusic();
            } else if (serialLine == "ME") {
                openMusicPlayer();
                musicView = MusicView::Equalizer;
                showMusic();
            } else if (serialLine.startsWith("MG ")) {
                const int space = serialLine.indexOf(' ', 3);
                if (space > 3) {
                    const int band = serialLine.substring(3, space).toInt();
                    const int gain = serialLine.substring(space + 1).toInt();
                    if (band >= 0 && band < 6) {
                        musicEq[band] = std::max(-12, std::min(12, gain));
                        setMusicEqualizer(musicEq, 6);
                        preferences.putBytes("musicEq", musicEq, sizeof(musicEq));
                        Serial.printf("EQ band %d = %d dB\n", band, musicEq[band]);
                    }
                }
            }
            serialLine = "";
        } else if (serialLine.length() < (serialLine.startsWith("YANDEX ") ? 392 : 80)) {
            serialLine += ch;
        }
    }
}

void handleConnectionEvents() {
    static NetworkEvent event;
    if (capturing || !getNetworkEvent(event)) {
        return;
    }
    connection = event.state;
    drawStatusBar();
    if (connection == ConnectionState::VoiceReady || connection == ConnectionState::VoiceError) {
        homeQueueDirty = true;
        if (resumeMusicAfterRecording && musicResumeNoteId == event.id) {
            musicResumeNoteId = "";
        }
    } else if (connection == ConnectionState::Reply || connection == ConnectionState::ReplyError) {
        homeQueueDirty = true;
        if (resumeMusicAfterRecording && musicResumeNoteId == event.id) {
            musicResumeNoteId = "";
        }
        if (page == Page::Voice) {
            return;
        }
        String transcript;
        String reply;
        String session;
        if (loadNoteFields(event.id, transcript, reply, session)) {
            latestTranscript = transcript;
            latestReply = reply;
            currentSessionId = session;
        } else {
            latestReply = event.text;
            latestTranscript = event.transcript;
            currentSessionId = event.session;
        }
        latestNoteId = event.id;
        resetReplyScroll();
        convStage = 2;
        awaitingReply = false;
        replyReady = true;
        homeNotice = "";
        if (page == Page::Reply) {
            drawReplyText();
        } else if (page == Page::Home) {
            showHome();
        }
    } else if (connection == ConnectionState::Transcript) {
        latestTranscript = event.transcript;
        convStage = 1;
        if (page == Page::Reply && awaitingReply) {
            drawReplyText();
        }
    } else if (connection == ConnectionState::Waiting || connection == ConnectionState::Sending) {
        if (page == Page::Reply && awaitingReply) {
            drawReplyText();
        }
    } else if (page == Page::Home) {
        drawHomeNotice();
    }
}

}  // namespace

void setup() {
    Serial.begin(115200);
    tlsPoolInstall();
    trackTaskStack(getArduinoLoopTaskStackSize());
    diagLogInit();
    auto config = M5.config();
    config.internal_spk = true;
    M5Cardputer.begin(config, true);
    auto& display = M5Cardputer.Display;
    display.setRotation(DisplayRotation);
    static LGFX_Sprite frame(&display);
    frame.setColorDepth(4);
    if (frame.createSprite(display.width(), display.height()) && frame.getPalette()) {
        frameBuffer = &frame;
    } else {
        frame.deleteSprite();
    }
    drawTarget = frameBuffer ? static_cast<LovyanGFX*>(frameBuffer) : &display;
    SPI.begin(SdClock, SdMiso, SdMosi, 12);
    if (preferences.begin("hermes-rec", false)) {
        themeIndex = preferences.getUChar("theme", 0) % ThemeCount;
        brightnessPct = std::max(10, std::min(100, static_cast<int>(preferences.getUChar("bright", 80))));
        volumeLevel = std::min(10, static_cast<int>(preferences.getUChar("volume", 8)));
        musicQuality = std::min<uint8_t>(2, preferences.getUChar("musicQuality", 0));
#if MUSIC_ONLY
        musicRussian = preferences.getBool("musicRussian", false);
        russianMusicSearch = musicRussian;
#endif
        lastMusicId = preferences.getString("musicLastId");
        musicBassLevel = std::min<uint8_t>(3, preferences.getUChar("musicBass", 0));
        setMusicBass(musicBassLevel);
        if (preferences.isKey("musicEq")
            && preferences.getBytes("musicEq", musicEq, sizeof(musicEq)) == sizeof(musicEq)) {
            setMusicEqualizer(musicEq, 6);
        }
        musicCacheUnits = preferences.getUChar("cacheSize", DefaultCacheUnits);
        if (std::find(std::begin(CacheChoices), std::end(CacheChoices), musicCacheUnits) == std::end(CacheChoices)) {
            musicCacheUnits = DefaultCacheUnits;
        }
        silentMode = preferences.getUChar("silent", 0) != 0;
        const int oldPercent = preferences.getUShort("chatScale", preferences.getUChar("chatZoom", 4) * 25);
        const int oldPixels = oldPercent < 100 ? 10 : (oldPercent * 12 + 50) / 100;
        const int savedPixels = preferences.getUChar("chatFontPx", oldPixels);
        for (int i = 0; i < ReplyFontCount; ++i) {
            if (abs(ReplyFonts[i].pixels - savedPixels) < abs(ReplyFonts[replyFont].pixels - savedPixels)) {
                replyFont = i;
            }
        }
        const uint32_t savedEpoch = preferences.getUInt("epoch", 0);
        if (time(nullptr) < 1700000000 && savedEpoch >= 1700000000) {
            timeval tv{};
            tv.tv_sec = static_cast<time_t>(savedEpoch);
            settimeofday(&tv, nullptr);
        }
    }
    applyBrightness();
    applyVolume();
    batteryLevel = M5.Power.getBatteryLevel();
    beginNetwork();
    setMusicCacheSize(musicCacheUnits);
    beginAudio();
#if MUSIC_ONLY
    openFavoriteTracks();
#else
    loadSavedReply();
    loadEvents();
    refreshHomeStats();
    historyLoaded = loadHistory();
    historyDirty = !historyLoaded;
    showHome();
#endif
    presentFrame();
}

void loop() {
    M5Cardputer.update();
    const bool keyDown = M5Cardputer.Keyboard.isKeyPressed(' ');
    if (keyDown && !keyWasDown) {
        spaceDownAt = millis();
        spaceHoldStarted = false;
    }
    const bool backButton = M5Cardputer.BtnA.wasPressed();
    const bool levelShortcut = handleLevelShortcuts();
    const auto& modifiers = M5Cardputer.Keyboard.keysState();
    const bool adjustingLevel = levelOverlay != LevelOverlay::None || modifiers.ctrl || modifiers.opt;
    const bool escapeDown = M5Cardputer.Keyboard.isKeyPressed('`');
    bool keyChanged = !capturing && M5Cardputer.Keyboard.isChange();
#if MUSIC_ONLY
    static bool escapeWasDown = false;
    const bool escapePressed = escapeDown && !escapeWasDown;
    escapeWasDown = escapeDown;
    keyChanged = keyChanged || escapePressed;
#else
    const bool escapePressed = escapeDown;
#endif
    if (!capturing && (backButton || (keyChanged && !levelShortcut))) {
        handleUiKeys(backButton, escapePressed);
    }
    updateMusicSeekKeys();
    const bool editingSpace = page == Page::TextInput || page == Page::NetworkName || page == Page::Password
        || page == Page::Music || page == Page::WirelessDisk;
    const bool voice = page == Page::Voice;
    const bool holdingToRecord = keyDown && !capturing && !editingSpace && !spaceHoldStarted;
    const bool playbackBusy = holdingToRecord && audioBusy();
    const uint32_t heldMs = millis() - spaceDownAt;
    if (recordMicRequested && (!holdingToRecord || voice)) {
        stopMic();
    }
    if (holdingToRecord && !voice && !playbackBusy && !recordMicRequested) {
        // Start the codec while the hold gesture is being confirmed.
        recordMicRequested = true;
        prepareMic();
    }
    const int progress = holdingToRecord && page == Page::Home
        ? std::min(heldMs, RecordHoldMs) * RecordProgressSteps / RecordHoldMs : 0;
    if (progress != recordHoldProgress) {
        recordHoldProgress = progress;
        if (page == Page::Home && homeWidgetsVisible && !capturing) {
            drawRecordWidget();
        }
    }
    if (voice) {
        if (levelShortcut) {
            voiceVolumeDirection = 0;
        } else {
            updateVoiceVolume();
        }
        if (voiceVolume != volumeLevel) {
            drawVoice();
            presentFrame();
        }
    }
    if (holdingToRecord && heldMs >= (voice ? VoiceHoldMs : RecordHoldMs)) {
        doubleTapDeadline = 0;
        spaceTapCount = 0;
        if (musicRequested && playbackBusy) {
            if (!replyAudioCancelled()) {
                resumeMusicAfterRecording = !musicPaused;
                musicResumeNoteId = "";
                pauseMusic(true);
            }
        } else if (playbackBusy) {
            spaceHoldStarted = true;
            if (page == Page::Home && homeWidgetsVisible) {
                recordHoldProgress = 0;
                drawRecordWidget();
            }
        } else if (!voice && !micReady) {
            spaceHoldStarted = true;
            stopMic();
            recordingError("Микрофон недоступен", "Ошибка микрофона", "Снова зажми SPACE");
        } else if (voice ? millis() - lastVoiceDraw >= 35 : !micWarmingUp()) {
            spaceHoldStarted = startRecording();
            if (recordMicRequested) {
                recordMicRequested = false;
                if (!capturing) {
                    stopMic();
                }
            }
        }
        if (spaceHoldStarted) {
            recordHoldProgress = 0;
        }
    }
    if (capturing) {
        captureBlock(keyDown);
    } else {
        updateReplyAudio();
        updateMusic();
        if (page == Page::WirelessDisk && shownDiskState != wirelessDiskState()) {
            if (wirelessDiskState() == DiskState::Closed) {
                showScreen(0);
            } else {
                showWirelessDisk();
            }
        }
        if (page == Page::Monitor && !adjustingLevel) {
            updateMonitorScroll();
            updateMonitor();
        } else if (page == Page::Monitor) {
            monitorScrollDirection = 0;
        } else if (monitorRunning) {
            endCpuMonitor();
            monitorRunning = false;
        }
        checkSerial();
        {
            static uint32_t lastDiagLog = 0;
            if (millis() - lastDiagLog >= 15000) {
                lastDiagLog = millis();
                diagLogSnapshot("HB");
            }
        }
        if (!adjustingLevel && volumeDirty && millis() - volumeChangedAt >= 450 && !audioBusy()) {
            volumeDirty = preferences.putUChar("volume", volumeLevel) != sizeof(volumeLevel);
            volumeChangedAt = millis();
        }
        if (!adjustingLevel && brightnessDirty && millis() - brightnessChangedAt >= 450 && !audioBusy()) {
            brightnessDirty = preferences.putUChar("bright", brightnessPct) != sizeof(brightnessPct);
            brightnessChangedAt = millis();
        }
        if (!adjustingLevel && takeEventsUpdated()) {
            loadEvents();
            drawStatusBar();
            if (page == Page::Notifications) {
                showNotifications();
            }
        }
        if (!adjustingLevel && millis() - lastBatteryCheck >= 5000) {
            lastBatteryCheck = millis();
            const int level = M5.Power.getBatteryLevel();
            const bool batteryChanged = level != batteryLevel;
            if (batteryChanged) {
                batteryLevel = level;
            }
            const time_t now = time(nullptr);
            const int minute = now >= 1700000000 ? static_cast<int>(now / 60) : -1;
            if (minute != lastClockMinute || batteryChanged) {
                lastClockMinute = minute;
                drawStatusBar();
            }
            if (now >= 1700000000) {
                const int hour = static_cast<int>(now / 3600);
                if (hour != lastSavedHour) {
                    lastSavedHour = hour;
                    preferences.putUInt("epoch", static_cast<uint32_t>(now));
                }
            }
        }
#if !MUSIC_ONLY
        const uint32_t statsElapsed = millis() - lastHomeStatsCheck;
        const bool periodic = statsElapsed >= 10000;
        const bool queueDue = page == Page::Home && homeWidgetsVisible && homeQueueDirty && statsElapsed >= 250;
        if (!holdingToRecord && !adjustingLevel && page != Page::WirelessDisk && page != Page::Monitor
            && !audioBusy() && (periodic || queueDue)) {
            lastHomeStatsCheck = millis();
            const unsigned previousPending = homeStatsCache.pending;
            if (refreshHomeStats() && page == Page::Home && homeWidgetsVisible
                && previousPending != homeStatsCache.pending) {
                drawQueueWidget();
            }
            if (periodic && loadHistory()) {
                historyLoaded = true;
                historyDirty = false;
            }
        }
#endif
    }
    if (page == Page::Voice && millis() - lastVoiceDraw >= 35) {
        drawVoice();
    }
    if (!keyDown && keyWasDown && page == Page::Home && !capturing && !spaceHoldStarted) {
        if (lastSpaceTap != 0 && spaceDownAt - lastSpaceTap < 450) {
            spaceTapCount++;
        } else {
            spaceTapCount = 1;
        }
        lastSpaceTap = millis();
        if (spaceTapCount >= 3) {
            spaceTapCount = 0;
            doubleTapDeadline = 0;
            enterVoiceMode();
        } else if (spaceTapCount == 2) {
            doubleTapDeadline = millis() + 450;
        }
    }
    if (!keyDown && doubleTapDeadline != 0 && static_cast<int32_t>(millis() - doubleTapDeadline) >= 0) {
        doubleTapDeadline = 0;
        spaceTapCount = 0;
        if (page == Page::Home && !capturing) {
            messageInput = "";
            textFollowUp = false;
            page = Page::TextInput;
            showTextInput();
        }
    }
    handleConnectionEvents();
    if (resumeMusicAfterRecording && musicResumeNoteId.isEmpty() && !keyDown && !capturing
        && !audioBusy() && !musicRequested) {
        startMusic(musicCursor, musicResumeMs, currentTrack.id);
        drawStatusBar();
    }
    updateWifiDisplay();
    presentFrame();
    keyWasDown = keyDown;
    likeKeyWasDown = M5Cardputer.Keyboard.isKeyPressed('r') || M5Cardputer.Keyboard.isKeyPressed('R');
    dislikeKeyWasDown = M5Cardputer.Keyboard.isKeyPressed('d') || M5Cardputer.Keyboard.isKeyPressed('D');
    waveKeyWasDown = M5Cardputer.Keyboard.isKeyPressed(MusicWaveKey);
    delay(1);
}

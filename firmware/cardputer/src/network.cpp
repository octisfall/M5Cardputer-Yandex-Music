#include "network.h"
#include "music_browse.h"
#include "music_download.h"
#include "system_monitor.h"
#include "tls_roots.h"
#include "voice_audio.h"

#include <ArduinoJson.h>
#include <algorithm>
#include <atomic>
#include <cstring>
#include <HTTPClient.h>
#include <Preferences.h>
#include <SD.h>
#include <SPI.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <time.h>
#include <vector>

namespace {

constexpr uint32_t SyncStackBytes = 24576;

constexpr char BridgeUrl[] = "https://example.invalid/cardputer/v1/notes/";
constexpr char BridgeTextUrl[] = "https://example.invalid/cardputer/v1/text/";
constexpr char BridgeEventsUrl[] = "https://example.invalid/cardputer/v1/events";
constexpr char QueuePath[] = "/hermes";
constexpr int SdSelect = 12;
SemaphoreHandle_t cardLock;
SemaphoreHandle_t bridgeIoLock;
unsigned cardMountUsers = 0;
QueueHandle_t events;
QueueHandle_t replies;
QueueHandle_t scans;
QueueHandle_t requestedNetwork;
TaskHandle_t networkTask;
QueueHandle_t musicDownloads;
std::atomic<bool> scanRequested{false};
std::atomic<bool> eventsUpdated{false};
std::atomic<bool> wifiEnabledFlag{true};
std::atomic<bool> diskRadioRequested{false};
std::atomic<bool> diskRadioQuiet{false};
std::atomic<bool> noteQueueChanged{true};
std::atomic<bool> bridgeTokenChanged{true};
ConnectionState currentState = ConnectionState::Offline;
bool announced = false;

void notifyNetwork() {
    if (networkTask) {
        xTaskNotifyGive(networkTask);
    }
}

struct WifiCredentials {
    char name[33];
    char password[65];
};

void announce(ConnectionState state, const String& text = "", const String& transcript = "", const String& id = "", const String& session = "") {
    const bool hasReply = state == ConnectionState::Reply || state == ConnectionState::ReplyError
        || state == ConnectionState::VoiceReady || state == ConnectionState::VoiceError;
    if (announced && state == currentState && !hasReply) {
        return;
    }
    currentState = state;
    announced = true;
    NetworkEvent event{};
    event.state = state;
    text.toCharArray(event.text, sizeof(event.text));
    transcript.toCharArray(event.transcript, sizeof(event.transcript));
    id.toCharArray(event.id, sizeof(event.id));
    session.toCharArray(event.session, sizeof(event.session));
    xQueueOverwrite(hasReply ? replies : events, &event);
}

String setting(const char* key) {
    Preferences prefs;
    if (!prefs.begin("hermes-net", true)) {
        return "";
    }
    return prefs.getString(key);
}

void readNetworks(Preferences& prefs, JsonDocument& networks) {
    const String saved = prefs.getString("networks", "");
    if (!saved.isEmpty() && !deserializeJson(networks, saved) && networks.is<JsonArray>()) {
        return;
    }
    auto list = networks.to<JsonArray>();
    for (unsigned slot = 1; slot <= 2; ++slot) {
        const String name = prefs.getString(slot == 1 ? "ssid1" : "ssid2", "");
        if (!name.isEmpty() && (list.size() == 0 || name != (list[0]["name"] | ""))) {
            auto entry = list.add<JsonObject>();
            entry["name"] = name;
            entry["password"] = prefs.getString(slot == 1 ? "pass1" : "pass2", "");
        }
    }
}

bool writeNetworks(Preferences& prefs, const JsonDocument& networks) {
    String serialized;
    serializeJson(networks, serialized);
    return prefs.putString("networks", serialized) == serialized.length();
}

bool connectWifi(const char* name, const char* password) {
    WiFi.disconnect();
    WiFi.begin(name, password);
    const uint32_t started = millis();
    while (!diskRadioRequested.load() && millis() - started < 7500) {
        if (WiFi.status() == WL_CONNECTED && WiFi.SSID() == name) {
            return true;
        }
        delay(120);
    }
    return false;
}

WifiScan visibleNetworks(int count) {
    WifiScan result{};
    for (int i = 0; i < count; ++i) {
        const String name = WiFi.SSID(i);
        if (name.isEmpty()) {
            continue;
        }
        const int32_t signal = WiFi.RSSI(i);
        size_t position = result.count;
        for (size_t j = 0; j < result.count; ++j) {
            if (name == result.entries[j].name) {
                position = j;
                break;
            }
        }
        if (position == result.count) {
            if (result.count == MaxNearbyNetworks) {
                continue;
            }
            ++result.count;
        } else if (result.entries[position].signal >= signal) {
            continue;
        }
        name.toCharArray(result.entries[position].name, sizeof(NearbyNetwork::name));
        result.entries[position].signal = signal;
        result.entries[position].secured = WiFi.encryptionType(i) != WIFI_AUTH_OPEN;
    }
    std::sort(result.entries, result.entries + result.count,
              [](const NearbyNetwork& left, const NearbyNetwork& right) {
                  return left.signal > right.signal;
              });
    return result;
}

void connectKnownNetwork(int scannedCount) {
    Preferences prefs;
    if (!prefs.begin("hermes-net", true)) {
        return;
    }
    JsonDocument networks;
    readNetworks(prefs, networks);
    prefs.end();
    std::vector<JsonVariantConst> reachable;
    for (auto entry : networks.as<JsonArrayConst>()) {
        const char* name = entry["name"] | "";
        for (int i = 0; i < scannedCount; ++i) {
            if (WiFi.SSID(i) == name) {
                reachable.push_back(entry);
                break;
            }
        }
    }
    for (auto entry : reachable) {
        if (diskRadioRequested.load() || uxQueueMessagesWaiting(requestedNetwork) || scanRequested.load()) {
            return;
        }
        if (connectWifi(entry["name"] | "", entry["password"] | "")) {
            return;
        }
    }
}

enum class NoteType { Audio, Text, Voice };

bool findOldestPendingNote(String& earliest, NoteType& type) {
    earliest = "";
    if (!takeCard()) {
        return false;
    }
    const bool mounted = mountCard();
    if (mounted) {
        File directory = SD.open(QueuePath);
        if (directory && directory.isDirectory()) {
            for (File entry = directory.openNextFile(); entry; entry = directory.openNextFile()) {
                const String name = entry.name();
                if (!entry.isDirectory() && !name.endsWith(SentVoiceWavSuffix)) {
                    String id;
                    NoteType candidate = NoteType::Audio;
                    if (name.endsWith(VoiceWavSuffix)) {
                        id = name.substring(0, name.length() - (sizeof(VoiceWavSuffix) - 1));
                        candidate = NoteType::Voice;
                    } else if (name.endsWith(".wav")) {
                        id = name.substring(0, name.length() - 4);
                    } else if (name.endsWith(".msg")) {
                        id = name.substring(0, name.length() - 4);
                        candidate = NoteType::Text;
                    }
                    if (!id.isEmpty()) {
                        const String result = String(QueuePath) + "/" + id + ".txt";
                        if ((candidate == NoteType::Voice || !SD.exists(result))
                            && (earliest.isEmpty() || id < earliest)) {
                            earliest = id;
                            type = candidate;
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
    return mounted;
}

bool saveNote(const String& id, const String& transcript, const String& reply, const String& session = "") {
    if (!takeCard()) {
        return false;
    }
    bool saved = false;
    if (mountCard()) {
        JsonDocument document;
        document["q"] = transcript;
        document["a"] = reply;
        document["s"] = session;
        String serialized;
        serializeJson(document, serialized);
        const String base = String(QueuePath) + "/" + id;
        const String partial = base + ".reply-part";
        const String target = base + ".txt";
        File file = SD.open(partial, FILE_WRITE);
        const bool written = file && file.print(serialized) == serialized.length();
        file.close();
        saved = written && !SD.exists(target) && SD.rename(partial, target);
        unmountCard();
    }
    releaseCard();
    return saved;
}

bool archiveVoiceRecording(const String& id) {
    if (!takeCard()) {
        return false;
    }
    bool archived = false;
    if (mountCard()) {
        const String base = String(QueuePath) + "/" + id;
        archived = SD.rename(base + VoiceWavSuffix, base + SentVoiceWavSuffix);
        unmountCard();
    }
    releaseCard();
    return archived;
}

int contactBridge(const String& id, const String& token, bool upload, JsonDocument& data, NoteType type) {
    WiFiClientSecure client;
    client.setCACert(HermesTrustRoots);
    client.setHandshakeTimeout(5);
    HTTPClient request;
    request.setConnectTimeout(5000);
    request.setTimeout(7000);
    const String url = (upload && type == NoteType::Text) ? String(BridgeTextUrl) + id : String(BridgeUrl) + id;
    if (!request.begin(client, url)) {
        return 0;
    }
    request.addHeader("Authorization", "Bearer " + token);
    if (type == NoteType::Voice) {
        request.addHeader("X-Cardputer-Reply", "audio");
    }
    int code = 0;
    if (!upload) {
        code = request.GET();
    } else if (takeCard()) {
        if (mountCard()) {
            File ses = SD.open(String(QueuePath) + "/" + id + ".ses", FILE_READ);
            if (ses) {
                const String session = ses.readString();
                ses.close();
                if (!session.isEmpty()) {
                    request.addHeader("X-Cardputer-Session", session);
                }
            }
            if (type == NoteType::Text) {
                const String path = String(QueuePath) + "/" + id + ".msg";
                File file = SD.open(path, FILE_READ);
                if (file) {
                    const String text = file.readString();
                    file.close();
                    JsonDocument body;
                    body["text"] = text;
                    String serialized;
                    serializeJson(body, serialized);
                    request.addHeader("Content-Type", "application/json");
                    code = request.POST(serialized);
                }
            } else {
                const String path = String(QueuePath) + "/" + id
                    + (type == NoteType::Voice ? VoiceWavSuffix : ".wav");
                File audio = SD.open(path, FILE_READ);
                if (audio) {
                    request.addHeader("Content-Type", "audio/wav");
                    code = request.sendRequest("POST", &audio, audio.size());
                    audio.close();
                }
            }
            unmountCard();
        }
        releaseCard();
    }
    data.clear();
    if (type == NoteType::Voice && (code == 200 || code == 202 || code == 404 || code == 409)) {
        JsonDocument filter;
        filter["status"] = true;
        filter["voice"] = true;
        if (deserializeJson(data, request.getString(), DeserializationOption::Filter(filter))
            || !(data["voice"] | false)) {
            code = 0;
        }
    } else if (code == 200 || code == 202) {
        if (deserializeJson(data, request.getString())) {
            code = 0;
        }
    }
    request.end();
    return code;
}

void pollEvents(const String& token) {
    uint32_t since = 0;
    {
        Preferences prefs;
        if (prefs.begin("hermes-net", true)) {
            since = prefs.getUInt("evId", 0);
            prefs.end();
        }
    }
    WiFiClientSecure client;
    client.setCACert(HermesTrustRoots);
    client.setHandshakeTimeout(5);
    HTTPClient request;
    request.setConnectTimeout(5000);
    request.setTimeout(7000);
    if (!request.begin(client, String(BridgeEventsUrl) + "?since=" + since)) {
        return;
    }
    request.addHeader("Authorization", "Bearer " + token);
    const int code = request.GET();
    if (code == 200) {
        JsonDocument incoming;
        if (!deserializeJson(incoming, request.getString())) {
            JsonArrayConst arr = incoming["events"].as<JsonArrayConst>();
            if (arr.size() > 0) {
                bool saved = false;
                uint32_t maxId = since;
                if (takeCard()) {
                    if (mountCard()) {
                        JsonDocument store;
                        File in = SD.open("/hermes/events.json", FILE_READ);
                        if (in) {
                            deserializeJson(store, in.readString());
                            in.close();
                        }
                        JsonArray list = store.is<JsonArray>() ? store.as<JsonArray>() : store.to<JsonArray>();
                        for (JsonObjectConst entry : arr) {
                            const uint32_t id = entry["id"] | 0;
                            maxId = std::max(maxId, id);
                            const char* text = entry["text"] | "";
                            if (isBridgeTestNotification(text)) {
                                continue;
                            }
                            JsonObject item = list.add<JsonObject>();
                            item["id"] = id;
                            item["text"] = text;
                            item["created"] = entry["created"] | 0;
                            item["read"] = false;
                        }
                        while (list.size() > 50) {
                            list.remove(0);
                        }
                        File out = SD.open("/hermes/events.json", FILE_WRITE);
                        if (out) {
                            serializeJson(store, out);
                            out.close();
                            saved = true;
                        }
                        unmountCard();
                    }
                    releaseCard();
                }
                if (saved) {
                    Preferences prefs;
                    if (prefs.begin("hermes-net", false)) {
                        prefs.putUInt("evId", maxId);
                        prefs.end();
                    }
                    eventsUpdated.store(true);
                }
            }
        }
    }
    request.end();
}

class BridgeAccess {
public:
    BridgeAccess() : acquired(takeBridgeIo(350)) {}
    ~BridgeAccess() {
        if (acquired) {
            releaseBridgeIo();
        }
    }
    explicit operator bool() const { return acquired; }
private:
    bool acquired;
};

void syncLoop(void*) {
    trackTaskStack(SyncStackBytes);
    WiFi.persistent(false);
    WiFi.mode(WIFI_STA);
    WiFi.setAutoReconnect(false);
    configTzTime("MSK-3", "pool.ntp.org", "time.google.com");
    uint32_t nextScan = 0;
    uint32_t nextEventsPoll = 0;
    uint32_t nextQueueScan = 0;
    uint32_t nextNotePoll = 0;
    constexpr uint32_t FirstPollDelay = 1200;
    uint32_t notePollDelay = FirstPollDelay;
    bool connected = false;
    NoteType type = NoteType::Audio;
    String id;
    String token;
    MusicDownload* download = nullptr;
    const auto wait = [&](uint32_t ms) {
        if (!download) {
            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(ms));
        }
    };
    const auto waitUntil = [&](uint32_t deadline) {
        const int32_t remaining = deadline - millis();
        wait(std::min<uint32_t>(2000, std::max<int32_t>(1, remaining)));
    };
    for (;;) {
        if (!download && musicDownloads) {
            xQueueReceive(musicDownloads, &download, 0);
        }
        if (download) {
            const bool interrupted = !wifiEnabledFlag.load() || diskRadioRequested.load();
            if (interrupted || !download->pump()) {
                download->finishOnNetworkTask();
                download = nullptr;
            } else {
                delay(1);
            }
        }
        if (!download && tryMusicBrowse()) {
            continue;
        }
        if (diskRadioRequested.load()) {
            connected = false;
            diskRadioQuiet.store(true);
            wait(100);
            continue;
        }
        diskRadioQuiet.store(false);
        if (bridgeTokenChanged.exchange(false)) {
#if MUSIC_ONLY
            // Standalone player: no bridge, so never load its token.
            token = "";
#else
            token = setting("bridge");
#endif
            connected = false;
        }
        if (!wifiEnabledFlag.load()) {
            if (WiFi.getMode() != WIFI_OFF) {
                WiFi.mode(WIFI_OFF);
            }
            connected = false;
            announce(ConnectionState::Offline);
            wait(500);
            continue;
        }
        if (WiFi.getMode() == WIFI_OFF) {
            WiFi.mode(WIFI_STA);
        }
        WifiCredentials preferred{};
        const bool manual = xQueueReceive(requestedNetwork, &preferred, 0) == pdTRUE;
        if (manual) {
            if (download) {
                download->pauseForNetwork();
            }
            connectWifi(preferred.name, preferred.password);
            if (download) {
                download->resumeAfterNetwork();
            }
            nextScan = millis() + 12000;
        }
        if (diskRadioRequested.load()) {
            continue;
        }
        const bool manualScan = scanRequested.exchange(false);
        const bool autoScan = !download && WiFi.status() != WL_CONNECTED
            && static_cast<int32_t>(millis() - nextScan) >= 0;
        if (manualScan || autoScan) {
            if (download) {
                download->pauseForNetwork();
            }
            const int scannedCount = WiFi.scanNetworks();
            const WifiScan nearby = visibleNetworks(scannedCount);
            xQueueOverwrite(scans, &nearby);
            Serial.printf("Wi-Fi scan: %u networks\n", static_cast<unsigned>(nearby.count));
            if (autoScan) {
                if (!manualScan) {
                    connectKnownNetwork(scannedCount);
                }
                nextScan = millis() + 12000;
            }
            WiFi.scanDelete();
            if (download) {
                download->resumeAfterNetwork();
            }
        }
        if (download) {
            continue;
        }
        if (WiFi.status() != WL_CONNECTED || token.isEmpty() || time(nullptr) < 1700000000) {
            connected = false;
            announce(ConnectionState::Offline);
            wait(600);
            continue;
        }
        if (!connected) {
            connected = true;
            nextEventsPoll = nextQueueScan = nextNotePoll = millis();
            notePollDelay = FirstPollDelay;
            if (id.isEmpty()) {
                announce(ConnectionState::Online);
            }
        }
        if (noteQueueChanged.exchange(false)) {
            nextQueueScan = millis();
        }
        if (static_cast<int32_t>(millis() - nextEventsPoll) >= 0) {
            BridgeAccess access;
            if (!access) {
                continue;
            }
            nextEventsPoll = millis() + 30000;
            pollEvents(token);
        }
        if (uxQueueSpacesAvailable(replies) == 0) {
            wait(250);
            continue;
        }
        if (id.isEmpty()) {
            if (static_cast<int32_t>(millis() - nextQueueScan) >= 0) {
                const bool scanned = findOldestPendingNote(id, type);
                nextQueueScan = millis() + (scanned ? 30000 : 2000);
                if (!id.isEmpty()) {
                    nextNotePoll = millis();
                    notePollDelay = type == NoteType::Voice ? 500 : FirstPollDelay;
                } else if (scanned) {
                    announce(ConnectionState::Online);
                }
            }
            if (id.isEmpty()) {
                waitUntil(static_cast<int32_t>(nextQueueScan - nextEventsPoll) < 0 ? nextQueueScan : nextEventsPoll);
                continue;
            }
        }
        if (static_cast<int32_t>(millis() - nextNotePoll) < 0) {
            waitUntil(static_cast<int32_t>(nextNotePoll - nextEventsPoll) < 0 ? nextNotePoll : nextEventsPoll);
            continue;
        }

        BridgeAccess access;
        if (!access) {
            continue;
        }
        JsonDocument response;
        int code = contactBridge(id, token, false, response, type);
        if (code == 404) {
            announce(ConnectionState::Sending);
            code = contactBridge(id, token, true, response, type);
        }
        if (type == NoteType::Voice && (code == 200 || code == 202 || code == 409)) {
            const String status = response["status"] | "";
            if ((status == "ready" || status == "error" || code == 409) && archiveVoiceRecording(id)) {
                announce(status == "ready" ? ConnectionState::VoiceReady : ConnectionState::VoiceError, "", "", id);
                id = "";
                nextQueueScan = millis();
                continue;
            }
            announce(ConnectionState::Waiting);
        } else if (code == 200 || code == 202) {
            const String result = response["status"] | "";
            if (result == "ready" || result == "error") {
                const String reply = response["reply"] | "";
                const String transcript = response["transcript"] | "";
                const String session = response["session"] | "";
                if (!reply.isEmpty() && saveNote(id, transcript, reply, session)) {
                    announce(result == "ready" ? ConnectionState::Reply : ConnectionState::ReplyError,
                             reply, transcript, id, session);
                    id = "";
                    nextQueueScan = millis();
                    continue;
                }
            } else {
                const String transcript = response["transcript"] | "";
                if (result == "dispatching" && !transcript.isEmpty()) {
                    announce(ConnectionState::Transcript, "", transcript, id);
                } else {
                    announce(ConnectionState::Waiting);
                }
            }
        } else {
            announce(ConnectionState::Offline);
            id = "";
            nextQueueScan = millis() + 8000;
            continue;
        }
        nextNotePoll = millis() + notePollDelay;
        notePollDelay = type == NoteType::Voice ? std::min<uint32_t>(1200, notePollDelay + 200)
                                               : std::min<uint32_t>(3500, notePollDelay + 600);
    }
}

}  // namespace

void beginNetwork() {
    WiFi.setSleep(false);
    cardLock = xSemaphoreCreateMutex();
    bridgeIoLock = xSemaphoreCreateMutex();
    events = xQueueCreate(1, sizeof(NetworkEvent));
    replies = xQueueCreate(1, sizeof(NetworkEvent));
    scans = xQueueCreate(1, sizeof(WifiScan));
    requestedNetwork = xQueueCreate(1, sizeof(WifiCredentials));
    musicDownloads = xQueueCreate(1, sizeof(MusicDownload*));
    xTaskCreate(syncLoop, "hermes-sync", SyncStackBytes, nullptr, 1, &networkTask);
}

bool scheduleMusicDownload(MusicDownload& download) {
    MusicDownload* job = &download;
    if (!networkTask || !musicDownloads || xQueueSend(musicDownloads, &job, 0) != pdTRUE) {
        return false;
    }
    notifyNetwork();
    return true;
}

void wakeNetwork() {
    noteQueueChanged.store(true);
    notifyNetwork();
}

void wakeMusicNetwork() {
    notifyNetwork();
}

bool takeBridgeIo(uint32_t timeoutMs) {
    return xSemaphoreTake(bridgeIoLock, pdMS_TO_TICKS(timeoutMs)) == pdTRUE;
}

void releaseBridgeIo() {
    xSemaphoreGive(bridgeIoLock);
}

bool takeCard(uint32_t timeoutMs) {
    const TickType_t ticks = timeoutMs == UINT32_MAX ? portMAX_DELAY : pdMS_TO_TICKS(timeoutMs);
    return xSemaphoreTake(cardLock, ticks) == pdTRUE;
}

bool takeEventsUpdated() {
    return eventsUpdated.exchange(false);
}

String deviceToken() {
    return setting("bridge");
}

void setWifiEnabled(bool enabled) {
    wifiEnabledFlag.store(enabled);
    notifyNetwork();
}

bool wifiEnabled() {
    return wifiEnabledFlag.load();
}

void requestDiskRadio(bool requested) {
    diskRadioRequested.store(requested);
    notifyNetwork();
}

bool diskRadioReady() {
    return diskRadioQuiet.load();
}

void releaseCard() {
    xSemaphoreGive(cardLock);
}

bool mountCard(uint32_t frequency) {
    if (cardMountUsers) {
        return true;
    }
#if MUSIC_ONLY
    constexpr uint8_t maxFiles = 3;
#else
    constexpr uint8_t maxFiles = 5;
#endif
    for (int attempt = 0; attempt < 2; ++attempt) {
        SD.end();
        if (SD.begin(SdSelect, SPI, frequency, CardMountPath, maxFiles) && SD.cardType() != CARD_NONE) {
            return true;
        }
        SD.end();
        delay(10);
    }
    return false;
}

void unmountCard() {
    if (!cardMountUsers) {
        SD.end();
    }
}

void retainMountedCard() {
    ++cardMountUsers;
}

void releaseMountedCard() {
    --cardMountUsers;
}

bool getNetworkEvent(NetworkEvent& event) {
    return xQueueReceive(replies, &event, 0) == pdTRUE
        || xQueueReceive(events, &event, 0) == pdTRUE;
}

void requestWifiScan() {
    scanRequested.store(true);
    notifyNetwork();
}

bool getWifiScan(WifiScan& scan) {
    return xQueueReceive(scans, &scan, 0) == pdTRUE;
}

String connectedWifiName() {
    return WiFi.status() == WL_CONNECTED ? WiFi.SSID() : String();
}

size_t savedWifiNames(String (&names)[MaxKnownNetworks]) {
    Preferences prefs;
    if (!prefs.begin("hermes-net", true)) {
        return 0;
    }
    JsonDocument networks;
    readNetworks(prefs, networks);
    size_t count = 0;
    for (auto entry : networks.as<JsonArrayConst>()) {
        if (count == MaxKnownNetworks) {
            break;
        }
        names[count++] = entry["name"] | "";
    }
    return count;
}

bool connectSavedWifi(const String& name) {
    Preferences prefs;
    if (!prefs.begin("hermes-net", true)) {
        return false;
    }
    JsonDocument networks;
    readNetworks(prefs, networks);
    for (auto entry : networks.as<JsonArrayConst>()) {
        if (name == (entry["name"] | "")) {
            WifiCredentials credentials{};
            name.toCharArray(credentials.name, sizeof(credentials.name));
            strlcpy(credentials.password, entry["password"] | "", sizeof(credentials.password));
            const bool queued = xQueueOverwrite(requestedNetwork, &credentials) == pdTRUE;
            if (queued) {
                notifyNetwork();
            }
            return queued;
        }
    }
    return false;
}

bool saveKnownNetwork(const String& name, const String& password) {
    if (name.isEmpty() || name.length() > 32 || password.length() > 64) {
        return false;
    }
    Preferences prefs;
    if (!prefs.begin("hermes-net", false)) {
        return false;
    }
    JsonDocument networks;
    readNetworks(prefs, networks);
    auto list = networks.as<JsonArray>();
    for (auto entry : list) {
        if (name == (entry["name"] | "")) {
            entry["password"] = password;
            return writeNetworks(prefs, networks);
        }
    }
    if (list.size() >= MaxKnownNetworks) {
        return false;
    }
    auto entry = list.add<JsonObject>();
    entry["name"] = name;
    entry["password"] = password;
    return writeNetworks(prefs, networks);
}

bool forgetKnownNetwork(const String& name) {
    Preferences prefs;
    if (!prefs.begin("hermes-net", false)) {
        return false;
    }
    JsonDocument networks;
    readNetworks(prefs, networks);
    auto list = networks.as<JsonArray>();
    size_t index = 0;
    for (auto entry : list) {
        if (name == (entry["name"] | "")) {
            list.remove(index);
            return writeNetworks(prefs, networks);
        }
        ++index;
    }
    return false;
}

bool bridgePaired() {
    return !setting("bridge").isEmpty();
}

bool isBridgeTestNotification(const char* text) {
    return std::strcmp(text, "Тестовое уведомление от Hermes") == 0;
}

bool saveBridgeToken(const String& token) {
    if (token.length() != 64 || token.indexOf(' ') != -1) {
        return false;
    }
    Preferences prefs;
    const bool saved = prefs.begin("hermes-net", false) && prefs.putString("bridge", token) == token.length();
    if (saved) {
        bridgeTokenChanged.store(true);
        notifyNetwork();
    }
    return saved;
}

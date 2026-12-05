#pragma once

#include <Arduino.h>

enum class ConnectionState { Offline, Online, Sending, Waiting, Transcript, Reply, ReplyError, VoiceReady, VoiceError };

constexpr char VoiceWavSuffix[] = ".voice.wav";
constexpr char SentVoiceWavSuffix[] = ".sent.voice.wav";

struct NetworkEvent {
    ConnectionState state;
    char text[3072];
    char transcript[1024];
    char id[17];
    char session[33];
};

constexpr size_t MaxKnownNetworks = 6;
constexpr size_t MaxNearbyNetworks = 16;
constexpr char CardMountPath[] = "/sd";

struct NearbyNetwork {
    char name[33];
    int32_t signal;
    bool secured;
};

struct WifiScan {
    NearbyNetwork entries[MaxNearbyNetworks];
    size_t count;
};

void beginNetwork();
void wakeNetwork();
void wakeMusicNetwork();
class MusicDownload;
bool scheduleMusicDownload(MusicDownload& download);
bool takeBridgeIo(uint32_t timeoutMs);
void releaseBridgeIo();
bool takeCard(uint32_t timeoutMs = 0);
bool takeEventsUpdated();
void releaseCard();
bool mountCard(uint32_t frequency = 25000000);
void unmountCard();
void retainMountedCard();
void releaseMountedCard();
bool getNetworkEvent(NetworkEvent& event);
void requestWifiScan();
bool getWifiScan(WifiScan& scan);
String connectedWifiName();
size_t savedWifiNames(String (&names)[MaxKnownNetworks]);
bool connectSavedWifi(const String& name);
bool saveKnownNetwork(const String& name, const String& password);
bool forgetKnownNetwork(const String& name);
bool bridgePaired();
bool isBridgeTestNotification(const char* text);
bool saveBridgeToken(const String& token);
String deviceToken();
void setWifiEnabled(bool enabled);
bool wifiEnabled();
void requestDiskRadio(bool requested);
bool diskRadioReady();

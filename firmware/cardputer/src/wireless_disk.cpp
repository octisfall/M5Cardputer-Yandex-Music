#include "wireless_disk.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>

#include <Arduino.h>
#include <SD.h>
#include <WiFi.h>
#include <esp_system.h>
#include <lwip/sockets.h>

#include "network.h"
#include "system_monitor.h"
#include "voice_audio.h"
#include "wireless_disk_page.h"

namespace {

constexpr uint32_t DiskStackBytes = 8192;

constexpr size_t NameLimit = 255;
constexpr size_t PathLimit = 768;
constexpr size_t TransferBlock = 2048;
std::atomic<DiskState> state{DiskState::Closed};
std::atomic<bool> stopRequested{false};
char networkName[24];
char password[17];

bool stopping() {
    return stopRequested.load();
}

bool sendBytes(int socket, const void* data, size_t size) {
    const auto* cursor = static_cast<const uint8_t*>(data);
    while (size && !stopping()) {
        const int count = lwip_send(socket, cursor, size, 0);
        if (count <= 0) {
            return false;
        }
        cursor += count;
        size -= count;
    }
    return size == 0;
}

bool sendText(int socket, const char* text) {
    return sendBytes(socket, text, strlen(text));
}

bool responseHeader(int socket, const char* code, const char* type, int64_t length) {
    char header[196];
    const int count = snprintf(header, sizeof(header),
        "HTTP/1.1 %s\r\nConnection: close\r\nCache-Control: no-store\r\n"
        "X-Content-Type-Options: nosniff\r\nContent-Type: %s\r\n", code, type);
    if (count < 0 || static_cast<size_t>(count) >= sizeof(header) || !sendBytes(socket, header, count)) {
        return false;
    }
    if (length < 0) {
        return true;
    }
    snprintf(header, sizeof(header), "Content-Length: %llu\r\n", static_cast<unsigned long long>(length));
    return sendText(socket, header);
}

void reply(int socket, const char* code, const char* message,
           const char* type = "text/plain; charset=utf-8") {
    if (responseHeader(socket, code, type, strlen(message)) && sendText(socket, "\r\n")) {
        sendText(socket, message);
    }
}

struct RequestReader {
    explicit RequestReader(int client) : socket(client) {}

    int socket;
    size_t cursor = 0;
    size_t end = 0;
    uint8_t data[TransferBlock];

    bool refill(uint32_t deadline) {
        if (cursor < end) {
            return !stopping();
        }
        while (!stopping() && static_cast<int32_t>(deadline - millis()) > 0) {
            const int count = lwip_recv(socket, data, sizeof(data), 0);
            if (count > 0) {
                cursor = 0;
                end = count;
                return true;
            }
            if (count == 0 || (errno != EAGAIN && errno != EWOULDBLOCK)) {
                break;
            }
        }
        return false;
    }

    bool line(char* buffer, size_t capacity, uint32_t deadline) {
        for (size_t i = 0; i < capacity; ++i) {
            if (!refill(deadline) || static_cast<int32_t>(deadline - millis()) <= 0) {
                return false;
            }
            const uint8_t ch = data[cursor++];
            if (ch == '\r') {
                if (!refill(deadline) || data[cursor++] != '\n') {
                    return false;
                }
                buffer[i] = '\0';
                return true;
            }
            if ((ch < 32 && ch != '\t') || ch == 127) {
                return false;
            }
            buffer[i] = ch;
        }
        return false;
    }
};

struct SharedCard {
    bool locked = takeCard(500);
    bool mounted = locked && mountCard();

    ~SharedCard() {
        if (mounted) {
            unmountCard();
        }
        if (locked) {
            releaseCard();
        }
    }
};

int fromHex(char digit) {
    if (digit >= '0' && digit <= '9') {
        return digit - '0';
    }
    digit |= 0x20;
    return digit >= 'a' && digit <= 'f' ? digit - 'a' + 10 : -1;
}

bool validName(const char* name) {
    const size_t length = strlen(name);
    if (!length || length > NameLimit || name[length - 1] == ' ' || name[length - 1] == '.') {
        return false;
    }
    for (const unsigned char* ch = reinterpret_cast<const unsigned char*>(name); *ch; ++ch) {
        if (*ch < 32 || *ch == 127 || strchr("/\\:\"<>|?*", *ch)) {
            return false;
        }
        if (*ch < 128) {
            continue;
        }
        const unsigned char lead = *ch;
        if (lead < 0xC2 || lead > 0xF4) {
            return false;
        }
        const int tails = lead < 0xE0 ? 1 : lead < 0xF0 ? 2 : 3;
        for (int i = 0; i < tails; ++i) {
            const unsigned char tail = *++ch;
            if (tail < 0x80 || tail > 0xBF
                || (i == 0 && ((lead == 0xE0 && tail < 0xA0) || (lead == 0xED && tail > 0x9F)
                    || (lead == 0xF0 && tail < 0x90) || (lead == 0xF4 && tail > 0x8F)))) {
                return false;
            }
        }
    }
    return true;
}

bool decodePath(const char* encoded, char* path) {
    size_t count = 0;
    while (*encoded && count < PathLimit) {
        char ch = *encoded++;
        if (ch == '%') {
            if (!encoded[0] || !encoded[1]) {
                return false;
            }
            const int high = fromHex(encoded[0]);
            const int low = fromHex(encoded[1]);
            if (high < 0 || low < 0) {
                return false;
            }
            ch = (high << 4) | low;
            encoded += 2;
        }
        if (!ch) {
            return false;
        }
        path[count++] = ch;
    }
    path[count] = '\0';
    if (*encoded || path[0] != '/') {
        return false;
    }
    if (count == 1) {
        return true;
    }
    for (char* name = path + 1;;) {
        char* slash = strchr(name, '/');
        if (!slash) {
            return validName(name);
        }
        *slash = '\0';
        const bool valid = validName(name);
        *slash = '/';
        if (!valid) {
            return false;
        }
        name = slash + 1;
    }
}

void listFiles(int socket, const char* path) {
    File dir = SD.open(path);
    if (!dir || !dir.isDirectory()) {
        reply(socket, "404 Not Found", "Папка не найдена.");
        return;
    }
    if (!responseHeader(socket, "200 OK", "text/plain; charset=utf-8", -1) || !sendText(socket, "\r\n")) {
        return;
    }
    while (!stopping()) {
        File file = dir.openNextFile();
        if (!file) {
            break;
        }
        const char* name = file.name();
        if (name && validName(name)) {
            char entry[NameLimit + 3];
            const size_t size = strlen(name);
            entry[0] = file.isDirectory() ? 'D' : 'F';
            memcpy(entry + 1, name, size);
            entry[size + 1] = '\n';
            if (!sendBytes(socket, entry, size + 2)) {
                break;
            }
        }
    }
}

void downloadFile(RequestReader& reader, const char* path, const char* name) {
    File file = SD.open(path, FILE_READ);
    if (!file || file.isDirectory()) {
        reply(reader.socket, "404 Not Found", "Файл не найден.");
        return;
    }
    const size_t size = file.size();
    char disposition[NameLimit * 3 + 84] = "Content-Disposition: attachment; filename=\"download\"; filename*=UTF-8''";
    char* tail = disposition + strlen(disposition);
    constexpr char hex[] = "0123456789ABCDEF";
    for (const unsigned char* ch = reinterpret_cast<const unsigned char*>(name); *ch; ++ch) {
        *tail++ = '%';
        *tail++ = hex[*ch >> 4];
        *tail++ = hex[*ch & 15];
    }
    strcpy(tail, "\r\n\r\n");
    if (!responseHeader(reader.socket, "200 OK", "application/octet-stream", size)
        || !sendText(reader.socket, disposition)) {
        return;
    }
    size_t remaining = size;
    while (remaining && !stopping()) {
        const size_t count = file.read(reader.data, std::min(remaining, sizeof(reader.data)));
        if (!count || count > remaining || !sendBytes(reader.socket, reader.data, count)) {
            return;
        }
        remaining -= count;
    }
}

void uploadFile(RequestReader& reader, const char* path, uint32_t length, bool expectContinue) {
    if (SD.exists(path)) {
        reply(reader.socket, "409 Conflict", "Файл с таким именем уже есть.");
        return;
    }
    // An 8.3 name avoids aliases belonging to unrelated long filenames.
    char partial[14];
    snprintf(partial, sizeof(partial), "/~%07X.TMP", static_cast<unsigned>(esp_random() & 0x0fffffff));
    if (SD.exists(partial) || strcasecmp(partial, path) == 0) {
        reply(reader.socket, "503 Service Unavailable", "Повтори загрузку.");
        return;
    }
    File file = SD.open(partial, FILE_WRITE);
    if (!file) {
        reply(reader.socket, "507 Insufficient Storage", "Не удалось создать файл.");
        return;
    }
    bool storageError = false;
    uint32_t remaining = length;
    if (expectContinue && !sendText(reader.socket, "HTTP/1.1 100 Continue\r\n\r\n")) {
        file.close();
        SD.remove(partial);
        return;
    }
    while (remaining && reader.refill(millis() + 5000)) {
        const size_t count = std::min<size_t>(remaining, reader.end - reader.cursor);
        if (file.write(reader.data + reader.cursor, count) != count) {
            storageError = true;
            break;
        }
        reader.cursor += count;
        remaining -= count;
    }
    file.close();
    bool saved = false;
    if (!remaining && !stopping()) {
        File written = SD.open(partial, FILE_READ);
        const bool complete = written && written.size() == length;
        written.close();
        saved = complete && SD.rename(partial, path);
    }
    if (saved) {
        reply(reader.socket, "201 Created", "Файл сохранён.");
        return;
    }
    SD.remove(partial);
    if (storageError || !remaining) {
        reply(reader.socket, "507 Insufficient Storage", "Не удалось сохранить файл. Проверь место на microSD.");
    } else {
        reply(reader.socket, "408 Request Timeout", "Загрузка прервалась.");
    }
}

void serveClient(int socket) {
    const timeval timeout{0, 250000};
    lwip_setsockopt(socket, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    lwip_setsockopt(socket, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
    RequestReader reader{socket};
    char line[832];
    const uint32_t deadline = millis() + 4000;
    if (!reader.line(line, sizeof(line), deadline)) {
        return;
    }
    char* target = strchr(line, ' ');
    if (!target) {
        return;
    }
    *target++ = '\0';
    char* version = strchr(target, ' ');
    if (!version || (strcmp(version, " HTTP/1.1") != 0 && strcmp(version, " HTTP/1.0") != 0)) {
        return;
    }
    *version = '\0';
    const bool get = strcmp(line, "GET") == 0;
    const bool put = strcmp(line, "PUT") == 0;
    const bool home = get && strcmp(target, "/") == 0;
    const bool list = get && strncmp(target, "/files/", 7) == 0;
    char path[PathLimit + 1];
    const char* route = list ? "/files/" : (put ? "/upload/" : "/download/");
    const size_t routeLength = strlen(route);
    const bool fileRoute = !list && (get || put) && strncmp(target, route, routeLength) == 0;
    if ((list || fileRoute) && !decodePath(target + routeLength - 1, path)) {
        reply(socket, "400 Bad Request", "Недопустимый путь.");
        return;
    }

    bool hostOK = false;
    bool originOK = true;
    bool expectContinue = false;
    bool hasLength = false;
    uint32_t length = 0;
    for (size_t count = 0;; ++count) {
        if (count >= 48 || !reader.line(line, sizeof(line), deadline)) {
            return;
        }
        if (!line[0]) {
            break;
        }
        char* value = strchr(line, ':');
        if (!value) {
            return;
        }
        *value++ = '\0';
        while (*value == ' ' || *value == '\t') {
            ++value;
        }
        if (strcasecmp(line, "Host") == 0) {
            hostOK = strcmp(value, DiskHost) == 0 || strcmp(value, "192.168.4.1:80") == 0;
        } else if (strcasecmp(line, "Origin") == 0) {
            originOK = originOK && strcmp(value, DiskUrl) == 0;
        } else if (strcasecmp(line, "Content-Length") == 0) {
            char* end = nullptr;
            const unsigned long long size = strtoull(value, &end, 10);
            if (hasLength || *value < '0' || *value > '9' || *end || size > UINT32_MAX) {
                reply(socket, "400 Bad Request", "Некорректный размер файла.");
                return;
            }
            length = size;
            hasLength = true;
        } else if (strcasecmp(line, "Transfer-Encoding") == 0) {
            reply(socket, "400 Bad Request", "Требуется размер файла.");
            return;
        } else if (strcasecmp(line, "Expect") == 0) {
            expectContinue = strcasecmp(value, "100-continue") == 0;
        }
    }
    if (!hostOK || !originOK) {
        reply(socket, "403 Forbidden", "Открой страницу Wi-Fi Cardputer.");
        return;
    }
    if (home) {
        if (responseHeader(socket, "200 OK", "text/html; charset=utf-8", sizeof(WirelessDiskPage))
            && sendText(socket, "Content-Encoding: gzip\r\n\r\n")) {
            sendBytes(socket, WirelessDiskPage, sizeof(WirelessDiskPage));
        }
        return;
    }
    if (!list && !fileRoute) {
        reply(socket, "404 Not Found", "Страница не найдена.");
        return;
    }
    if (put && !hasLength) {
        reply(socket, "411 Length Required", "Требуется размер файла.");
        return;
    }
    SharedCard card;
    if (!card.mounted) {
        reply(socket, "503 Service Unavailable", "microSD недоступна.");
        return;
    }
    if (list) {
        listFiles(socket, path);
        return;
    }
    if (put) {
        uploadFile(reader, path, length, expectContinue);
    } else {
        downloadFile(reader, path, strrchr(path, '/') + 1);
    }
}

void serveDisk(int listener) {
    while (!stopping()) {
        sockaddr_in address{};
        socklen_t length = sizeof(address);
        const int client = lwip_accept(listener, reinterpret_cast<sockaddr*>(&address), &length);
        if (client < 0) {
            delay(20);
            continue;
        }
        lwip_fcntl(client, F_SETFL, 0);
        serveClient(client);
        if (!stopping() && lwip_shutdown(client, SHUT_WR) == 0) {
            // A rejected upload can still have request bytes in flight.
            // Drain them briefly so TCP delivers the error before closing.
            char discard[512];
            const uint32_t deadline = millis() + 300;
            while (!stopping() && static_cast<int32_t>(deadline - millis()) > 0
                   && lwip_recv(client, discard, sizeof(discard), 0) > 0) {}
        }
        lwip_close(client);
    }
}

void diskTask(void*) {
    trackTaskStack(DiskStackBytes);
    requestDiskRadio(true);
    while (!diskRadioReady()) {
        delay(20);
    }
    while (!stopping()) {
        const auto audio = replyAudioState();
        if (audio != ReplyAudioState::Loading && audio != ReplyAudioState::Playing) {
            break;
        }
        delay(20);
    }

    DiskState result = DiskState::Closed;
    bool sdReady = false;
    if (!stopping()) {
        SharedCard card;
        sdReady = card.mounted;
        if (sdReady) {
            retainMountedCard();
        }
    }
    if (!stopping()) {
        result = sdReady ? DiskState::Failed : DiskState::NoCard;
        if (sdReady && WiFi.mode(WIFI_AP) && WiFi.softAP(networkName, password)) {
            const int listener = lwip_socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
            if (listener >= 0) {
                const int reuse = 1;
                lwip_setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
                sockaddr_in address{};
                address.sin_family = AF_INET;
                address.sin_addr.s_addr = inet_addr(DiskHost);
                address.sin_port = htons(80);
                auto starting = DiskState::Starting;
                if (!stopping() && lwip_bind(listener, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0
                    && lwip_listen(listener, 3) == 0 && lwip_fcntl(listener, F_SETFL, O_NONBLOCK) == 0
                    && state.compare_exchange_strong(starting, DiskState::Ready)) {
                    serveDisk(listener);
                    result = DiskState::Closed;
                }
                lwip_close(listener);
            }
        }
    }
    WiFi.mode(WIFI_OFF);
    if (sdReady) {
        while (!takeCard(500)) {}
        releaseMountedCard();
        unmountCard();
        releaseCard();
    }
    setWifiEnabled(false);
    requestDiskRadio(false);
    while (diskRadioReady()) {
        delay(20);
    }
    auto starting = DiskState::Starting;
    if (!state.compare_exchange_strong(starting, result)) {
        state.store(DiskState::Closed);
    }
    untrackTaskStack();
    vTaskDelete(nullptr);
}

}  // namespace

void openWirelessDisk() {
    const auto previous = state.load();
    if (previous == DiskState::Starting || previous == DiskState::Ready || previous == DiskState::Stopping) {
        return;
    }
    const auto suffix = static_cast<unsigned>(esp_random() & 0xffff);
    snprintf(networkName, sizeof(networkName), "Cardputer-USB-%04X", suffix);
    const auto first = static_cast<unsigned>(esp_random());
    const auto second = static_cast<unsigned>(esp_random());
    snprintf(password, sizeof(password), "%08X%08X", first, second);
    stopRequested.store(false);
    state.store(DiskState::Starting);
    if (xTaskCreate(diskTask, "wireless-disk", DiskStackBytes, nullptr, 1, nullptr) != pdPASS) {
        state.store(DiskState::Failed);
        setWifiEnabled(false);
    }
}

void closeWirelessDisk() {
    stopRequested.store(true);
    auto current = state.load();
    while (current == DiskState::Ready || current == DiskState::Starting) {
        if (state.compare_exchange_weak(current, DiskState::Stopping)) {
            return;
        }
    }
    if (current == DiskState::Failed || current == DiskState::NoCard) {
        state.store(DiskState::Closed);
    }
}

DiskState wirelessDiskState() { return state.load(); }
const char* wirelessDiskName() { return networkName; }
const char* wirelessDiskPassword() { return password; }

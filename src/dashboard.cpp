#include "dashboard.h"

#include <Preferences.h>
#include <WiFi.h>
#include <mutex>
#include <esp_timer.h>
#include <esp_wifi.h>
#include <esp_wifi_ap_get_sta_list.h>

namespace {
extern const char dashboardHtml[] asm("_binary_web_dashboard_html_start");
constexpr size_t capacity = 64;
struct History {
    uint8_t mac[6];
    uint32_t connections;
    uint32_t acceptances; // Preserve the layout of older records.
    uint64_t insertion;
};
struct Device {
    History history;
    bool online;
};

Device devices[capacity]{};
size_t count = 0;
uint64_t lastInsertion = 0;
Preferences storage;
bool storageReady = false;
bool writeFailed = false;
std::mutex guard;

String key(size_t index) {
    return "dev" + String(index);
}

bool save(size_t index, const History& history) {
    if (!storageReady || storage.putBytes(key(index).c_str(), &history, sizeof(history)) != sizeof(history)) {
        writeFailed = true;
        Serial.println("Failed to save device history");
        return false;
    }
    return true;
}

constexpr size_t eventCapacity = 48;
struct Connection {
    uint32_t sequence;
    uint8_t mac[6];
    int64_t seconds; // Positive values are UTC timestamps. Other values store the negated uptime in seconds.
};
enum class EventType : uint8_t { connection, login, loginSuccess };
struct Activity {
    Connection connection;
    EventType type;
    // Preserve the legacy record layout, including its trailing padding.
    alignas(Connection) char user[73]; // 24 UTF-16 code units take at most 72 UTF-8 bytes.
};
Activity recent[eventCapacity]{};
bool awaitingClock[eventCapacity]{};
uint32_t newest = 0;
int64_t bootUtc = 0;

int64_t uptimeSeconds() {
    return esp_timer_get_time() / 1000000;
}

String eventKey(size_t slot) {
    return "evt" + String(slot);
}

void saveEvent(size_t slot) {
    const size_t length = offsetof(Activity, user) + strlen(recent[slot].user) + 1;
    if (!storageReady || storage.putBytes(eventKey(slot).c_str(), &recent[slot], length) != length) {
        writeFailed = true;
    }
}

void addActivity(const uint8_t* mac, EventType type, const char* user = "") {
    size_t slot = newest % eventCapacity;
    recent[slot] = {};
    recent[slot].type = type;
    strlcpy(recent[slot].user, user, sizeof(recent[slot].user));
    auto& entry = recent[slot].connection;
    entry.sequence = ++newest;
    memcpy(entry.mac, mac, 6);
    auto uptime = uptimeSeconds();
    entry.seconds = bootUtc ? bootUtc + uptime : -uptime;
    awaitingClock[slot] = !bootUtc;
    saveEvent(slot);
}

void syncClock(WebServer& web) {
    String value = web.arg("utc");
    char* end;
    int64_t utc = strtoll(value.c_str(), &end, 10);
    if (*end || utc < 1704067200LL || utc >= 4102444800LL) {
        web.send(400);
        return;
    }
    {
        std::lock_guard<std::mutex> lock(guard);
        if (!bootUtc) {
            bootUtc = utc - uptimeSeconds();
            for (size_t i = 0; i < eventCapacity; ++i) {
                if (!awaitingClock[i]) continue;
                recent[i].connection.seconds = bootUtc - recent[i].connection.seconds;
                awaitingClock[i] = false;
                saveEvent(i);
            }
        }
    }
    web.send(204);
}

String formatMac(const uint8_t* mac) {
    char text[18];
    snprintf(text, sizeof(text), "%02X:%02X:%02X:%02X:%02X:%02X",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    return String(text);
}

size_t findDevice(const uint8_t* mac) {
    for (size_t i = 0; i < count; ++i) {
        if (memcmp(devices[i].history.mac, mac, 6) == 0) return i;
    }
    return count;
}

// Active sessions are independent of the device history limit.
struct Session {
    uint8_t mac[6];
    bool active;
};
Session sessions[ESP_WIFI_MAX_CONN_NUM]{};

Session* findSession(const uint8_t* mac) {
    for (auto& session : sessions) {
        if (session.active && !memcmp(session.mac, mac, 6)) return &session;
    }
    return nullptr;
}

bool peerMac(IPAddress peer, uint8_t* mac) {
    wifi_sta_list_t stations{};
    wifi_sta_mac_ip_list_t addresses{};
    if (esp_wifi_ap_get_sta_list(&stations) != ESP_OK ||
        esp_wifi_ap_get_sta_list_with_ip(&stations, &addresses) != ESP_OK) return false;
    for (int i = 0; i < addresses.num; ++i) {
        if (addresses.sta[i].ip.addr == static_cast<uint32_t>(peer)) {
            memcpy(mac, addresses.sta[i].mac, 6);
            return true;
        }
    }
    return false;
}

void onWiFiEvent(arduino_event_id_t event, arduino_event_info_t info) {
    std::lock_guard<std::mutex> lock(guard);
    if (event == ARDUINO_EVENT_WIFI_AP_STACONNECTED) {
        auto mac = info.wifi_ap_staconnected.mac;
        size_t i = findDevice(mac);
        if (i < count && devices[i].online) return;
        addActivity(mac, EventType::connection);
        const bool insert = i == count;
        History updated{};
        if (insert) {
            i = lastInsertion % capacity;
            memcpy(updated.mac, mac, sizeof(updated.mac));
            updated.insertion = lastInsertion + 1;
        } else {
            updated = devices[i].history;
        }
        ++updated.connections;
        if (!save(i, updated)) return;
        devices[i] = {updated, true};
        if (insert) {
            lastInsertion = updated.insertion;
            if (count < capacity) ++count;
        }
    } else if (event == ARDUINO_EVENT_WIFI_AP_STADISCONNECTED) {
        auto mac = info.wifi_ap_stadisconnected.mac;
        if (auto* session = findSession(mac)) session->active = false;
        size_t i = findDevice(mac);
        if (i < count) devices[i].online = false;
    }
}

String relativeAge(int64_t seconds) {
    if (seconds < 0) return "Unknown time";
    if (seconds < 60) return String(seconds) + " s ago";
    if (seconds < 3600) return String(seconds / 60) + " min ago";
    if (seconds < 86400) return String(seconds / 3600) + " h ago";
    return String(seconds / 86400) + (seconds < 172800 ? " day ago" : " days ago");
}

void showDashboard(WebServer& web) {
    Device snapshot[capacity];
    static Activity events[eventCapacity]; // Only the synchronous HTTP server uses this buffer.
    int64_t ages[eventCapacity];
    uint32_t latest;
    size_t entries;
    bool failed;
    {
        std::lock_guard<std::mutex> lock(guard);
        latest = newest;
        memcpy(events, recent, sizeof(events));
        int64_t now = uptimeSeconds();
        for (size_t i = 0; i < eventCapacity; ++i) {
            ages[i] = -1;
            if (awaitingClock[i]) ages[i] = now + recent[i].connection.seconds;
            else if (bootUtc && recent[i].connection.seconds > 0) ages[i] = bootUtc + now - recent[i].connection.seconds;
        }
        entries = count;
        const size_t oldest = entries == capacity ? lastInsertion % capacity : 0;
        for (size_t i = 0; i < entries; ++i) {
            snapshot[i] = devices[(oldest + i) % capacity];
        }
        failed = !storageReady || writeFailed;
    }
    String page(dashboardHtml);
    page.replace("{{ONLINE}}", String(WiFi.softAPgetStationNum()));
    page.replace("{{COUNT}}", String(entries));
    page.replace("{{STORAGE_WARNING}}", failed ? "" : "hidden");
    page.replace("{{FULL_WARNING}}", entries == capacity ? "" : "hidden");
    page.replace("{{EMPTY}}", latest ? "hidden" : "");
    page.replace("{{ACTIVITY}}", latest ? "" : "hidden");
    page.replace("{{DEVICES}}", entries ? "" : "hidden");
    String rows;
    for (size_t i = 0; i < entries; ++i) {
        const auto& d = snapshot[i];
        rows += "<tr><td>" + formatMac(d.history.mac) + "</td><td>";
        rows += d.online ? "Online" : "Offline";
        rows += "</td><td>" + String(d.history.connections) + "</td></tr>";
    }
    page.replace("{{DEVICE_ROWS}}", rows);
    rows.clear();
    for (size_t n = 0; n < eventCapacity && n < latest; ++n) {
        size_t slot = (latest - 1 - n) % eventCapacity;
        const auto& e = events[slot].connection;
        if (e.sequence != latest - n) continue;
        rows += F("<tr><td>");
        rows += relativeAge(ages[slot]);
        rows += "</td><td>";
        const uint8_t unknown[6]{};
        rows += memcmp(e.mac, unknown, 6) ? formatMac(e.mac) : String("Unknown");
        rows += "</td><td>";
        switch (events[slot].type) {
            case EventType::login: rows += "Failed login"; break;
            case EventType::loginSuccess: rows += "Successful login"; break;
            default: rows += "Connection"; break;
        }
        rows += "</td><td>";
        if (events[slot].type != EventType::connection && events[slot].user[0]) {
            String alias(events[slot].user);
            alias.replace("&", "&amp;");
            alias.replace("<", "&lt;");
            alias.replace(">", "&gt;");
            rows += alias;
        } else {
            rows += "—";
        }
        rows += "</td></tr>";
    }
    page.replace("{{EVENT_ROWS}}", rows);
    web.sendHeader("Cache-Control", "no-store");
    web.send(200, "text/html; charset=utf-8", page);
}
}

void startDashboard(WebServer& web) {
    storageReady = storage.begin("welcome-history", false);
    if (storageReady) {
        for (; count < capacity; ++count) {
            String name = key(count);
            if (!storage.isKey(name.c_str())) break;
            auto& history = devices[count].history;
            const size_t length = storage.getBytesLength(name.c_str());
            const bool legacy = length == offsetof(History, insertion);
            if ((!legacy && length != sizeof(history)) ||
                storage.getBytes(name.c_str(), &history, length) != length) {
                storageReady = false;
                break;
            }
            // Earlier firmware inserted devices in ascending slot order.
            if (legacy) history.insertion = count + 1;
            lastInsertion = std::max(lastInsertion, history.insertion);
        }
    }
    if (storageReady) {
        for (size_t i = 0; i < eventCapacity; ++i) {
            String name = eventKey(i);
            if (!storage.isKey(name.c_str())) continue;
            size_t length = storage.getBytesLength(name.c_str());
            const size_t prefix = offsetof(Activity, user);
            const bool legacy = length == sizeof(Connection) || length == prefix;
            if ((!legacy && (length <= prefix || length > prefix + sizeof(recent[i].user))) ||
                storage.getBytes(name.c_str(), &recent[i], length) != length ||
                (!legacy && recent[i].user[length - prefix - 1] != '\0')) {
                recent[i] = {};
                writeFailed = true;
                continue;
            }
            newest = std::max(newest, recent[i].connection.sequence);
        }
        Serial.printf("Device history in flash: %u devices\n", static_cast<unsigned>(count));
    } else {
        Serial.println("Failed to open device history in flash");
    }
    WiFi.onEvent(onWiFiEvent);
    web.on("/clock", HTTP_POST, [&web] { syncClock(web); });
    web.on("/dashboard", HTTP_GET, [&web] { showDashboard(web); });
}

bool isAuthenticated(IPAddress peer) {
    uint8_t mac[6]{};
    std::lock_guard<std::mutex> lock(guard);
    return peerMac(peer, mac) && findSession(mac);
}

bool recordLogin(IPAddress peer, const String& user, bool valid) {
    uint8_t mac[6]{};
    std::lock_guard<std::mutex> lock(guard);
    bool authorized = false;
    if (peerMac(peer, mac) && valid) {
        authorized = findSession(mac) != nullptr;
        if (!authorized) {
            for (auto& session : sessions) {
                if (session.active) continue;
                memcpy(session.mac, mac, sizeof(mac));
                session.active = true;
                authorized = true;
                break;
            }
        }
    }
    addActivity(mac, authorized ? EventType::loginSuccess : EventType::login,
                user.length() < sizeof(Activity::user) ? user.c_str() : "");
    return authorized;
}

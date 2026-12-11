#include <Arduino.h>
#include <DNSServer.h>
#include <WebServer.h>
#include <WiFi.h>
#include <SHA2Builder.h>
#include <HMACBuilder.h>

#include "dashboard.h"

namespace {
extern const char loginHtml[] asm("_binary_web_login_html_start");
extern const char indexHtml[] asm("_binary_web_index_html_start");
extern const char sha256Js[] asm("_binary_web_vendor_sha256_js_start");
extern const char clockJs[] asm("_binary_web_clock_js_start");
constexpr char ssid[] = "Free-wifi";
DNSServer dns;
WebServer web(80);
String portalHost;

struct TestAccount {
    const char* user;
    const char* password;
};
constexpr TestAccount accounts[] = {{"admin", "admin"}};

struct Challenge {
    IPAddress peer;
    String token;
    uint32_t issuedAt;
};
Challenge challenges[16];
size_t nextChallenge = 0;

String issueChallenge() {
    uint8_t bytes[16];
    esp_fill_random(bytes, sizeof(bytes));
    char hex[33];
    for (size_t i = 0; i < sizeof(bytes); ++i) {
        snprintf(hex + 2 * i, 3, "%02x", bytes[i]);
    }
    challenges[nextChallenge] = {web.client().remoteIP(), String(hex), millis()};
    nextChallenge = (nextChallenge + 1) % 16;
    return String(hex);
}

bool validAccount(const String& user) {
    const String token = web.arg("challenge");
    const String proof = web.arg("proof");
    if (token.length() != 32 || proof.length() != 64) return false;
    for (auto& challenge : challenges) {
        if (challenge.token != token || challenge.peer != web.client().remoteIP()) continue;
        challenge.token.clear();
        if (millis() - challenge.issuedAt > 300000) return false;
        for (const auto& account : accounts) {
            if (user != account.user) continue;
            SHA256Builder sha;
            HMACBuilder hmac(&sha);
            hmac.setKey(account.password);
            hmac.begin();
            hmac.add(token + ":" + user);
            hmac.calculate();
            return hmac.toString() == proof;
        }
        break;
    }
    return false;
}

void redirectTo(const char* path) {
    web.sendHeader("Cache-Control", "no-store");
    web.sendHeader("Location", "http://" + portalHost + path);
    web.send(303, "text/plain", "");
}

bool isPortalHost() {
    return web.hostHeader() == portalHost || web.hostHeader() == portalHost + ":80";
}

void showIndex() {
    if (!isAuthenticated(web.client().remoteIP())) {
        redirectTo("/login");
        return;
    }
    if (!isPortalHost()) {
        redirectTo("/");
        return;
    }
    web.sendHeader("Cache-Control", "no-store");
    web.send_P(200, "text/html; charset=utf-8", indexHtml);
}

void showLogin(bool attempted) {
    if (!isPortalHost()) {
        redirectTo("/login");
        return;
    }
    if (isAuthenticated(web.client().remoteIP())) {
        redirectTo("/");
        return;
    }
    if (attempted) {
        const String user = web.arg("user");
        if (recordLogin(web.client().remoteIP(), user, validAccount(user))) {
            redirectTo("/");
            return;
        }
    }
    String page(loginHtml);
    page.replace("{{ERROR_VISIBILITY}}", attempted ? "" : "hidden");
    page.replace("{{CHALLENGE}}", issueChallenge());
    web.sendHeader("Cache-Control", "no-store");
    web.send(attempted ? 401 : 200, "text/html; charset=utf-8", page);
}

void handleProbe() {
    if (!isAuthenticated(web.client().remoteIP())) {
        redirectTo("/login");
        return;
    }
    web.sendHeader("Cache-Control", "no-store");
    const String path = web.uri();
    if (path == "/generate_204" || path == "/gen_204") web.send(204);
    else if (path == "/hotspot-detect.html" || path == "/library/test/success.html")
        web.send(200, "text/html", "<HTML><HEAD><TITLE>Success</TITLE></HEAD><BODY>Success</BODY></HTML>");
    else if (path == "/connecttest.txt") web.send(200, "text/plain", "Microsoft Connect Test");
    else if (path == "/ncsi.txt") web.send(200, "text/plain", "Microsoft NCSI");
    else web.send(404, "text/plain", "Local resource not available");
}

}

void setup() {
    Serial.begin(115200);
    startDashboard(web);
    const IPAddress address(192, 168, 4, 1);
    const IPAddress subnet(255, 255, 255, 0);
    const IPAddress firstLease(192, 168, 4, 2);
    if (!WiFi.mode(WIFI_AP) ||
        !WiFi.softAPConfig(address, address, subnet, firstLease, address) ||
        !WiFi.softAP(ssid)) {
        Serial.println("Failed to start the access point");
        return;
    }
    portalHost = address.toString();
    if (!dns.start(53, "*", address)) {
        Serial.println("Failed to start the portal DNS server");
    }
    web.on("/", HTTP_GET, showIndex);
    web.on("/index.html", HTTP_GET, showIndex);
    web.on("/login", HTTP_GET, [] { showLogin(false); });
    web.on("/login", HTTP_POST, [] { showLogin(true); });
    web.on("/clock.js", HTTP_GET, [] { web.send_P(200, "application/javascript", clockJs); });
    web.on("/sha256.js", HTTP_GET, [] { web.send_P(200, "application/javascript", sha256Js); });
    web.onNotFound(handleProbe);
    web.begin();
    Serial.printf("%s - http://%s/\n", ssid, portalHost.c_str());
}

void loop() {
    web.handleClient();
    delay(2);
}

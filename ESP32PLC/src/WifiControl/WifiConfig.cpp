#include <Arduino.h>
#include <WiFi.h>
#include <ESPmDNS.h>
#include <esp_netif.h>
#include "WifiControl/WifiConfig.h"
#include "HAL/Net/NetManager.h"
#include "FileSystem/FSInterface.h"
#include "Define.h"
#include "Functions.h"
#include "Devices/StatusLED.h"
#include "Devices/Log.h"
#include "Display/Display.h"
#include "MQTT.h"

/* Force hostname onto the lwIP STA netif — Arduino setHostname() gets
   overwritten by the framework default during WiFi.begin(). */
static void applyHostnameToNetif(const char* hostname) {
    esp_netif_t* netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if (netif) esp_netif_set_hostname(netif, hostname);
}

/* Returns a hostname safe for the network stack (RFC 952 / RFC 1123):
   only [a-zA-Z0-9-], max 32 chars, no leading/trailing hyphens. */
static String sanitizeHostname(const String& raw) {  // keep static — internal use only
    String out;
    out.reserve(32);
    for (size_t i = 0; i < raw.length() && out.length() < 32; i++) {
        char c = raw[i];
        if (isAlphaNumeric(c)) {
            out += (char)tolower(c);
        } else if (c == ' ' || c == '_' || c == '-') {
            out += '-';
        }
        // all other chars are dropped
    }
    // strip leading/trailing hyphens
    while (out.length() > 0 && out[0] == '-')             out.remove(0, 1);
    while (out.length() > 0 && out[out.length()-1] == '-') out.remove(out.length()-1);
    if (out.length() == 0) out = "espplc";
    return out;
}

void WiFiApplyHostname() {
    applyHostnameToNetif(sanitizeHostname(GetHostName()).c_str());
}

void WiFiBeginSTA() {
    String ssid = GetSSID();
    String pass = GetSSIDPassword();
    String hostname = sanitizeHostname(GetHostName());
    WiFi.disconnect(true, true);
    delay(100);
    WiFi.mode(WIFI_STA);
    WiFi.config(INADDR_NONE, INADDR_NONE, INADDR_NONE, INADDR_NONE);
    WiFi.setHostname(hostname.c_str());
    applyHostnameToNetif(hostname.c_str());  // must be before begin() so DHCP sends it
    Log(LOG, "WiFi: connecting to %s hostname=%s\r\n", ssid.c_str(), hostname.c_str());
    WiFi.begin(ssid.c_str(), pass.c_str());
}

void WiFiStop() {
    WiFi.disconnect(true, false);
    WiFi.softAPdisconnect(true);
    WiFi.mode(WIFI_OFF);
    Log(LOG, "WiFi: radio off\r\n");
}

void WiFiStartAP(bool recovery) {
    SetMQTTLockout(true);
    String apSsid = sanitizeHostname(GetHostName());
    Log(LOG, "WiFi: %s AP — SSID=%s\r\n", recovery ? "recovery" : "setup", apSsid.c_str());
    if (IsAPOpen())
        Log(NOTIFY_FORCE, "WiFi: AP is OPEN (no password) after reset — save WiFi settings to secure it\r\n");
    else
        // FORCE: must reach the serial port at any log level — it's how you
        // find the password on a unit with a dead LCD
        Log(NOTIFY_FORCE, "WiFi: AP password — %s\r\n", GetAPPassword().c_str());
    WiFi.disconnect(true);
    delay(250);
    WiFi.mode(WIFI_AP);
    delay(250);
    WiFi.setHostname(apSsid.c_str());
    String apPass = GetAPPassword();   // empty = open network
    if (!WiFi.softAP(apSsid.c_str(), apPass.length() ? apPass.c_str() : nullptr))
        Log(ERROR, "WiFi: softAP() FAILED — SSID=%s pass_len=%u\r\n",
            apSsid.c_str(), (unsigned)apPass.length());
    Log(LOG, "WiFi: AP IP %s\r\n", WiFi.softAPIP().toString().c_str());
    DisplaySetAPMode(true, apSsid.c_str());
    DisplayBrightnes(25);
    DisplayAPInfo(apSsid.c_str());
}

// ── Neighbor discovery ────────────────────────────────────────────────────────
static NeighborEntry _neighbors[NEIGHBOR_MAX];
static int           _neighborCount = 0;

void NeighborScan() {
    _neighborCount = 0;
    String selfHost = sanitizeHostname(GetHostName());
    int n = MDNS.queryService("http", "tcp");
    for (int i = 0; i < n && _neighborCount < NEIGHBOR_MAX; i++) {
        String h = MDNS.hostname(i);
        String hLow = h; hLow.toLowerCase();
        if (hLow == selfHost) continue;
        if (!hLow.startsWith("espplc")) continue;
        strlcpy(_neighbors[_neighborCount].name, h.c_str(),                    48);
        strlcpy(_neighbors[_neighborCount].ip,   MDNS.address(i).toString().c_str(), 16);
        _neighborCount++;
    }
    Log(LOG, "Neighbors: found %d\r\n", _neighborCount);
}

int NeighborCount() { return _neighborCount; }
const NeighborEntry* NeighborGet(int i) {
    if (i < 0 || i >= _neighborCount) return nullptr;
    return &_neighbors[i];
}

char GetWiFisetupMode(void) {
    return (char)GetWiFiMode();
}

String GetIPStr() { return NetIPStr(); }

String GetSanitizedHostname() { return sanitizeHostname(GetHostName()); }

// Empty string = open AP (after a reset with openAP, see IsAPOpen()).
String GetAPPassword() {
    if (IsAPOpen()) return String();
    byte mac[6];
    NetMacBytes(mac);
    char buf[9];  // 8 hex chars — WPA2 minimum is 8
    snprintf(buf, sizeof(buf), "%02X%02X%02X%02X", mac[2], mac[3], mac[4], mac[5]);
    return String(buf);
}

#include "NetManager.h"
#include "EthHAL.h"
#include "NetConfig.h"
#include <WiFi.h>
#include <ESPmDNS.h>
#include <esp_mac.h>
#include "WifiControl/WifiConfig.h"
#include "FileSystem/FSInterface.h"
#include "Functions.h"
#include "MQTT.h"
#include "Devices/StatusLED.h"
#include "Devices/Log.h"
#include "Display/Display.h"

#define WIFI_STA_TIMEOUT_MS   30000UL                // STA connect window
#define AP_RECOVERY_MS        (5UL * 60UL * 1000UL)  // recovery AP idle -> restart
#define WIFI_LOST_REBOOT_MS   (5UL * 60UL * 1000UL)  // on Wi-Fi fallback, lost this long -> restart

static NetLink  _link        = NET_NONE;
static bool     _recoveryAP  = false;
static uint32_t _stateSince  = 0;      // millis() of the last state change
static uint32_t _ethLostSince = 0;     // ETH without IP, while on ETH
static uint32_t _wifiLostSince = 0;    // Wi-Fi station disconnected, while on Wi-Fi
static bool     _netAnnounced = false; // modules / mDNS started once

static void _setLink(NetLink l) {
    if (l != _link) {
        _link = l;
        _stateSince = millis();
    }
}

// First time any link is up: mDNS, modules, neighbour scan (once per boot).
// mDNS runs on every predefined interface (ETH_DEF, WIFI_STA_DEF, WIFI_AP_DEF).
static void _announce() {
    if (_netAnnounced) return;
    _netAnnounced = true;
    String host = GetSanitizedHostname();
    if (MDNS.begin(host.c_str())) {
        MDNS.addService("http", "tcp", 80);
        Log(LOG, "[%lus] NET: mDNS http://%s.local\r\n", millis() / 1000UL, host.c_str());
    } else {
        Log(ERROR, "[%lus] NET: mDNS failed\r\n", millis() / 1000UL);
    }
    WiFiOK();          // modules.startNetwork()
    NeighborScan();
}

static void _mqttAllow() {
    if (GetMQTTEnabled() && GetMQTTIP().length()) SetMQTTLockout(false);
}

static void _enterEth() {
    _setLink(NET_ETH);
    _recoveryAP = false;
    _ethLostSince = 0;
    Log(LOG, "[%lus] NET: on Ethernet — IP %s (%u Mbps)\r\n", millis() / 1000UL, EthLocalIP().toString().c_str(), EthSpeedMbps());
    DisplaySetAPMode(false, nullptr);
    _mqttAllow();
    _announce();
}

static void _enterWifi() {
    _setLink(NET_WIFI);
    _wifiLostSince = 0;
    WiFiApplyHostname();
    Log(LOG, "[%lus] NET: on Wi-Fi — IP %s RSSI %d\r\n", millis() / 1000UL, WiFi.localIP().toString().c_str(), (int)WiFi.RSSI());
    _mqttAllow();
    _announce();
}

static void _enterAP(bool recovery) {
    _recoveryAP = recovery;
    _setLink(NET_AP);
    WiFiStartAP(recovery);
    _announce();
}

// No usable Ethernet: Wi-Fi station if configured, otherwise the setup AP.
static void _startFallback() {
    if (GetWiFiMode() == WIFI_STA_MODE && GetSSID().length()) {
        Log(NOTIFY, "[%lus] NET: no Ethernet IP — starting Wi-Fi station\r\n", millis() / 1000UL);
        SetLEDStatus(WIFI_CONNECTING, 250);
        WiFiBeginSTA();
        _setLink(NET_WIFI_CONN);
    } else {
        Log(NOTIFY, "[%lus] NET: no Ethernet IP and Wi-Fi not configured — setup AP\r\n", millis() / 1000UL);
        _enterAP(false);
    }
}

void NetStart() {
    const NetConfig& c = GetNetConfig();
    EthIpConfig ip;
    ip.dhcp = c.ethDhcp;
    if (!c.ethDhcp) {
        ip.ip.fromString(c.ip);
        ip.mask.fromString(c.mask);
        if (*c.gw)   ip.gw.fromString(c.gw);
        if (*c.dns1) ip.dns1.fromString(c.dns1);
        if (*c.dns2) ip.dns2.fromString(c.dns2);
    }
    String host = GetSanitizedHostname();
    EthStart(host.c_str(), ip);

    // Wait for Ethernet up to the fallback timeout
    DisplayLog("ETH: waiting for link");
    uint32_t t = millis();
    while (!EthHasIP() && millis() - t < (uint32_t)c.wifiFallbackS * 1000UL) {
        LEDUpdate();
        delay(20);
    }
    if (EthHasIP()) { _enterEth(); return; }

    _startFallback();
    // Boot keeps the old blocking behaviour for the station connect
    if (_link == NET_WIFI_CONN) {
        t = millis();
        while (WiFi.status() != WL_CONNECTED && millis() - t < WIFI_STA_TIMEOUT_MS) {
            LEDUpdate();
            delay(20);
            if (EthHasIP()) break;           // cable plugged in meanwhile
        }
        if (EthHasIP())                          { WiFiStop(); _enterEth(); }
        else if (WiFi.status() == WL_CONNECTED)  _enterWifi();
        else {
            Log(ERROR, "[%lus] NET: Wi-Fi station timed out — recovery AP\r\n", millis() / 1000UL);
            DisplayLog("WiFi failed — AP mode");
            _enterAP(true);
        }
    }
}

void NetLoop() {
    const NetConfig& c = GetNetConfig();
    uint32_t now = millis();
    bool ethUp     = EthHasIP();
    bool ethStable = ethUp && (now - EthIPSinceMs() >= (uint32_t)c.ethHoldoffS * 1000UL);

    switch (_link) {
    case NET_NONE:
        if (ethUp) _enterEth();
        break;

    case NET_ETH:
        if (ethUp) { _ethLostSince = 0; break; }
        if (!_ethLostSince) {
            _ethLostSince = now;
            Log(ERROR, "[%lus] NET: Ethernet lost — Wi-Fi fallback in %us\r\n", millis() / 1000UL, c.wifiFallbackS);
        } else if (now - _ethLostSince >= (uint32_t)c.wifiFallbackS * 1000UL) {
            _startFallback();
        }
        break;

    case NET_WIFI_CONN:
        if (ethStable) {
            Log(LOG, "[%lus] NET: Ethernet back — Wi-Fi off\r\n", millis() / 1000UL);
            WiFiStop(); _enterEth();
        } else if (WiFi.status() == WL_CONNECTED) {
            _enterWifi();
        } else if (now - _stateSince > WIFI_STA_TIMEOUT_MS) {
            Log(ERROR, "[%lus] NET: Wi-Fi station timed out — recovery AP\r\n", millis() / 1000UL);
            _enterAP(true);
        }
        break;

    case NET_WIFI:
        if (ethStable) {
            Log(LOG, "[%lus] NET: Ethernet stable %us — Wi-Fi off\r\n", millis() / 1000UL, c.ethHoldoffS);
            WiFiStop(); _enterEth();
            break;
        }
        // The station reconnects by itself; restart only after a long outage
        if (WiFi.status() != WL_CONNECTED) {
            if (!_wifiLostSince) {
                _wifiLostSince = now;
                Log(ERROR, "[%lus] NET: Wi-Fi lost — reconnecting (restart after %lu min)\r\n", millis() / 1000UL, WIFI_LOST_REBOOT_MS / 60000UL);
            } else if (now - _wifiLostSince > WIFI_LOST_REBOOT_MS) {
                Log(NOTIFY_FORCE, "[%lus] NET: no network for %lu min — restarting\r\n", millis() / 1000UL, WIFI_LOST_REBOOT_MS / 60000UL);
                delay(500);
                ESP.restart();
            }
        } else if (_wifiLostSince) {
            Log(LOG, "[%lus] NET: Wi-Fi reconnected after %lus\r\n", millis() / 1000UL, (now - _wifiLostSince) / 1000);
            _wifiLostSince = 0;
        }
        break;

    case NET_AP:
        if (ethStable) {
            Log(LOG, "[%lus] NET: Ethernet stable %us — AP off\r\n", millis() / 1000UL, c.ethHoldoffS);
            WiFiStop(); _enterEth();
            break;
        }
        if (_recoveryAP) {
            // Keep the AP while someone is connected (config session in progress)
            if (WiFi.softAPgetStationNum() > 0) { _stateSince = now; break; }
            if (now - _stateSince > AP_RECOVERY_MS) {
                Log(NOTIFY, "[%lus] NET: recovery AP idle — restarting to retry\r\n", millis() / 1000UL);
                delay(100);
                ESP.restart();
            }
        }
        break;
    }
}

NetLink NetActive()       { return _link; }
bool    NetIsUp()         { return _link == NET_ETH || _link == NET_WIFI; }
bool    NetIsAP()         { return _link == NET_AP; }
bool    NetIsRecoveryAP() { return _link == NET_AP && _recoveryAP; }

const char* NetLinkName() {
    switch (_link) {
    case NET_ETH:       return "Ethernet";
    case NET_WIFI:      return "Wi-Fi";
    case NET_WIFI_CONN: return "Wi-Fi (connecting)";
    case NET_AP:        return _recoveryAP ? "AP (recovery)" : "AP (setup)";
    default:            return "none";
    }
}

IPAddress NetLocalIP() {
    switch (_link) {
    case NET_ETH:  return EthLocalIP();
    case NET_WIFI: return WiFi.localIP();
    case NET_AP:   return WiFi.softAPIP();
    default:       return IPAddress((uint32_t)0);
    }
}

String  NetIPStr() { return NetLocalIP().toString(); }
int32_t NetRSSI()  { return _link == NET_WIFI ? WiFi.RSSI() : 0; }

void NetMacBytes(uint8_t mac[6]) {
    esp_read_mac(mac, ESP_MAC_WIFI_STA);   // valid before Wi-Fi starts
}

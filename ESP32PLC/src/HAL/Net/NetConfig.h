#pragma once
// Ethernet / link-failover settings, NVS namespace "eth".
// Wi-Fi settings stay in namespace "wifi" (FileSystem/FSInterface).

#include <Arduino.h>

#define NET_WIFI_FALLBACK_S_DEFAULT  15   // ETH without IP this long -> start Wi-Fi
#define NET_ETH_HOLDOFF_S_DEFAULT    30   // ETH stable this long -> drop Wi-Fi fallback

struct NetConfig {
    bool     ethDhcp = true;
    char     ip[16]   = "";
    char     mask[16] = "255.255.255.0";
    char     gw[16]   = "";
    char     dns1[16] = "";
    char     dns2[16] = "";
    uint16_t wifiFallbackS = NET_WIFI_FALLBACK_S_DEFAULT;
    uint16_t ethHoldoffS   = NET_ETH_HOLDOFF_S_DEFAULT;
};

const NetConfig& GetNetConfig();          // loaded once, cached
void             NetConfigLoad();
// Validates (dotted IPv4, timeouts 1..3600 s); returns false + reason on error.
bool             SaveNetConfig(const NetConfig& c, String* err = nullptr);
void             NetConfigClear();        // network / factory reset

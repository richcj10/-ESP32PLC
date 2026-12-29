#pragma once
// Network manager — Ethernet primary, Wi-Fi fallback.
//
//  Boot: Ethernet starts; wait up to the Wi-Fi fallback timeout (default 15 s)
//        for an Ethernet IP. None -> Wi-Fi station (if configured) or setup AP.
//  ETH lost for the fallback timeout  -> Wi-Fi station / setup AP.
//  On Wi-Fi or AP, ETH back and stable for the hold-off (default 30 s)
//        -> Wi-Fi off, back to Ethernet.
//  Wi-Fi station can't connect in 30 s (ETH also down) -> recovery AP; restarts
//        after 5 min without clients (same as before Ethernet).
//  No setup AP while Ethernet has an IP.

#include <Arduino.h>
#include <IPAddress.h>

enum NetLink : uint8_t {
    NET_NONE = 0,     // no usable link yet
    NET_ETH,          // Ethernet
    NET_WIFI,         // Wi-Fi station connected
    NET_WIFI_CONN,    // Wi-Fi station connecting
    NET_AP,           // setup / recovery access point
};

void        NetStart();           // blocking: until a link is up or an AP is running
void        NetLoop();            // call from loop()

NetLink     NetActive();
bool        NetIsUp();            // ETH or Wi-Fi station with an IP (not AP)
bool        NetIsAP();
bool        NetIsRecoveryAP();
const char* NetLinkName();        // "Ethernet", "Wi-Fi", "AP", ...
IPAddress   NetLocalIP();
String      NetIPStr();
int32_t     NetRSSI();            // Wi-Fi only, 0 otherwise
void        NetMacBytes(uint8_t mac[6]);   // stable device MAC (Wi-Fi STA base MAC)

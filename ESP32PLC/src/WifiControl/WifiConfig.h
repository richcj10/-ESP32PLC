#ifndef WIFICONFIG_H
#define  WIFICONFIG_H

#include <Arduino.h>

#define WIFI_STA_MODE 1
#define WIFI_AP_MODE 2

// Wi-Fi primitives — the link policy (Ethernet primary, Wi-Fi fallback) lives in
// HAL/Net/NetManager. These only drive the radio.
void WiFiBeginSTA();                 // non-blocking connect with the saved SSID
void WiFiStartAP(bool recovery);     // setup AP (recovery = STA failed)
void WiFiStop();                     // radio off
void WiFiApplyHostname();            // re-apply hostname to the STA netif

char   GetWiFisetupMode(void);       // saved Wi-Fi mode (STA/AP)
String GetIPStr();                   // address of the active link
String GetAPPassword();
String GetSanitizedHostname();

#define NEIGHBOR_MAX 8
struct NeighborEntry { char name[48]; char ip[16]; };

void                 NeighborScan();
int                  NeighborCount();
const NeighborEntry* NeighborGet(int i);

#endif

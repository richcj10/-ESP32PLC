#pragma once
// Ethernet HAL — drives the S31 EMAC directly through ESP-IDF (esp_eth + esp_netif).
//
// Arduino core 4.0.0's ETH library only supports RGMII on the S31, so this
// module builds the MAC/PHY from the board profile (src/HAL/Board.h):
//   CoreBoard  RGMII + YT8531 (gigabit)
//   PLC PCB    RMII 10/100 (PHY chip and clock source from the profile)
// Arduino networking (WiFiClient, AsyncWebServer, PubSubClient, ArduinoOTA,
// mDNS) works on top: they use lwIP sockets, which route over this interface.

#include <Arduino.h>
#include <IPAddress.h>

struct EthIpConfig {
    bool      dhcp = true;
    IPAddress ip, mask, gw, dns1, dns2;   // used when dhcp == false
};

bool      EthStart(const char* hostname, const EthIpConfig& cfg);  // once, at boot
bool      EthStarted();
bool      EthLinkUp();          // PHY reports link
bool      EthHasIP();           // link up and an address assigned (DHCP lease or static)
uint32_t  EthIPSinceMs();       // millis() when EthHasIP() last became true (0 = not up)

IPAddress EthLocalIP();
IPAddress EthSubnet();
IPAddress EthGateway();
IPAddress EthDNS(uint8_t i = 0);
uint16_t  EthSpeedMbps();       // 10 / 100 / 1000, 0 = no link
bool      EthFullDuplex();
String    EthMacStr();
const char* EthPhyName();

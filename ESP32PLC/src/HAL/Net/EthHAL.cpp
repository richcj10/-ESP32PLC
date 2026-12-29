#include "EthHAL.h"
#include "HAL/Board.h"
#include "Devices/Log.h"

#include <esp_eth.h>
#include <esp_eth_mac_esp.h>
#include <esp_eth_phy.h>
#include <esp_netif.h>
#include <esp_event.h>
#include <lwip/ip4_addr.h>

static esp_eth_handle_t _eth    = nullptr;
static esp_netif_t*     _netif  = nullptr;
static bool             _started = false;
static volatile bool    _link    = false;
static volatile bool    _gotIP   = false;     // DHCP lease (dynamic mode)
static bool             _dhcp    = true;
static uint32_t         _ipSince = 0;
static uint8_t          _mac[6]  = {};

// ── PHY specific setup ───────────────────────────────────────────────────────

#if BOARD_ETH_PHY == ETH_PHY_KIND_YT8531
// YT8531 on RGMII: re-enable autonegotiation (the generic driver's reset turns it
// off) and set ~2 ns RX/TX clock delays. Same values as the IDF bring-up that
// gave 1000/Full on the CoreBoard (TX delay 13 x 150 ps).
static esp_err_t _phyRegWrite(uint32_t reg, uint32_t val) {
    esp_eth_phy_reg_rw_data_t d = { .reg_addr = reg, .reg_value_p = &val };
    return esp_eth_ioctl(_eth, ETH_CMD_WRITE_PHY_REG, &d);
}
static esp_err_t _phyRegRead(uint32_t reg, uint32_t* val) {
    esp_eth_phy_reg_rw_data_t d = { .reg_addr = reg, .reg_value_p = val };
    return esp_eth_ioctl(_eth, ETH_CMD_READ_PHY_REG, &d);
}
static esp_err_t _yt8531Ext(uint32_t extReg, uint32_t clearMask, uint32_t setBits) {
    uint32_t v = 0;
    esp_err_t e;
    if ((e = _phyRegWrite(0x1E, extReg)) != ESP_OK) return e;   // EXT address
    if ((e = _phyRegRead(0x1F, &v)) != ESP_OK)      return e;   // EXT data
    v = (v & ~clearMask) | setBits;
    return _phyRegWrite(0x1F, v);
}
static bool _phySpecificInit() {
    bool an = true;
    if (esp_eth_ioctl(_eth, ETH_CMD_S_AUTONEGO, &an) != ESP_OK) return false;
    if (_yt8531Ext(0xA001, 0, (1U << 8)) != ESP_OK) return false;                    // RX ~2 ns
    if (_yt8531Ext(0xA003, 0x00FFU, (13U << 4) | 13U) != ESP_OK) return false;       // TX 13 steps
    Log(LOG, "ETH: YT8531 RGMII delays set (RX ~2 ns, TX 13 x 150 ps)\r\n");
    return true;
}
#else
static bool _phySpecificInit() { return true; }
#endif

// ── Events ───────────────────────────────────────────────────────────────────

static void _onEth(void*, esp_event_base_t, int32_t id, void*) {
    switch (id) {
    case ETHERNET_EVENT_CONNECTED: {
        _link = true;
        eth_speed_t sp = ETH_SPEED_10M; eth_duplex_t dx = ETH_DUPLEX_HALF;
        esp_eth_ioctl(_eth, ETH_CMD_G_SPEED, &sp);
        esp_eth_ioctl(_eth, ETH_CMD_G_DUPLEX_MODE, &dx);
        Log(LOG, "[%lus] ETH: link up %u Mbps %s\r\n", millis() / 1000UL, EthSpeedMbps(), dx == ETH_DUPLEX_FULL ? "full" : "half");
        if (!_dhcp) _ipSince = millis();          // static address is usable on link
        break;
    }
    case ETHERNET_EVENT_DISCONNECTED:
        _link = false; _gotIP = false; _ipSince = 0;
        Log(ERROR, "[%lus] ETH: link down\r\n", millis() / 1000UL);
        break;
    default: break;
    }
}

static void _onIP(void*, esp_event_base_t, int32_t id, void* data) {
    if (id == IP_EVENT_ETH_GOT_IP) {
        auto* e = (ip_event_got_ip_t*)data;
        if (e->esp_netif != _netif) return;
        _gotIP = true;
        _ipSince = millis();
        Log(LOG, "[%lus] ETH: IP " IPSTR "  mask " IPSTR "  gw " IPSTR "\r\n",
            millis() / 1000UL, IP2STR(&e->ip_info.ip), IP2STR(&e->ip_info.netmask), IP2STR(&e->ip_info.gw));
    } else if (id == IP_EVENT_ETH_LOST_IP) {
        _gotIP = false; _ipSince = 0;
        Log(ERROR, "ETH: lost IP\r\n");
    }
}

// ── Start ────────────────────────────────────────────────────────────────────

static void _setDns(esp_netif_dns_type_t type, const IPAddress& a) {
    if (a == IPAddress((uint32_t)0)) return;
    esp_netif_dns_info_t d = {};
    d.ip.type = ESP_IPADDR_TYPE_V4;
    d.ip.u_addr.ip4.addr = (uint32_t)a;
    esp_netif_set_dns_info(_netif, type, &d);
}

bool EthStart(const char* hostname, const EthIpConfig& cfg) {
    if (_started) return true;
    _dhcp = cfg.dhcp;

    // Network stack and default event loop (idempotent; WiFi does the same)
    esp_netif_init();
    esp_err_t e = esp_event_loop_create_default();
    if (e != ESP_OK && e != ESP_ERR_INVALID_STATE) { Log(ERROR, "ETH: event loop failed %d\r\n", e); return false; }

    // MAC
    eth_esp32_emac_config_t emac = ETH_ESP32_EMAC_DEFAULT_CONFIG();
    emac.smi_gpio.mdc_num  = PIN_ETH_MDC;
    emac.smi_gpio.mdio_num = PIN_ETH_MDIO;
#if BOARD_ETH_IF == ETH_IF_RMII
    emac.interface = EMAC_DATA_INTERFACE_RMII;
    emac.clock_config.rmii.clock_mode = (BOARD_ETH_RMII_CLK == ETH_RMII_CLK_OUT) ? EMAC_CLK_OUT : EMAC_CLK_EXT_IN;
    emac.clock_config.rmii.clock_gpio = PIN_ETH_RMII_CLK;
    emac.emac_dataif_gpio.rmii.tx_en_num  = PIN_ETH_RMII_TX_EN;
    emac.emac_dataif_gpio.rmii.txd0_num   = PIN_ETH_RMII_TXD0;
    emac.emac_dataif_gpio.rmii.txd1_num   = PIN_ETH_RMII_TXD1;
    emac.emac_dataif_gpio.rmii.crs_dv_num = PIN_ETH_RMII_CRS_DV;
    emac.emac_dataif_gpio.rmii.rxd0_num   = PIN_ETH_RMII_RXD0;
    emac.emac_dataif_gpio.rmii.rxd1_num   = PIN_ETH_RMII_RXD1;
    emac.clock_config_out_in.rmii.clock_mode = EMAC_CLK_EXT_IN;
    emac.clock_config_out_in.rmii.clock_gpio = -1;
#endif
    // RGMII: IDF's S31 default already matches the CoreBoard pins (8-19).

    eth_mac_config_t macCfg = ETH_MAC_DEFAULT_CONFIG();
    esp_eth_mac_t* mac = esp_eth_mac_new_esp32(&emac, &macCfg);
    if (!mac) { Log(ERROR, "ETH: MAC create failed\r\n"); return false; }

    // PHY
    eth_phy_config_t phyCfg = ETH_PHY_DEFAULT_CONFIG();
    phyCfg.phy_addr       = BOARD_ETH_PHY_ADDR;
    phyCfg.reset_gpio_num = PIN_ETH_PHY_RST;
    esp_eth_phy_t* phy = esp_eth_phy_new_generic(&phyCfg);
    if (!phy) { Log(ERROR, "ETH: PHY create failed\r\n"); mac->del(mac); return false; }

    esp_eth_config_t ethCfg = ETH_DEFAULT_CONFIG(mac, phy);
    if ((e = esp_eth_driver_install(&ethCfg, &_eth)) != ESP_OK) {
        Log(ERROR, "ETH: driver install failed %d\r\n", e);
        phy->del(phy); mac->del(mac); _eth = nullptr;
        return false;
    }
    if (!_phySpecificInit()) Log(ERROR, "ETH: PHY specific init failed\r\n");
    esp_eth_ioctl(_eth, ETH_CMD_G_MAC_ADDR, _mac);

    // Netif. Key "ETH_DEF" so mDNS picks the interface up automatically.
    esp_netif_config_t nifCfg = ESP_NETIF_DEFAULT_ETH();
    _netif = esp_netif_new(&nifCfg);
    if (!_netif) { Log(ERROR, "ETH: netif create failed\r\n"); return false; }
    if (hostname && *hostname) esp_netif_set_hostname(_netif, hostname);

    if (!cfg.dhcp) {
        esp_netif_dhcpc_stop(_netif);
        esp_netif_ip_info_t ip = {};
        ip.ip.addr      = (uint32_t)cfg.ip;
        ip.netmask.addr = (uint32_t)cfg.mask;
        ip.gw.addr      = (uint32_t)cfg.gw;
        if ((e = esp_netif_set_ip_info(_netif, &ip)) != ESP_OK)
            Log(ERROR, "ETH: static IP set failed %d\r\n", e);
        _setDns(ESP_NETIF_DNS_MAIN,   cfg.dns1);
        _setDns(ESP_NETIF_DNS_BACKUP, cfg.dns2);
        Log(LOG, "ETH: static %s / %s gw %s\r\n", cfg.ip.toString().c_str(),
            cfg.mask.toString().c_str(), cfg.gw.toString().c_str());
    }

    esp_netif_attach(_netif, esp_eth_new_netif_glue(_eth));
    esp_event_handler_register(ETH_EVENT, ESP_EVENT_ANY_ID, &_onEth, nullptr);
    esp_event_handler_register(IP_EVENT, IP_EVENT_ETH_GOT_IP, &_onIP, nullptr);
    esp_event_handler_register(IP_EVENT, IP_EVENT_ETH_LOST_IP, &_onIP, nullptr);

    if ((e = esp_eth_start(_eth)) != ESP_OK) { Log(ERROR, "ETH: start failed %d\r\n", e); return false; }
    _started = true;
    Log(LOG, "ETH: started (%s, %s, MAC %s)\r\n", BOARD_NAME, EthPhyName(), EthMacStr().c_str());
    return true;
}

// ── Accessors ────────────────────────────────────────────────────────────────

bool     EthStarted()   { return _started; }
bool     EthLinkUp()    { return _link; }
bool     EthHasIP()     { return _link && (_dhcp ? _gotIP : true); }
uint32_t EthIPSinceMs() { return EthHasIP() ? _ipSince : 0; }

static esp_netif_ip_info_t _info() {
    esp_netif_ip_info_t i = {};
    if (_netif) esp_netif_get_ip_info(_netif, &i);
    return i;
}
IPAddress EthLocalIP() { return IPAddress(_info().ip.addr); }
IPAddress EthSubnet()  { return IPAddress(_info().netmask.addr); }
IPAddress EthGateway() { return IPAddress(_info().gw.addr); }
IPAddress EthDNS(uint8_t i) {
    esp_netif_dns_info_t d = {};
    if (!_netif || esp_netif_get_dns_info(_netif, i ? ESP_NETIF_DNS_BACKUP : ESP_NETIF_DNS_MAIN, &d) != ESP_OK)
        return IPAddress((uint32_t)0);
    return IPAddress(d.ip.u_addr.ip4.addr);
}

uint16_t EthSpeedMbps() {
    if (!_link || !_eth) return 0;
    eth_speed_t sp = ETH_SPEED_10M;
    esp_eth_ioctl(_eth, ETH_CMD_G_SPEED, &sp);
    switch (sp) {
    case ETH_SPEED_10M:  return 10;
    case ETH_SPEED_100M: return 100;
#if CONFIG_SOC_EMAC_SUPPORT_1000M
    case ETH_SPEED_1000M: return 1000;
#endif
    default: return 0;
    }
}

bool EthFullDuplex() {
    if (!_link || !_eth) return false;
    eth_duplex_t dx = ETH_DUPLEX_HALF;
    esp_eth_ioctl(_eth, ETH_CMD_G_DUPLEX_MODE, &dx);
    return dx == ETH_DUPLEX_FULL;
}

String EthMacStr() {
    char b[18];
    snprintf(b, sizeof(b), "%02X:%02X:%02X:%02X:%02X:%02X", _mac[0], _mac[1], _mac[2], _mac[3], _mac[4], _mac[5]);
    return String(b);
}

const char* EthPhyName() {
#if BOARD_ETH_PHY == ETH_PHY_KIND_YT8531
    return "YT8531 RGMII";
#else
    return "802.3 RMII";
#endif
}

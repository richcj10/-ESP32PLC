#include "NetConfig.h"
#include <Preferences.h>
#include <IPAddress.h>
#include "Devices/Log.h"

static NetConfig _cfg;
static bool      _loaded = false;

void NetConfigLoad() {
    Preferences p;
    p.begin("eth", true);
    _cfg = NetConfig();                         // defaults
    if (p.isKey("dhcp")) {
        _cfg.ethDhcp = p.getBool("dhcp", true);
        p.getString("ip",   _cfg.ip,   sizeof(_cfg.ip));
        p.getString("mask", _cfg.mask, sizeof(_cfg.mask));
        p.getString("gw",   _cfg.gw,   sizeof(_cfg.gw));
        p.getString("dns1", _cfg.dns1, sizeof(_cfg.dns1));
        p.getString("dns2", _cfg.dns2, sizeof(_cfg.dns2));
        _cfg.wifiFallbackS = p.getUShort("wfb", NET_WIFI_FALLBACK_S_DEFAULT);
        _cfg.ethHoldoffS   = p.getUShort("hold", NET_ETH_HOLDOFF_S_DEFAULT);
    }
    p.end();
    _loaded = true;
    Log(LOG, "NVS: ETH %s%s%s, Wi-Fi fallback %us, ETH hold-off %us\r\n",
        _cfg.ethDhcp ? "DHCP" : "static ", _cfg.ethDhcp ? "" : _cfg.ip, "",
        _cfg.wifiFallbackS, _cfg.ethHoldoffS);
}

const NetConfig& GetNetConfig() {
    if (!_loaded) NetConfigLoad();
    return _cfg;
}

static bool _validIp(const char* s, bool allowEmpty) {
    if (!s || !*s) return allowEmpty;
    IPAddress a;
    return a.fromString(s);
}

bool SaveNetConfig(const NetConfig& c, String* err) {
    auto fail = [&](const char* m) { if (err) *err = m; return false; };
    if (!c.ethDhcp) {
        if (!_validIp(c.ip, false))   return fail("invalid IP address");
        if (!_validIp(c.mask, false)) return fail("invalid subnet mask");
        if (!_validIp(c.gw, true))    return fail("invalid gateway");
    }
    if (!_validIp(c.dns1, true) || !_validIp(c.dns2, true)) return fail("invalid DNS server");
    if (c.wifiFallbackS < 1 || c.wifiFallbackS > 3600) return fail("Wi-Fi fallback must be 1-3600 s");
    if (c.ethHoldoffS < 1 || c.ethHoldoffS > 3600)     return fail("Ethernet hold-off must be 1-3600 s");

    Preferences p;
    p.begin("eth", false);
    p.putBool("dhcp", c.ethDhcp);
    p.putString("ip",   c.ip);
    p.putString("mask", c.mask);
    p.putString("gw",   c.gw);
    p.putString("dns1", c.dns1);
    p.putString("dns2", c.dns2);
    p.putUShort("wfb",  c.wifiFallbackS);
    p.putUShort("hold", c.ethHoldoffS);
    p.end();
    _cfg = c;
    _loaded = true;
    Log(LOG, "NVS: ETH settings saved (%s)\r\n", c.ethDhcp ? "DHCP" : c.ip);
    return true;
}

void NetConfigClear() {
    Preferences p;
    p.begin("eth", false);
    p.clear();
    p.end();
    _cfg = NetConfig();
    _loaded = true;
}

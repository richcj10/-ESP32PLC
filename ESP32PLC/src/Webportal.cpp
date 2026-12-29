#include <ArduinoJson.h>
#include <LittleFS.h>
#include <Preferences.h>
#include <AsyncTCP.h>
#include <ESPAsyncWebServer.h>
#include <DNSServer.h>
#include "FileSystem/FSInterface.h"
#include "WifiControl/WifiConfig.h"
#include <ESPmDNS.h>
#include "Sensors.h"
#include "Define.h"
#include "Functions.h"
#include "Remote/FwUpdater.h"
#include "Remote/MasterController.h"
#include "HAL/Digital/Digital.h"
#include "HAL/DeviceConfig.h"
#include "Modules/ModuleManager.h"
#include "MQTT.h"
#include "FwVersion.h"
#include "ControlTask.h"

#include "Devices/Log.h"
#include <esp_heap_caps.h>
#include <nvs.h>
#include <WiFi.h>
#include "HAL/Board.h"
#include "HAL/Net/NetManager.h"
#include "HAL/Net/EthHAL.h"
#include "HAL/Net/NetConfig.h"

// ArduinoJson allocator that uses PSRAM so large device configs don't
// exhaust internal DRAM.  Falls back to internal heap if PSRAM is full.
struct SpiRamAllocator {
    void* allocate(size_t size) {
        void* p = heap_caps_malloc(size, MALLOC_CAP_SPIRAM);
        return p ? p : malloc(size);
    }
    void deallocate(void* ptr) { heap_caps_free(ptr); }
};
using SpiRamJsonDocument = BasicJsonDocument<SpiRamAllocator>;

#define HTTP_PORT 80

AsyncWebServer server(HTTP_PORT);
AsyncWebSocket ws("/ws");

unsigned long LastTime = 0;

// WebSocket is server -> browser only (log lines, FW progress); incoming frames are ignored.
void onWsEvent(AsyncWebSocket* server, AsyncWebSocketClient* client,
               AwsEventType type, void* arg, uint8_t* data, size_t len) {
  (void)arg; (void)data; (void)len;
  if (type == WS_EVT_CONNECT) {
    Log(NOTIFY, "ws[%s][%u] connect", server->url(), client->id());
    client->ping();
  } else if (type == WS_EVT_DISCONNECT) {
    Log(NOTIFY, "ws[%s][%u] disconnect", server->url(), client->id());
  } else if (type == WS_EVT_ERROR) {
    Log(ERROR, "WS Error");
  }
}

/* ── WebSocket FW progress event ────────────────────────────────────────── */

void WebFwProgressSend(uint8_t percent, bool done, bool success, const char *msg) {
    char buf[160];
    int n = snprintf(buf, sizeof(buf),
        "{\"Type\":20,\"FW_PROG\":%u,\"FW_DONE\":%s,\"FW_OK\":%s",
        percent, done ? "true" : "false", success ? "true" : "false");
    if (msg && msg[0])
        snprintf(buf + n, sizeof(buf) - n, ",\"FW_MSG\":\"%s\"}", msg);
    else
        strncat(buf, "}", sizeof(buf) - strlen(buf) - 1);
    // In-progress updates are lossy (the page also polls /fw/list); never let them
    // push the WebSocket queue into overflow. The final (done) message always goes.
    if (!done && !ws.availableForWriteAll()) return;
    ws.textAll(buf);
}

/* ── FW upload context (one upload at a time) ───────────────────────────── */

static struct {
    uint8_t *hexBuf  = nullptr;
    size_t   hexCap  = 0;
    size_t   hexLen  = 0;
    uint8_t  slaveId = 0;
    uint8_t  slot    = FW_SLOT_APP;   /* ?slot=blupd → bootloader updater image */
    bool     isHex   = false;
    bool     ok      = false;
    bool     aborted = false; /* set on size violation or alloc failure */
    bool     writeOk = true;  /* cleared on any LittleFS write error    */
    char     msg[80] = {};
} fwUp;

static void _onFwUpload(AsyncWebServerRequest *req,
                        const String &filename, size_t index,
                        uint8_t *data, size_t len, bool final)
{
    if (index == 0) {
        String idStr  = req->hasParam("id") ? req->getParam("id")->value() : "0";
        fwUp.slaveId  = (uint8_t)idStr.toInt();
        fwUp.slot     = (req->hasParam("slot") && req->getParam("slot")->value() == "blupd")
                        ? FW_SLOT_BL_UPDATER : FW_SLOT_APP;
        fwUp.isHex    = filename.endsWith(".hex") || (len > 0 && data[0] == ':');
        fwUp.ok       = false;
        fwUp.aborted  = false;
        fwUp.writeOk  = true;
        fwUp.hexLen   = 0;
        fwUp.msg[0]   = '\0';

        Log(LOG, "FwUpload: start — file=%s id=%u type=%s contentLen=%u\r\n",
            filename.c_str(), (unsigned)fwUp.slaveId,
            fwUp.isHex ? "HEX" : "BIN",
            (unsigned)req->contentLength());

        /* Size guard for raw binary — hex files are parsed after receipt */
        if (!fwUp.isHex && req->contentLength() > FW_MAX_BIN_SIZE) {
            fwUp.aborted = true;
            snprintf(fwUp.msg, sizeof(fwUp.msg),
                     "File too large (%u B, max %u B)",
                     (unsigned)req->contentLength(), FW_MAX_BIN_SIZE);
            Log(ERROR, "FwUpload: %s\r\n", fwUp.msg);
            return;
        }

        if (fwUp.isHex) {
            if (!fwUp.hexBuf) {
                fwUp.hexBuf = (uint8_t *)ps_malloc(FW_MAX_HEX_SIZE);
                if (!fwUp.hexBuf) fwUp.hexBuf = (uint8_t *)malloc(FW_MAX_HEX_SIZE);
                fwUp.hexCap = FW_MAX_HEX_SIZE;
            }
            if (!fwUp.hexBuf) {
                fwUp.aborted = true;
                strncpy(fwUp.msg, "Buffer alloc failed", sizeof(fwUp.msg) - 1);
                Log(ERROR, "FwUpload: HEX buffer alloc failed (heap=%u PSRAM=%u)\r\n",
                    (unsigned)ESP.getFreeHeap(), (unsigned)ESP.getFreePsram());
                return;
            }
            Log(LOG, "FwUpload: HEX buffer ready cap=%u\r\n", (unsigned)fwUp.hexCap);
        } else {
            fwUpdater.init();
            if (fwUp.hexBuf) { free(fwUp.hexBuf); fwUp.hexBuf = nullptr; }
            Log(LOG, "FwUpload: BIN mode — writing to %s\r\n",
                FwUpdater::fwPath(fwUp.slaveId, fwUp.slot).c_str());
        }
    }

    if (fwUp.aborted) return;

    if (fwUp.isHex) {
        if (fwUp.hexBuf && fwUp.hexLen + len <= fwUp.hexCap) {
            memcpy(fwUp.hexBuf + fwUp.hexLen, data, len);
            fwUp.hexLen += len;
        } else if (fwUp.hexBuf) {
            Log(ERROR, "FwUpload: HEX buffer overflow — hexLen=%u len=%u cap=%u\r\n",
                (unsigned)fwUp.hexLen, (unsigned)len, (unsigned)fwUp.hexCap);
        }
    } else {
        File f = LittleFS.open(FwUpdater::fwPath(fwUp.slaveId, fwUp.slot),
                               index == 0 ? "w" : "a");
        if (!f) {
            Log(ERROR, "FwUpload: LittleFS open failed at index=%u\r\n", (unsigned)index);
            fwUp.writeOk = false;
        } else {
            size_t written = f.write(data, len);
            if (written != len) {
                Log(ERROR, "FwUpload: short write — wanted=%u got=%u\r\n",
                    (unsigned)len, (unsigned)written);
                fwUp.writeOk = false;
            }
            f.close();
        }
    }

    if (final) {
        if (fwUp.aborted) {
            Log(ERROR, "FwUpload: aborted — %s\r\n", fwUp.msg);
        } else if (fwUp.isHex) {
            Log(LOG, "FwUpload: HEX received %u bytes — parsing\r\n", (unsigned)fwUp.hexLen);
            if (fwUp.hexBuf && fwUp.hexLen > 0) {
                fwUpdater.init();
                fwUp.ok = fwUpdater.storeFirmware(fwUp.slaveId, fwUp.hexBuf,
                                                   fwUp.hexLen, true, fwUp.slot);
                snprintf(fwUp.msg, sizeof(fwUp.msg),
                         fwUp.ok ? "HEX converted and stored" : "HEX parse failed");
                Log(fwUp.ok ? LOG : ERROR, "FwUpload: %s\r\n", fwUp.msg);
            } else {
                strncpy(fwUp.msg, "No HEX data received", sizeof(fwUp.msg) - 1);
                Log(ERROR, "FwUpload: no HEX data (hexBuf=%s hexLen=%u)\r\n",
                    fwUp.hexBuf ? "ok" : "null", (unsigned)fwUp.hexLen);
            }
        } else {
            fwUp.ok = fwUp.writeOk && fwUpdater.hasFirmware(fwUp.slaveId, fwUp.slot);
            if (fwUp.ok)
                snprintf(fwUp.msg, sizeof(fwUp.msg), "BIN stored (%lu B)",
                         (unsigned long)fwUpdater.firmwareSize(fwUp.slaveId, fwUp.slot));
            else if (!fwUp.writeOk)
                strncpy(fwUp.msg, "Write error — LittleFS full?", sizeof(fwUp.msg) - 1);
            else
                strncpy(fwUp.msg, "Write failed", sizeof(fwUp.msg) - 1);
            Log(fwUp.ok ? LOG : ERROR, "FwUpload: BIN final — %s\r\n", fwUp.msg);
        }
    }
}

/* Spawn a short task to reboot after the HTTP response has been flushed. */
static void _scheduleReboot() {
    xTaskCreate([](void*) { vTaskDelay(pdMS_TO_TICKS(800)); ESP.restart(); },
                "autoReboot", 1024, nullptr, 2, nullptr);
}

/* ── Remote.json upload context ─────────────────────────────────────────────── */

static struct {
    bool ok      = false;
    bool aborted = false;
    char msg[80] = {};
} remUp;

static void _onRemoteUpload(AsyncWebServerRequest *req,
                            const String& /*filename*/, size_t index,
                            uint8_t *data, size_t len, bool final)
{
    if (index == 0) {
        remUp.ok      = false;
        remUp.aborted = false;
        remUp.msg[0]  = '\0';
        if (req->contentLength() > 16384) {
            remUp.aborted = true;
            strncpy(remUp.msg, "File too large (max 16 KB)", sizeof(remUp.msg) - 1);
            return;
        }
    }
    if (remUp.aborted) return;

    File f = LittleFS.open("/Remote.json", index == 0 ? "w" : "a");
    if (!f) {
        remUp.aborted = true;
        strncpy(remUp.msg, "FS open failed", sizeof(remUp.msg) - 1);
        return;
    }
    if (f.write(data, len) != len) {
        remUp.aborted = true;
        strncpy(remUp.msg, "Write error — LittleFS full?", sizeof(remUp.msg) - 1);
    }
    f.close();

    if (final && !remUp.aborted) {
        remUp.ok = true;
        strncpy(remUp.msg, "Saved — rebooting", sizeof(remUp.msg) - 1);
        Log(NOTIFY, "Web: Remote.json uploaded (%u B)\r\n", (unsigned)(index + len));
    }
}

/* ── Config body accumulation buffer (one request at a time) ───────────────── */
static constexpr size_t CFG_BUF_SIZE = 512;
static char*  _cfgBuf    = nullptr;
static size_t _cfgBufLen = 0;

static void _cfgBodyHandler(AsyncWebServerRequest*, uint8_t *data, size_t len,
                             size_t index, size_t total) {
    if (!_cfgBuf) return;
    if (index == 0) _cfgBufLen = 0;
    if (_cfgBufLen + len < CFG_BUF_SIZE - 1) {
        memcpy(_cfgBuf + _cfgBufLen, data, len);
        _cfgBufLen += len;
    }
    if (index + len >= total) _cfgBuf[_cfgBufLen] = '\0';
}

/* ── Device config body buffer (holds full Remote.json — sized to match parser budget) */
static constexpr size_t DEV_BUF_SIZE = 65536;
static char*  _devBuf    = nullptr;
static size_t _devBufLen = 0;

static void _devBodyHandler(AsyncWebServerRequest*, uint8_t *data, size_t len,
                            size_t index, size_t total) {
    if (!_devBuf) return;
    if (index == 0) _devBufLen = 0;
    if (_devBufLen + len < DEV_BUF_SIZE - 1) {
        memcpy(_devBuf + _devBufLen, data, len);
        _devBufLen += len;
    }
    if (index + len >= total) _devBuf[_devBufLen] = '\0';
}

/* ── Captive portal ─────────────────────────────────────────────────────── */
static DNSServer _dns;
static bool      _captive = false;

// The captive portal follows the AP: it starts when the network manager opens
// the setup/recovery AP and stops when Ethernet (or Wi-Fi) takes over.
void CaptivePortalLoop() {
    bool ap = NetIsAP();
    if (ap && !_captive) {
        _dns.start(53, "*", WiFi.softAPIP());
        _captive = true;
        Log(LOG, "Web: captive portal on — DNS wildcard -> %s\r\n", WiFi.softAPIP().toString().c_str());
    } else if (!ap && _captive) {
        _dns.stop();
        _captive = false;
        Log(LOG, "Web: captive portal off\r\n");
    }
    if (_captive) _dns.processNextRequest();
}

static void _captiveRedirect(AsyncWebServerRequest *req) {
    if (!_captive) { req->send(404); return; }
    req->redirect("http://192.168.4.1/");
}

static void _scheduleRestart() {
    TimerHandle_t t = xTimerCreate("rst", pdMS_TO_TICKS(800), pdFALSE, nullptr,
        [](TimerHandle_t h) { xTimerDelete(h, 0); ESP.restart(); });
    if (t) xTimerStart(t, 0);
}

void WebStart(){
  // Allocate shared response buffers in PSRAM
  _cfgBuf  = (char*) heap_caps_malloc(CFG_BUF_SIZE,    MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!_cfgBuf)  _cfgBuf  = (char*) malloc(CFG_BUF_SIZE);
  _devBuf  = (char*) heap_caps_malloc(DEV_BUF_SIZE,    MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!_devBuf)  _devBuf  = (char*) malloc(DEV_BUF_SIZE);

  Log(DEBUG,"Web Server Start!");

  /* ── Captive portal ────────────────────────────────────────────────────
     Routes always registered; they only redirect while the AP is up
     (CaptivePortalLoop starts/stops the DNS with the AP). */
  {
    // OS-specific captive-portal detection URLs — must be before serveStatic
    server.on("/generate_204",               HTTP_GET, _captiveRedirect); // Android
    server.on("/gen_204",                    HTTP_GET, _captiveRedirect); // Android alt
    server.on("/hotspot-detect.html",        HTTP_GET, _captiveRedirect); // iOS / macOS
    server.on("/library/test/success.html",  HTTP_GET, _captiveRedirect); // iOS alt
    server.on("/ncsi.txt",                   HTTP_GET, _captiveRedirect); // Windows
    server.on("/connecttest.txt",            HTTP_GET, _captiveRedirect); // Windows 10
    server.on("/redirect",                   HTTP_GET, _captiveRedirect); // generic
    server.on("/canonical.html",             HTTP_GET, _captiveRedirect); // macOS alt
  }

  /* POST /api/reboot */
  server.on("/api/reboot", HTTP_POST, [](AsyncWebServerRequest *req) {
    req->send(200, "application/json", "{\"ok\":true,\"msg\":\"Rebooting\"}");
    _scheduleRestart();
  });

  /* POST /api/factory-reset — clears NVS + Remote.json, then reboots */
  server.on("/api/factory-reset", HTTP_POST, [](AsyncWebServerRequest *req) {
    req->send(200, "application/json", "{\"ok\":true,\"msg\":\"Factory reset — rebooting\"}");
    FactoryReset();
    _scheduleRestart();
  });

  /* GET /api/mem — heap and PSRAM usage report */
  server.on("/api/mem", HTTP_GET, [](AsyncWebServerRequest *req) {
    AsyncResponseStream *resp = req->beginResponseStream("application/json");

    multi_heap_info_t hi;
    heap_caps_get_info(&hi, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    size_t heapTotal   = hi.total_free_bytes + hi.total_allocated_bytes;
    size_t heapFree    = hi.total_free_bytes;
    size_t heapMin     = hi.minimum_free_bytes;
    size_t heapLargest = hi.largest_free_block;

    multi_heap_info_t ps;
    heap_caps_get_info(&ps, MALLOC_CAP_SPIRAM);
    size_t psTotal   = ps.total_free_bytes + ps.total_allocated_bytes;
    size_t psFree    = ps.total_free_bytes;
    size_t psMin     = ps.minimum_free_bytes;
    size_t psLargest = ps.largest_free_block;

    // NVS usage is counted in 32-byte entries (a string takes 1 + ceil(len/32))
    nvs_stats_t ns = {};
    nvs_get_stats(NULL, &ns);

    // Main-loop timing since the previous /api/mem call
    uint32_t lMax, lPeak, lAvg, lHz;
    LoopStatsRead(&lMax, &lPeak, &lAvg, &lHz);
    uint32_t cMax, cPeak, cAvg, cHz;
    ControlStatsRead(&cMax, &cPeak, &cAvg, &cHz);

    resp->printf(
      "{\"heap\":{\"total\":%u,\"free\":%u,\"min_free\":%u,\"largest_block\":%u},"
       "\"psram\":{\"total\":%u,\"free\":%u,\"min_free\":%u,\"largest_block\":%u},"
       "\"nvs\":{\"total\":%u,\"used\":%u,\"free\":%u,\"namespaces\":%u},"
       "\"loop\":{\"max_us\":%u,\"peak_us\":%u,\"avg_us\":%u,\"per_sec\":%u},"
       "\"ctrl\":{\"max_us\":%u,\"peak_us\":%u,\"avg_us\":%u,\"per_sec\":%u}}",
      heapTotal, heapFree, heapMin, heapLargest,
      psTotal,   psFree,   psMin,   psLargest,
      (unsigned)ns.total_entries, (unsigned)ns.used_entries,
      (unsigned)ns.free_entries,  (unsigned)ns.namespace_count,
      (unsigned)lMax, (unsigned)lPeak, (unsigned)lAvg, (unsigned)lHz,
      (unsigned)cMax, (unsigned)cPeak, (unsigned)cAvg, (unsigned)cHz);

    req->send(resp);
  });

  /* GET /api/version — git-derived FW and web asset versions */
  server.on("/api/version", HTTP_GET, [](AsyncWebServerRequest *req) {
    char buf[128];
    snprintf(buf, sizeof(buf),
        "{\"fw\":\"%s\",\"fw_sha\":\"%s\",\"web\":\"%s\"}",
        GetFwVersion(), GetFwSha(), GetWebVersion());
    req->send(200, "application/json", buf);
  });

  /* ── API routes first — must be before serveStatic ──────────────────── */

  /* ── Config: GET /config/wifi ──────────────────────────────────────────── */
  // Network settings + live status. Wi-Fi fields kept at the top level for
  // older pages/backups; Ethernet settings under "eth", live state under "link".
  server.on("/config/wifi", HTTP_GET, [](AsyncWebServerRequest *req) {
    Preferences p; p.begin("wifi", true);
    bool nvs = p.isKey("mode"); p.end();
    const NetConfig& nc = GetNetConfig();
    StaticJsonDocument<768> d;
    d["mode"] = GetWiFiMode();
    d["ssid"] = GetSSID();
    d["host"] = GetHostName();
    d["dhcp"] = 1;
    d["ip"]   = GetIPStr();
    d["nvs"]  = nvs;
    JsonObject e = d.createNestedObject("eth");
    e["dhcp"] = nc.ethDhcp;
    e["ip"]   = nc.ip;   e["mask"] = nc.mask; e["gw"] = nc.gw;
    e["dns1"] = nc.dns1; e["dns2"] = nc.dns2;
    e["wfb"]  = nc.wifiFallbackS;
    e["hold"] = nc.ethHoldoffS;
    JsonObject l = d.createNestedObject("link");
    l["active"]   = NetLinkName();
    l["ip"]       = NetIPStr();
    l["eth_up"]   = EthLinkUp();
    l["eth_ip"]   = EthHasIP() ? EthLocalIP().toString() : String("");
    l["eth_mask"] = EthHasIP() ? EthSubnet().toString()  : String("");
    l["eth_gw"]   = EthHasIP() ? EthGateway().toString() : String("");
    l["eth_dns"]  = EthHasIP() ? EthDNS(0).toString()    : String("");
    l["eth_mbps"] = EthSpeedMbps();
    l["eth_fd"]   = EthFullDuplex();
    l["eth_mac"]  = EthMacStr();
    l["eth_phy"]  = EthPhyName();
    l["rssi"]     = NetRSSI();
    l["board"]    = BOARD_NAME;
    String out;
    serializeJson(d, out);
    req->send(200, "application/json", out);
  });

  /* ── Config: POST /config/wifi ─────────────────────────────────────────── */
  server.on("/config/wifi", HTTP_POST,
    [](AsyncWebServerRequest *req) {
        StaticJsonDocument<640> doc;
        if (deserializeJson(doc, _cfgBuf, _cfgBufLen)) {
            req->send(400, "application/json", "{\"ok\":false,\"error\":\"invalid JSON\"}");
            return;
        }
        uint8_t    mode = doc["mode"] | (uint8_t)2;
        const char *ssid = doc["ssid"] | "";
        const char *pass = doc["pass"] | "";
        const char *host = doc["host"] | "ESP32PLC";
        if (mode == 1 && strlen(ssid) == 0) {
            req->send(400, "application/json", "{\"ok\":false,\"error\":\"STA mode requires SSID\"}");
            return;
        }
        // Optional Ethernet block — validated before anything is saved
        if (doc.containsKey("eth")) {
            JsonObject e = doc["eth"];
            NetConfig nc = GetNetConfig();
            nc.ethDhcp = e["dhcp"] | true;
            strlcpy(nc.ip,   e["ip"]   | "", sizeof(nc.ip));
            strlcpy(nc.mask, e["mask"] | "255.255.255.0", sizeof(nc.mask));
            strlcpy(nc.gw,   e["gw"]   | "", sizeof(nc.gw));
            strlcpy(nc.dns1, e["dns1"] | "", sizeof(nc.dns1));
            strlcpy(nc.dns2, e["dns2"] | "", sizeof(nc.dns2));
            nc.wifiFallbackS = e["wfb"]  | (uint16_t)NET_WIFI_FALLBACK_S_DEFAULT;
            nc.ethHoldoffS   = e["hold"] | (uint16_t)NET_ETH_HOLDOFF_S_DEFAULT;
            String err;
            if (!SaveNetConfig(nc, &err)) {
                String r = String("{\"ok\":false,\"error\":\"") + err + "\"}";
                req->send(400, "application/json", r);
                return;
            }
        }
        SaveWiFiConfig(mode, ssid, pass, host);
        Log(LOG, "Config: WiFi updated via web (mode=%u ssid=%s) — restarting\r\n", mode, ssid);
        char resp[160];
        snprintf(resp, sizeof(resp),
            "{\"ok\":true,\"msg\":\"Saved. Restarting...\",\"mode\":%u,\"ssid\":\"%s\",\"host\":\"%s\"}",
            mode, ssid, host);
        req->send(200, "application/json", resp);
        _scheduleRestart();
    },
    nullptr,
    _cfgBodyHandler
  );

  /* ── Config: GET /config/mqtt ──────────────────────────────────────────── */
  server.on("/config/mqtt", HTTP_GET, [](AsyncWebServerRequest *req) {
    char buf[240];
    snprintf(buf, sizeof(buf),
        "{\"enabled\":%s,\"ip\":\"%s\",\"port\":%u,\"user\":\"%s\",\"state\":\"%s\"}",
        GetMQTTEnabled() ? "true" : "false",
        GetMQTTIP().c_str(), (unsigned)GetMQTTPort(), GetMQTTUser().c_str(),
        GetMQTTState());
    req->send(200, "application/json", buf);
  });

  /* ── Config: POST /config/mqtt ─────────────────────────────────────────── */
  server.on("/config/mqtt", HTTP_POST,
    [](AsyncWebServerRequest *req) {
        StaticJsonDocument<256> doc;
        if (deserializeJson(doc, _cfgBuf, _cfgBufLen)) {
            req->send(400, "application/json", "{\"ok\":false,\"error\":\"invalid JSON\"}");
            return;
        }
        bool       enabled = doc["enabled"] | false;
        const char *ip     = doc["ip"]   | "";
        uint16_t   port    = doc["port"] | (uint16_t)1883;
        const char *user   = doc["user"] | "esp32plc";
        const char *pass   = doc["pass"] | "";
        if (enabled && strlen(ip) == 0) {
            req->send(400, "application/json", "{\"ok\":false,\"error\":\"IP required when enabled\"}");
            return;
        }
        SaveMQTTConfig(enabled, ip, port, user, pass);
        Log(LOG, "Config: MQTT updated via web (enabled=%u ip=%s) — restarting\r\n", enabled, ip);
        char resp[160];
        snprintf(resp, sizeof(resp),
            "{\"ok\":true,\"msg\":\"Saved. Restarting...\",\"enabled\":%s,\"ip\":\"%s\",\"port\":%u}",
            enabled ? "true" : "false", ip, port);
        req->send(200, "application/json", resp);
        _scheduleRestart();
    },
    nullptr,
    _cfgBodyHandler
  );

  /* ── Config: GET /config/backup — download full config as JSON file ──────── */
  server.on("/config/backup", HTTP_GET, [](AsyncWebServerRequest *req) {
    StaticJsonDocument<768> doc;
    doc["device"] = GetHostName();
    doc["label"]  = GetDeviceLabel();
    JsonObject w  = doc.createNestedObject("wifi");
    w["mode"] = GetWiFiMode();
    w["ssid"] = GetSSID();
    w["pass"] = GetSSIDPassword();
    w["host"] = GetHostName();
    JsonObject m  = doc.createNestedObject("mqtt");
    m["enabled"] = GetMQTTEnabled();
    m["ip"]      = GetMQTTIP();
    m["port"]    = GetMQTTPort();
    m["user"]    = GetMQTTUser();
    m["pass"]    = GetMQTTPassword();
    char buf[768];
    serializeJson(doc, buf, sizeof(buf));
    AsyncWebServerResponse *resp = req->beginResponse(200, "application/json", buf);
    resp->addHeader("Content-Disposition",
                    "attachment; filename=\"esp32plc-config.json\"");
    req->send(resp);
  });

  /* ── Config: POST /config/restore — restore backup JSON + restart ─────── */
  server.on("/config/restore", HTTP_POST,
    [](AsyncWebServerRequest *req) {
      StaticJsonDocument<512> doc;
      if (deserializeJson(doc, _cfgBuf, _cfgBufLen)) {
        req->send(400, "application/json", "{\"ok\":false,\"error\":\"invalid JSON\"}");
        return;
      }
      bool saved = false;
      if (doc["label"].is<const char*>()) {
        SetDeviceLabel(doc["label"]);
        saved = true;
      }
      if (doc.containsKey("wifi")) {
        JsonObject w = doc["wifi"];
        SaveWiFiConfig(w["mode"] | (uint8_t)2,
                       w["ssid"] | "", w["pass"] | "", w["host"] | "");
        saved = true;
      }
      if (doc.containsKey("mqtt")) {
        JsonObject m = doc["mqtt"];
        SaveMQTTConfig(m["enabled"] | false, m["ip"] | "",
                       m["port"] | (uint16_t)1883,
                       m["user"] | "esp32plc", m["pass"] | "");
        saved = true;
      }
      if (!saved) {
        req->send(400, "application/json",
                  "{\"ok\":false,\"error\":\"no wifi or mqtt key\"}");
        return;
      }
      req->send(200, "application/json",
                "{\"ok\":true,\"msg\":\"Restored. Restarting...\"}");
      _scheduleRestart();
    },
    nullptr,
    _cfgBodyHandler
  );

  /* GET /fw/list — JSON device + firmware status */
  server.on("/fw/list", HTTP_GET, [](AsyncWebServerRequest *req) {
    static FwDeviceInfo devs[MAX_REMOTE_DEVICES];   // was capped at 8
    uint8_t count = GetFwDeviceList(devs, MAX_REMOTE_DEVICES);
    const FwUpdater::Status &st = fwUpdater.getStatus();

    AsyncResponseStream *resp = req->beginResponseStream("application/json");
    char stMsg[64];                                   // job message, quotes made JSON-safe
    strlcpy(stMsg, st.message, sizeof(stMsg));
    for (char *c = stMsg; *c; c++) if (*c == '"' || *c == '\\') *c = '\'';
    resp->printf("{\"updating\":%s,\"blUpdate\":%s,\"slaveId\":%u,\"progress\":%u,"
                 "\"done\":%s,\"ok\":%s,\"msg\":\"%s\",\"devices\":[",
        st.running ? "true" : "false", st.blUpdate ? "true" : "false",
        (unsigned)st.slaveId, (unsigned)st.progress,
        st.done ? "true" : "false", st.success ? "true" : "false", stMsg);
    for (uint8_t i = 0; i < count; i++) {
        uint8_t  id    = devs[i].slaveId;
        bool     hasFw = fwUpdater.hasFirmware(id);
        bool     hasBl = fwUpdater.hasFirmware(id, FW_SLOT_BL_UPDATER);
        resp->printf("%s{\"name\":\"%s\",\"id\":%u,\"hasFw\":%s,\"fwSize\":%lu,\"hasBl\":%s,\"blSize\":%lu,\"blTarget\":%u,\"blVer\":%u}",
            i ? "," : "", devs[i].name, (unsigned)id,
            hasFw ? "true" : "false", (unsigned long)(hasFw ? fwUpdater.firmwareSize(id) : 0),
            hasBl ? "true" : "false", (unsigned long)(hasBl ? fwUpdater.firmwareSize(id, FW_SLOT_BL_UPDATER) : 0),
            (unsigned)(hasBl ? fwUpdater.updaterTargetVersion(id) : 0),
            (unsigned)fwUpdater.knownBlVersion(id));
    }
    resp->print("]}");
    req->send(resp);
  });

  /* POST /fw/blquery?id=<slaveId> — manual bootloader-version check. The device
   * restarts into its bootloader and back (~3-5 s offline). Never run automatically. */
  server.on("/fw/blquery", HTTP_POST, [](AsyncWebServerRequest *req) {
    if (!req->hasParam("id")) {
      req->send(400, "application/json", "{\"ok\":false,\"msg\":\"missing id\"}");
      return;
    }
    uint8_t id = (uint8_t)req->getParam("id")->value().toInt();
    if (fwUpdater.getStatus().running) {
      req->send(409, "application/json", "{\"ok\":false,\"msg\":\"a device job is already running\"}");
      return;
    }
    bool ok = fwUpdater.startBlVersionQuery(id);
    req->send(200, "application/json", ok ? "{\"ok\":true,\"msg\":\"Bootloader check started\"}"
                                          : "{\"ok\":false,\"msg\":\"Failed to start\"}");
  });

  /* POST /fw/blupdate?id=<slaveId> — guided bootloader update (needs the
   * updater image, ?slot=blupd upload, and the app image). Progress arrives
   * over the WebSocket like a normal flash, with a step message. */
  server.on("/fw/blupdate", HTTP_POST, [](AsyncWebServerRequest *req) {
    if (!req->hasParam("id")) {
      req->send(400, "application/json", "{\"ok\":false,\"msg\":\"missing id\"}");
      return;
    }
    uint8_t id = (uint8_t)req->getParam("id")->value().toInt();
    if (fwUpdater.getStatus().running) {
      req->send(409, "application/json", "{\"ok\":false,\"msg\":\"update already running\"}");
      return;
    }
    if (!fwUpdater.hasFirmware(id, FW_SLOT_BL_UPDATER) || !fwUpdater.hasFirmware(id)) {
      req->send(400, "application/json", "{\"ok\":false,\"msg\":\"upload both the updater and the app first\"}");
      return;
    }
    bool ok = fwUpdater.startBootloaderUpdate(id);
    req->send(200, "application/json", ok ? "{\"ok\":true,\"msg\":\"Bootloader update started\"}"
                                          : "{\"ok\":false,\"msg\":\"Failed to start\"}");
  });

  /* POST /fw/upload?id=<slaveId> — upload .hex or .bin */
  server.on("/fw/upload", HTTP_POST,
    [](AsyncWebServerRequest *req) {
      char resp[120];
      snprintf(resp, sizeof(resp), "{\"ok\":%s,\"msg\":\"%s\"}",
               fwUp.ok ? "true" : "false", fwUp.msg);
      req->send(200, "application/json", resp);
    },
    _onFwUpload
  );

  /* POST /api/remote/upload — replace Remote.json; reboot to apply */
  server.on("/api/remote/upload", HTTP_POST,
    [](AsyncWebServerRequest *req) {
      char resp[140];
      snprintf(resp, sizeof(resp), "{\"ok\":%s,\"msg\":\"%s\"%s}",
               remUp.ok ? "true" : "false", remUp.msg,
               remUp.ok ? ",\"reboot\":true" : "");
      req->send(remUp.ok ? 200 : 400, "application/json", resp);
      if (remUp.ok) _scheduleReboot();
    },
    _onRemoteUpload
  );

  /* POST /fw/flash?id=<slaveId> — trigger OTA flash task */
  server.on("/fw/flash", HTTP_POST, [](AsyncWebServerRequest *req) {
    if (!req->hasParam("id")) {
      Log(ERROR, "FwFlash: missing id param\r\n");
      req->send(400, "application/json", "{\"ok\":false,\"msg\":\"missing id\"}");
      return;
    }
    uint8_t slaveId     = (uint8_t)req->getParam("id")->value().toInt();
    bool skipTrigger    = req->hasParam("skip_trigger") &&
                          req->getParam("skip_trigger")->value() == "1";
    Log(LOG, "FwFlash: request for slave %u%s\r\n",
        (unsigned)slaveId, skipTrigger ? " (skip trigger)" : "");
    if (fwUpdater.getStatus().running) {
      Log(ERROR, "FwFlash: rejected — update already running for slave %u\r\n",
          (unsigned)fwUpdater.getStatus().slaveId);
      req->send(409, "application/json", "{\"ok\":false,\"msg\":\"update already running\"}");
      return;
    }
    if (!fwUpdater.hasFirmware(slaveId)) {
      Log(ERROR, "FwFlash: no firmware stored for slave %u\r\n", (unsigned)slaveId);
      req->send(400, "application/json", "{\"ok\":false,\"msg\":\"no firmware stored\"}");
      return;
    }
    Log(LOG, "FwFlash: firmware size=%lu B — starting update\r\n",
        (unsigned long)fwUpdater.firmwareSize(slaveId));
    bool ok = fwUpdater.startUpdate(slaveId, skipTrigger);
    char resp[80];
    snprintf(resp, sizeof(resp), "{\"ok\":%s,\"msg\":\"%s\"}",
             ok ? "true" : "false",
             ok ? "Update started" : "Failed to start update");
    Log(ok ? LOG : ERROR, "FwFlash: startUpdate returned %s\r\n", ok ? "ok" : "fail");
    req->send(200, "application/json", resp);
  });

  /* GET + POST /api/devices/scan — registered BEFORE /api/devices to win prefix match.
   * POST: start background bus scan.  GET: poll status/results. */
  server.on("/api/devices/scan", HTTP_ANY, [](AsyncWebServerRequest *req) {
    if (req->method() == HTTP_POST) {
        if (IsBusScanRunning()) {
            req->send(200, "application/json", "{\"ok\":true,\"msg\":\"Already scanning\"}");
            return;
        }
        uint8_t from = (uint8_t)(req->hasParam("from") ? req->getParam("from")->value().toInt() : 1);
        uint8_t to   = (uint8_t)(req->hasParam("to")   ? req->getParam("to")->value().toInt()   : 247);
        if (from < 1)   from = 1;
        if (to   > 247) to   = 247;
        if (from > to)  from = 1;
        StartBusScan(from, to);
        char msg[60];
        snprintf(msg, sizeof(msg), "{\"ok\":true,\"msg\":\"Scan started (addr %u-%u)\"}",
                 (unsigned)from, (unsigned)to);
        req->send(200, "application/json", msg);
    } else {
        AsyncResponseStream *resp = req->beginResponseStream("application/json");
        resp->printf("{\"running\":%s,\"progress\":%u,\"total\":%u,\"addresses\":%s,\"probe\":%s}",
            IsBusScanRunning() ? "true" : "false",
            (unsigned)GetBusScanProgress(),
            (unsigned)GetBusScanTotal(),
            GetBusScanResult(),
            GetBusScanProbe());
        req->send(resp);
    }
  });

  /* POST /api/modbus/write-regs — queue a FC16 write to any slave.
   * Body: {"addr":22,"startReg":0,"values":[10,5]}               */
  server.on("/api/modbus/write-regs", HTTP_POST,
    [](AsyncWebServerRequest *req) {
        if (!_devBuf || _devBufLen == 0) {
            req->send(400, "application/json", "{\"ok\":false,\"msg\":\"no body\"}");
            return;
        }
        StaticJsonDocument<256> doc;
        if (deserializeJson(doc, (const char*)_devBuf, _devBufLen)) {
            req->send(400, "application/json", "{\"ok\":false,\"msg\":\"JSON error\"}");
            return;
        }
        uint8_t  addr     = doc["addr"]     | (uint8_t)0;
        uint16_t startReg = doc["startReg"] | (uint16_t)0;
        JsonArray vArr    = doc["values"].as<JsonArray>();
        if (!addr || vArr.isNull() || vArr.size() == 0 || vArr.size() > 8) {
            req->send(400, "application/json", "{\"ok\":false,\"msg\":\"invalid params\"}");
            return;
        }
        uint16_t vals[8]; uint8_t n = 0;
        for (JsonVariant v : vArr) vals[n++] = (uint16_t)v.as<int>();
        bool ok = QueueModbusWriteRegs(addr, startReg, vals, n);
        req->send(200, "application/json", ok ? "{\"ok\":true}" : "{\"ok\":false,\"msg\":\"queue full\"}");
    },
    nullptr, _devBodyHandler
  );

  /* POST /api/devices/save — registered BEFORE /api/devices to win prefix match. */
  server.on("/api/devices/save", HTTP_POST,
    [](AsyncWebServerRequest *req) {
        if (!_devBuf || _devBufLen == 0) {
            req->send(400, "application/json", "{\"ok\":false,\"msg\":\"No data received\"}");
            return;
        }
        SpiRamJsonDocument doc(65536);
        if (deserializeJson(doc, (const char*)_devBuf, _devBufLen)) {
            req->send(400, "application/json", "{\"ok\":false,\"msg\":\"Invalid JSON\"}");
            return;
        }
        File f = LittleFS.open("/Remote.json", "w");
        if (!f) {
            req->send(500, "application/json", "{\"ok\":false,\"msg\":\"FS open failed\"}");
            return;
        }
        f.write((const uint8_t*)_devBuf, _devBufLen);
        f.close();
        Log(NOTIFY, "Web: Remote.json saved via devices tab (%u B)\r\n", (unsigned)_devBufLen);
        req->send(200, "application/json", "{\"ok\":true,\"msg\":\"Saved — restart required to activate\",\"reboot\":true}");
    },
    nullptr,
    _devBodyHandler
  );

  /* GET /api/devices/status — live verification status per device address.
   * Registered BEFORE /api/devices to win prefix match. */
  server.on("/api/devices/status", HTTP_GET, [](AsyncWebServerRequest *req) {
    const RemoteConfig_t& cfg = GetRemoteConfig();
    AsyncResponseStream *resp = req->beginResponseStream("application/json");
    bool revOk = RemoteConfigRevOK();
    resp->printf("{\"_rev\":%s", revOk ? "true" : "false");
    if (!revOk)
        resp->printf(",\"_revGot\":\"%s\",\"_revNeeded\":\"%s\"",
            RemoteConfigRevGot(), RemoteConfigRevNeeded());
    bool seen[MAX_REMOTE_DEVICES] = {};   // was a hard-coded 8: devices past the 8th got no status
    for (uint8_t g = 0; g < RemoteGrpCount(); g++) {
        uint8_t di = RemoteGrpDevIdx(g);
        if (di >= cfg.deviceCount || di >= MAX_REMOTE_DEVICES || seen[di]) continue;
        seen[di] = true;
        ModuleStatus_t st = RemoteDevStatus(di);
        resp->print(",");
        if (st == MODULE_INVALID || st == MODULE_TYPE_MISMATCH) {
            // Find the group that polls from register 0 (version=reg0, typeId=reg1)
            ModbusDevice* verDev = nullptr;
            for (uint8_t gg = 0; gg < RemoteGrpCount(); gg++) {
                if (RemoteGrpDevIdx(gg) != di) continue;
                uint8_t gcfgIdx = RemoteGrpGrpIdx(gg);
                if (gcfgIdx < cfg.devices[di].groupCount &&
                    cfg.devices[di].groups[gcfgIdx].startReg == 0 &&
                    cfg.devices[di].groups[gcfgIdx].count >= 2) {
                    verDev = RemoteGrpDevice(gg);
                    break;
                }
            }
            if (st == MODULE_INVALID) {
                uint16_t got = verDev ? verDev->getRaw(0) : 0;
                resp->printf("\"%u\":{\"status\":\"invalid\",\"expected\":%u,\"got\":%u}",
                    (unsigned)cfg.devices[di].address,
                    (unsigned)cfg.devices[di].swVersion, (unsigned)got);
            } else {
                uint16_t got = verDev ? verDev->getRaw(1) : 0;
                resp->printf("\"%u\":{\"status\":\"type_mismatch\",\"expected\":%u,\"got\":%u}",
                    (unsigned)cfg.devices[di].address,
                    (unsigned)cfg.devices[di].typeId, (unsigned)got);
            }
        } else {
            const char* s = (st == MODULE_VALID)  ? "valid"   :
                            (st == MODULE_OFFLINE) ? "offline" : "unknown";
            resp->printf("\"%u\":\"%s\"", (unsigned)cfg.devices[di].address, s);
        }
    }
    resp->print("}");
    req->send(resp);
  });

  /* GET /api/data/live?addr=X — current register values for one device */
  server.on("/api/data/live", HTTP_GET, [](AsyncWebServerRequest *req) {
    if (!req->hasParam("addr")) {
        req->send(400, "application/json", "{\"error\":\"addr required\"}");
        return;
    }
    uint8_t addr = (uint8_t)req->getParam("addr")->value().toInt();
    const RemoteConfig_t& cfg = GetRemoteConfig();

    uint8_t devIdx = 255;
    for (uint8_t i = 0; i < cfg.deviceCount; i++) {
        if (cfg.devices[i].address == addr) { devIdx = i; break; }
    }
    if (devIdx == 255) {
        req->send(404, "application/json", "{\"error\":\"not found\"}");
        return;
    }

    const RemoteDeviceCfg_t& dcfg = cfg.devices[devIdx];
    ModuleStatus_t st = RemoteDevStatus(devIdx);
    const char* stStr = (st == MODULE_VALID)        ? "valid"        :
                        (st == MODULE_OFFLINE)       ? "offline"      :
                        (st == MODULE_INVALID)       ? "invalid"      :
                        (st == MODULE_TYPE_MISMATCH) ? "type_mismatch": "unknown";

    AsyncResponseStream *resp = req->beginResponseStream("application/json");
    resp->printf("{\"addr\":%u,\"name\":\"%s\",\"status\":\"%s\",\"groups\":[",
                 (unsigned)addr, dcfg.name, stStr);

    bool firstGrp = true;
    for (uint8_t gi = 0; gi < dcfg.groupCount; gi++) {
        const RemoteGroupCfg_t& gcfg = dcfg.groups[gi];
        if (!gcfg.mqttEnable) continue;

        ModbusDevice* dev = nullptr;
        for (uint8_t g = 0; g < RemoteGrpCount(); g++) {
            if (RemoteGrpDevIdx(g) == devIdx && RemoteGrpGrpIdx(g) == gi) {
                dev = RemoteGrpDevice(g); break;
            }
        }

        if (!firstGrp) resp->print(",");
        firstGrp = false;
        resp->printf("{\"name\":\"%s\",\"regs\":[", gcfg.name);
        for (uint8_t ri = 0; ri < gcfg.count; ri++) {
            uint16_t raw = dev ? dev->getRaw(ri) : 0;
            float val = gcfg.scale > 0.0f ? (float)raw / gcfg.scale : (float)raw;
            const char* rn = (gcfg.regs[ri][0] != '\0') ? gcfg.regs[ri] : "?";
            if (ri > 0) resp->print(",");
            resp->printf("{\"n\":\"%s\",\"v\":%.2f,\"u\":\"%s\"}", rn, val, gcfg.units[ri]);
        }
        resp->print("]}");
    }
    resp->print("]}");
    req->send(resp);
  });

  /* GET /api/devices — serve Remote.json directly; registered last as it prefix-matches all /api/devices/* */
  server.on("/api/devices", HTTP_GET, [](AsyncWebServerRequest *req) {
    if (!LittleFS.exists("/Remote.json")) {
        req->send(200, "application/json", "{\"devices\":[]}");
        return;
    }
    req->send(LittleFS, "/Remote.json", "application/json");
  });

  /* GET /api/io — current shield I/O state */
  server.on("/api/io", HTTP_GET, [](AsyncWebServerRequest *req) {
    int      type   = GetDeviceType();
    uint8_t  inCnt  = GetInputCount();
    uint8_t  outCnt = GetOutputCount();
    bool     noShield = (type == 0 || (inCnt == 0 && outCnt == 0));

    AsyncResponseStream *resp = req->beginResponseStream("application/json");
    resp->printf("{\"type\":%d,\"name\":\"%s\"", type, GetBoardName().c_str());

    float tempF = getDeviceClimateTemprature();
    float humid = getDeviceClimateHumidity();

    if (noShield) {
        resp->printf(",\"inputs\":[],\"outputs\":[]"
                     ",\"tempF\":%.2f,\"humid\":%.2f"
                     ",\"error\":\"No shield detected or unknown type\"}",
                     tempF, humid);
    } else {
        resp->print(",\"inputs\":[");
        for (uint8_t i = 0; i < inCnt; i++) {
            if (i) resp->print(",");
            resp->print(GetInput(i) ? "true" : "false");
        }
        resp->print("],\"outputs\":[");
        for (uint8_t i = 0; i < outCnt; i++) {
            if (i) resp->print(",");
            resp->print(GetOutput(i) ? "true" : "false");
        }
        resp->printf("],\"tempF\":%.2f,\"humid\":%.2f,\"error\":null}", tempF, humid);
    }
    req->send(resp);
  });

  /* POST /api/io — set a shield output
   * Body: {"n":0,"val":1}   val: 1/true = HIGH, 0/false = LOW */
  server.on("/api/io", HTTP_POST,
    [](AsyncWebServerRequest *req) {
        StaticJsonDocument<64> doc;
        if (deserializeJson(doc, _cfgBuf, _cfgBufLen)) {
            req->send(400, "application/json", "{\"ok\":false,\"msg\":\"invalid JSON\"}");
            return;
        }
        if (!doc.containsKey("n")) {
            req->send(400, "application/json", "{\"ok\":false,\"msg\":\"missing n\"}");
            return;
        }
        uint8_t n   = (uint8_t)(doc["n"].as<int>());
        bool    val = doc["val"].as<bool>();
        if (n >= GetOutputCount()) {
            req->send(400, "application/json", "{\"ok\":false,\"msg\":\"out of range\"}");
            return;
        }
        SetOutput(n, val);
        Log(LOG, "Web: io/out/%u = %s\r\n", (unsigned)n, val ? "on" : "off");
        req->send(200, "application/json", "{\"ok\":true}");
    },
    nullptr,
    _cfgBodyHandler
  );

  /* POST /api/led — set LED strip color or turn off
   * Body: {"r":255,"g":0,"b":0,"bri":255}  or  {"off":true} */
  server.on("/api/led", HTTP_POST,
    [](AsyncWebServerRequest *req) {
        StaticJsonDocument<64> doc;
        if (deserializeJson(doc, _cfgBuf, _cfgBufLen)) {
            req->send(400, "application/json", "{\"ok\":false,\"msg\":\"invalid JSON\"}");
            return;
        }
        if (doc["off"].as<bool>()) {
            LEDWebSetOff();
        } else {
            uint8_t r   = doc["r"]   | 255;
            uint8_t g   = doc["g"]   | 0;
            uint8_t b   = doc["b"]   | 0;
            uint8_t bri = doc["bri"] | 255;
            LEDWebSetColor(r, g, b, bri);
        }
        req->send(200, "application/json", "{\"ok\":true}");
    },
    nullptr,
    _cfgBodyHandler
  );

  /* GET /api/files — list LittleFS files with sizes + usage stats */
  server.on("/api/files", HTTP_GET, [](AsyncWebServerRequest *req) {
    size_t total = LittleFS.totalBytes();
    size_t used  = LittleFS.usedBytes();
    String json = "{\"total\":" + String(total) +
                  ",\"used\":"  + String(used)  +
                  ",\"files\":[";
    File root = LittleFS.open("/");
    File f    = root.openNextFile();
    bool first = true;
    while (f) {
      if (!f.isDirectory()) {
        if (!first) json += ",";
        String fname = String(f.name());
        if (!fname.startsWith("/")) fname = "/" + fname;
        json += "{\"name\":\"" + fname +
                "\",\"size\":"  + String(f.size()) + "}";
        first = false;
      }
      f = root.openNextFile();
    }
    json += "]}";
    req->send(200, "application/json", json);
  });

  /* DELETE /api/files?name=/Remote.json — delete a file */
  server.on("/api/files", HTTP_DELETE, [](AsyncWebServerRequest *req) {
    if (!req->hasParam("name")) {
      req->send(400, "application/json", "{\"ok\":false,\"msg\":\"missing name\"}");
      return;
    }
    String name = req->getParam("name")->value();
    if (!name.startsWith("/")) name = "/" + name;
    bool ok = LittleFS.remove(name);
    char resp[80];
    snprintf(resp, sizeof(resp), "{\"ok\":%s,\"msg\":\"%s\"}",
             ok ? "true" : "false",
             ok ? "Deleted" : "Delete failed");
    req->send(200, "application/json", resp);
    Log(ok ? LOG : ERROR, "Web: %s file %s\r\n", ok ? "deleted" : "failed to delete", name.c_str());
  });

  /* POST /api/files/upload?name=/Remote.json — upload any file to LittleFS (multipart) */
  static struct { bool ok = false; bool aborted = false; char msg[80] = {}; char path[64] = {}; } _fileUp;
  server.on("/api/files/upload", HTTP_POST,
    [](AsyncWebServerRequest *req) {
      char resp[120];
      snprintf(resp, sizeof(resp), "{\"ok\":%s,\"msg\":\"%s\"}",
               _fileUp.ok ? "true" : "false", _fileUp.msg);
      req->send(_fileUp.ok ? 200 : 400, "application/json", resp);
    },
    [](AsyncWebServerRequest *req, const String& filename, size_t index, uint8_t *data, size_t len, bool final) {
      if (index == 0) {
        _fileUp.ok = false; _fileUp.aborted = false; _fileUp.msg[0] = '\0';
        String name = req->hasParam("name") ? req->getParam("name")->value() : "/" + filename;
        if (!name.startsWith("/")) name = "/" + name;
        strlcpy(_fileUp.path, name.c_str(), sizeof(_fileUp.path));
        Log(NOTIFY, "Web: uploading → %s\r\n", _fileUp.path);
      }
      if (_fileUp.aborted) return;
      File f = LittleFS.open(_fileUp.path, index == 0 ? "w" : "a");
      if (!f) { _fileUp.aborted = true; strlcpy(_fileUp.msg, "FS open failed", sizeof(_fileUp.msg)); return; }
      if (f.write(data, len) != len) { _fileUp.aborted = true; strlcpy(_fileUp.msg, "Write failed — full?", sizeof(_fileUp.msg)); }
      f.close();
      if (final && !_fileUp.aborted) {
        _fileUp.ok = true;
        snprintf(_fileUp.msg, sizeof(_fileUp.msg), "%s saved (%u B)", _fileUp.path, (unsigned)(index + len));
        Log(NOTIFY, "Web: %s\r\n", _fileUp.msg);
      }
    }
  );

  /* GET /api/label  — read device label from NVS */
  server.on("/api/label", HTTP_GET, [](AsyncWebServerRequest* req) {
    StaticJsonDocument<192> doc;
    doc["label"] = GetDeviceLabel();
    String out;
    serializeJson(doc, out);   // escapes quotes/backslashes in the label
    req->send(200, "application/json", out);
  });

  /* POST /api/label  — save device label to NVS (survives filesystem uploads) */
  server.on("/api/label", HTTP_POST, [](AsyncWebServerRequest*){},
    nullptr,
    [](AsyncWebServerRequest* req, uint8_t* data, size_t len, size_t, size_t) {
      StaticJsonDocument<192> doc;
      if (deserializeJson(doc, data, len) != DeserializationError::Ok) { req->send(400); return; }
      SetDeviceLabel(doc["label"] | "");
      req->send(200, "application/json", "{\"ok\":true}");
    }
  );

  /* GET /api/neighbors  — return cached mDNS peer list */
  server.on("/api/neighbors", HTTP_GET, [](AsyncWebServerRequest* req) {
    String json = "[";
    for (int i = 0; i < NeighborCount(); i++) {
      const NeighborEntry* e = NeighborGet(i);
      if (i > 0) json += ",";
      json += "{\"name\":\"" + String(e->name) + "\",\"ip\":\"" + String(e->ip) + "\"}";
    }
    json += "]";
    req->send(200, "application/json", json);
  });

  /* POST /api/neighbors/scan  — trigger live mDNS scan, return results */
  server.on("/api/neighbors/scan", HTTP_POST, [](AsyncWebServerRequest* req) {
    NeighborScan();
    String json = "[";
    for (int i = 0; i < NeighborCount(); i++) {
      const NeighborEntry* e = NeighborGet(i);
      if (i > 0) json += ",";
      json += "{\"name\":\"" + String(e->name) + "\",\"ip\":\"" + String(e->ip) + "\"}";
    }
    json += "]";
    req->send(200, "application/json", json);
  });

  /* GET /log — recent log ring buffer as plain text, newest last */
  server.on("/log", HTTP_GET, [](AsyncWebServerRequest* req) {
    uint8_t count = LogRingCount();
    String out;
    out.reserve((size_t)count * 80);
    for (uint8_t i = 0; i < count; i++) {
      out += LogRingGet(i);
      out += '\n';
    }
    req->send(200, "text/plain", out);
  });

  /* ── Static file serving and root page ───────────────────────────────── */
  server.on("/", HTTP_GET, [](AsyncWebServerRequest* request) {
    Log(DEBUG,"MP server\r\n");
    request->send(LittleFS, "/Main.html", "text/html");
  });
  server.on("/ESP32PLC.css", HTTP_GET, [](AsyncWebServerRequest* request) {
    request->send(LittleFS, "/ESP32PLC.css", "text/css");
  });
  server.serveStatic("/", LittleFS, "/").setCacheControl("max-age=600");

  server.onNotFound([](AsyncWebServerRequest *request){
    if (_captive) {
      // Unknown URL in AP mode — redirect to portal (covers remaining OS probes)
      request->redirect("http://192.168.4.1/");
      return;
    }
    Log(DEBUG,"Bad Request: %s\r\n",request->url());
    request->send(404);
  });
  /* GET /api/debug/settings */
  server.on("/api/debug/settings", HTTP_GET, [](AsyncWebServerRequest* req) {
    char buf[64];
    snprintf(buf, sizeof(buf), "{\"joy_cal\":%s,\"log_level\":%u}",
             GetJoyCalPageEnabled() ? "true" : "false", (unsigned)LogGetLevel());
    req->send(200, "application/json", buf);
  });

  /* POST /api/debug/settings  body: {"joy_cal":true} and/or {"log_level":1..4}
   * log_level applies immediately (no restart) and is saved to NVS. */
  server.on("/api/debug/settings", HTTP_POST,
    [](AsyncWebServerRequest*) {},   // response sent from the body handler
    nullptr,
    [](AsyncWebServerRequest* req, uint8_t* data, size_t len, size_t, size_t) {
        StaticJsonDocument<64> doc;
        if (deserializeJson(doc, data, len) == DeserializationError::Ok) {
            if (doc.containsKey("joy_cal"))
                SetJoyCalPageEnabled(doc["joy_cal"].as<bool>());
            if (doc.containsKey("log_level")) {
                LogSetLevel(doc["log_level"].as<uint8_t>());
                SetSavedLogLevel(LogGetLevel());
                Log(NOTIFY_FORCE, "Log level set to %u", (unsigned)LogGetLevel());
            }
        }
        req->send(200, "application/json", "{\"ok\":true}");
    });

  modules.registerRoutes(server);

  ws.onEvent(onWsEvent);
  server.addHandler(&ws);
  server.begin();
}

// Periodic WebSocket housekeeping. (This used to push an empty "{}" status
// frame every 2 s — its fields had all moved to REST endpoints like /api/io.)
void WebHandel(){
  if ((millis() - LastTime) > 2000) {
    LastTime = millis();
    ws.cleanupClients();   // free closed/dead clients — AsyncWebSocket needs this called
  }
}

// Called from Log() on any task — uses local buffers only.
// Skips (drops the line) when the WebSocket queue is full rather than waiting.
char WebLogSend(const char* line){
  if (ws.count() == 0 || !ws.availableForWriteAll()) return 0;
  StaticJsonDocument<64> doc;           // line is stored by pointer, not copied
  doc["Type"] = 10;                     // Log Send Command
  doc["LOG"]  = line;
  char buf[320];
  serializeJson(doc, buf, sizeof(buf));   // no trailing newline — appendLog() adds it
  ws.textAll(buf);
  return 1;
}

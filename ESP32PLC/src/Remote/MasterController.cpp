#include "HAL/Board.h"
#include "MasterController.h"
#include "RemoteDeviceType.h"
#include <Arduino.h>
#include "Devices/Log.h"
#include "MQTT.h"
#include "FileSystem/FSInterface.h"

// timeout=500ms, minPoll=10ms — Modbus spec only needs ~1ms at 38400 baud; 200ms default wrecks fire sequence timing
ModbusMasterController master(Serial1, 38400, PIN_RS485_RX, PIN_RS485_TX, PIN_RS485_DIR, 500, 10);
static RemoteMaster    remoteMaster;

// MQTT publish bridge — called by RemoteMaster for online/offline events.
// RemoteMaster runs in the control task, and PubSubClient isn't thread-safe, so
// messages are queued here and published by loop() via RemoteFlushPublishes().
// Topic gets "ESPPLC/<hostname>/" so device status lands under the same root.
struct PendingPub { char topic[64]; char payload[64]; };
static QueueHandle_t _pubQueue = nullptr;

static void _mqttPublish(const char* subTopic, const char* payload) {
    if (!_pubQueue) return;
    PendingPub m;
    strlcpy(m.topic,   subTopic, sizeof(m.topic));
    strlcpy(m.payload, payload,  sizeof(m.payload));
    xQueueSend(_pubQueue, &m, 0);          // drop if full — status is re-sent on change
}

void RemoteFlushPublishes() {
    if (!_pubQueue) return;
    PendingPub m;
    while (xQueueReceive(_pubQueue, &m, 0) == pdTRUE) {
        if (!GetMQTTStatus()) continue;    // not connected: discard (state is live anyway)
        char fullTopic[128];
        snprintf(fullTopic, sizeof(fullTopic), "%s/%s", GetMQTTBaseTopic(), m.topic);
        GetMQTTClient().publish(fullTopic, m.payload);
    }
}

// ----------------------------------------------------------------
// Public group pool accessors
// ----------------------------------------------------------------
uint8_t        RemoteGrpCount()                { return remoteMaster.grpCount(); }
ModbusDevice*  RemoteGrpDevice(uint8_t g)      { return remoteMaster.grpDevice(g); }
uint8_t        RemoteGrpDevIdx(uint8_t g)      { return remoteMaster.grpDevIdx(g); }
uint8_t        RemoteGrpGrpIdx(uint8_t g)      { return remoteMaster.grpGrpIdx(g); }
ModuleStatus_t RemoteDevStatus(uint8_t devIdx) { return remoteMaster.devStatus(devIdx); }

// ----------------------------------------------------------------
// Setup
// ----------------------------------------------------------------
char RemoteStart() {
    if (!_pubQueue) _pubQueue = xQueueCreate(8, sizeof(PendingPub));
    remoteMaster.setPublishCallback(_mqttPublish);

    const RemoteConfig_t& cfg = GetRemoteConfig();
    Log(NOTIFY, "Remote: config loaded=%s deviceCount=%u\r\n",
        cfg.loaded ? "yes" : "NO", (unsigned)cfg.deviceCount);

    if (cfg.loaded) {
        for (uint8_t i = 0; i < cfg.deviceCount; i++) {
            const RemoteDeviceCfg_t& d = cfg.devices[i];
            Log(NOTIFY, "Remote:   dev[%u] name=%s addr=%u groups=%u typeId=%u swVer=0x%04X\r\n",
                i, d.name, (unsigned)d.address, (unsigned)d.groupCount,
                (unsigned)d.typeId, (unsigned)d.swVersion);
            for (uint8_t g = 0; g < d.groupCount; g++) {
                const RemoteGroupCfg_t& gr = d.groups[g];
                Log(NOTIFY, "Remote:     grp[%u] name=%s fc=%u reg=%u+%u poll=%lums\r\n",
                    g, gr.name, (unsigned)gr.fc, (unsigned)gr.startReg,
                    (unsigned)gr.count, (unsigned long)gr.pollMs);
            }
        }
    }

    // Warn on duplicate mqttTopic entries — first-match-wins means duplicates silently drop
    if (cfg.loaded) {
        for (uint8_t di = 0; di < cfg.deviceCount; di++) {
            for (uint8_t gi = 0; gi < cfg.devices[di].groupCount; gi++) {
                const char* t = cfg.devices[di].groups[gi].mqttTopic;
                if (!t[0]) continue;
                for (uint8_t dj = di; dj < cfg.deviceCount; dj++) {
                    uint8_t gstart = (dj == di) ? gi + 1 : 0;
                    for (uint8_t gj = gstart; gj < cfg.devices[dj].groupCount; gj++) {
                        if (strcmp(t, cfg.devices[dj].groups[gj].mqttTopic) == 0) {
                            Log(NOTIFY, "WARNING: duplicate mqttTopic \"%s\" on dev[%u].grp[%u] and dev[%u].grp[%u] — only first will respond\r\n",
                                t, (unsigned)di, (unsigned)gi, (unsigned)dj, (unsigned)gj);
                        }
                    }
                }
            }
        }
    }

    if (!remoteMaster.begin(master, cfg)) {
        // No JSON config — fall back to hardcoded OCC at address 22
        Log(NOTIFY, "Remote: no JSON config — using hardcoded OCC defaults\r\n");
        ModbusDevice* dev = new ModbusDevice(22, READ_INPUT_REGISTERS, 0, 3);
        dev->setPollRate(500);
        master.addDevice(*dev);
        master.begin();
    }

    Log(NOTIFY, "Remote: polling started — %u group(s) registered\r\n",
        (unsigned)remoteMaster.grpCount());
    return 1;
}

// ----------------------------------------------------------------
// RS-485 bus suspend / resume for FW update
// ----------------------------------------------------------------
void SuspendRemotePolling() { remoteMaster.suspend(); }
void ResumeRemotePolling()  { remoteMaster.resume(); }

// ----------------------------------------------------------------
// Device list for FW update UI
// ----------------------------------------------------------------
uint8_t GetFwDeviceList(FwDeviceInfo *out, uint8_t maxCount) {
    return remoteMaster.getDeviceList(out, maxCount);
}

bool QueueModbusWriteRegs(uint8_t addr, uint16_t startReg,
                          const uint16_t *values, uint8_t count) {
    return master.queueWriteMulti(addr, startReg, values, count);
}

// ----------------------------------------------------------------
// Runtime
// ----------------------------------------------------------------
void RemoteRun() {
    remoteMaster.update();
}

// ----------------------------------------------------------------
// Occupancy accessor — first group of first device
// ----------------------------------------------------------------
bool     GetOccupied()  { return remoteMaster.grpCount() > 0 ? remoteMaster.grpDevice(0)->getRaw(0) != 0 : false; }






// ----------------------------------------------------------------
// Modbus bus scan — probes each address with a FC3 read (1 register)
// Runs as a FreeRTOS task so it doesn't block the web server.
// ----------------------------------------------------------------
static constexpr uint8_t MB_TX_EN = 20;  // matches master constructor pin

static uint16_t _mbCRC(const uint8_t* b, uint8_t n) {
    uint16_t c = 0xFFFF;
    for (uint8_t i = 0; i < n; i++) {
        c ^= b[i];
        for (uint8_t j = 0; j < 8; j++)
            c = (c & 1u) ? (c >> 1) ^ 0xA001u : (c >> 1);
    }
    return c;
}

static bool _probeAddr(uint8_t addr) {
    uint8_t req[8] = { addr, 0x03, 0x00, 0x00, 0x00, 0x01, 0, 0 };
    uint16_t crc = _mbCRC(req, 6);
    req[6] = (uint8_t)(crc & 0xFF);
    req[7] = (uint8_t)(crc >> 8);

    // 1. Ensure receive mode and clear stale RX bytes
    digitalWrite(MB_TX_EN, LOW);
    delay(2);
    while (Serial1.available()) Serial1.read();

    // 2. Enable driver, brief DE-setup, then send frame
    digitalWrite(MB_TX_EN, HIGH);
    delayMicroseconds(200);
    Serial1.write(req, 8);
    // Time-based TX wait instead of flush():
    //   8 bytes × 10 bits / 38400 baud = 2.08 ms → 6 ms gives 3× margin and
    //   avoids relying on flush() semantics (varies between ESP32 core versions).
    delay(6);
    digitalWrite(MB_TX_EN, LOW);
    delayMicroseconds(500);  // RE enable + Modbus turnaround guard

    // 3. Discard any echo bytes (transceivers that keep RX live during TX)
    while (Serial1.available()) Serial1.read();

    // 4. Wait for slave response (FC3 normal = 7 B, error = 5 B)
    unsigned long t = millis();
    while (Serial1.available() < 4) {
        if (millis() - t > 200) return false;
        delay(2);
    }
    uint8_t first = (uint8_t)Serial1.read();
    delay(15);
    while (Serial1.available()) Serial1.read();  // drain rest of frame
    return (first == addr);
}

// Read FC4 reg 0 (version) and reg 1 (typeId) — called only for addresses that
// already responded to _probeAddr(), so the bus is quiet and timing is clean.
static bool _probeFC4(uint8_t addr, uint16_t* ver, uint16_t* tid) {
    uint8_t req[8] = { addr, 0x04, 0x00, 0x00, 0x00, 0x02, 0, 0 };
    uint16_t crc = _mbCRC(req, 6);
    req[6] = (uint8_t)(crc & 0xFF);
    req[7] = (uint8_t)(crc >> 8);

    digitalWrite(MB_TX_EN, LOW);
    delay(2);
    while (Serial1.available()) Serial1.read();

    digitalWrite(MB_TX_EN, HIGH);
    delayMicroseconds(200);
    Serial1.write(req, 8);
    delay(6);
    digitalWrite(MB_TX_EN, LOW);
    delayMicroseconds(500);
    while (Serial1.available()) Serial1.read();

    unsigned long t = millis();
    while (Serial1.available() < 9) {
        if (millis() - t > 200) return false;
        delay(2);
    }
    delay(5);
    uint8_t resp[16]; uint8_t n = 0;
    while (Serial1.available() && n < 16) resp[n++] = (uint8_t)Serial1.read();

    if (n < 9 || resp[0] != addr || resp[1] != 0x04 || resp[2] != 4) return false;
    uint16_t gotCrc = (uint16_t)resp[n-2] | ((uint16_t)resp[n-1] << 8);
    if (gotCrc != _mbCRC(resp, n-2)) return false;

    *ver = ((uint16_t)resp[3] << 8) | resp[4];
    *tid = ((uint16_t)resp[5] << 8) | resp[6];
    return true;
}

// ── Direct bus access for the guided bootloader update ──────────────────────
// Only valid while normal polling is suspended (the caller owns the bus).

bool ProbeModbusAddr(uint8_t addr) { return _probeAddr(addr); }

// FC16 write straight to the bus; true when the slave echoes a valid reply.
bool RawWriteRegs(uint8_t addr, uint16_t startReg, const uint16_t* vals, uint8_t n) {
    if (n == 0 || n > 8) return false;
    uint8_t req[9 + 2 * 8 + 2];
    uint8_t len = 0;
    req[len++] = addr;
    req[len++] = 0x10;
    req[len++] = (uint8_t)(startReg >> 8);
    req[len++] = (uint8_t)(startReg & 0xFF);
    req[len++] = 0;
    req[len++] = n;
    req[len++] = (uint8_t)(n * 2);
    for (uint8_t i = 0; i < n; i++) {
        req[len++] = (uint8_t)(vals[i] >> 8);
        req[len++] = (uint8_t)(vals[i] & 0xFF);
    }
    uint16_t crc = _mbCRC(req, len);
    req[len++] = (uint8_t)(crc & 0xFF);
    req[len++] = (uint8_t)(crc >> 8);

    digitalWrite(MB_TX_EN, LOW);
    while (Serial1.available()) Serial1.read();
    digitalWrite(MB_TX_EN, HIGH);
    delayMicroseconds(200);
    Serial1.write(req, len);
    Serial1.flush();                       // wait for the last stop bit
    digitalWrite(MB_TX_EN, LOW);

    // FC16 reply: addr, 0x10, start(2), count(2), crc(2) = 8 bytes
    uint8_t resp[8]; uint8_t got = 0;
    unsigned long t = millis();
    while (got < 8 && millis() - t < 500) {
        if (Serial1.available()) resp[got++] = (uint8_t)Serial1.read();
        else delay(1);
    }
    if (got < 8 || resp[0] != addr || resp[1] != 0x10) return false;
    uint16_t rc = (uint16_t)resp[6] | ((uint16_t)resp[7] << 8);
    return rc == _mbCRC(resp, 6);
}

static volatile bool    _scanRunning = false;
static volatile uint8_t _scanProg    = 0;
static volatile uint8_t _scanTotal   = 0;
static char             _scanResult[1024] = "[]"; // up to 247 addresses × 4 chars each
static char             _probeResult[512] = "[]"; // {a,v,t} per responding device

static struct { uint8_t from; uint8_t to; } _scanArg;

static void _scanTask(void*) {
    delay(300);  // let any in-flight Modbus transaction drain
    uint8_t from = _scanArg.from;
    uint8_t to   = _scanArg.to;
    _scanTotal   = (uint8_t)(to - from + 1);
    _scanProg    = 0;

    // Build into private static buffers so the externally-visible strings
    // stay as "[]" until the scan is fully done (avoids partial JSON in browser).
    static char _build[1024];
    _build[0] = '[';
    char* p    = _build + 1;
    bool  first = true;

    static char _pbuild[512];
    _pbuild[0] = '[';
    char* pp    = _pbuild + 1;
    bool  pfirst = true;

    for (uint8_t a = from; a <= to; a++) {
        _scanProg++;
        if (_probeAddr(a)) {
            Log(NOTIFY_FORCE, "Scan: addr %u responded\r\n", (unsigned)a);
            size_t rem = sizeof(_build) - (size_t)(p - _build) - 4;
            if (!first && rem > 4) *p++ = ',';
            p += snprintf(p, rem, "%u", (unsigned)a);
            first = false;

            uint16_t ver = 0, tid = 0;
            if (_probeFC4(a, &ver, &tid)) {
                size_t prem = sizeof(_pbuild) - (size_t)(pp - _pbuild) - 4;
                if (prem > 32) {
                    if (!pfirst) *pp++ = ',';
                    pp += snprintf(pp, prem, "{\"a\":%u,\"v\":%u,\"t\":%u}",
                                   (unsigned)a, (unsigned)ver, (unsigned)tid);
                    pfirst = false;
                }
            }
        }
        delay(5);
    }
    *p++ = ']'; *p  = '\0';
    *pp++ = ']'; *pp = '\0';

    // Atomically publish complete results
    strlcpy(_scanResult,  _build,  sizeof(_scanResult));
    strlcpy(_probeResult, _pbuild, sizeof(_probeResult));
    Log(NOTIFY_FORCE, "Scan complete: %s  probe: %s\r\n", _scanResult, _probeResult);
    ResumeRemotePolling();
    _scanRunning = false;
    vTaskDelete(nullptr);
}

void StartBusScan(uint8_t from, uint8_t to) {
    if (_scanRunning) return;
    _scanArg     = { from, to };
    _scanRunning = true;
    _scanProg    = 0;
    _scanTotal   = (uint8_t)(to - from + 1);
    strlcpy(_scanResult,  "[]", sizeof(_scanResult));
    strlcpy(_probeResult, "[]", sizeof(_probeResult));
    SuspendRemotePolling();
    xTaskCreate(_scanTask, "mbScan", 3072, nullptr, 1, nullptr);
}

bool        IsBusScanRunning()  { return _scanRunning;  }
const char* GetBusScanResult()  { return _scanResult;   }
const char* GetBusScanProbe()   { return _probeResult;  }
uint8_t     GetBusScanProgress(){ return _scanProg;     }
uint8_t     GetBusScanTotal()   { return _scanTotal;    }

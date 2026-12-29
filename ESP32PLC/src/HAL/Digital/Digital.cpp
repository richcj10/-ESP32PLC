#include "Digital.h"
#include <Arduino.h>
#include "Define.h"
#include "../DeviceConfig.h"
#include "Devices/Log.h"

/* ── Private state ───────────────────────────────────────────────────────── */

static uint8_t _inPins[8]   = {};
static uint8_t _inCount     = 0;
static bool    _inState[8]  = {};

static uint8_t _outPins[8]  = {};
static uint8_t _outCount    = 0;

static bool         _userLED    = false;
static bool         _swLast     = false;
static bool         _swVal      = false;
static unsigned long _swDebounce = 0;

/* ── MCU fixed pins ──────────────────────────────────────────────────────── */

void DigitalStart(void) {
    pinMode(PIN_USER_LED, OUTPUT);
}

/* ── Shield I/O init ─────────────────────────────────────────────────────── */

static void _addInput(uint8_t pin) {
    if (_inCount < 8) { _inPins[_inCount++] = pin; }
}

static void _addOutput(uint8_t pin) {
    if (_outCount < 8) { _outPins[_outCount++] = pin; }
}

void IOStart(void) {
    _inCount  = 0;
    _outCount = 0;

    switch (GetDeviceType()) {

    // case 1 (ESP32-S3 shield on 45/48/13/14 + 38-42) does not exist on the S31:
    // those pins are RGMII / TFT here. Type 2 (S31 shield via the RP2040) comes
    // with the RP2040 host driver.
    default:
        break;
    }

    for (uint8_t i = 0; i < _inCount;  i++) pinMode(_inPins[i],  INPUT);
    for (uint8_t i = 0; i < _outCount; i++) pinMode(_outPins[i], OUTPUT);
}

/* ── Main-loop scan ──────────────────────────────────────────────────────── */

void ScanIO(void) {
    for (uint8_t i = 0; i < _inCount; i++)
        _inState[i] = digitalRead(_inPins[i]);
}

/* ── Accessors ───────────────────────────────────────────────────────────── */

uint8_t GetInputCount(void)  { return _inCount; }
uint8_t GetOutputCount(void) { return _outCount; }

bool GetInput(uint8_t n) {
    // Inputs are active-low (NOT): pin HIGH = signal LOW = inactive, pin LOW = signal HIGH = active
    return (n < _inCount) && !_inState[n];
}

bool GetOutput(uint8_t n) {
    return (n < _outCount) && (bool)digitalRead(_outPins[n]);
}

void SetOutput(uint8_t n, bool val) {
    if (n < _outCount) digitalWrite(_outPins[n], val ? HIGH : LOW);
}

/* ── MCU user controls ───────────────────────────────────────────────────── */


void ToggletUserLED(void) {
    _userLED = !_userLED;
    digitalWrite(PIN_USER_LED, _userLED);
}


bool GetUserSWValue(void) { return !_swVal; }

/* ── Legacy shim ─────────────────────────────────────────────────────────── */


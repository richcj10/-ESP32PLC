
#include "TFT.h"
#include "HAL/Board.h"
#include "HAL/Digital/Digital.h"
#include <Arduino.h>
#include <SPI.h>
#include <esp_heap_caps.h>
#include <qrcode.h>
#include "Functions.h"
#include <PNGdec.h>
#include <new>
#include "Sensors.h"
#include "TFTBitMaps.h"
#include "Devices/Log.h"
#include "Define.h"
#include "WifiControl/WifiConfig.h"
#include "FileSystem/FSInterface.h"

#define MAX_IMAGE_WIDTH 240

// PNG decoder is ~45 KB — only needed to draw the boot logo once, so it lives
// in PSRAM for the duration of TFTLogo() instead of permanently in internal RAM.
static PNG* _png = nullptr;

// ── LovyanGFX device: ST7789 240x320 on SPI2, backlight PWM ─────────────────
// Same settings the TFT_eSPI build flags used: 40 MHz write, 20 MHz read,
// RGB order, rotation 3 and inversion set at init (TFTInit).
class LGFX_PLC : public lgfx::LGFX_Device {
    lgfx::Panel_ST7789 _panel;
    lgfx::Bus_SPI      _bus;
    lgfx::Light_PWM    _light;
public:
    LGFX_PLC() {
        {
            auto c = _bus.config();
            c.spi_host    = SPI2_HOST;
            c.spi_mode    = 0;
            c.freq_write  = 40000000;
            c.freq_read   = 20000000;
            c.spi_3wire   = false;
            c.use_lock    = true;
            // SPI DMA needs scripts/patch_lovyangfx.py on the S31 (8-byte aligned
            // AXI-DMA descriptors); without it the first pushImage can hang.
            c.dma_channel = SPI_DMA_CH_AUTO;
            c.pin_sclk    = PIN_TFT_SCLK;
            c.pin_mosi    = PIN_TFT_MOSI;
            c.pin_miso    = -1;
            c.pin_dc      = PIN_TFT_DC;
            _bus.config(c);
            _panel.setBus(&_bus);
        }
        {
            auto c = _panel.config();
            c.pin_cs        = PIN_TFT_CS;
            c.pin_rst       = PIN_TFT_RST;
            c.pin_busy      = -1;
            c.panel_width   = 240;
            c.panel_height  = 320;
            c.offset_x      = 0;
            c.offset_y      = 0;
            c.readable      = false;
            c.invert        = false;
            c.rgb_order     = false;
            c.dlen_16bit    = false;
            c.bus_shared    = false;
            _panel.config(c);
        }
        {
            auto c = _light.config();
            c.pin_bl      = PIN_TFT_BL;
            c.invert      = false;
            c.freq        = 5000;
            c.pwm_channel = 0;
            _light.config(c);
            _panel.setLight(&_light);
        }
        setPanel(&_panel);
    }
};

static LGFX_PLC tft;
LGFX_Sprite Screen(&tft);   // full-screen back buffer, drawn into PSRAM

static int16_t xpos = 40;
static int16_t ypos = 60;

int pngDraw(PNGDRAW *pDraw);

// Boot log — lines shift up as new ones arrive, oldest fade out
#define BOOT_LOG_LINES  10
#define BOOT_LOG_LINE_H 11          // 8px text + 3px gap
#define BOOT_LOG_Y      120         // below 180x108 logo drawn at y=5

static char    (*_bootBuf)[52] = nullptr;
static uint8_t _bootN = 0;

static void _bootDrawLine(uint8_t row, const char* text) {
    tft.setTextSize(1);
    tft.setTextWrap(false);
    tft.setTextColor(TFT_WHITE, TFT_BLACK);
    tft.setCursor(21, BOOT_LOG_Y + row * BOOT_LOG_LINE_H);
    tft.print("> ");
    tft.print(text);
}

void TFTBootLog(const char* line) {
    if (!_bootBuf) return;
    if (_bootN < BOOT_LOG_LINES) {
        // Append: draw only the new line, never touch previous ones
        uint8_t row = _bootN;
        strlcpy(_bootBuf[_bootN++], line, sizeof(_bootBuf[0]));
        _bootDrawLine(row, _bootBuf[row]);
    } else {
        // Scroll (>10 lines — rare): shift buffer, clear area, redraw all
        for (uint8_t i = 0; i < BOOT_LOG_LINES - 1; i++)
            strlcpy(_bootBuf[i], _bootBuf[i + 1], sizeof(_bootBuf[0]));
        strlcpy(_bootBuf[BOOT_LOG_LINES - 1], line, sizeof(_bootBuf[0]));
        tft.fillRect(0, BOOT_LOG_Y, 320, BOOT_LOG_LINES * BOOT_LOG_LINE_H + 2, TFT_BLACK);
        for (uint8_t i = 0; i < BOOT_LOG_LINES; i++)
            _bootDrawLine(i, _bootBuf[i]);
    }
}

void TFTInit() {
    tft.init();
    tft.setRotation(3);
    tft.invertDisplay(1);
    tft.fillScreen(TFT_BLACK);

    // Full-screen back buffer — uses PSRAM (150 KB) when BOARD_HAS_PSRAM is set,
    // falls back to internal SRAM if ps_malloc returns null.
    Screen.setColorDepth(16);
    Screen.setPsram(true);
    void* buf = Screen.createSprite(320, 240);  // landscape: 320 wide × 240 tall
    if (buf)
        Log(NOTIFY, "TFT: Screen sprite OK (%s)\r\n",
            heap_caps_get_free_size(MALLOC_CAP_SPIRAM) > 0 ? "PSRAM" : "SRAM");
    else
        Log(ERROR, "TFT: Screen sprite alloc failed — drawing direct\r\n");

    _bootBuf = (char(*)[52]) heap_caps_malloc(BOOT_LOG_LINES * 52, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!_bootBuf) _bootBuf = (char(*)[52]) malloc(BOOT_LOG_LINES * 52);
    // Logo centered horizontally (200px wide) at top for boot screen
    xpos = (320 - 200) / 2;  // = 60
    ypos = 5;
    TFTLogo();
}

void TFTLogo() {
    void* mem = heap_caps_malloc(sizeof(PNG), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!mem) mem = malloc(sizeof(PNG));
    if (!mem) return;                       // no logo — not worth failing boot over
    _png = new (mem) PNG();
    if (_png->openFLASH((uint8_t *)Logo, sizeof(Logo), pngDraw) == PNG_SUCCESS) {
        tft.startWrite();
        _png->decode(NULL, 0);
        tft.endWrite();
    }
    _png->~PNG();
    free(mem);
    _png = nullptr;
}

int pngDraw(PNGDRAW *pDraw) {
    uint16_t lineBuffer[MAX_IMAGE_WIDTH];
    _png->getLineAsRGB565(pDraw, lineBuffer, PNG_RGB565_BIG_ENDIAN, 0xff000000);
    tft.pushImage(xpos, ypos + pDraw->y, pDraw->iWidth, 1, lineBuffer);
    return 1;
}

void TFTDisplayClear() {
    tft.fillScreen(TFT_BLACK);
}

void TFTDisplayAPInfo(const char* ssid) {
    tft.fillScreen(TFT_BLACK);

    // ── Header ──────────────────────────────────────────────────────────────
    tft.fillRect(0, 0, 320, 26, TFT_NAVY);
    tft.setTextColor(TFT_CYAN);
    tft.setTextSize(2);
    tft.setCursor(IsForcedAPMode() ? 30 : 38, 5);
    tft.print(IsForcedAPMode() ? "FORCED AP MODE" : "AP MODE");

    // ── WiFi network ────────────────────────────────────────────────────────
    tft.setTextColor(0x4208); // dim grey label
    tft.setTextSize(1);
    tft.setCursor(22, 33);
    tft.print("WiFi Network");

    tft.setTextColor(TFT_YELLOW);
    tft.setTextSize(2);
    tft.setCursor(22, 44);
    tft.print(ssid);                         // e.g. ESPPLC-18152

    // thin separator
    tft.drawFastHLine(22, 67, 160, 0x4208);

    // ── Browser URL ─────────────────────────────────────────────────────────
    tft.setTextColor(0x4208);
    tft.setTextSize(1);
    tft.setCursor(22, 72);
    tft.print("Open Browser");

    tft.setTextColor(TFT_GREEN);
    tft.setTextSize(2);
    tft.setCursor(22, 83);
    tft.print("192.168.4.1");

    // mDNS alternative — just hostname.local, no http:// prefix
    tft.setTextColor(TFT_CYAN);
    tft.setTextSize(1);
    tft.setCursor(22, 106);
    char mdns[48];
    snprintf(mdns, sizeof(mdns), "%s.local", ssid);
    tft.print(mdns);

    // ── Password ─────────────────────────────────────────────────────────────
    String apPass = GetAPPassword();
    tft.setTextColor(0x4208);
    tft.setTextSize(1);
    tft.setCursor(22, 118);
    tft.print("Password");
    tft.setTextSize(2);
    tft.setCursor(22, 128);
    if (apPass.length() == 0) {
        // Open AP after a boot-button reset — no password, no QR code
        tft.setTextColor(TFT_YELLOW);
        tft.print("OPEN");
        tft.setTextSize(1);
        tft.setCursor(190, 40);
        tft.print("Button reset:");
        tft.setCursor(190, 52);
        tft.print("open network.");
        tft.setCursor(190, 70);
        tft.print("Save WiFi on the");
        tft.setCursor(190, 82);
        tft.print("web page to");
        tft.setCursor(190, 94);
        tft.print("secure it.");
        return;
    }
    tft.setTextColor(TFT_WHITE);
    tft.print(apPass);

    // ── QR code — version 3 (29 modules), scale 3 = 87x87 px ───────────────
    QRCode qrcode;
    char qrText[96];
    snprintf(qrText, sizeof(qrText), "WIFI:T:WPA;S:%s;P:%s;;", ssid, apPass.c_str());
    uint8_t qrcodeData[qrcode_getBufferSize(3)];
    qrcode_initText(&qrcode, qrcodeData, 3, ECC_LOW, qrText);

    const int qrScale = 3;
    const int qrX     = 190;
    const int qrY     = 32;
    tft.fillRect(qrX - 4, qrY - 4,
                 qrcode.size * qrScale + 8,
                 qrcode.size * qrScale + 8, TFT_WHITE);
    tft.startWrite();
    for (uint8_t y = 0; y < qrcode.size; y++) {
        for (uint8_t x = 0; x < qrcode.size; x++) {
            uint16_t col = qrcode_getModule(&qrcode, x, y) ? TFT_BLACK : TFT_WHITE;
            tft.fillRect(qrX + x * qrScale, qrY + y * qrScale, qrScale, qrScale, col);
        }
    }
    tft.endWrite();

    tft.setTextColor(TFT_WHITE);
    tft.setTextSize(1);
    tft.setCursor(qrX - 4, qrY + qrcode.size * qrScale + 10);
    tft.print("Scan to join WiFi");
}

// ── Display hardware seam (Display.cpp calls these) ───────────────────────────
#ifdef DISPLAY_TFT
#include "Display.h"

void TFTSetBrightness(uint8_t b) { tft.setBrightness(b); }

void _hw_init() {
    Log(NOTIFY, "TFT Init");
    TFTInit();
}

void _hw_clear()                    { TFTDisplayClear(); }
void _hw_brightness(uint8_t b)      { TFTSetBrightness(b); }
void _hw_boot_log(const char* line) { TFTBootLog(line); }
void _hw_ap_info(const char* ssid)  { TFTDisplayAPInfo(ssid); }
#endif // DISPLAY_TFT

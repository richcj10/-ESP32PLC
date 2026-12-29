#ifndef TFT_H
#define  TFT_H

// ST7789 240x320 on SPI, driven by LovyanGFX (TFT_eSPI does not support the S31).
// Pins come from the board profile (HAL/Board.h).
#define LGFX_USE_V1
#include <LovyanGFX.hpp>

// Full-screen PSRAM back-buffer — draw here, push once with Screen.pushSprite(0,0)
extern LGFX_Sprite Screen;

void TFTInit();
void TFTDisplayClear();
void TFTLogo();
void TFTSetBrightness(uint8_t b);   // 0-255, backlight PWM

void TFTDisplayAPInfo(const char* ssid);
void TFTBootLog(const char* line);

#endif

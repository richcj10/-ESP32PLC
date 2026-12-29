#ifndef MENU_H
#define  MENU_H

#include <stdint.h>

#define TFT 1
#define OLED 2

// TFT backlight: PIN_TFT_BL (HAL/Board.h), PWM driven by LovyanGFX (TFT.cpp)

void DisplaySaver();
void DisplayTimeoutReset();
void DisplayManager();
void DispalySleepControl(char value);
void DisplaySetup();
void DispalyConfigSet(char value);
void DisplayBrightnes(char Brightness);
void DisplayLog(const char *Text);
void DisplayClear();
void DisplayAPInfo(const char* ssid);
void DisplaySetAPMode(bool ap, const char* ssid);

/* Upload progress — disables screen saver and forces display on */
void DisplayUploadStatus(const char* title, uint8_t pct, const char* msg);
void DisplayUploadDone(bool success, const char* msg);

#endif

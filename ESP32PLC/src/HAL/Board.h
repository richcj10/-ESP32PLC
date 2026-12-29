#pragma once
// Board profiles for the ESP32-S31 PLC.
//
// Select one with a build flag in platformio.ini:
//   -DBOARD_S31_COREBOARD   ESP32-S31-Function-CoreBoard-1 (development, default)
//   -DBOARD_S31_PLC         custom PLC PCB (ESP32-S31-WROOM-3)
//
// All pin numbers used by the firmware come from here. Pins not available on a
// board are -1; code must check before using them.
//
// Reserved on every S31 board (never assign):
//   26-28, 30-32  flash (no in-package flash on the S31)
//   36            strap: flash voltage (VDD_SPI) - must read HIGH at reset
//                 until EFUSE_PMU_FLASH_POWER_SEL_EN/SEL are burned
//   33/34         USB Serial/JTAG
//   58/59         UART0 (console on the CoreBoard; ROM log pulses GPIO58 at reset)
//   60/61         straps: boot mode (61 must be HIGH at reset)

#if !defined(BOARD_S31_COREBOARD) && !defined(BOARD_S31_PLC)
#define BOARD_S31_COREBOARD
#endif

#if defined(BOARD_S31_COREBOARD) && defined(BOARD_S31_PLC)
#error "Select exactly one board profile"
#endif

// ── Ethernet PHY types (BOARD_ETH_PHY) ───────────────────────────────────────
// Core 4.0.0 (IDF 6.1) ships only the generic IEEE 802.3 PHY driver for the S31;
// chip-specific drivers moved out of IDF. Chip quirks are applied with register
// writes after init (see EthHAL.cpp, as for the YT8531 delays).
#define ETH_PHY_KIND_YT8531   1   // RGMII gigabit (CoreBoard): generic + delay setup
#define ETH_PHY_KIND_GENERIC  2   // RMII 10/100, any IEEE 802.3 PHY (e.g. LAN8720A)

// ── Ethernet interface (BOARD_ETH_IF) ────────────────────────────────────────
#define ETH_IF_RGMII  1
#define ETH_IF_RMII   2

// ── RMII clock source (BOARD_ETH_RMII_CLK) ───────────────────────────────────
#define ETH_RMII_CLK_EXT_IN  1    // 50 MHz from PHY/oscillator into GPIO13
#define ETH_RMII_CLK_OUT     2    // S31 generates 50 MHz on GPIO13

#if defined(BOARD_S31_COREBOARD)
// ═════════════════════════════════════════════════════════════════════════════
//  ESP32-S31-Function-CoreBoard-1 (J2 header pins only)
// ═════════════════════════════════════════════════════════════════════════════
#define BOARD_NAME            "S31-CoreBoard"

// Ethernet: on-board YT8531, RGMII (IO MUX pins 8-19 fixed)
#define BOARD_ETH_IF          ETH_IF_RGMII
#define BOARD_ETH_PHY         ETH_PHY_KIND_YT8531
#define BOARD_ETH_PHY_ADDR    -1          // auto-detect
#define PIN_ETH_MDC           5
#define PIN_ETH_MDIO          6
#define PIN_ETH_PHY_RST       7
// (GPIO4 = PHY INT_N via 0R on this board - leave unused)

// TFT (ST7789, SPI)
#define PIN_TFT_MOSI          38
#define PIN_TFT_SCLK          40
#define PIN_TFT_CS            35
#define PIN_TFT_DC            39
#define PIN_TFT_RST           0
#define PIN_TFT_BL            1

// I2C (HDC2080, PCF8574 joystick, OLED)
#define PIN_I2C_SDA           2
#define PIN_I2C_SCL           3

// RS485 (Serial1) to remote Modbus nodes
#define PIN_RS485_RX          21
#define PIN_RS485_TX          22
#define PIN_RS485_DIR         23

// LEDs
#define PIN_USER_LED          25
#define PIN_STATUS_LED        60          // on-board WS2812

// RP2040 I/O co-processor (Raspberry Pi Pico wired to the header)
#define PIN_RP_SCK            43
#define PIN_RP_MOSI           44
#define PIN_RP_MISO           45
#define PIN_RP_CS             46
#define PIN_RP_IRQ            47
#define PIN_RP_RUN            48
#define PIN_RP_BOOTSEL        49

#elif defined(BOARD_S31_PLC)
// ═════════════════════════════════════════════════════════════════════════════
//  Custom PLC PCB (ESP32-S31-WROOM-3, RMII 10/100, USB Serial/JTAG console)
// ═════════════════════════════════════════════════════════════════════════════
#define BOARD_NAME            "S31-PLC"

// Ethernet: RMII 10/100 (IO MUX: TXD0 8, TXD1 9, TX_EN 12, REF_CLK 13,
// CRS_DV 15, RXD1 18, RXD0 19). PHY chip and clock source not chosen yet.
#define BOARD_ETH_IF          ETH_IF_RMII
#ifndef BOARD_ETH_PHY
#define BOARD_ETH_PHY         ETH_PHY_KIND_GENERIC
#endif
#ifndef BOARD_ETH_RMII_CLK
#define BOARD_ETH_RMII_CLK    ETH_RMII_CLK_EXT_IN
#endif
#define BOARD_ETH_PHY_ADDR    -1
#define PIN_ETH_MDC           5
#define PIN_ETH_MDIO          6
#define PIN_ETH_PHY_RST       7
#define PIN_ETH_RMII_CLK      13
#define PIN_ETH_RMII_TXD0     8
#define PIN_ETH_RMII_TXD1     9
#define PIN_ETH_RMII_TX_EN    12
#define PIN_ETH_RMII_CRS_DV   15
#define PIN_ETH_RMII_RXD0     19
#define PIN_ETH_RMII_RXD1     18

// TFT (ST7789, SPI)
#define PIN_TFT_MOSI          38
#define PIN_TFT_SCLK          40
#define PIN_TFT_CS            35
#define PIN_TFT_DC            39
#define PIN_TFT_RST           0
#define PIN_TFT_BL            1

// I2C (HDC2080, PCF8574 joystick)
#define PIN_I2C_SDA           2
#define PIN_I2C_SCL           3

// RS485 (Serial1)
#define PIN_RS485_RX          21
#define PIN_RS485_TX          22
#define PIN_RS485_DIR         23

// LEDs
#define PIN_USER_LED          25
#define PIN_STATUS_LED        60          // WS2812

// RP2040 I/O co-processor
#define PIN_RP_SCK            10
#define PIN_RP_MOSI           11
#define PIN_RP_MISO           14
#define PIN_RP_CS             16
#define PIN_RP_IRQ            17
#define PIN_RP_RUN            4
#define PIN_RP_BOOTSEL        37

// GPIO61: reserved (optional BOOT button / joystick-centre diode).
// Spare: 20, 24, 36 (after eFuse burn), 42-57, 58, 59.
#endif

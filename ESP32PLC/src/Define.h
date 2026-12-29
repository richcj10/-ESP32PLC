#ifndef DEFINE_H
#define  DEFINE_H

#define SREENTIMEOUT    20000
#define AP_SCREEN_TIMEOUT 60000

// Board pins (RS485, user LED, I2C, TFT, Ethernet, RP2040 link) live in HAL/Board.h.
// PLC inputs/outputs move to the RP2040 I/O co-processor (S31 shield, device type 2).
// The S3 user switch (GPIO0) is gone: GPIO0 is TFT reset on the S31.
#include "HAL/Board.h"

#define HIGHRSSI 56
#define LOWRSSI 80

#define REMOTE_CONFIG_REV "2.0"

#endif  /* DEFINE_H */

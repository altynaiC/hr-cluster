#pragma once

#include "esp_err.h"

/** Initialize the USB OTG HS device stack (CDC ACM for enumeration bring-up). */
esp_err_t carplay_usb_init(void);

#pragma once

#include "esp_err.h"

/**
 * Wired CarPlay USB Host bring-up (Task #4, milestone 4.1).
 *
 * The ESP32-P4 is the USB Host on the OTG HS port (USB 2.0 Type-A socket):
 *   1. wait for an Apple device (VID 0x05ac)
 *   2. read every configuration descriptor; if no configuration has both the
 *      Apple USB Multiplexor (ff/fe/02) and a CDC-NCM function (02/0d), send
 *      vendor request 0x52 (IN, value 0, index 4, 1 byte) so the iPhone
 *      re-enumerates with its CarPlay configurations
 *   3. re-enumerate with the CarPlay configuration selected (learned value is
 *      fed back through the USB Host enumeration filter callback)
 *   4. claim the USBMUX interface, run the USBMUX v2 handshake and open a TCP
 *      connection to the lockdown port (62078)
 *
 * Needs CONFIG_CARPLAY_USB_HOST=y and CONFIG_USB_HOST_ENABLE_ENUM_FILTER_CALLBACK=y.
 * Mutually exclusive with CONFIG_CARPLAY_USB_DEVICE (same OTG HS controller;
 * unplug the OTG Type-C cable before using the Type-A host port).
 */
esp_err_t carplay_host_init(void);

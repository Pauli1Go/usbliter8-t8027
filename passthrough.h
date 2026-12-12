#pragma once

#include "bus.h"

#include <stdbool.h>

// Shows the phone to the computer on the USB-C port, for good. Runs on the
// USB core: usb_bus_start(passthrough_run, NULL).
int passthrough_run(bus_t *b, void *ctx);

// Calls fn on core0 while passthrough holds still out of flash, with
// interrupts off: for reading BOOT, which blocks flash
bool passthrough_paused(bool (*fn)(void));

// Exploit failed: a vendor device with only the log and BOOTSEL requests
int status_run(bus_t *b, void *ctx);

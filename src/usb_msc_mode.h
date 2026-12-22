#pragma once

#include <GfxRenderer.h>
#include <HalGPIO.h>

// Enters exclusive USB Mass Storage (USB Drive) mode, exposing microSD to PC via USB-C.
// Blocks until host ejects the drive or user presses any physical button, then cleanly
// syncs SD, disconnects USB, and reboots so SdFat & normal USB-Serial/JTAG restore cleanly.
void usbMscRunBlocking(GfxRenderer& r, HalGPIO& gpio);

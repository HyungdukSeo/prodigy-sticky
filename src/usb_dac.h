#pragma once

#include <cstddef>
#include <cstdint>

// Native ESP32-S3 USB Host UAC 1.0 (USB Audio Class) Isochronous OUT driver
// Supports standard USB-C DAC dongles & USB-C earphones (16-bit PCM stereo/mono).

bool usbDacStart(bool force = false);
void usbDacStop();

bool usbDacIsRunning();
bool usbDacIsConnected();
int usbDacSampleRate();
int usbDacChannels();
const char* usbDacStatusText();

// Write decoded 16-bit signed PCM frames into the USB DAC ring buffer.
// Automatically resamples & maps channels to match the connected DAC, applying volPct (0..100).
// Returns number of source frames accepted.
size_t usbDacWritePcm(const int16_t* samples, size_t frameCount,
                      int srcRate, int srcChannels, int volPct);

// Available free frame capacity in PCM ring buffer
size_t usbDacFreeFrames();
void usbDacFlush();

#include "usb_dac.h"

#include <Arduino.h>
#include <driver/usb_serial_jtag.h>
#include <esp_heap_caps.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <usb/usb_helpers.h>
#include <usb/usb_host.h>
#include <cstring>

// UAC 1.0 AudioStreaming constants (USB_CLASS_AUDIO = 0x01 comes from usb_types_ch9.h)
static constexpr uint8_t USB_SUBCLASS_AUDIOSTREAMING = 0x02;
static constexpr uint8_t CS_INTERFACE = 0x24;
static constexpr uint8_t AS_FORMAT_TYPE = 0x02;
static constexpr uint8_t UAC_SET_CUR = 0x01;
static constexpr uint16_t UAC_EP_SAMPLING_FREQ_CONTROL = 0x0100;

static constexpr int NUM_ISO_XFERS = 4;
static constexpr int PACKETS_PER_XFER = 4;
static constexpr size_t PCM_RING_BYTES = 32768;  // ~170ms @ 48kHz 16-bit stereo

struct UacEndpointInfo {
  bool found = false;
  uint8_t ifaceNum = 0;
  uint8_t altSetting = 0;
  uint8_t epAddr = 0;
  uint16_t maxPacketSize = 0;
  uint8_t channels = 2;
  uint8_t bitRes = 16;
  uint32_t chosenRate = 48000;
};

static volatile bool hostInstalled = false;
static volatile bool stopRequested = false;
static volatile bool dacConnected = false;
static volatile bool streamingActive = false;

static TaskHandle_t daemonTaskHandle = nullptr;
static TaskHandle_t clientTaskHandle = nullptr;
static usb_host_client_handle_t clientHdl = nullptr;
static usb_device_handle_t devHdl = nullptr;
static uint8_t devAddr = 0;
static UacEndpointInfo dacInfo = {};
static usb_transfer_t* isoXfers[NUM_ISO_XFERS] = {nullptr};
static SemaphoreHandle_t ctrlDoneSem = nullptr;
static volatile esp_err_t ctrlLastStatus = ESP_OK;

static char dacStatusBuf[48] = "USB DAC Off";

// Lock-free single-producer / single-consumer PCM byte ring buffer
static uint8_t* pcmRing = nullptr;
static volatile size_t pcmHead = 0;
static volatile size_t pcmTail = 0;
static uint32_t fracAccum = 0;  // For exact 44.1kHz (44/45 samples per ms)

// Linear resampler phase accumulator (fixed-point 16.16)
static uint32_t rsPhase = 0;
static int16_t rsPrevL = 0;
static int16_t rsPrevR = 0;

static inline size_t pcmUsedBytes() {
  size_t h = pcmHead, t = pcmTail;
  return (h >= t) ? (h - t) : (PCM_RING_BYTES - t + h);
}

static inline size_t pcmFreeBytes() {
  return PCM_RING_BYTES - 1 - pcmUsedBytes();
}

static size_t pcmPopBytes(uint8_t* dst, size_t want) {
  size_t avail = pcmUsedBytes();
  size_t take = (want < avail) ? want : avail;
  size_t t = pcmTail;
  size_t first = PCM_RING_BYTES - t;
  if (first > take) first = take;
  memcpy(dst, pcmRing + t, first);
  if (take > first) {
    memcpy(dst + first, pcmRing, take - first);
  }
  pcmTail = (t + take) % PCM_RING_BYTES;
  return take;
}

static void pcmPushSample(int16_t l, int16_t r, int dstCh) {
  size_t frameBytes = (dstCh == 1) ? 2 : 4;
  if (pcmFreeBytes() < frameBytes) return;
  uint8_t tmp[4];
  if (dstCh == 1) {
    int16_t m = (int16_t)(((int32_t)l + (int32_t)r) >> 1);
    tmp[0] = (uint8_t)(m & 0xFF);
    tmp[1] = (uint8_t)((m >> 8) & 0xFF);
  } else {
    tmp[0] = (uint8_t)(l & 0xFF);
    tmp[1] = (uint8_t)((l >> 8) & 0xFF);
    tmp[2] = (uint8_t)(r & 0xFF);
    tmp[3] = (uint8_t)((r >> 8) & 0xFF);
  }
  size_t h = pcmHead;
  for (size_t i = 0; i < frameBytes; i++) {
    pcmRing[h] = tmp[i];
    h = (h + 1) % PCM_RING_BYTES;
  }
  pcmHead = h;
}

// ===========================================================================
// UAC 1.0 Descriptor Parser
// ===========================================================================

static UacEndpointInfo parseUacOutConfig(const usb_config_desc_t* cfg) {
  UacEndpointInfo best = {};
  if (!cfg) return best;

  int off = 0;
  const usb_standard_desc_t* desc = (const usb_standard_desc_t*)cfg;
  bool inAudioStream = false;
  uint8_t curIface = 0;
  uint8_t curAlt = 0;
  uint8_t curCh = 2;
  uint8_t curBits = 16;
  uint32_t curRate = 48000;

  while ((desc = usb_parse_next_descriptor(desc, cfg->wTotalLength, &off)) != nullptr) {
    if (desc->bDescriptorType == USB_B_DESCRIPTOR_TYPE_INTERFACE) {
      const usb_intf_desc_t* intf = (const usb_intf_desc_t*)desc;
      if (intf->bInterfaceClass == USB_CLASS_AUDIO &&
          intf->bInterfaceSubClass == USB_SUBCLASS_AUDIOSTREAMING &&
          intf->bAlternateSetting > 0) {
        inAudioStream = true;
        curIface = intf->bInterfaceNumber;
        curAlt = intf->bAlternateSetting;
        curCh = 2;
        curBits = 16;
        curRate = 48000;
      } else {
        inAudioStream = false;
      }
    } else if (inAudioStream && desc->bDescriptorType == CS_INTERFACE && desc->bLength >= 11) {
      const uint8_t* raw = (const uint8_t*)desc;
      if (raw[2] == AS_FORMAT_TYPE && raw[3] == 1) {  // FORMAT_TYPE_I
        curCh = raw[4];
        curBits = raw[6];
        uint8_t samFreqType = raw[7];
        if (samFreqType == 0 && desc->bLength >= 14) {
          // Continuous range: tLowerSamFreq .. tUpperSamFreq
          uint32_t lo = raw[8] | ((uint32_t)raw[9] << 8) | ((uint32_t)raw[10] << 16);
          uint32_t hi = raw[11] | ((uint32_t)raw[12] << 8) | ((uint32_t)raw[13] << 16);
          if (44100 >= lo && 44100 <= hi) curRate = 44100;
          else if (48000 >= lo && 48000 <= hi) curRate = 48000;
          else curRate = lo;
        } else if (samFreqType > 0) {
          uint32_t pick = 0;
          for (uint8_t i = 0; i < samFreqType; i++) {
            int pos = 8 + i * 3;
            if (pos + 2 >= desc->bLength) break;
            uint32_t f = raw[pos] | ((uint32_t)raw[pos + 1] << 8) | ((uint32_t)raw[pos + 2] << 16);
            if (f == 44100) { pick = 44100; break; }
            if (f == 48000) pick = 48000;
            else if (pick == 0) pick = f;
          }
          if (pick > 0) curRate = pick;
        }
      }
    } else if (inAudioStream && desc->bDescriptorType == USB_B_DESCRIPTOR_TYPE_ENDPOINT) {
      const usb_ep_desc_t* ep = (const usb_ep_desc_t*)desc;
      bool isIso = ((ep->bmAttributes & USB_BM_ATTRIBUTES_XFERTYPE_MASK) == USB_BM_ATTRIBUTES_XFER_ISOC);
      bool isOut = ((ep->bEndpointAddress & 0x80) == 0);
      if (isIso && isOut && curBits == 16 && (curCh == 1 || curCh == 2)) {
        // Prefer 16-bit stereo over mono
        if (!best.found || (curCh == 2 && best.channels != 2)) {
          best.found = true;
          best.ifaceNum = curIface;
          best.altSetting = curAlt;
          best.epAddr = ep->bEndpointAddress;
          best.maxPacketSize = ep->wMaxPacketSize & 0x07FF;
          best.channels = curCh;
          best.bitRes = curBits;
          best.chosenRate = curRate;
        }
      }
    }
  }
  return best;
}

// ===========================================================================
// Control & Isochronous Transfer Callbacks
// ===========================================================================

static void ctrlTransferCb(usb_transfer_t* xfer) {
  ctrlLastStatus = (xfer->status == USB_TRANSFER_STATUS_COMPLETED) ? ESP_OK : ESP_FAIL;
  if (ctrlDoneSem) xSemaphoreGive(ctrlDoneSem);
}

static esp_err_t sendSyncControl(uint8_t bmReqType, uint8_t bReq,
                                 uint16_t wVal, uint16_t wIdx,
                                 const uint8_t* payload, uint16_t wLen) {
  if (!clientHdl || !devHdl || !ctrlDoneSem) return ESP_ERR_INVALID_STATE;
  usb_transfer_t* xfer = nullptr;
  esp_err_t err = usb_host_transfer_alloc(sizeof(usb_setup_packet_t) + wLen, 0, &xfer);
  if (err != ESP_OK || !xfer) return ESP_ERR_NO_MEM;

  usb_setup_packet_t* setup = (usb_setup_packet_t*)xfer->data_buffer;
  setup->bmRequestType = bmReqType;
  setup->bRequest = bReq;
  setup->wValue = wVal;
  setup->wIndex = wIdx;
  setup->wLength = wLen;
  if (wLen > 0 && payload) {
    memcpy(xfer->data_buffer + sizeof(usb_setup_packet_t), payload, wLen);
  }
  xfer->num_bytes = sizeof(usb_setup_packet_t) + wLen;
  xfer->device_handle = devHdl;
  xfer->bEndpointAddress = 0;
  xfer->callback = ctrlTransferCb;
  xfer->context = nullptr;

  xSemaphoreTake(ctrlDoneSem, 0);
  err = usb_host_transfer_submit_control(clientHdl, xfer);
  if (err == ESP_OK) {
    if (xSemaphoreTake(ctrlDoneSem, pdMS_TO_TICKS(1000)) == pdTRUE) {
      err = ctrlLastStatus;
    } else {
      err = ESP_ERR_TIMEOUT;
    }
  }
  usb_host_transfer_free(xfer);
  return err;
}

static uint16_t nextIsoPacketBytes() {
  uint32_t frameBytes = (uint32_t)dacInfo.channels * 2;
  uint32_t samples = dacInfo.chosenRate / 1000;
  uint32_t rem = dacInfo.chosenRate % 1000;
  fracAccum += rem;
  if (fracAccum >= 1000) {
    fracAccum -= 1000;
    samples++;
  }
  uint32_t bytes = samples * frameBytes;
  if (bytes > dacInfo.maxPacketSize) bytes = dacInfo.maxPacketSize;
  return (uint16_t)bytes;
}

static void fillAndSubmitIsoXfer(usb_transfer_t* xfer) {
  if (!xfer || !streamingActive || !devHdl || stopRequested) return;

  size_t bufOff = 0;
  for (int i = 0; i < xfer->num_isoc_packets; i++) {
    uint16_t pktBytes = nextIsoPacketBytes();
    xfer->isoc_packet_desc[i].num_bytes = pktBytes;
    size_t got = pcmPopBytes(xfer->data_buffer + bufOff, pktBytes);
    if (got < pktBytes) {
      memset(xfer->data_buffer + bufOff + got, 0, pktBytes - got);
    }
    bufOff += pktBytes;
  }
  xfer->num_bytes = bufOff;
  usb_host_transfer_submit(xfer);
}

static void isoTransferCb(usb_transfer_t* xfer) {
  if (!streamingActive || stopRequested || !devHdl) return;
  if (xfer->status == USB_TRANSFER_STATUS_NO_DEVICE ||
      xfer->status == USB_TRANSFER_STATUS_CANCELED) {
    return;
  }
  fillAndSubmitIsoXfer(xfer);
}

static void teardownDevice() {
  streamingActive = false;
  dacConnected = false;

  if (devHdl && dacInfo.found) {
    usb_host_endpoint_halt(devHdl, dacInfo.epAddr);
    usb_host_endpoint_flush(devHdl, dacInfo.epAddr);
    usb_host_interface_release(clientHdl, devHdl, dacInfo.ifaceNum);
  }
  for (int i = 0; i < NUM_ISO_XFERS; i++) {
    if (isoXfers[i]) {
      usb_host_transfer_free(isoXfers[i]);
      isoXfers[i] = nullptr;
    }
  }
  if (devHdl && clientHdl) {
    usb_host_device_close(clientHdl, devHdl);
  }
  devHdl = nullptr;
  devAddr = 0;
  dacInfo = {};
  snprintf(dacStatusBuf, sizeof(dacStatusBuf), "Waiting USB DAC...");
}

static void setupConnectedDevice(uint8_t addr) {
  if (!clientHdl) return;
  if (usb_host_device_open(clientHdl, addr, &devHdl) != ESP_OK) {
    snprintf(dacStatusBuf, sizeof(dacStatusBuf), "USB open failed");
    return;
  }
  devAddr = addr;

  const usb_config_desc_t* cfg = nullptr;
  if (usb_host_get_active_config_descriptor(devHdl, &cfg) != ESP_OK || !cfg) {
    teardownDevice();
    snprintf(dacStatusBuf, sizeof(dacStatusBuf), "USB desc error");
    return;
  }

  dacInfo = parseUacOutConfig(cfg);
  if (!dacInfo.found) {
    teardownDevice();
    snprintf(dacStatusBuf, sizeof(dacStatusBuf), "Not a UAC1 DAC");
    return;
  }

  if (usb_host_interface_claim(clientHdl, devHdl, dacInfo.ifaceNum, dacInfo.altSetting) != ESP_OK) {
    teardownDevice();
    snprintf(dacStatusBuf, sizeof(dacStatusBuf), "USB claim failed");
    return;
  }

  // SET_INTERFACE(ifaceNum, altSetting)
  sendSyncControl(0x01, 0x0B, dacInfo.altSetting, dacInfo.ifaceNum, nullptr, 0);

  // UAC 1.0 SET_CUR endpoint sampling frequency (optional on fixed-rate DACs, ignore failure)
  uint8_t rateBytes[3] = {
    (uint8_t)(dacInfo.chosenRate & 0xFF),
    (uint8_t)((dacInfo.chosenRate >> 8) & 0xFF),
    (uint8_t)((dacInfo.chosenRate >> 16) & 0xFF)
  };
  sendSyncControl(0x22, UAC_SET_CUR, UAC_EP_SAMPLING_FREQ_CONTROL, dacInfo.epAddr, rateBytes, 3);

  size_t perXferBytes = (size_t)dacInfo.maxPacketSize * PACKETS_PER_XFER;
  if (perXferBytes < 256) perXferBytes = 256;
  for (int i = 0; i < NUM_ISO_XFERS; i++) {
    if (usb_host_transfer_alloc(perXferBytes, PACKETS_PER_XFER, &isoXfers[i]) != ESP_OK) {
      teardownDevice();
      snprintf(dacStatusBuf, sizeof(dacStatusBuf), "USB xfer OOM");
      return;
    }
    isoXfers[i]->device_handle = devHdl;
    isoXfers[i]->bEndpointAddress = dacInfo.epAddr;
    isoXfers[i]->callback = isoTransferCb;
    isoXfers[i]->context = nullptr;
  }

  fracAccum = 0;
  dacConnected = true;
  streamingActive = true;
  snprintf(dacStatusBuf, sizeof(dacStatusBuf), "USB DAC %ukHz %s",
           (unsigned)(dacInfo.chosenRate / 1000), dacInfo.channels == 2 ? "Stereo" : "Mono");

  for (int i = 0; i < NUM_ISO_XFERS; i++) {
    fillAndSubmitIsoXfer(isoXfers[i]);
  }
}

// ===========================================================================
// USB Host Tasks
// ===========================================================================

static void clientEventCb(const usb_host_client_event_msg_t* msg, void*) {
  if (!msg) return;
  if (msg->event == USB_HOST_CLIENT_EVENT_NEW_DEV) {
    if (!devHdl) setupConnectedDevice(msg->new_dev.address);
  } else if (msg->event == USB_HOST_CLIENT_EVENT_DEV_GONE) {
    if (msg->dev_gone.dev_hdl == devHdl) teardownDevice();
  }
}

static void usbDaemonTask(void*) {
  while (!stopRequested) {
    uint32_t eventFlags = 0;
    usb_host_lib_handle_events(pdMS_TO_TICKS(100), &eventFlags);
    if (eventFlags & USB_HOST_LIB_EVENT_FLAGS_NO_CLIENTS) {
      usb_host_device_free_all();
    }
  }
  daemonTaskHandle = nullptr;
  vTaskDelete(nullptr);
}

static void usbClientTask(void*) {
  usb_host_client_config_t cliCfg = {};
  cliCfg.is_synchronous = false;
  cliCfg.max_num_event_msg = 6;
  cliCfg.async.client_event_callback = clientEventCb;
  cliCfg.async.callback_arg = nullptr;

  if (usb_host_client_register(&cliCfg, &clientHdl) != ESP_OK) {
    clientTaskHandle = nullptr;
    vTaskDelete(nullptr);
    return;
  }

  while (!stopRequested) {
    usb_host_client_handle_events(clientHdl, pdMS_TO_TICKS(50));
  }

  teardownDevice();
  usb_host_client_deregister(clientHdl);
  clientHdl = nullptr;
  clientTaskHandle = nullptr;
  vTaskDelete(nullptr);
}

// ===========================================================================
// Public API
// ===========================================================================

bool usbDacStart(bool force) {
  if (hostInstalled) return true;

  // Never hijack USB-Serial/JTAG while tethered to a PC unless user explicitly forces USB DAC!
  if (!force && usb_serial_jtag_is_connected()) {
    snprintf(dacStatusBuf, sizeof(dacStatusBuf), "USB tethered (PC)");
    return false;
  }

  if (!pcmRing) {
    pcmRing = (uint8_t*)heap_caps_malloc(PCM_RING_BYTES, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!pcmRing) {
      pcmRing = (uint8_t*)heap_caps_malloc(PCM_RING_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    }
    if (!pcmRing) return false;
  }
  if (!ctrlDoneSem) ctrlDoneSem = xSemaphoreCreateBinary();

  pcmHead = 0;
  pcmTail = 0;
  stopRequested = false;

  usb_host_config_t hostCfg = {};
  hostCfg.skip_phy_setup = false;
  hostCfg.intr_flags = ESP_INTR_FLAG_LEVEL1;
  if (usb_host_install(&hostCfg) != ESP_OK) {
    snprintf(dacStatusBuf, sizeof(dacStatusBuf), "USB Host init err");
    return false;
  }

  hostInstalled = true;
  snprintf(dacStatusBuf, sizeof(dacStatusBuf), "Waiting USB DAC...");
  xTaskCreatePinnedToCore(usbDaemonTask, "usb_dmn", 4096, nullptr, 4, &daemonTaskHandle, 0);
  xTaskCreatePinnedToCore(usbClientTask, "usb_cli", 4096, nullptr, 4, &clientTaskHandle, 0);
  return true;
}

void usbDacStop() {
  if (!hostInstalled) return;
  stopRequested = true;
  unsigned long t0 = millis();
  while ((clientTaskHandle != nullptr || daemonTaskHandle != nullptr) && (millis() - t0 < 800)) {
    delay(20);
  }
  usb_host_uninstall();
  hostInstalled = false;
  dacConnected = false;
  streamingActive = false;
  snprintf(dacStatusBuf, sizeof(dacStatusBuf), "USB DAC Off");
}

bool usbDacIsRunning() { return hostInstalled; }
bool usbDacIsConnected() { return dacConnected; }
int usbDacSampleRate() { return dacConnected ? (int)dacInfo.chosenRate : 44100; }
int usbDacChannels() { return dacConnected ? (int)dacInfo.channels : 2; }
const char* usbDacStatusText() { return dacStatusBuf; }

size_t usbDacFreeFrames() {
  size_t fb = (dacConnected && dacInfo.channels == 1) ? 2 : 4;
  return pcmFreeBytes() / fb;
}

void usbDacFlush() {
  pcmTail = pcmHead;
  rsPhase = 0;
  rsPrevL = 0;
  rsPrevR = 0;
}

size_t usbDacWritePcm(const int16_t* samples, size_t frameCount,
                      int srcRate, int srcChannels, int volPct) {
  if (!dacConnected || !pcmRing || !samples || frameCount == 0 || srcRate <= 0) return 0;

  const int dstRate = (int)dacInfo.chosenRate;
  const int dstCh = (int)dacInfo.channels;
  if (volPct < 0) volPct = 0;
  if (volPct > 100) volPct = 100;
  // Smooth perceptual volume curve (0..256)
  const int32_t gainQ8 = (volPct * volPct * 256) / 10000;

  if (srcRate == dstRate) {
    size_t written = 0;
    size_t frameBytes = (dstCh == 1) ? 2 : 4;
    while (written < frameCount && pcmFreeBytes() >= frameBytes) {
      int32_t l = (srcChannels == 1) ? samples[written] : samples[written * 2];
      int32_t r = (srcChannels == 1) ? l : samples[written * 2 + 1];
      l = (l * gainQ8) >> 8;
      r = (r * gainQ8) >> 8;
      pcmPushSample((int16_t)l, (int16_t)r, dstCh);
      written++;
    }
    return written;
  }

  // Fixed-point 16.16 linear resampler (e.g. 44.1kHz -> 48kHz)
  const uint32_t step = (uint32_t)(((uint64_t)srcRate << 16) / (uint64_t)dstRate);
  const size_t frameBytes = (dstCh == 1) ? 2 : 4;

  size_t srcIdx = 0;
  while (srcIdx < frameCount && pcmFreeBytes() >= frameBytes) {
    int16_t curL = (srcChannels == 1) ? samples[srcIdx] : samples[srcIdx * 2];
    int16_t curR = (srcChannels == 1) ? curL : samples[srcIdx * 2 + 1];
    while (rsPhase < 65536U && pcmFreeBytes() >= frameBytes) {
      uint32_t frac = rsPhase;
      int32_t l = ((int32_t)rsPrevL * (int32_t)(65536 - frac) + (int32_t)curL * (int32_t)frac) >> 16;
      int32_t r = ((int32_t)rsPrevR * (int32_t)(65536 - frac) + (int32_t)curR * (int32_t)frac) >> 16;
      l = (l * gainQ8) >> 8;
      r = (r * gainQ8) >> 8;
      pcmPushSample((int16_t)l, (int16_t)r, dstCh);
      rsPhase += step;
    }
    if (rsPhase >= 65536U) {
      rsPhase -= 65536U;
      rsPrevL = curL;
      rsPrevR = curR;
      srcIdx++;
    } else {
      break;  // Ring buffer full; caller will retry remaining frames
    }
  }
  return srcIdx;
}

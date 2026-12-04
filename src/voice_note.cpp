#include "voice_note.h"
#include "ui_core.h"
#include "korean_font.h"
#include "notes_app.h"
#include "pepe_chat.h"
#include "rtc_clock.h"
#include "storage_mgr.h"
#include "wifi_mgr.h"
#include "tailscale_mgr.h"

#include <Arduino.h>
#include <WiFi.h>
#include <board_pins.h>
#include <driver/gpio.h>
#include <driver/i2s_common.h>
#include <driver/i2s_pdm.h>
#include <esp_http_client.h>
#include <esp_crt_bundle.h>
#include <esp_heap_caps.h>
#include <mbedtls/base64.h>
#include <mbedtls/ssl.h>
#include <cJSON.h>
#include <freertos/FreeRTOS.h>
#include <freertos/idf_additions.h>
#include <freertos/task.h>
#include <freertos/semphr.h>

#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <string>
#include <vector>

extern GfxRenderer gRenderer;

static constexpr uint32_t VOICE_SAMPLE_RATE = 16000;
static constexpr uint32_t VOICE_MAX_SEC = 45;
static constexpr size_t WAV_HEADER_SIZE = 44;
static constexpr size_t VOICE_MAX_PCM_BYTES = VOICE_SAMPLE_RATE * 2 * VOICE_MAX_SEC;  // 1.44 MB in PSRAM
static constexpr size_t VOICE_BUF_TOTAL = WAV_HEADER_SIZE + VOICE_MAX_PCM_BYTES;

enum class VoiceState : uint8_t {
  IDLE = 0,
  RECORDING,
  TRANSCRIBING,
  DONE,
  ERROR
};

enum class VoiceJob : uint8_t {
  NONE = 0,
  RECORD_AND_STT,
  RETRY_STT
};

struct SttConfigSnap {
  std::string prov;
  std::string key;
  std::string url;
  std::string model;
};

static SemaphoreHandle_t voiceMutex = nullptr;
static SemaphoreHandle_t voiceWakeSem = nullptr;
static TaskHandle_t voiceWorkerHandle = nullptr;

static volatile VoiceState vState = VoiceState::IDLE;
static volatile bool workerBusy = false;
static volatile bool stopRecRequested = false;
static volatile bool cancelRecRequested = false;
static volatile bool pushToTalkActive = false;
static volatile bool inlineChatMode = false;

static VoiceJob pendingJob = VoiceJob::NONE;
static SttConfigSnap jobCfg;

static uint8_t* wavBuf = nullptr;   // PSRAM buffer: [0..43]=WAV header, [44..]=16kHz 16-bit mono PCM
static volatile size_t wavPcmBytes = 0;
static volatile int liveMicLevel = 0;  // 0..100
static unsigned long recStartMs = 0;
static unsigned long lastRecUiMs = 0;
static AppScreen prevScreen = AppScreen::HOME;

static std::string vStatus = "Hold AI button and speak (Korean / English)";
static std::string vTranscript;
static std::string vSavedFilename;
static bool pendingSaveToNotes = false;
static bool pendingPasteToChat = false;
static bool pendingChatError = false;

static void setVoiceErrorLocked(const std::string& msg) {
  vState = VoiceState::ERROR;
  vStatus = msg;
  if (inlineChatMode) pendingChatError = true;
}

static void snapshotSttConfigLocked() {
  jobCfg.prov = gConfig.sttProvider[0] ? gConfig.sttProvider : "groq";
  jobCfg.key = gConfig.sttApiKey;
  jobCfg.url = gConfig.sttUrl;
  jobCfg.model = gConfig.sttModel;
}

// ===========================================================================
// Crisp Piezo Buzzer Feedback (GPIO 48)
// ===========================================================================

static void voiceBeep(int freqHz, int durMs) {
  pinMode(BUZZER_PIN, OUTPUT);
  if (freqHz <= 0 || durMs <= 0) return;
  int halfPeriodUs = 500000 / freqHz;
  unsigned long endUs = micros() + (unsigned long)durMs * 1000UL;
  while ((long)(endUs - micros()) > 0) {
    digitalWrite(BUZZER_PIN, HIGH);
    delayMicroseconds(halfPeriodUs);
    digitalWrite(BUZZER_PIN, LOW);
    delayMicroseconds(halfPeriodUs);
  }
  digitalWrite(BUZZER_PIN, LOW);
}

// ===========================================================================
// Provider Labels & Config Helpers
// ===========================================================================

const char* voiceSttProviderLabel(const char* prov) {
  if (!prov) return "Groq Whisper";
  if (strcmp(prov, "openai") == 0) return "OpenAI Whisper";
  if (strcmp(prov, "gemini") == 0) return "Gemini 2.5";
  if (strcmp(prov, "custom") == 0) return "Custom Whisper";
  return "Groq Whisper";
}

void voiceSttCycleProvider() {
  if (strcmp(gConfig.sttProvider, "groq") == 0) strcpy(gConfig.sttProvider, "openai");
  else if (strcmp(gConfig.sttProvider, "openai") == 0) strcpy(gConfig.sttProvider, "gemini");
  else if (strcmp(gConfig.sttProvider, "gemini") == 0) strcpy(gConfig.sttProvider, "custom");
  else strcpy(gConfig.sttProvider, "groq");
  storageSaveConfig(gConfig);
}

static void writeWavHeader(uint8_t* dst, uint32_t pcmBytes) {
  uint32_t fileSizeMinus8 = pcmBytes + 36;
  uint32_t byteRate = VOICE_SAMPLE_RATE * 2;
  uint16_t blockAlign = 2;
  uint16_t bitsPerSample = 16;

  memcpy(dst + 0, "RIFF", 4);
  memcpy(dst + 4, &fileSizeMinus8, 4);
  memcpy(dst + 8, "WAVE", 4);
  memcpy(dst + 12, "fmt ", 4);
  uint32_t fmtSize = 16;
  uint16_t audioFmt = 1;  // PCM
  uint16_t channels = 1;
  memcpy(dst + 16, &fmtSize, 4);
  memcpy(dst + 20, &audioFmt, 2);
  memcpy(dst + 22, &channels, 2);
  memcpy(dst + 24, &VOICE_SAMPLE_RATE, 4);
  memcpy(dst + 28, &byteRate, 4);
  memcpy(dst + 32, &blockAlign, 2);
  memcpy(dst + 34, &bitsPerSample, 2);
  memcpy(dst + 36, "data", 4);
  memcpy(dst + 40, &pcmBytes, 4);
}

// ===========================================================================
// PDM Microphone Capture Helper (runs inside persistent voice_worker task)
// ===========================================================================

static bool runPdmCapture() {
  // Power ON PDM microphone rail (GPIO 38)
  gpio_config_t pwrCfg = {};
  pwrCfg.pin_bit_mask = 1ULL << MIC_EN;
  pwrCfg.mode = GPIO_MODE_OUTPUT;
  gpio_config(&pwrCfg);
  gpio_set_level((gpio_num_t)MIC_EN, 1);
  vTaskDelay(pdMS_TO_TICKS(30));

  i2s_chan_handle_t rxChan = nullptr;
  i2s_chan_config_t chanCfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
  chanCfg.dma_desc_num = 6;
  chanCfg.dma_frame_num = 256;
  esp_err_t err = i2s_new_channel(&chanCfg, nullptr, &rxChan);

  i2s_pdm_rx_config_t pdmCfg = {};
  pdmCfg.clk_cfg = I2S_PDM_RX_CLK_DEFAULT_CONFIG(VOICE_SAMPLE_RATE);
  pdmCfg.slot_cfg = I2S_PDM_RX_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_MONO);
  pdmCfg.gpio_cfg.clk = (gpio_num_t)MIC_CLK;
  pdmCfg.gpio_cfg.din = (gpio_num_t)MIC_DATA;
  pdmCfg.gpio_cfg.invert_flags.clk_inv = false;

  bool enabled = false;
  if (err == ESP_OK) err = i2s_channel_init_pdm_rx_mode(rxChan, &pdmCfg);
  if (err == ESP_OK) {
    err = i2s_channel_enable(rxChan);
    enabled = (err == ESP_OK);
  }

  if (err != ESP_OK || !wavBuf) {
    Serial.printf("[VOICE] PDM init failed err=%d heap=%u maxBlk=%u\n",
                  (int)err,
                  (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                  (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
    if (rxChan) {
      if (enabled) i2s_channel_disable(rxChan);
      i2s_del_channel(rxChan);
    }
    gpio_set_level((gpio_num_t)MIC_EN, 0);
    if (voiceMutex) xSemaphoreTake(voiceMutex, portMAX_DELAY);
    setVoiceErrorLocked("PDM microphone init failed");
    if (voiceMutex) xSemaphoreGive(voiceMutex);
    gScreenDirty = true;
    return false;
  }

  // Discard initial 100ms PDM startup click/pop
  int16_t tmp[512];
  for (int i = 0; i < 3 && !stopRecRequested && !cancelRecRequested; i++) {
    size_t br = 0;
    i2s_channel_read(rxChan, tmp, sizeof(tmp), &br, 100);
  }

  size_t pcmOff = 0;
  float dcEst = 0.0f;

  while (!stopRecRequested && !cancelRecRequested && pcmOff + sizeof(tmp) <= VOICE_MAX_PCM_BYTES) {
    size_t bytesRead = 0;
    esp_err_t r = i2s_channel_read(rxChan, tmp, sizeof(tmp), &bytesRead, 200);
    if (r != ESP_OK || bytesRead == 0) continue;

    size_t nSamples = bytesRead / 2;
    double sumSq = 0.0;
    for (size_t i = 0; i < nSamples; i++) {
      // Remove DC offset & apply gentle 2.2x gain with soft clamp for clear STT
      float s = (float)tmp[i];
      dcEst = dcEst * 0.995f + s * 0.005f;
      float centered = (s - dcEst) * 2.2f;
      if (centered > 32767.0f) centered = 32767.0f;
      if (centered < -32768.0f) centered = -32768.0f;
      tmp[i] = (int16_t)centered;
      sumSq += (double)centered * (double)centered;
    }

    memcpy(wavBuf + WAV_HEADER_SIZE + pcmOff, tmp, nSamples * 2);
    pcmOff += nSamples * 2;
    wavPcmBytes = pcmOff;

    double rms = sqrt(sumSq / (nSamples > 0 ? (double)nSamples : 1.0));
    int lvl = (int)(rms / 120.0);
    if (lvl > 100) lvl = 100;
    liveMicLevel = lvl;
  }

  // Shut down PDM microphone cleanly to free DMA SRAM and save power
  if (enabled) i2s_channel_disable(rxChan);
  i2s_del_channel(rxChan);
  gpio_set_level((gpio_num_t)MIC_EN, 0);

  liveMicLevel = 0;
  bool cancelled = cancelRecRequested;

  if (cancelled) {
    if (voiceMutex) xSemaphoreTake(voiceMutex, portMAX_DELAY);
    vState = VoiceState::IDLE;
    vStatus = "Cancelled";
    inlineChatMode = false;
    if (voiceMutex) xSemaphoreGive(voiceMutex);
    gScreenDirty = true;
    return false;
  }

  // Require at least 0.35s of audio (~11.2 KB)
  if (pcmOff < (VOICE_SAMPLE_RATE * 2 * 35 / 100)) {
    if (voiceMutex) xSemaphoreTake(voiceMutex, portMAX_DELAY);
    setVoiceErrorLocked("Too short (<0.4s) - Hold AI button while speaking");
    if (voiceMutex) xSemaphoreGive(voiceMutex);
    gScreenDirty = true;
    return false;
  }

  writeWavHeader(wavBuf, (uint32_t)pcmOff);
  Serial.printf("[VOICE] Recorded %.2fs (%u bytes WAV)\n",
                (float)pcmOff / (VOICE_SAMPLE_RATE * 2), (unsigned)(pcmOff + WAV_HEADER_SIZE));
  return true;
}

// ===========================================================================
// Robust HTTPS Streaming Helpers (ESP-IDF 5.4 mbedTLS + EAGAIN-safe)
// ===========================================================================

static bool httpWriteAllReliable(esp_http_client_handle_t cli, const char* data, size_t len, const char* tag) {
  size_t sent = 0;
  unsigned long stallStart = millis();
  while (sent < len) {
    // Cap at 1024 B (< 1 TCP MSS 1440 B & < 4 KB TLS record) so each esp_http_client_write()
    // maps to a single transport write, avoiding esp_http_client.c's partial-widx drop bug.
    size_t chunk = len - sent;
    if (chunk > 1024) chunk = 1024;
    int w = esp_http_client_write(cli, data + sent, (int)chunk);
    if (w > 0) {
      sent += (size_t)w;
      stallStart = millis();
    } else if (w == 0 || w == MBEDTLS_ERR_SSL_WANT_WRITE || w == MBEDTLS_ERR_SSL_WANT_READ ||
               w == -ESP_ERR_HTTP_EAGAIN) {
      if (millis() - stallStart > 25000) {
        Serial.printf("[VOICE] %s write stall timeout at %u/%u (w=%d)\n",
                      tag, (unsigned)sent, (unsigned)len, w);
        return false;
      }
      vTaskDelay(pdMS_TO_TICKS(15));
    } else {
      Serial.printf("[VOICE] %s write error w=%d (0x%x) at %u/%u errno=%d\n",
                    tag, w, (unsigned)(-w), (unsigned)sent, (unsigned)len, errno);
      return false;
    }
  }
  return true;
}

static int httpFetchHeadersReliable(esp_http_client_handle_t cli, unsigned long timeoutMs, const char* tag) {
  unsigned long t0 = millis();
  for (;;) {
    int hdrLen = esp_http_client_fetch_headers(cli);
    if (hdrLen >= 0) return hdrLen;
    if (hdrLen == -ESP_ERR_HTTP_EAGAIN && (millis() - t0 < timeoutMs)) {
      vTaskDelay(pdMS_TO_TICKS(15));
      continue;
    }
    Serial.printf("[VOICE] %s fetch_headers failed (%d) after %lums\n",
                  tag, hdrLen, (unsigned long)(millis() - t0));
    return hdrLen;
  }
}

static bool httpReadBodyReliable(esp_http_client_handle_t cli, std::string& resp,
                                 size_t maxBytes, unsigned long timeoutMs, const char* tag) {
  char rbuf[1024];
  unsigned long lastRx = millis();
  while (resp.size() < maxBytes) {
    int r = esp_http_client_read(cli, rbuf, sizeof(rbuf));
    if (r > 0) {
      resp.append(rbuf, (size_t)r);
      lastRx = millis();
    } else if (r == 0) {
      return true;  // Clean EOF
    } else if (r == -ESP_ERR_HTTP_EAGAIN && (millis() - lastRx < timeoutMs)) {
      vTaskDelay(pdMS_TO_TICKS(15));
    } else {
      Serial.printf("[VOICE] %s body read error r=%d (got %u bytes)\n",
                    tag, r, (unsigned)resp.size());
      return !resp.empty();
    }
  }
  return true;
}

// ===========================================================================
// STT HTTP/HTTPS Client (Whisper-compatible AND Google Gemini)
// ===========================================================================

static bool runWhisperStt(const std::string& url, const std::string& model,
                          const std::string& apiKey, const uint8_t* wav, size_t wavLen,
                          std::string& outText, std::string& outErr) {
  static const char* BOUNDARY = "----ProdigyStickyBoundary7f3a9c";

  std::string partHeader;
  partHeader += "--"; partHeader += BOUNDARY; partHeader += "\r\n";
  partHeader += "Content-Disposition: form-data; name=\"model\"\r\n\r\n";
  partHeader += model + "\r\n";

  partHeader += "--"; partHeader += BOUNDARY; partHeader += "\r\n";
  partHeader += "Content-Disposition: form-data; name=\"response_format\"\r\n\r\n";
  partHeader += "json\r\n";

  // Bilingual prompt guides Whisper to preserve BOTH Korean & English naturally
  partHeader += "--"; partHeader += BOUNDARY; partHeader += "\r\n";
  partHeader += "Content-Disposition: form-data; name=\"prompt\"\r\n\r\n";
  partHeader += "한국어와 영어가 섞인 자연스러운 음성 메모입니다. Korean and English mixed voice note.\r\n";

  partHeader += "--"; partHeader += BOUNDARY; partHeader += "\r\n";
  partHeader += "Content-Disposition: form-data; name=\"file\"; filename=\"voice.wav\"\r\n";
  partHeader += "Content-Type: audio/wav\r\n\r\n";

  std::string partFooter = std::string("\r\n--") + BOUNDARY + "--\r\n";
  size_t totalLen = partHeader.size() + wavLen + partFooter.size();

  esp_http_client_config_t cfg = {};
  cfg.url = url.c_str();
  cfg.method = HTTP_METHOD_POST;
  cfg.timeout_ms = 12000;
  cfg.buffer_size = 2048;
  cfg.buffer_size_tx = 1024;
  cfg.keep_alive_enable = false;
  if (url.rfind("https://", 0) == 0) {
    cfg.crt_bundle_attach = esp_crt_bundle_attach;
  }

  esp_http_client_handle_t cli = esp_http_client_init(&cfg);
  if (!cli) {
    outErr = "HTTP client init failed";
    return false;
  }

  std::string ct = std::string("multipart/form-data; boundary=") + BOUNDARY;
  esp_http_client_set_header(cli, "Content-Type", ct.c_str());
  esp_http_client_set_header(cli, "Connection", "close");
  if (!apiKey.empty()) {
    std::string auth = "Bearer " + apiKey;
    esp_http_client_set_header(cli, "Authorization", auth.c_str());
  }

  esp_err_t err = esp_http_client_open(cli, (int)totalLen);
  if (err != ESP_OK) {
    outErr = "Connect failed (" + std::to_string((int)err) + ")";
    esp_http_client_cleanup(cli);
    return false;
  }

  bool ok = httpWriteAllReliable(cli, partHeader.data(), partHeader.size(), "Whisper") &&
            httpWriteAllReliable(cli, (const char*)wav, wavLen, "Whisper") &&
            httpWriteAllReliable(cli, partFooter.data(), partFooter.size(), "Whisper");

  if (!ok) {
    outErr = "Upload stream failed";
    esp_http_client_close(cli);
    esp_http_client_cleanup(cli);
    return false;
  }

  int hdrLen = httpFetchHeadersReliable(cli, 30000, "Whisper");
  if (hdrLen < 0) {
    outErr = "Response timeout (" + std::to_string(hdrLen) + ")";
    esp_http_client_close(cli);
    esp_http_client_cleanup(cli);
    return false;
  }
  int status = esp_http_client_get_status_code(cli);

  std::string resp;
  httpReadBodyReliable(cli, resp, 32768, 25000, "Whisper");
  esp_http_client_close(cli);
  esp_http_client_cleanup(cli);

  Serial.printf("[VOICE] Whisper HTTP %d (%u bytes)\n", status, (unsigned)resp.size());
  if (status < 200 || status >= 300) {
    outErr = "HTTP " + std::to_string(status);
    if (!resp.empty()) {
      cJSON* er = cJSON_Parse(resp.c_str());
      if (er) {
        const cJSON* eo = cJSON_GetObjectItemCaseSensitive(er, "error");
        const cJSON* em = cJSON_IsObject(eo) ? cJSON_GetObjectItemCaseSensitive(eo, "message") : nullptr;
        if (cJSON_IsString(em) && em->valuestring) outErr += std::string(": ") + em->valuestring;
        cJSON_Delete(er);
      }
    }
    return false;
  }

  cJSON* root = cJSON_Parse(resp.c_str());
  if (!root) {
    outErr = "Invalid JSON response";
    return false;
  }
  const cJSON* txt = cJSON_GetObjectItemCaseSensitive(root, "text");
  if (cJSON_IsString(txt) && txt->valuestring) {
    outText = txt->valuestring;
    cJSON_Delete(root);
    return true;
  }
  cJSON_Delete(root);
  outErr = "No 'text' field in response";
  return false;
}

static bool runGeminiStt(const std::string& model, const std::string& apiKey,
                         const uint8_t* wav, size_t wavLen,
                         std::string& outText, std::string& outErr) {
  std::string url = "https://generativelanguage.googleapis.com/v1beta/models/" +
                    model + ":generateContent?key=" + apiKey;

  const std::string prefix =
      "{\"contents\":[{\"parts\":[{\"text\":"
      "\"Transcribe this voice memo accurately in Korean and English, preserving mixed Korean/English terms naturally. "
      "Output ONLY the transcribed text with no quotes or extra explanation.\"},"
      "{\"inlineData\":{\"mimeType\":\"audio/wav\",\"data\":\"";
  const std::string suffix = "\"}}]}]}";

  size_t b64Len = ((wavLen + 2) / 3) * 4;
  size_t totalLen = prefix.size() + b64Len + suffix.size();

  esp_http_client_config_t cfg = {};
  cfg.url = url.c_str();
  cfg.method = HTTP_METHOD_POST;
  cfg.timeout_ms = 12000;
  cfg.buffer_size = 2048;
  cfg.buffer_size_tx = 1024;
  cfg.keep_alive_enable = false;
  cfg.crt_bundle_attach = esp_crt_bundle_attach;

  esp_http_client_handle_t cli = esp_http_client_init(&cfg);
  if (!cli) {
    outErr = "HTTP client init failed";
    return false;
  }
  esp_http_client_set_header(cli, "Content-Type", "application/json");
  esp_http_client_set_header(cli, "Connection", "close");

  esp_err_t err = esp_http_client_open(cli, (int)totalLen);
  if (err != ESP_OK) {
    outErr = "Gemini connect failed (" + std::to_string((int)err) + ")";
    esp_http_client_cleanup(cli);
    return false;
  }

  bool ok = httpWriteAllReliable(cli, prefix.data(), prefix.size(), "Gemini");

  // Stream base64 in 3072-byte raw blocks (multiples of 3!) -> 4096-byte base64 blocks
  uint8_t b64Chunk[4100];
  size_t off = 0;
  while (ok && off < wavLen) {
    size_t chunk = wavLen - off;
    if (chunk > 3072) chunk = 3072;
    size_t outLen = 0;
    mbedtls_base64_encode(b64Chunk, sizeof(b64Chunk), &outLen, wav + off, chunk);
    ok = httpWriteAllReliable(cli, (const char*)b64Chunk, outLen, "Gemini");
    off += chunk;
  }
  if (ok) ok = httpWriteAllReliable(cli, suffix.data(), suffix.size(), "Gemini");

  if (!ok) {
    outErr = "Gemini upload stream failed";
    esp_http_client_close(cli);
    esp_http_client_cleanup(cli);
    return false;
  }

  int hdrLen = httpFetchHeadersReliable(cli, 35000, "Gemini");
  if (hdrLen < 0) {
    outErr = "Gemini response timeout (" + std::to_string(hdrLen) + ")";
    esp_http_client_close(cli);
    esp_http_client_cleanup(cli);
    return false;
  }
  int status = esp_http_client_get_status_code(cli);

  std::string resp;
  httpReadBodyReliable(cli, resp, 32768, 25000, "Gemini");
  esp_http_client_close(cli);
  esp_http_client_cleanup(cli);

  Serial.printf("[VOICE] Gemini HTTP %d (%u bytes)\n", status, (unsigned)resp.size());
  if (status < 200 || status >= 300) {
    outErr = "Gemini HTTP " + std::to_string(status);
    cJSON* er = cJSON_Parse(resp.c_str());
    if (er) {
      const cJSON* eo = cJSON_GetObjectItemCaseSensitive(er, "error");
      const cJSON* em = cJSON_IsObject(eo) ? cJSON_GetObjectItemCaseSensitive(eo, "message") : nullptr;
      if (cJSON_IsString(em) && em->valuestring) outErr += std::string(": ") + em->valuestring;
      cJSON_Delete(er);
    }
    return false;
  }

  cJSON* root = cJSON_Parse(resp.c_str());
  if (!root) {
    outErr = "Invalid Gemini JSON";
    return false;
  }
  const cJSON* cands = cJSON_GetObjectItemCaseSensitive(root, "candidates");
  const cJSON* c0 = cJSON_IsArray(cands) ? cJSON_GetArrayItem(cands, 0) : nullptr;
  const cJSON* content = c0 ? cJSON_GetObjectItemCaseSensitive(c0, "content") : nullptr;
  const cJSON* parts = content ? cJSON_GetObjectItemCaseSensitive(content, "parts") : nullptr;
  const cJSON* p0 = cJSON_IsArray(parts) ? cJSON_GetArrayItem(parts, 0) : nullptr;
  const cJSON* txt = p0 ? cJSON_GetObjectItemCaseSensitive(p0, "text") : nullptr;
  if (cJSON_IsString(txt) && txt->valuestring) {
    outText = txt->valuestring;
    cJSON_Delete(root);
    return true;
  }
  cJSON_Delete(root);
  outErr = "No transcript returned";
  return false;
}

static void trimSpaces(std::string& s) {
  while (!s.empty() && (s.front() == ' ' || s.front() == '\n' || s.front() == '\r' || s.front() == '\t')) {
    s.erase(s.begin());
  }
  while (!s.empty() && (s.back() == ' ' || s.back() == '\n' || s.back() == '\r' || s.back() == '\t')) {
    s.pop_back();
  }
}

static void runSttJob(const SttConfigSnap& cfgSnap) {
  if (voiceMutex) xSemaphoreTake(voiceMutex, portMAX_DELAY);
  vState = VoiceState::TRANSCRIBING;
  char msg[80];
  snprintf(msg, sizeof(msg), "Transcribing (%.1fs) via %s...",
           (float)wavPcmBytes / (VOICE_SAMPLE_RATE * 2),
           voiceSttProviderLabel(cfgSnap.prov.c_str()));
  vStatus = msg;
  if (voiceMutex) xSemaphoreGive(voiceMutex);
  gScreenDirty = true;

  std::string prov = cfgSnap.prov;
  std::string key = cfgSnap.key;
  std::string customUrl = cfgSnap.url;
  std::string model = cfgSnap.model;
  size_t wavLen = wavPcmBytes + WAV_HEADER_SIZE;

  Serial.printf("[VOICE] STT start: prov=%s wav=%uB heap=%u maxBlk=%u psram=%u\n",
                prov.c_str(), (unsigned)wavLen,
                (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
                (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));

  std::string text;
  std::string errMsg;
  bool ok = false;

  if (!wifiMgrIsConnected()) {
    errMsg = "Wi-Fi not connected";
  } else if (prov != "custom" && key.empty()) {
    errMsg = "Set STT API Key in Settings or http://<IP>:8080";
  } else if (prov == "custom" && customUrl.empty()) {
    errMsg = "Set Custom STT URL in Settings or http://<IP>:8080";
  } else {
    // Wake Tailscale peer if Custom URL points to a Tailscale IP (100.x.y.z)
    if (prov == "custom") {
      size_t scheme = customUrl.find("://");
      if (scheme != std::string::npos) {
        size_t hs = scheme + 3;
        size_t he = customUrl.find_first_of(":/", hs);
        std::string host = (he == std::string::npos) ? customUrl.substr(hs) : customUrl.substr(hs, he - hs);
        if (host.rfind("100.", 0) == 0 && tailscaleIsConnected()) {
          std::string resIp, wgIf;
          uint32_t lv = 0;
          tailscaleEnsurePeer(host.c_str(), resIp, lv, wgIf, 6000);
        }
      }
    }

    auto attemptOnce = [&]() -> bool {
      text.clear();
      errMsg.clear();
      if (prov == "gemini") {
        std::string m = model.empty() ? "gemini-2.5-flash" : model;
        return runGeminiStt(m, key, wavBuf, wavLen, text, errMsg);
      } else if (prov == "openai") {
        std::string m = model.empty() ? "gpt-4o-mini-transcribe" : model;
        return runWhisperStt("https://api.openai.com/v1/audio/transcriptions",
                             m, key, wavBuf, wavLen, text, errMsg);
      } else if (prov == "custom") {
        std::string m = model.empty() ? "whisper-1" : model;
        return runWhisperStt(customUrl, m, key, wavBuf, wavLen, text, errMsg);
      } else {
        // Default: Groq Whisper Large v3 Turbo (free tier, fast, great Korean+English)
        std::string m = model.empty() ? "whisper-large-v3-turbo" : model;
        return runWhisperStt("https://api.groq.com/openai/v1/audio/transcriptions",
                             m, key, wavBuf, wavLen, text, errMsg);
      }
    };

    ok = attemptOnce();
    // Retry once cleanly on transient network/TLS glitches (never on HTTP 4xx auth/quota errors)
    if (!ok && errMsg.rfind("HTTP 4", 0) != 0 && errMsg.rfind("Gemini HTTP 4", 0) != 0 &&
        wifiMgrIsConnected()) {
      Serial.printf("[VOICE] Transient STT error ('%s'), retrying once...\n", errMsg.c_str());
      vTaskDelay(pdMS_TO_TICKS(350));
      ok = attemptOnce();
    }
  }

  trimSpaces(text);

  Serial.printf("[VOICE] STT done: ok=%d len=%u err='%s' heap=%u maxBlk=%u psram=%u\n",
                ok ? 1 : 0, (unsigned)text.size(), errMsg.c_str(),
                (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
                (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));

  if (voiceMutex) xSemaphoreTake(voiceMutex, portMAX_DELAY);
  if (ok && !text.empty()) {
    vTranscript = text;
    vState = VoiceState::DONE;
    if (inlineChatMode) {
      vStatus = "Pasting to PePe Chat...";
      pendingPasteToChat = true;
    } else {
      vStatus = "Transcribed! Saving to Notes...";
      pendingSaveToNotes = true;
    }
  } else {
    setVoiceErrorLocked(errMsg.empty() ? "No speech detected" : errMsg);
  }
  if (voiceMutex) xSemaphoreGive(voiceMutex);
  gScreenDirty = true;
}

// Persistent worker task (never exits -> zero FreeRTOS TCB/stack leak!)
static void voiceWorkerTask(void*) {
  for (;;) {
    xSemaphoreTake(voiceWakeSem, portMAX_DELAY);

    VoiceJob job = VoiceJob::NONE;
    SttConfigSnap cfgSnap;
    if (voiceMutex) xSemaphoreTake(voiceMutex, portMAX_DELAY);
    job = pendingJob;
    pendingJob = VoiceJob::NONE;
    cfgSnap = jobCfg;
    if (voiceMutex) xSemaphoreGive(voiceMutex);

    if (job == VoiceJob::RECORD_AND_STT) {
      if (runPdmCapture()) {
        runSttJob(cfgSnap);
      }
    } else if (job == VoiceJob::RETRY_STT) {
      runSttJob(cfgSnap);
    }

    if (voiceMutex) xSemaphoreTake(voiceMutex, portMAX_DELAY);
    workerBusy = false;
    if (voiceMutex) xSemaphoreGive(voiceMutex);
  }
}

// ===========================================================================
// Public Lifecycle & Controls
// ===========================================================================

void voiceNoteBegin() {
  if (!voiceMutex) voiceMutex = xSemaphoreCreateMutex();
  if (!voiceWakeSem) voiceWakeSem = xSemaphoreCreateBinary();
  pinMode(MIC_EN, OUTPUT);
  digitalWrite(MIC_EN, LOW);

  if (!voiceWorkerHandle) {
    BaseType_t ok = xTaskCreatePinnedToCoreWithCaps(
        voiceWorkerTask, "voice_worker", 24576, nullptr, 3, &voiceWorkerHandle, 0,
        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (ok != pdPASS) {
      Serial.println("[VOICE] WARN: PSRAM worker alloc failed, falling back to internal RAM");
      xTaskCreatePinnedToCore(voiceWorkerTask, "voice_worker", 12288, nullptr, 3, &voiceWorkerHandle, 0);
    }
  }
}

bool voiceNoteIsRecording() {
  return vState == VoiceState::RECORDING;
}

bool voiceNoteIsBusy() {
  return workerBusy || vState == VoiceState::RECORDING || vState == VoiceState::TRANSCRIBING;
}

static bool startRecordingInternal(bool pushToTalk, bool inlineForChat) {
  if (!voiceWorkerHandle) voiceNoteBegin();

  if (voiceMutex) xSemaphoreTake(voiceMutex, portMAX_DELAY);
  bool busy = workerBusy || vState == VoiceState::RECORDING || vState == VoiceState::TRANSCRIBING ||
              pendingPasteToChat || pendingChatError;
  if (busy) {
    if (voiceMutex) xSemaphoreGive(voiceMutex);
    if (inlineForChat) pepeChatShowToast("Voice busy (transcribing)...");
    return false;
  }

  if (!wavBuf) {
    wavBuf = (uint8_t*)heap_caps_malloc(VOICE_BUF_TOTAL, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!wavBuf) {
      if (inlineForChat) {
        if (voiceMutex) xSemaphoreGive(voiceMutex);
        pepeChatShowToast("PSRAM audio buffer error");
        return false;
      }
      inlineChatMode = false;
      setVoiceErrorLocked("PSRAM audio buffer alloc failed");
      if (voiceMutex) xSemaphoreGive(voiceMutex);
      gScreen = AppScreen::VOICE_NOTE;
      gScreenDirty = true;
      return false;
    }
  }

  if (!voiceWorkerHandle) {
    if (inlineForChat) {
      if (voiceMutex) xSemaphoreGive(voiceMutex);
      pepeChatShowToast("Voice worker unavailable");
      return false;
    }
    inlineChatMode = false;
    setVoiceErrorLocked("Voice worker task unavailable");
    if (voiceMutex) xSemaphoreGive(voiceMutex);
    gScreen = AppScreen::VOICE_NOTE;
    gScreenDirty = true;
    return false;
  }

  inlineChatMode = inlineForChat;
  if (!inlineForChat && gScreen != AppScreen::VOICE_NOTE) {
    prevScreen = (gScreen == AppScreen::SCREENSAVER) ? AppScreen::HOME : gScreen;
  }

  snapshotSttConfigLocked();
  workerBusy = true;
  vState = VoiceState::RECORDING;
  vTranscript.clear();
  vSavedFilename.clear();
  pendingSaveToNotes = false;
  pendingPasteToChat = false;
  pendingChatError = false;
  vStatus = inlineForChat
                ? "Listening (KR/EN)... Release AI button"
                : (pushToTalk ? "Listening... Release AI button to save"
                              : "Listening... Tap 'Stop' when finished");
  stopRecRequested = false;
  cancelRecRequested = false;
  pushToTalkActive = pushToTalk;
  wavPcmBytes = 0;
  liveMicLevel = 0;
  recStartMs = millis();
  lastRecUiMs = recStartMs;
  pendingJob = VoiceJob::RECORD_AND_STT;
  if (voiceMutex) xSemaphoreGive(voiceMutex);

  if (!inlineForChat) {
    gScreen = AppScreen::VOICE_NOTE;
  }
  gScreenDirty = true;

  voiceBeep(2200, 45);
  xSemaphoreGive(voiceWakeSem);
  return true;
}

bool voiceNoteStartRecording(bool pushToTalk) {
  return startRecordingInternal(pushToTalk, false);
}

bool voiceNoteStartInlineForChat(bool pushToTalk) {
  return startRecordingInternal(pushToTalk, true);
}

bool voiceNoteOverlayActive() {
  return inlineChatMode && (vState == VoiceState::RECORDING || vState == VoiceState::TRANSCRIBING);
}

void voiceNoteStopAndTranscribe() {
  if (vState == VoiceState::RECORDING && !stopRecRequested) {
    stopRecRequested = true;
    pushToTalkActive = false;
    voiceBeep(1500, 45);
  }
}

void voiceNoteCancel() {
  if (vState == VoiceState::RECORDING) {
    cancelRecRequested = true;
    pushToTalkActive = false;
  } else if (!workerBusy) {
    inlineChatMode = false;
    gScreen = prevScreen;
    gScreenDirty = true;
  }
}

void voiceNoteRetryTranscribe() {
  if (!voiceWorkerHandle) voiceNoteBegin();
  if (voiceMutex) xSemaphoreTake(voiceMutex, portMAX_DELAY);
  if (workerBusy || !voiceWorkerHandle) {
    if (voiceMutex) xSemaphoreGive(voiceMutex);
    return;
  }
  if (!wavBuf || wavPcmBytes < 1000) {
    if (voiceMutex) xSemaphoreGive(voiceMutex);
    voiceNoteStartRecording(false);
    return;
  }
  snapshotSttConfigLocked();
  workerBusy = true;
  vState = VoiceState::TRANSCRIBING;
  pendingSaveToNotes = false;
  pendingPasteToChat = false;
  pendingChatError = false;
  pendingJob = VoiceJob::RETRY_STT;
  if (voiceMutex) xSemaphoreGive(voiceMutex);
  gScreenDirty = true;
  xSemaphoreGive(voiceWakeSem);
}

void voiceNoteLoop() {
  // Periodic E-Ink timer/meter update while recording (~1.2s cadence)
  if (vState == VoiceState::RECORDING && (gScreen == AppScreen::VOICE_NOTE || inlineChatMode)) {
    unsigned long now = millis();
    if (now - lastRecUiMs >= 1200) {
      lastRecUiMs = now;
      gScreenDirty = true;
    }
  }

  bool doPaste = false, doChatErr = false, doSave = false;
  std::string txtSnap, errSnap;

  if (voiceMutex) xSemaphoreTake(voiceMutex, portMAX_DELAY);
  if (pendingPasteToChat) {
    pendingPasteToChat = false;
    txtSnap = vTranscript;
    inlineChatMode = false;
    vState = VoiceState::IDLE;
    doPaste = true;
  } else if (pendingChatError) {
    pendingChatError = false;
    errSnap = vStatus;
    inlineChatMode = false;
    vState = VoiceState::IDLE;
    doChatErr = true;
  } else if (pendingSaveToNotes && !gRenderer.isRefreshing()) {
    pendingSaveToNotes = false;
    txtSnap = vTranscript;
    doSave = true;
  }
  if (voiceMutex) xSemaphoreGive(voiceMutex);

  // Inline PePe Chat mode: paste transcribed Korean/English directly into chat draft box!
  if (doPaste) {
    if (!txtSnap.empty()) {
      pepeChatAppendDraft(txtSnap);
      voiceBeep(2400, 35);
      delay(35);
      voiceBeep(2800, 45);
    }
    gScreenDirty = true;
    return;
  }

  // Inline PePe Chat mode error: dismiss popup & show clean toast on chat screen
  if (doChatErr) {
    pepeChatShowToast(errSnap);
    gScreenDirty = true;
    return;
  }

  // Save completed transcript to microSD /prodigy/notes/ on main task (100% SPI-safe!)
  if (doSave && !txtSnap.empty()) {
    char fname[48];
    char hdr[48];
    time_t now = time(nullptr);
    if (now > 1700000000) {
      struct tm t;
      localtime_r(&now, &t);
      snprintf(fname, sizeof(fname), "voice_%04d%02d%02d_%02d%02d%02d.txt",
               t.tm_year + 1900, t.tm_mon + 1, t.tm_mday,
               t.tm_hour, t.tm_min, t.tm_sec);
      snprintf(hdr, sizeof(hdr), "[Voice %02d:%02d] ", t.tm_hour, t.tm_min);
    } else {
      snprintf(fname, sizeof(fname), "voice_%lu.txt", (unsigned long)(millis() / 1000));
      snprintf(hdr, sizeof(hdr), "[Voice] ");
    }

    std::string content = std::string(hdr) + txtSnap + "\n";
    bool saved = notesCreateAndSave(fname, content);

    if (voiceMutex) xSemaphoreTake(voiceMutex, portMAX_DELAY);
    if (saved) {
      vSavedFilename = fname;
      vStatus = std::string("Saved to Notes: ") + fname;
    } else {
      vStatus = "Transcribed (SD save failed!)";
    }
    if (voiceMutex) xSemaphoreGive(voiceMutex);

    voiceBeep(2400, 35);
    delay(40);
    voiceBeep(2800, 45);
    gScreenDirty = true;
  }
}

// ===========================================================================
// Compact Floating Recording / Transcribing Popup Overlay (for PePe AI Chat)
// ===========================================================================

void drawVoiceNoteOverlay(GfxRenderer& r) {
  if (!voiceNoteOverlayActive()) return;
  const int sw = r.getScreenWidth();
  const int sh = r.getScreenHeight();
  const bool tc = !gConfig.darkMode;

  int pw = sw - 48;
  if (pw > 400) pw = 400;
  int ph = 118;
  int px = (sw - pw) / 2;
  int py = sh - BOTTOM_BAR_H - ph - 38;
  if (py < STATUS_BAR_H + 20) py = STATUS_BAR_H + 20;

  // Crisp double-bordered modal popup
  uiFillRect(r, px, py, pw, ph, !tc);
  r.drawRect(px, py, pw, ph, tc);
  r.drawRect(px + 1, py + 1, pw - 2, ph - 2, tc);
  r.drawRect(px + 2, py + 2, pw - 4, ph - 4, tc);

  if (vState == VoiceState::RECORDING) {
    float secs = (float)wavPcmBytes / (VOICE_SAMPLE_RATE * 2);
    // Inverted REC badge on left
    uiFillRect(r, px + 14, py + 14, 112, 30, tc);
    char recStr[24];
    snprintf(recStr, sizeof(recStr), "REC %04.1fs", secs);
    uiText(r, FONT_UI, px + 20, py + 20, recStr, 100, !tc, EpdFontFamily::BOLD);
    uiText(r, FONT_UI, px + 136, py + 20, "Listening (KR/EN)", pw - 150, tc, EpdFontFamily::BOLD);

    // Live audio level meter bar
    int barX = px + 14;
    int barY = py + 54;
    int barW = pw - 28;
    int barH = 18;
    r.drawRect(barX, barY, barW, barH, tc);
    r.drawRect(barX + 1, barY + 1, barW - 2, barH - 2, tc);
    int fillW = ((barW - 6) * liveMicLevel) / 100;
    if (fillW > 0) uiFillRect(r, barX + 3, barY + 3, fillW, barH - 6, tc);

    uiText(r, FONT_SMALL, px + 14, py + 84,
           "Release AI button to paste into chat", pw - 28, tc);
  } else {
    uiText(r, FONT_BODY, px + 18, py + 26, "Transcribing (KR/EN)...", pw - 36, tc, EpdFontFamily::BOLD);
    char sub[64];
    snprintf(sub, sizeof(sub), "Via %s  ->  PePe Chat", voiceSttProviderLabel(gConfig.sttProvider));
    uiText(r, FONT_SMALL, px + 18, py + 62, sub, pw - 36, tc);
  }
}

bool handleVoiceNoteOverlayTap(GfxRenderer& r, int x, int y) {
  (void)r; (void)x; (void)y;
  if (!voiceNoteOverlayActive()) return false;
  if (vState == VoiceState::RECORDING) {
    voiceNoteStopAndTranscribe();
  }
  return true;
}

// ===========================================================================
// Voice-to-Note Screen UI (Korean + English Wrapping)
// ===========================================================================

static void drawWrappedUtf8Box(GfxRenderer& r, int x, int y, int maxW, int maxH,
                               const std::string& text, bool black) {
  int cy = y;
  int lineH = 22;
  const char* p = text.c_str();
  while (*p && cy + 16 <= y + maxH) {
    if (*p == '\r') { p++; continue; }
    if (*p == '\n') { p++; cy += lineH; continue; }

    // Fit as many UTF-8 characters as fit in maxW
    const char* lineStart = p;
    const char* scan = p;
    int px = 0;
    while (*scan && *scan != '\n' && *scan != '\r') {
      const char* prev = scan;
      uint32_t cp = nextUtf8Codepoint(scan);
      int cw = (cp >= 0x80) ? 16 : 8;
      if (px + cw > maxW) {
        scan = prev;
        break;
      }
      px += cw;
    }
    if (scan == lineStart) {
      nextUtf8Codepoint(scan);  // Always advance at least 1 char
    }
    std::string line(lineStart, scan - lineStart);
    drawUtf8Mono(r, x, cy, line.c_str(), maxW, black);
    cy += lineH;
    p = scan;
  }
}

void drawVoiceNoteScreen(GfxRenderer& r, HalGPIO& gpio) {
  const int sw = r.getScreenWidth();
  const int sh = r.getScreenHeight();
  const bool tc = !gConfig.darkMode;

  VoiceState st;
  std::string statusSnap, transSnap, fileSnap;
  if (voiceMutex) xSemaphoreTake(voiceMutex, portMAX_DELAY);
  st = vState;
  statusSnap = vStatus;
  transSnap = vTranscript;
  fileSnap = vSavedFilename;
  if (voiceMutex) xSemaphoreGive(voiceMutex);

  r.clearScreen();
  if (gConfig.darkMode) uiFillRect(r, 0, 0, sw, sh, true);
  uiDrawStatusBar(r, gpio, "AI Voice Note (KR/EN)");

  int y = STATUS_BAR_H + 10;
  char provLine[80];
  snprintf(provLine, sizeof(provLine), "STT Engine: %s  |  Lang: Korean + English",
           voiceSttProviderLabel(gConfig.sttProvider));
  uiText(r, FONT_SMALL, 12, y, provLine, sw - 24, tc, EpdFontFamily::BOLD);
  y += 22;
  uiLine(r, 8, y, sw - 8, y, tc);
  y += 14;

  if (st == VoiceState::RECORDING) {
    float secs = (float)wavPcmBytes / (VOICE_SAMPLE_RATE * 2);
    int cx = sw / 2;

    // Big crisp microphone recording badge
    int boxW = 240, boxH = 88;
    int bx = cx - boxW / 2;
    int by = y + 16;
    uiFillRect(r, bx, by, boxW, boxH, tc);
    char recTitle[32];
    snprintf(recTitle, sizeof(recTitle), "REC  %04.1fs", secs);
    int tw = r.getTextWidth(FONT_LARGE, recTitle, EpdFontFamily::BOLD);
    r.drawText(FONT_LARGE, cx - tw / 2, by + 22, recTitle, !tc, EpdFontFamily::BOLD);
    const char* sub = "Speak Korean / English";
    int sw2 = r.getTextWidth(FONT_SMALL, sub);
    r.drawText(FONT_SMALL, cx - sw2 / 2, by + 56, sub, !tc);

    // Live audio level meter bar
    int barW = sw - 64;
    int barH = 22;
    int barX = 32;
    int barY = by + boxH + 28;
    r.drawRect(barX, barY, barW, barH, tc);
    r.drawRect(barX + 1, barY + 1, barW - 2, barH - 2, tc);
    int lvl = liveMicLevel;
    int fillW = ((barW - 6) * lvl) / 100;
    if (fillW > 0) uiFillRect(r, barX + 3, barY + 3, fillW, barH - 6, tc);

    int stY = barY + barH + 22;
    uiText(r, FONT_UI, 16, stY, statusSnap.c_str(), sw - 32, tc, EpdFontFamily::BOLD);
    uiText(r, FONT_SMALL, 16, stY + 28, "Max 45s | Release AI button (or tap Stop) to transcribe", sw - 32, tc);

    uiDrawBottomBar(r, "Cancel", "", "", "Stop");
  } else if (st == VoiceState::TRANSCRIBING) {
    int cy = sh / 2 - 36;
    uiText(r, FONT_LARGE, 24, cy, "Transcribing...", sw - 48, tc, EpdFontFamily::BOLD);
    uiText(r, FONT_UI, 24, cy + 34, statusSnap.c_str(), sw - 48, tc);
    uiDrawBottomBar(r, "", "", "", "");
  } else {
    // DONE, ERROR, or IDLE
    uiText(r, FONT_UI, 12, y, statusSnap.c_str(), sw - 24, tc, EpdFontFamily::BOLD);
    y += 28;

    int boxH = sh - y - BOTTOM_BAR_H - 12;
    if (boxH > 40) {
      r.drawRect(10, y, sw - 20, boxH, tc);
      if (!transSnap.empty()) {
        drawWrappedUtf8Box(r, 18, y + 10, sw - 36, boxH - 20, transSnap, tc);
      } else if (st == VoiceState::ERROR) {
        uiText(r, FONT_SMALL, 18, y + 14, "Tip: Set Groq (free), OpenAI, or Gemini API key in", sw - 36, tc);
        uiText(r, FONT_SMALL, 18, y + 36, "Settings -> STT API Key  OR  http://<Tailscale-IP>:8080", sw - 36, tc);
      } else {
        uiText(r, FONT_SMALL, 18, y + 14, "Hold AI button (GPIO4) anywhere to record a voice note,", sw - 36, tc);
        uiText(r, FONT_SMALL, 18, y + 36, "or tap 'Record' below for hands-free recording.", sw - 36, tc);
      }
    }

    const char* b1 = (wavBuf && wavPcmBytes > 1000) ? "Retry" : "";
    const char* b3 = !fileSnap.empty() ? "Open Note" : "Notes";
    uiDrawBottomBar(r, "Record", b1, "Back", b3);
  }
}

void handleVoiceNoteTap(GfxRenderer& r, int x, int y) {
  int bar = uiHitBottomBar(r, x, y);
  if (bar < 0) return;

  if (vState == VoiceState::RECORDING) {
    if (bar == 0) {
      voiceNoteCancel();
      gScreen = prevScreen;
      gScreenDirty = true;
    } else if (bar == 3) {
      voiceNoteStopAndTranscribe();
    }
    return;
  }
  if (vState == VoiceState::TRANSCRIBING) return;

  if (bar == 0) {
    voiceNoteStartRecording(false);
  } else if (bar == 1 && wavBuf && wavPcmBytes > 1000) {
    voiceNoteRetryTranscribe();
  } else if (bar == 2) {
    gScreen = prevScreen;
    gScreenDirty = true;
  } else if (bar == 3) {
    std::string fn;
    if (voiceMutex) xSemaphoreTake(voiceMutex, portMAX_DELAY);
    fn = vSavedFilename;
    if (voiceMutex) xSemaphoreGive(voiceMutex);
    if (!fn.empty()) {
      notesOpenFile(fn);
    } else {
      gScreen = AppScreen::NOTES_LIST;
      gScreenDirty = true;
    }
  }
}

void handleVoiceNoteKey(const KeyEvent& ev) {
  if (!ev.pressed) return;
  if (vState == VoiceState::RECORDING) {
    if (ev.hidCode == HID_KEY_ESCAPE) {
      voiceNoteCancel();
      gScreen = prevScreen;
      gScreenDirty = true;
    } else if (ev.hidCode == HID_KEY_ENTER || ev.ascii == ' ') {
      voiceNoteStopAndTranscribe();
    }
    return;
  }
  if (vState == VoiceState::TRANSCRIBING) return;

  if (ev.hidCode == HID_KEY_ESCAPE) {
    gScreen = prevScreen;
    gScreenDirty = true;
  } else if (ev.ascii == 'r' || ev.ascii == 'R') {
    voiceNoteStartRecording(false);
  } else if (ev.hidCode == HID_KEY_ENTER || ev.ascii == '\n' || ev.ascii == '\r') {
    std::string fn;
    if (voiceMutex) xSemaphoreTake(voiceMutex, portMAX_DELAY);
    fn = vSavedFilename;
    if (voiceMutex) xSemaphoreGive(voiceMutex);
    if (!fn.empty()) notesOpenFile(fn);
    else voiceNoteStartRecording(false);
  }
}

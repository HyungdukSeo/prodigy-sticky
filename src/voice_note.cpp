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

static SemaphoreHandle_t voiceMutex = nullptr;
static volatile VoiceState vState = VoiceState::IDLE;
static volatile bool stopRecRequested = false;
static volatile bool cancelRecRequested = false;
static volatile bool recTaskRunning = false;
static volatile bool sttTaskRunning = false;
static volatile bool pushToTalkActive = false;
static volatile bool inlineChatMode = false;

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
// PDM Microphone Capture Task (PSRAM stack + PSRAM WAV buffer)
// ===========================================================================

static void startSttWorker();

static void voiceRecTask(void*) {
  recTaskRunning = true;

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
    Serial.printf("[VOICE] PDM init failed err=%d\n", (int)err);
    if (rxChan) {
      if (enabled) i2s_channel_disable(rxChan);
      i2s_del_channel(rxChan);
    }
    gpio_set_level((gpio_num_t)MIC_EN, 0);
    if (voiceMutex) xSemaphoreTake(voiceMutex, portMAX_DELAY);
    vState = VoiceState::ERROR;
    vStatus = "PDM microphone init failed";
    if (voiceMutex) xSemaphoreGive(voiceMutex);
    recTaskRunning = false;
    gScreenDirty = true;
    vTaskDelete(nullptr);
    return;
  }

  // Discard initial 100ms PDM startup click/pop
  int16_t tmp[512];
  for (int i = 0; i < 3; i++) {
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

  // Shut down PDM microphone cleanly to save power
  if (enabled) i2s_channel_disable(rxChan);
  i2s_del_channel(rxChan);
  gpio_set_level((gpio_num_t)MIC_EN, 0);

  liveMicLevel = 0;
  bool cancelled = cancelRecRequested;
  recTaskRunning = false;

  if (cancelled) {
    if (voiceMutex) xSemaphoreTake(voiceMutex, portMAX_DELAY);
    vState = VoiceState::IDLE;
    vStatus = "Cancelled";
    if (voiceMutex) xSemaphoreGive(voiceMutex);
    gScreenDirty = true;
    vTaskDelete(nullptr);
    return;
  }

  // Require at least 0.35s of audio (~11.2 KB)
  if (pcmOff < (VOICE_SAMPLE_RATE * 2 * 35 / 100)) {
    if (voiceMutex) xSemaphoreTake(voiceMutex, portMAX_DELAY);
    vState = VoiceState::ERROR;
    vStatus = "Too short (<0.4s) - Hold AI button while speaking";
    if (inlineChatMode) pendingChatError = true;
    if (voiceMutex) xSemaphoreGive(voiceMutex);
    gScreenDirty = true;
    vTaskDelete(nullptr);
    return;
  }

  writeWavHeader(wavBuf, (uint32_t)pcmOff);
  Serial.printf("[VOICE] Recorded %.2fs (%u bytes WAV)\n",
                (float)pcmOff / (VOICE_SAMPLE_RATE * 2), (unsigned)(pcmOff + WAV_HEADER_SIZE));
  startSttWorker();
  vTaskDelete(nullptr);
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
  cfg.timeout_ms = 35000;
  cfg.buffer_size = 4096;
  cfg.buffer_size_tx = 4096;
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

  auto writeAll = [&](const char* data, size_t len) -> bool {
    size_t sent = 0;
    unsigned long stallStart = millis();
    while (sent < len) {
      size_t chunk = len - sent;
      if (chunk > 2048) chunk = 2048;
      int w = esp_http_client_write(cli, data + sent, (int)chunk);
      if (w > 0) {
        sent += (size_t)w;
        stallStart = millis();
      } else if (w == 0 || w == MBEDTLS_ERR_SSL_WANT_WRITE || w == MBEDTLS_ERR_SSL_WANT_READ) {
        if (millis() - stallStart > 15000) {
          Serial.printf("[VOICE] Whisper write stall timeout at %u/%u (w=%d)\n",
                        (unsigned)sent, (unsigned)len, w);
          return false;
        }
        vTaskDelay(pdMS_TO_TICKS(15));
      } else {
        Serial.printf("[VOICE] Whisper write error w=%d (0x%x) at %u/%u errno=%d\n",
                      w, (unsigned)(-w), (unsigned)sent, (unsigned)len, errno);
        return false;
      }
    }
    return true;
  };

  bool ok = writeAll(partHeader.data(), partHeader.size()) &&
            writeAll((const char*)wav, wavLen) &&
            writeAll(partFooter.data(), partFooter.size());

  if (!ok) {
    outErr = "Upload stream failed";
    esp_http_client_close(cli);
    esp_http_client_cleanup(cli);
    return false;
  }

  esp_http_client_fetch_headers(cli);
  int status = esp_http_client_get_status_code(cli);

  std::string resp;
  char rbuf[1024];
  int r;
  while ((r = esp_http_client_read(cli, rbuf, sizeof(rbuf))) > 0 && resp.size() < 32768) {
    resp.append(rbuf, (size_t)r);
  }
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
  cfg.timeout_ms = 40000;
  cfg.buffer_size = 4096;
  cfg.buffer_size_tx = 4096;
  cfg.crt_bundle_attach = esp_crt_bundle_attach;

  esp_http_client_handle_t cli = esp_http_client_init(&cfg);
  if (!cli) {
    outErr = "HTTP client init failed";
    return false;
  }
  esp_http_client_set_header(cli, "Content-Type", "application/json");

  esp_err_t err = esp_http_client_open(cli, (int)totalLen);
  if (err != ESP_OK) {
    outErr = "Gemini connect failed (" + std::to_string((int)err) + ")";
    esp_http_client_cleanup(cli);
    return false;
  }

  auto writeAll = [&](const char* data, size_t len) -> bool {
    size_t sent = 0;
    unsigned long stallStart = millis();
    while (sent < len) {
      size_t chunk = len - sent;
      if (chunk > 2048) chunk = 2048;
      int w = esp_http_client_write(cli, data + sent, (int)chunk);
      if (w > 0) {
        sent += (size_t)w;
        stallStart = millis();
      } else if (w == 0 || w == MBEDTLS_ERR_SSL_WANT_WRITE || w == MBEDTLS_ERR_SSL_WANT_READ) {
        if (millis() - stallStart > 15000) {
          Serial.printf("[VOICE] Gemini write stall timeout at %u/%u (w=%d)\n",
                        (unsigned)sent, (unsigned)len, w);
          return false;
        }
        vTaskDelay(pdMS_TO_TICKS(15));
      } else {
        Serial.printf("[VOICE] Gemini write error w=%d (0x%x) at %u/%u errno=%d\n",
                      w, (unsigned)(-w), (unsigned)sent, (unsigned)len, errno);
        return false;
      }
    }
    return true;
  };

  bool ok = writeAll(prefix.data(), prefix.size());

  // Stream base64 in 3072-byte raw blocks (multiples of 3!) -> 4096-byte base64 blocks
  uint8_t b64Chunk[4100];
  size_t off = 0;
  while (ok && off < wavLen) {
    size_t chunk = wavLen - off;
    if (chunk > 3072) chunk = 3072;
    size_t outLen = 0;
    mbedtls_base64_encode(b64Chunk, sizeof(b64Chunk), &outLen, wav + off, chunk);
    ok = writeAll((const char*)b64Chunk, outLen);
    off += chunk;
  }
  if (ok) ok = writeAll(suffix.data(), suffix.size());

  if (!ok) {
    outErr = "Gemini upload stream failed";
    esp_http_client_close(cli);
    esp_http_client_cleanup(cli);
    return false;
  }

  esp_http_client_fetch_headers(cli);
  int status = esp_http_client_get_status_code(cli);

  std::string resp;
  char rbuf[1024];
  int r;
  while ((r = esp_http_client_read(cli, rbuf, sizeof(rbuf))) > 0 && resp.size() < 32768) {
    resp.append(rbuf, (size_t)r);
  }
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

static void voiceSttTask(void*) {
  sttTaskRunning = true;

  std::string prov = gConfig.sttProvider[0] ? gConfig.sttProvider : "groq";
  std::string key = gConfig.sttApiKey;
  std::string customUrl = gConfig.sttUrl;
  std::string model = gConfig.sttModel;
  size_t wavLen = wavPcmBytes + WAV_HEADER_SIZE;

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

    if (prov == "gemini") {
      if (model.empty()) model = "gemini-2.5-flash";
      ok = runGeminiStt(model, key, wavBuf, wavLen, text, errMsg);
    } else if (prov == "openai") {
      if (model.empty()) model = "gpt-4o-mini-transcribe";
      ok = runWhisperStt("https://api.openai.com/v1/audio/transcriptions",
                         model, key, wavBuf, wavLen, text, errMsg);
    } else if (prov == "custom") {
      if (model.empty()) model = "whisper-1";
      ok = runWhisperStt(customUrl, model, key, wavBuf, wavLen, text, errMsg);
    } else {
      // Default: Groq Whisper Large v3 Turbo (free tier, fast, great Korean+English)
      if (model.empty()) model = "whisper-large-v3-turbo";
      ok = runWhisperStt("https://api.groq.com/openai/v1/audio/transcriptions",
                         model, key, wavBuf, wavLen, text, errMsg);
    }
  }

  trimSpaces(text);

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
    vState = VoiceState::ERROR;
    vStatus = errMsg.empty() ? "No speech detected" : errMsg;
    if (inlineChatMode) pendingChatError = true;
  }
  if (voiceMutex) xSemaphoreGive(voiceMutex);

  sttTaskRunning = false;
  gScreenDirty = true;
  vTaskDelete(nullptr);
}

static void startSttWorker() {
  if (sttTaskRunning) return;
  if (voiceMutex) xSemaphoreTake(voiceMutex, portMAX_DELAY);
  vState = VoiceState::TRANSCRIBING;
  char msg[80];
  snprintf(msg, sizeof(msg), "Transcribing (%.1fs) via %s...",
           (float)wavPcmBytes / (VOICE_SAMPLE_RATE * 2),
           voiceSttProviderLabel(gConfig.sttProvider));
  vStatus = msg;
  if (voiceMutex) xSemaphoreGive(voiceMutex);
  gScreenDirty = true;

  // Run HTTPS STT on PSRAM stack so internal SRAM stays healthy with Tailscale!
  BaseType_t ok = xTaskCreatePinnedToCoreWithCaps(
      voiceSttTask, "voice_stt", 24576, nullptr, 1, nullptr, 0,
      MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (ok != pdPASS) {
    if (voiceMutex) xSemaphoreTake(voiceMutex, portMAX_DELAY);
    vState = VoiceState::ERROR;
    vStatus = "Failed to start STT worker task";
    if (voiceMutex) xSemaphoreGive(voiceMutex);
    gScreenDirty = true;
  }
}

// ===========================================================================
// Public Lifecycle & Controls
// ===========================================================================

void voiceNoteBegin() {
  if (!voiceMutex) voiceMutex = xSemaphoreCreateMutex();
  pinMode(MIC_EN, OUTPUT);
  digitalWrite(MIC_EN, LOW);
}

bool voiceNoteIsRecording() {
  return vState == VoiceState::RECORDING || recTaskRunning;
}

bool voiceNoteIsBusy() {
  return recTaskRunning || sttTaskRunning;
}

static void startRecordingInternal(bool pushToTalk, bool inlineForChat) {
  if (recTaskRunning || sttTaskRunning) return;

  if (!wavBuf) {
    wavBuf = (uint8_t*)heap_caps_malloc(VOICE_BUF_TOTAL, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!wavBuf) {
      if (inlineForChat) {
        pepeChatShowToast("PSRAM audio buffer error");
        return;
      }
      if (voiceMutex) xSemaphoreTake(voiceMutex, portMAX_DELAY);
      vState = VoiceState::ERROR;
      vStatus = "PSRAM audio buffer alloc failed";
      if (voiceMutex) xSemaphoreGive(voiceMutex);
      gScreen = AppScreen::VOICE_NOTE;
      gScreenDirty = true;
      return;
    }
  }

  inlineChatMode = inlineForChat;
  if (!inlineForChat && gScreen != AppScreen::VOICE_NOTE) {
    prevScreen = (gScreen == AppScreen::SCREENSAVER) ? AppScreen::HOME : gScreen;
  }

  if (voiceMutex) xSemaphoreTake(voiceMutex, portMAX_DELAY);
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
  if (voiceMutex) xSemaphoreGive(voiceMutex);

  stopRecRequested = false;
  cancelRecRequested = false;
  pushToTalkActive = pushToTalk;
  wavPcmBytes = 0;
  liveMicLevel = 0;
  recStartMs = millis();
  lastRecUiMs = recStartMs;

  if (!inlineForChat) {
    gScreen = AppScreen::VOICE_NOTE;
  }
  gScreenDirty = true;

  voiceBeep(2200, 45);

  BaseType_t ok = xTaskCreatePinnedToCoreWithCaps(
      voiceRecTask, "voice_rec", 8192, nullptr, 2, nullptr, 0,
      MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (ok != pdPASS) {
    if (voiceMutex) xSemaphoreTake(voiceMutex, portMAX_DELAY);
    vState = VoiceState::ERROR;
    vStatus = "Failed to start mic task";
    if (inlineChatMode) pendingChatError = true;
    if (voiceMutex) xSemaphoreGive(voiceMutex);
    gScreenDirty = true;
  }
}

void voiceNoteStartRecording(bool pushToTalk) {
  startRecordingInternal(pushToTalk, false);
}

void voiceNoteStartInlineForChat(bool pushToTalk) {
  startRecordingInternal(pushToTalk, true);
}

bool voiceNoteOverlayActive() {
  return inlineChatMode && (vState == VoiceState::RECORDING || vState == VoiceState::TRANSCRIBING);
}

void voiceNoteStopAndTranscribe() {
  if (recTaskRunning && !stopRecRequested) {
    stopRecRequested = true;
    pushToTalkActive = false;
    voiceBeep(1500, 45);
  }
}

void voiceNoteCancel() {
  if (recTaskRunning) {
    cancelRecRequested = true;
    pushToTalkActive = false;
  } else if (!sttTaskRunning) {
    gScreen = prevScreen;
    gScreenDirty = true;
  }
}

void voiceNoteRetryTranscribe() {
  if (recTaskRunning || sttTaskRunning) return;
  if (!wavBuf || wavPcmBytes < 1000) {
    voiceNoteStartRecording(false);
    return;
  }
  startSttWorker();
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

  // Inline PePe Chat mode: paste transcribed Korean/English directly into chat draft box!
  if (pendingPasteToChat) {
    std::string txt;
    if (voiceMutex) xSemaphoreTake(voiceMutex, portMAX_DELAY);
    pendingPasteToChat = false;
    txt = vTranscript;
    inlineChatMode = false;
    vState = VoiceState::IDLE;
    if (voiceMutex) xSemaphoreGive(voiceMutex);

    if (!txt.empty()) {
      pepeChatAppendDraft(txt);
      voiceBeep(2400, 35);
      delay(35);
      voiceBeep(2800, 45);
    }
    gScreenDirty = true;
    return;
  }

  // Inline PePe Chat mode error: dismiss popup & show clean toast on chat screen
  if (pendingChatError) {
    std::string err;
    if (voiceMutex) xSemaphoreTake(voiceMutex, portMAX_DELAY);
    pendingChatError = false;
    err = vStatus;
    inlineChatMode = false;
    vState = VoiceState::IDLE;
    if (voiceMutex) xSemaphoreGive(voiceMutex);
    pepeChatShowToast(err);
    gScreenDirty = true;
    return;
  }

  // Save completed transcript to microSD /prodigy/notes/ on main task (100% SPI-safe!)
  if (pendingSaveToNotes && !gRenderer.isRefreshing()) {
    std::string txt;
    if (voiceMutex) xSemaphoreTake(voiceMutex, portMAX_DELAY);
    pendingSaveToNotes = false;
    txt = vTranscript;
    if (voiceMutex) xSemaphoreGive(voiceMutex);

    if (!txt.empty()) {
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

      std::string content = std::string(hdr) + txt + "\n";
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
  } else if (bar == 1) {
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
  }
}

#include "AudioOut.h"
#include "driver/i2s.h"
#include <math.h>

// GPIO43 is UART0 TX. It is safe as the I2S data pin only if the Arduino Serial console is the USB
// CDC port (board default for the XIAO ESP32-S3), not UART0.
#if !defined(ARDUINO_USB_CDC_ON_BOOT) || !ARDUINO_USB_CDC_ON_BOOT
#warning "AudioOut: ARDUINO_USB_CDC_ON_BOOT is not 1: Serial may be using UART0 (GPIO43), which is the MAX98357A DIN pin"
#endif

static const i2s_port_t SPK_PORT = I2S_NUM_1;
static const size_t     CHUNK    = 256;          // mono samples per i2s_write (1 KB of stereo frames)
static const size_t     RAMP     = 160;          // 10 ms at 16 kHz: fade in/out, no click

AudioOut::AudioOut(int bclkPin, int wsPin, int dataPin) {
    _bclk = bclkPin; _ws = wsPin; _data = dataPin;
    _queue = nullptr; _task = nullptr;
    _playing = false; _stop = false; _blocked = nullptr;
    _defaultVol = 80;
    _curPos = 0; _curTotal = 0;
    _played = _rejected = _errors = 0;
}

bool AudioOut::begin() {
    if (_task) return true;
    _queue = xQueueCreate(2, sizeof(Req));
    if (!_queue) { Serial.println("[AUDIO] ERROR: playback queue not created"); return false; }
    BaseType_t ok = xTaskCreatePinnedToCore(taskEntry, "AudioOutTask", 5120, this, 2, &_task, 1);
    if (ok != pdPASS) {
        _task = nullptr;
        Serial.println("[AUDIO] ERROR: playback task not created");
        return false;
    }
    Serial.printf("[AUDIO] MAX98357A playback ready (I2S1 TX: BCLK=GPIO%d LRC=GPIO%d DIN=GPIO%d, vol=%u%%)\n",
                  _bclk, _ws, _data, (unsigned)_defaultVol);
    return true;
}

void AudioOut::setVolume(uint8_t volumePct) {
    if (volumePct > 100) volumePct = 100;
    _defaultVol = volumePct;
}

uint8_t AudioOut::getProgress() const {
    if (!_playing || _curTotal == 0) return 0;
    size_t p = _curPos;
    size_t t = _curTotal;
    if (p >= t) return 100;
    return (uint8_t)((p * 100) / t);
}

bool AudioOut::submit(const Req& r) {
    if (!_queue) return false;
    if (_blocked && *_blocked) { _rejected++; Serial.println("[AUDIO] playback refused: recording in progress"); return false; }
    if (_playing || uxQueueMessagesWaiting(_queue) > 0) { _rejected++; Serial.println("[AUDIO] playback refused: busy"); return false; }
    if (xQueueSend(_queue, &r, 0) != pdTRUE) { _rejected++; return false; }
    return true;
}

bool AudioOut::playTone(uint16_t freqHz, uint16_t durationMs, uint8_t volumePct) {
    if (freqHz < 100 || freqHz > 4000 || durationMs == 0 || durationMs > 5000) return false;
    uint8_t v = (volumePct == 255) ? _defaultVol : volumePct;
    Req r = {Req::TONE, freqHz, durationMs, nullptr, 0, 16000, v};
    return submit(r);
}

bool AudioOut::playPcm(int16_t* samples, size_t sampleCount, uint32_t sampleRate, uint8_t volumePct) {
    if (!samples || sampleCount == 0 || sampleRate < 8000 || sampleRate > 48000) return false;
    uint8_t v = (volumePct == 255) ? _defaultVol : volumePct;
    Req r = {Req::PCM, 0, 0, samples, sampleCount, sampleRate, v};
    return submit(r);                        // on false the caller keeps ownership
}

void AudioOut::stop() {
    _stop = true;
}

void AudioOut::taskEntry(void* arg) {
    static_cast<AudioOut*>(arg)->taskLoop();
}

void AudioOut::taskLoop() {
    Req r;
    for (;;) {
        if (xQueueReceive(_queue, &r, portMAX_DELAY) == pdTRUE) {
            _stop = false;
            _playing = true;
            _curPos = 0;
            _curTotal = 0;
            run(r);
            _playing = false;
            _curPos = 0;
            _curTotal = 0;
            if (r.kind == Req::PCM && r.samples) free(r.samples);
        }
    }
}

bool AudioOut::openI2S(uint32_t rate) {
    i2s_config_t cfg = {};
    cfg.mode = (i2s_mode_t)(I2S_MODE_MASTER | I2S_MODE_TX);
    cfg.sample_rate = rate;
    cfg.bits_per_sample = I2S_BITS_PER_SAMPLE_16BIT;
    cfg.channel_format = I2S_CHANNEL_FMT_RIGHT_LEFT;           // stereo frames (mono duplicated)
    cfg.communication_format = I2S_COMM_FORMAT_STAND_I2S;
    cfg.intr_alloc_flags = ESP_INTR_FLAG_LEVEL1;
    cfg.dma_buf_count = 8;
    cfg.dma_buf_len = 256;
    cfg.use_apll = false;
    cfg.tx_desc_auto_clear = true;                              // silence on underrun, not a repeated buffer
    cfg.fixed_mclk = 0;
    if (i2s_driver_install(SPK_PORT, &cfg, 0, NULL) != ESP_OK) {
        Serial.println("[AUDIO] ERROR: i2s_driver_install(I2S1) failed");
        return false;
    }
    i2s_pin_config_t pins = {};
    pins.mck_io_num = I2S_PIN_NO_CHANGE;
    pins.bck_io_num = _bclk;
    pins.ws_io_num = _ws;
    pins.data_out_num = _data;
    pins.data_in_num = I2S_PIN_NO_CHANGE;
    if (i2s_set_pin(SPK_PORT, &pins) != ESP_OK) {
        Serial.println("[AUDIO] ERROR: i2s_set_pin(I2S1) failed");
        i2s_driver_uninstall(SPK_PORT);
        return false;
    }
    i2s_zero_dma_buffer(SPK_PORT);
    return true;
}

void AudioOut::closeI2S() {
    i2s_zero_dma_buffer(SPK_PORT);
    vTaskDelay(pdMS_TO_TICKS(150));                             // let the DMA ring drain (8 x 256 frames)
    i2s_driver_uninstall(SPK_PORT);
}

// Writes `n` mono samples (already positioned at `posBase` of `total` for fade handling), scaled by
// volume and duplicated to both slots. Returns false on an I2S write timeout/error.
bool AudioOut::writeFrames(const int16_t* mono, size_t n, uint8_t vol, size_t rampIn, size_t rampOut, size_t posBase, size_t total) {
    int16_t frames[CHUNK * 2];
    if (n > CHUNK) n = CHUNK;
    for (size_t i = 0; i < n; i++) {
        int32_t s = ((int32_t)mono[i] * (int32_t)vol) / 100;
        size_t pos = posBase + i;
        if (pos < rampIn) s = s * (int32_t)pos / (int32_t)rampIn;
        size_t fromEnd = total - 1 - pos;
        if (fromEnd < rampOut) s = s * (int32_t)fromEnd / (int32_t)rampOut;
        if (s > 32767) s = 32767; else if (s < -32768) s = -32768;
        frames[2 * i] = (int16_t)s;
        frames[2 * i + 1] = (int16_t)s;
    }
    size_t written = 0;
    esp_err_t e = i2s_write(SPK_PORT, frames, n * 4, &written, pdMS_TO_TICKS(500));   // bounded wait
    return e == ESP_OK && written == n * 4;
}

void AudioOut::run(const Req& r) {
    if (_blocked && *_blocked) { _rejected++; return; }
    uint8_t vol = r.vol > 100 ? 100 : r.vol;

    if (!openI2S(r.rate)) { _errors++; return; }
    bool ok = true;

    if (r.kind == Req::TONE) {
        size_t total = (size_t)r.rate * r.ms / 1000;
        _curTotal = total;
        int16_t buf[CHUNK];
        float phase = 0.0f;
        float step = 2.0f * (float)M_PI * (float)r.freq / (float)r.rate;
        size_t pos = 0;
        while (pos < total && !_stop && ok) {
            size_t n = min((size_t)CHUNK, total - pos);
            for (size_t i = 0; i < n; i++) {
                buf[i] = (int16_t)(sinf(phase) * 20000.0f);
                phase += step;
                if (phase > 2.0f * (float)M_PI) phase -= 2.0f * (float)M_PI;
            }
            ok = writeFrames(buf, n, vol, RAMP, RAMP, pos, total);
            pos += n;
            _curPos = pos;
        }
    } else {
        _curTotal = r.count;
        size_t pos = 0;
        while (pos < r.count && !_stop && ok) {
            size_t n = min((size_t)CHUNK, r.count - pos);
            ok = writeFrames(r.samples + pos, n, vol, RAMP, RAMP, pos, r.count);
            pos += n;
            _curPos = pos;
        }
    }

    closeI2S();
    if (!ok) { _errors++; Serial.println("[AUDIO] playback error (I2S write failed/timed out)"); }
    else if (_stop) { Serial.println("[AUDIO] playback stopped"); }
    else { _played++; }
}

String AudioOut::diagLine() {
    char b[96];
    snprintf(b, sizeof(b), "playing=%d played=%lu rejected=%lu errors=%lu vol=%u%%",
             (int)_playing, (unsigned long)_played, (unsigned long)_rejected, (unsigned long)_errors,
             (unsigned)_defaultVol);
    return String(b);
}
#pragma once
#include <Arduino.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/task.h>

// MAX98357A speaker playback (I2S TX).
//
//   LRC  (word select) = XIAO D2 = GPIO3
//   BCLK               = XIAO D3 = GPIO4
//   DIN                = XIAO D6 = GPIO43
//
// Resource rules (ESP32-S3):
//   * the PDM microphone owns I2S_NUM_0 (RX, PDM; PDM RX exists only on I2S0) and is NOT touched;
//   * playback uses I2S_NUM_1 in standard (Philips) TX mode, installed when playback starts and
//     uninstalled when it ends (DMA memory is returned, the pins go idle between messages);
//   * the camera uses the LCD_CAM peripheral, not I2S, so there is no conflict;
//   * playback only reads PSRAM/RAM buffers: it never touches the SD card or the SPI bus.
//
// Audio is mono 16-bit; every sample is written to BOTH I2S slots, so the amplifier produces the
// same level whether its SD_MODE pin selects left, right or (L+R)/2.
//
// Playback runs in its own task: play*() return immediately. A recording in progress blocks
// playback (and vice-versa, enforced by the caller through setBlockedFlag()).
class AudioOut {
public:
    AudioOut(int bclkPin, int wsPin, int dataPin);

    bool begin();                                   // creates the task and queue

    // Both take effect asynchronously. They return false if rejected (busy, blocked, bad args).
    bool playTone(uint16_t freqHz, uint16_t durationMs, uint8_t volumePct);
    // Takes OWNERSHIP of `samples` (allocated with ps_malloc/malloc): it is free()d by the task
    // (also when playback is rejected later). Returns false if it was NOT accepted (then the
    // caller still owns the buffer).
    bool playPcm(int16_t* samples, size_t sampleCount, uint32_t sampleRate, uint8_t volumePct);

    void stop();                                    // abort current playback (e.g. emergency)
    bool isPlaying() const { return _playing; }
    bool isBusy() const { return _playing || (_queue && uxQueueMessagesWaiting(_queue) > 0); }

    // Default volume (0..100) used when callers pass 255 or omit explicit volume.
    void setVolume(uint8_t volumePct);
    uint8_t getVolume() const { return _defaultVol; }

    // 0..100 progress of the current playback (0 when idle or tone).
    uint8_t getProgress() const;

    // While *flag is true (microphone recording) playback is refused.
    void setBlockedFlag(volatile bool* flag) { _blocked = flag; }

    struct Stats { uint32_t played, rejected, errors; };
    Stats getStats() const { return {_played, _rejected, _errors}; }
    String diagLine();

private:
    struct Req {
        enum Kind : uint8_t { TONE, PCM } kind;
        uint16_t freq;
        uint16_t ms;
        int16_t* samples;
        size_t   count;
        uint32_t rate;
        uint8_t  vol;
    };

    int _bclk, _ws, _data;
    QueueHandle_t _queue;
    TaskHandle_t  _task;
    volatile bool _playing;
    volatile bool _stop;
    volatile bool* _blocked;
    uint8_t _defaultVol = 80;
    volatile size_t _curPos = 0;
    volatile size_t _curTotal = 0;
    uint32_t _played, _rejected, _errors;

    static void taskEntry(void* arg);
    void taskLoop();
    bool openI2S(uint32_t rate);
    void closeI2S();
    bool writeFrames(const int16_t* mono, size_t n, uint8_t vol, size_t rampIn, size_t rampOut, size_t posBase, size_t total);
    void run(const Req& r);
    bool submit(const Req& r);
};
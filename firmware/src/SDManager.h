#pragma once
#include <Arduino.h>
#include <SD.h>
#include "ResourceManager.h"

// microSD on the shared SPI bus (CS = GPIO21). EVERY access takes the ResourceManager SPI mutex.
// Large transfers are done in small chunks and the mutex is released between chunks, so the RFID
// reader (same bus) is never starved for more than one chunk (a few tens of ms).
//
// The card is detected at boot only (SD.begin() on an empty slot is slow and would hold the SPI
// bus). Insert the card BEFORE power-up / reboot. Without a card every call fails cleanly and the
// rest of the firmware keeps working.
class SDManager {
public:
    SDManager(uint8_t csPin, ResourceManager& rm);
    bool begin();
    bool writeLog(String message);
    bool isConnected() const { return connected; }

    // ---- voice recording store (/rec/XXXXXXXX.pcm = raw 16-bit mono PCM, exactly what is uploaded) ----
    // Writes data to a temporary file, verifies the size and renames it, so an interrupted write
    // never leaves something that looks like a complete recording.
    bool saveRecording(const uint8_t* data, size_t len, char* pathOut, size_t pathSize);
    // Reads a whole file into PSRAM. Caller frees with free(). nullptr on failure.
    uint8_t* loadFile(const char* path, size_t& lenOut);
    bool removeFile(const char* path);
    // Path of one stored recording (any), false if none / error. Stale *.tmp files are deleted.
    bool nextRecording(char* pathOut, size_t pathSize);
    int  recordingCount();

    uint32_t failures() const { return failCount; }

private:
    uint8_t csPin;
    ResourceManager& resourceManager;
    bool connected;
    uint32_t failCount;

    bool lock(const char* who, uint32_t timeoutMs = 1500);
    void unlock(const char* who);
    bool ensureDir(const char* dir);
};

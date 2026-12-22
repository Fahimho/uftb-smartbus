#include "SDManager.h"
#include "esp_system.h"

static const size_t   SD_CHUNK      = 4096;    // bytes per SPI-mutex hold
static const char*    REC_DIR       = "/rec";
static const int      MAX_RECORDINGS = 10;

SDManager::SDManager(uint8_t csPin, ResourceManager& rm)
    : csPin(csPin), resourceManager(rm) {
    connected = false;
    failCount = 0;
}

bool SDManager::lock(const char* who, uint32_t timeoutMs) {
    return resourceManager.acquireSPI(who, timeoutMs);
}

void SDManager::unlock(const char* who) {
    resourceManager.releaseSPI(who);
}

bool SDManager::begin() {
    if (!resourceManager.acquireSPI("SD_Init")) return false;

    connected = SD.begin(csPin);
    if (connected && SD.cardType() == CARD_NONE) connected = false;

    resourceManager.releaseSPI("SD_Init");
    if (connected) {
        // creating the folder is part of "SD works"
        connected = ensureDir(REC_DIR);
    }
    return connected;
}

bool SDManager::ensureDir(const char* dir) {
    if (!lock("SD_Dir")) return false;
    bool ok = SD.exists(dir) || SD.mkdir(dir);
    unlock("SD_Dir");
    if (!ok) failCount++;
    return ok;
}

bool SDManager::writeLog(String message) {
    if (!connected) return false;

    if (!lock("SD_Write")) return false;

    File file = SD.open("/log.txt", FILE_APPEND);
    bool success = false;
    if (file) {
        file.println(message);
        file.close();
        success = true;
    }

    unlock("SD_Write");
    if (!success) failCount++;
    return success;
}

bool SDManager::saveRecording(const uint8_t* data, size_t len, char* pathOut, size_t pathSize) {
    if (!connected || !data || len == 0) return false;
    if (recordingCount() >= MAX_RECORDINGS) {
        Serial.println("[SD] recording store full: not saving");
        return false;
    }

    uint32_t id = esp_random();
    char tmpPath[40], finalPath[40];
    snprintf(tmpPath,   sizeof(tmpPath),   "%s/%08lX.tmp", REC_DIR, (unsigned long)id);
    snprintf(finalPath, sizeof(finalPath), "%s/%08lX.pcm", REC_DIR, (unsigned long)id);

    // open
    if (!lock("SD_RecOpen")) return false;
    File f = SD.open(tmpPath, FILE_WRITE);
    unlock("SD_RecOpen");
    if (!f) { failCount++; return false; }

    // write in chunks, releasing the SPI bus in between
    size_t done = 0;
    bool ok = true;
    while (done < len) {
        size_t n = min(SD_CHUNK, len - done);
        if (!lock("SD_RecWrite", 3000)) { ok = false; break; }
        size_t w = f.write(data + done, n);
        unlock("SD_RecWrite");
        if (w != n) { ok = false; break; }
        done += n;
        vTaskDelay(1);                       // let the RFID reader (and everything else) in
    }

    // close (needs the bus too); if it cannot be taken the handle is abandoned (logged)
    bool closed = false;
    if (lock("SD_RecClose", 3000)) {
        f.flush();
        size_t sz = f.size();
        f.close();
        closed = true;
        if (ok && sz != len) ok = false;
        if (ok) {
            ok = SD.rename(tmpPath, finalPath);
        }
        if (!ok) SD.remove(tmpPath);
        unlock("SD_RecClose");
    } else {
        Serial.println("[SD] could not close recording file (SPI busy)");
        ok = false;
    }
    (void)closed;

    if (!ok) { failCount++; return false; }
    if (pathOut && pathSize) snprintf(pathOut, pathSize, "%s", finalPath);
    Serial.printf("[SD] recording saved: %s (%u bytes)\n", finalPath, (unsigned)len);
    return true;
}

uint8_t* SDManager::loadFile(const char* path, size_t& lenOut) {
    lenOut = 0;
    if (!connected || !path) return nullptr;

    if (!lock("SD_Read")) return nullptr;
    File f = SD.open(path, FILE_READ);
    size_t total = f ? (size_t)f.size() : 0;
    unlock("SD_Read");
    if (!f || total == 0) { if (f) { if (lock("SD_Read")) { f.close(); unlock("SD_Read"); } } failCount++; return nullptr; }

    uint8_t* buf = (uint8_t*)ps_malloc(total);
    if (!buf) {
        if (lock("SD_Read")) { f.close(); unlock("SD_Read"); }
        Serial.println("[SD] loadFile: PSRAM allocation failed");
        return nullptr;
    }

    size_t done = 0;
    bool ok = true;
    while (done < total) {
        size_t n = min(SD_CHUNK, total - done);
        if (!lock("SD_Read", 3000)) { ok = false; break; }
        size_t r = f.read(buf + done, n);
        unlock("SD_Read");
        if (r != n) { ok = false; break; }
        done += n;
        vTaskDelay(1);
    }
    if (lock("SD_Read", 3000)) { f.close(); unlock("SD_Read"); }

    if (!ok) { free(buf); failCount++; return nullptr; }
    lenOut = total;
    return buf;
}

bool SDManager::removeFile(const char* path) {
    if (!connected || !path) return false;
    if (!lock("SD_Del")) return false;
    bool ok = SD.remove(path);
    unlock("SD_Del");
    if (!ok) failCount++;
    return ok;
}

bool SDManager::nextRecording(char* pathOut, size_t pathSize) {
    if (!connected || !pathOut || pathSize == 0) return false;
    pathOut[0] = 0;
    char staleTmp[40] = {0};

    if (!lock("SD_List")) return false;
    File dir = SD.open(REC_DIR);
    if (dir) {
        File e = dir.openNextFile();
        while (e) {
            String name = String(e.name());
            int slash = name.lastIndexOf('/');
            if (slash >= 0) name = name.substring(slash + 1);
            bool isDir = e.isDirectory();
            e.close();
            if (!isDir) {
                if (name.endsWith(".pcm")) {
                    snprintf(pathOut, pathSize, "%s/%s", REC_DIR, name.c_str());
                    break;
                } else if (name.endsWith(".tmp") && !staleTmp[0]) {
                    snprintf(staleTmp, sizeof(staleTmp), "%s/%s", REC_DIR, name.c_str());
                }
            }
            e = dir.openNextFile();
        }
        dir.close();
    }
    if (staleTmp[0]) SD.remove(staleTmp);       // leftover of an interrupted write
    unlock("SD_List");
    return pathOut[0] != 0;
}

int SDManager::recordingCount() {
    if (!connected) return 0;
    int n = 0;
    if (!lock("SD_List")) return MAX_RECORDINGS;   // unknown: be conservative
    File dir = SD.open(REC_DIR);
    if (dir) {
        File e = dir.openNextFile();
        while (e) {
            String name = String(e.name());
            if (!e.isDirectory() && name.endsWith(".pcm")) n++;
            e.close();
            e = dir.openNextFile();
        }
        dir.close();
    }
    unlock("SD_List");
    return n;
}

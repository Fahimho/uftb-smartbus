#include "RFIDManager.h"

// The MFRC522 callback API does not support a context parameter.
// This pointer connects the callback to the ResourceManager.
static ResourceManager* rfidResourceManager = nullptr;

// MFRC522 calls this with:
// true  = select RFID (CS LOW)
// false = deselect RFID (CS HIGH)
static void rfidCSCallback(bool active) {
    if (rfidResourceManager != nullptr) {
        rfidResourceManager->setRfidCS(active);
    }
}


RFIDManager::RFIDManager(uint8_t csPin, ResourceManager& rm)
    : mfrc522(csPin, UINT8_MAX),
      resMgr(rm) {
}


bool RFIDManager::begin() {

    Serial.println("[RFID] Initializing MFRC522 with MCP23017 CS...");

    _connected = false;

    if (!resMgr.isMcpConnected()) {
        Serial.println("[ERROR] MCP23017 not connected.");
        return false;
    }

    // Connect the callback to the ResourceManager.
    rfidResourceManager = &resMgr;

    // Acquire shared SPI mutex.
    if (!resMgr.acquireSPI("RFID_INIT")) {
        Serial.println("[ERROR] Could not acquire SPI bus.");
        return false;
    }

    // Register callbacks BEFORE PCD_Init().
    mfrc522.setChipSelectCallback(
        rfidCSCallback,
        rfidCSCallback
    );

    // Initialize MFRC522.
    mfrc522.PCD_Init();

    delay(50);

    // Read MFRC522 version register.
    byte version = mfrc522.PCD_ReadRegister(MFRC522::VersionReg);

    Serial.print("[RFID] MFRC522 Version: 0x");
    Serial.println(version, HEX);

    // Always release SPI after initialization.
    resMgr.releaseSPI("RFID_INIT");

    if (version == 0x00 || version == 0xFF) {
        Serial.println("[ERROR] MFRC522 communication failed.");
        Serial.println("[RFID] Check SPI wiring and MCP23017 CS.");
        return false;
    }

    _connected = true;

    Serial.println("[OK] MFRC522 initialized successfully.");
    Serial.println("[RFID] CS controlled by MCP23017 GPA5.");

    return true;
}


bool RFIDManager::isConnected() {
    return _connected;
}


// Scan pacing: the reader is polled at most every 100 ms (every poll is ~16 MCP23017 chip-select
// transactions on the shared I2C bus, so polling at loop speed was wasteful), a UID seen again
// within 2 s is ignored (a card resting on the reader / double tap), and the reader is checked
// every 30 s so a lost reader is reported and re-initialised instead of failing silently.
static const uint32_t SCAN_PERIOD_MS   = 100;
static const uint32_t DUPLICATE_MS     = 2000;
static const uint32_t HEALTH_PERIOD_MS = 30000;
static const uint32_t REINIT_PERIOD_MS = 15000;

bool RFIDManager::readVersionLocked(byte& version) {
    version = mfrc522.PCD_ReadRegister(MFRC522::VersionReg);
    return !(version == 0x00 || version == 0xFF);
}

void RFIDManager::maintenance(uint32_t now) {
    // Only a reader that was working once and then vanished is re-initialised; if the MCP23017
    // (chip-select) is absent there is nothing to retry.
    if (!resMgr.isMcpConnected() || rfidResourceManager == nullptr) return;
    if (now - _lastReinitMs < REINIT_PERIOD_MS) return;
    _lastReinitMs = now;
    if (!resMgr.acquireSPI("RFID_REINIT", 300)) return;
    mfrc522.PCD_Init();
    byte v = 0;
    bool ok = readVersionLocked(v);
    resMgr.releaseSPI("RFID_REINIT");
    _reinits++;
    if (ok) {
        _connected = true;
        _healthFails = 0;
        Serial.printf("[RFID] reader recovered (version 0x%02X)\n", v);
    }
}

bool RFIDManager::scan() {

    uint32_t now = millis();

    if (!_connected) {
        if (rfidResourceManager != nullptr) maintenance(now);   // begin() ran once: try to recover
        return false;
    }

    if (now - _lastScanMs < SCAN_PERIOD_MS) {
        return false;
    }
    _lastScanMs = now;

    if (!resMgr.acquireSPI("RFID", 200)) {      // short wait: never stall the caller (the SD uses the bus in chunks)
        _spiBusy++;
        return false;
    }

    _scans++;
    bool found = false;

    // Periodic health check (still under the same SPI hold)
    if (now - _lastHealthMs > HEALTH_PERIOD_MS) {
        _lastHealthMs = now;
        byte v = 0;
        if (readVersionLocked(v)) {
            _healthFails = 0;
        } else if (++_healthFails >= 2) {
            _connected = false;
            Serial.printf("[ERROR] MFRC522 stopped answering (version 0x%02X): will retry every 15 s\n", v);
            resMgr.releaseSPI("RFID");
            return false;
        }
    }

    if (mfrc522.PICC_IsNewCardPresent()) {
        if (mfrc522.PICC_ReadCardSerial()) {
            String uid = "";
            for (byte i = 0; i < mfrc522.uid.size; i++) {
                if (mfrc522.uid.uidByte[i] < 0x10) uid += "0";
                uid += String(mfrc522.uid.uidByte[i], HEX);
            }
            uid.toUpperCase();

            // Finish communication with the card.
            mfrc522.PICC_HaltA();
            mfrc522.PCD_StopCrypto1();

            if (uid == _lastAcceptedUID && (now - _lastAcceptedMs) < DUPLICATE_MS) {
                _dupSuppressed++;
            } else {
                _lastUID = uid;
                _lastAcceptedUID = uid;
                _lastAcceptedMs = now;
                _cards++;
                found = true;
            }
        } else {
            _readFail++;                         // card answered REQA but the UID read failed
            Serial.println("[RFID] card detected but UID read failed (keep the card still)");
        }
    }

    resMgr.releaseSPI("RFID");

    return found;
}

String RFIDManager::diagLine() {
    char b[128];
    snprintf(b, sizeof(b), "connected=%d scans=%lu cards=%lu readFail=%lu dup=%lu spiBusy=%lu reinits=%lu",
             (int)_connected, (unsigned long)_scans, (unsigned long)_cards, (unsigned long)_readFail,
             (unsigned long)_dupSuppressed, (unsigned long)_spiBusy, (unsigned long)_reinits);
    return String(b);
}


String RFIDManager::getLastUID() {
    return _lastUID;
}
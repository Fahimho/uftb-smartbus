#pragma once

#include <Arduino.h>
#include <MFRC522.h>
#include "ResourceManager.h"

class RFIDManager {

public:

    // Constructor
    // csPin: Native CS pin placeholder (external CS is MCP23017 GPA5)
    RFIDManager(uint8_t csPin, ResourceManager& rm);

    // Initialize RFID reader
    bool begin();

    // Scan for an RFID card
    bool scan();

    // Check RFID connection status
    bool isConnected();

    // Get the last scanned card UID
    String getLastUID();

    // One-line status for the heartbeat log (scans, cards, read failures, re-inits ...)
    String diagLine();


private:

    // MFRC522 instance
    MFRC522 mfrc522;

    // Shared ResourceManager instance
    ResourceManager& resMgr;

    // RFID connection status
    bool _connected = false;

    // Last scanned RFID UID
    String _lastUID = "";

    // Phase 2: scan pacing, duplicate suppression, health check / recovery
    uint32_t _lastScanMs = 0;
    uint32_t _lastHealthMs = 0;
    uint32_t _lastReinitMs = 0;
    uint32_t _lastAcceptedMs = 0;
    String   _lastAcceptedUID = "";
    uint8_t  _healthFails = 0;
    uint32_t _scans = 0, _cards = 0, _readFail = 0, _dupSuppressed = 0, _spiBusy = 0, _reinits = 0;

    bool readVersionLocked(byte& version);     // caller holds the SPI mutex
    void maintenance(uint32_t now);            // tries to bring a lost reader back

};
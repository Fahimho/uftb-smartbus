#pragma once
#include <Arduino.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <PubSubClient.h>
#include <functional>

// HTTP + MQTT client for the backend (endpoints, JSON field names and MQTT topics are unchanged).
//
// Phase 2 threading model:
//   * loopMQTT() and the MQTT callbacks run ONLY in the NetTask (see Workers.cpp);
//   * the post*/upload*/fetch* calls are made by the NetTask and the AlertTask. They keep no shared
//     state (every call owns its HTTPClient), so the two tasks may use them concurrently;
//   * every request has a bounded connect timeout and total timeout.
// Every call can report the HTTP status through the optional `codeOut` (negative = transport error).

// Result of POST /api/trips/attendance (Phase 3: BOARDING / EXIT / ALREADY_SCANNED / NO_TRIP)
struct AttendanceResult {
    bool   alreadyScanned = false;   // backend rejected: same UID within 60 s cooldown
    bool   noTrip         = false;   // backend: no active trip for this bus (HTTP 400)
    String name;                     // student display name ("" if unknown)
    String type;                     // "BOARDING" or "EXIT" when accepted, "" otherwise
    int    code           = -100;    // HTTP status; -100 = not attempted (offline)
};

class NetworkManager {
public:
    NetworkManager(const char* ssid, const char* password, const char* backendUrl, const char* mqttServer);
    void begin();
    void loopMQTT();                 // non-blocking when offline; bounded (about 5 s) while connecting
    bool isConnected();
    bool mqttConnected() { return mqttClient.connected(); }
    String getStatus();

    void setBusId(String busId);
    String getBusId() { return _busId; }

    // Phase 3: returns AttendanceResult (name, type, alreadyScanned, noTrip, code).
    AttendanceResult postAttendance(String uid, String type, String busId);

    bool postGPS(String busId, double lat, double lng, double speed, String status, int* codeOut = nullptr);

    // Returns true if the bus has an active IN_PROGRESS trip on the backend.
    // Also returns the current tripId (empty if none). Used to keep OLED in sync.
    bool fetchActiveTrip(const String& busId, String& tripIdOut, int* codeOut = nullptr);

    // Returns the eventId ("" if unknown). A 201 without a parsable id still sets *codeOut = 201.
    String postEmergency(String busId, double lat, double lng, int* codeOut = nullptr);
    bool postAlertStatus(String eventId, String status, int* codeOut = nullptr);
    bool uploadPhoto(const String& requestId, const String& base64Image, int* codeOut = nullptr);

    // Raw 16-bit mono PCM upload (voice message). Same endpoint/query as Phase 1.
    bool uploadVoicePcm(const String& busId, const uint8_t* data, size_t length, uint32_t sampleRate, int* codeOut = nullptr);

    // Downloads an admin voice message converted to raw 16 kHz mono s16le PCM
    // (GET /api/trips/audio/pcm?path=...). Allocates the result in PSRAM (caller frees with free()).
    // Returns nullptr on failure. At most capBytes are read.
    uint8_t* fetchPcm(const char* storagePath, size_t capBytes, size_t& bytesOut, int* codeOut = nullptr);

    // Deletes a single voice broadcast from backend (Firestore + Storage).
    bool deleteAudioBroadcast(const String& id, int* codeOut = nullptr);

    // Deletes all voice broadcasts for this bus from backend (Firestore + Storage).
    bool deleteAllAudioBroadcasts(const String& busId, int* codeOut = nullptr);

    void setMessageCallback(std::function<void(String)> callback);
    void setCameraCallback(std::function<void(String)> callback);
    void setAudioCallback(std::function<void(String)> callback);
    void setAdminCallCallback(std::function<void(String)> callback);
    void setContactsUpdateCallback(std::function<void(String)> callback);

private:
    const char* ssid;
    const char* password;
    const char* backendUrl;
    const char* mqttServer;

    String _busId;

    WiFiClientSecure espClient;
    PubSubClient mqttClient;

    std::function<void(String)> onMessage;
    std::function<void(String)> onCamera;
    std::function<void(String)> onAudio;
    std::function<void(String)> onAdminCall;
    std::function<void(String)> onContactsUpdate;

    bool _callbackInstalled;
    uint32_t _lastWifiRetryMs;
    uint32_t _lastMqttAttemptMs;

    void installMqttCallback();
    void connectMQTT();
    String url(const char* path) const;
};
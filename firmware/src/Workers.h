#pragma once
#include <Arduino.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/task.h>
#include "NetworkManager.h"
#include "Sim800Manager.h"
#include "SDManager.h"
#include "AudioOut.h"

// Phase 2: everything that used to block loop() (HTTP, MQTT connect, GSM, uploads) now runs in two
// background tasks. loop() only enqueues small jobs and consumes small UI events.

enum UiEventType : uint8_t {
    UE_SERVER_MESSAGE = 1,   // a = message text for the bus display
    UE_CAMERA_REQUEST,       // a = requestId
    UE_RECORD_REQUEST,       // admin asked for a voice recording
    UE_ADMIN_CALL,           // a/b = status lines
    UE_STUDENT,              // a = student name, b = "BOARDING" | "EXIT" (backend-confirmed)
    UE_ALERT_RESULT,         // a/b = emergency outcome lines
    UE_AUDIO_RESULT,         // a/b = voice upload outcome lines
    UE_PLAY_RESULT,          // a/b = playback status lines
    UE_VOICE_RECEIVED,       // a = broadcast id, b = storage path ("audio/..."), c = "dur|timeLabel"
    UE_VOICE_DELETED,        // a = deleted id (or "ALL" for CLEAR_ALL)
    UE_VOICE_PLAY_DONE,      // playback finished (a = id if known)
    UE_TRIP_STATE,           // a = "1" (active) or "0" (not active), b = tripId
    UE_ATTENDANCE_STATUS     // a = status text ("Already scanned" / "No active trip"), b = name (optional)
};

struct UiEvent {
    UiEventType type;
    char a[96];
    char b[48];
    char c[24];   // compact metadata for voice (e.g. "15|2:36A")
};

class Workers {
public:
    Workers(NetworkManager& net, Sim800Manager& gsm, SDManager& sd, AudioOut& audio);

    bool begin();
    bool pollEvent(UiEvent& ev);

    // ---- producers (any task) ----
    bool enqueueEmergency(const char* busId, const char* lat, const char* lng);
    bool emergencyBusy() const { return _emergencyBusy; }

    // type is passed through for backward compat; the backend decides BOARDING/EXIT/ALREADY_SCANNED
    bool enqueueAttendance(const char* busId, const char* uid, const char* type);
    bool enqueueGps(const char* busId, double lat, double lng, double speedKmh, bool moving);
    bool enqueuePhoto(const char* requestId, String* base64);
    bool enqueueVoiceUpload(int16_t* pcm, size_t bytes, uint32_t sampleRate, const char* busId);
    bool voiceUploadBusy() const { return _voiceBusy; }

    // Manual play / delete from the OLED Voice Inbox
    bool enqueuePlayFetch(const char* broadcastId, const char* storagePath);
    bool enqueueDeleteAudio(const char* broadcastId, const char* busId, bool all);
    bool playFetchBusy() const { return _playBusy; }

    // Ask the NetTask to poll the backend immediately for the active trip state (for OLED sync)
    void requestTripStateSync() { _tripSyncPending = true; }

    String diagLine();

private:
    struct NetJob {
        enum Type : uint8_t {
            GPS = 1, ATTENDANCE, PHOTO, VOICE, PLAY_FETCH,
            DELETE_AUDIO, DELETE_ALL_AUDIO
        } type;
        char     busId[16];
        char     s1[48];          // uid / broadcastId
        char     s2[12];          // attendance type
        char     path[112];       // PHOTO requestId / PLAY_FETCH storage path
        double   lat, lng, speed;
        bool     moving;
        String*  str;             // PHOTO: base64 image (owned)
        uint8_t* data;            // VOICE: PCM buffer (owned)
        size_t   len;
        uint32_t rate;
    };
    struct AlertJob {
        enum Type : uint8_t { EMERGENCY = 1, ADMIN_CALL } type;
        char busId[16];
        char lat[16];
        char lng[16];
        char number[24];
    };
    struct PendingAtt {
        char     busId[16];
        char     uid[24];
        char     type[12];
        uint32_t queuedMs;
    };

    NetworkManager& _net;
    Sim800Manager&  _gsm;
    SDManager&      _sd;
    AudioOut&       _audio;

    QueueHandle_t _netQ, _alertQ, _uiQ;
    TaskHandle_t  _netTask, _alertTask;
    portMUX_TYPE  _mux;
    volatile bool _emergencyBusy;
    volatile bool _voiceBusy;
    volatile bool _playBusy;
    volatile bool _tripSyncPending;
    bool          _lastTripActive;

    static const int MAX_PENDING_ATT = 20;
    PendingAtt _pending[MAX_PENDING_ATT];
    int        _pendingCount;
    uint32_t   _nextPendingMs;
    uint32_t   _nextRecoveryMs;
    uint32_t   _recoveryBackoffMs;

    uint32_t _gpsOk, _gpsFail, _attOk, _attDropped, _attRetried, _photoOk, _photoFail;
    uint32_t _voiceOk, _voiceSaved, _voiceFail, _emergencies, _emergencyRejected, _uiDropped, _jobsDropped;

    static void netEntry(void* arg);
    static void alertEntry(void* arg);
    void netLoop();
    void alertLoop();

    void registerCallbacks();
    void pushEvent(UiEventType t, const char* a, const char* b = "", const char* c = "");
    bool pushNetJob(const NetJob& j);

    void handleGps(const NetJob& j);
    void handleAttendance(const NetJob& j);
    void handlePhoto(NetJob& j);
    void handleVoice(NetJob& j);
    void handlePlayFetch(const NetJob& j);
    void handleDeleteAudio(const NetJob& j);
    void handleTripSync();
    void retryPending(uint32_t now);
    void recoverStoredRecording(uint32_t now);
    bool uploadWithRetry(const uint8_t* data, size_t len, uint32_t rate, const char* busId, int attempts, int* lastCode);

    void runEmergency(const AlertJob& j);
    void runAdminCall(const AlertJob& j);
};
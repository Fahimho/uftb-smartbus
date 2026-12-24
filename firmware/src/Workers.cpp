#include "Workers.h"
#include "JsonLite.h"
#include "Diag.h"
#include <new>

static const size_t   MAX_PCM_BYTES      = 2000000;        // 60 s at 16 kHz mono 16-bit
static const uint32_t PENDING_ATT_RETRY  = 15000;
static const uint32_t PENDING_ATT_MAXAGE = 10UL * 60UL * 1000UL;
static const uint32_t RECOVERY_FIRST_MS  = 60000;
static const uint32_t RECOVERY_MAX_MS    = 30UL * 60UL * 1000UL;
static const uint32_t TRIP_SYNC_PERIOD   = 5000;

static bool safeAudioPath(const char* p) {
    if (!p || strncmp(p, "audio/", 6) != 0) return false;
    size_t n = strlen(p);
    if (n < 7 || n > 100) return false;
    for (size_t i = 6; i < n; i++) {
        char c = p[i];
        if (!(isalnum((unsigned char)c) || c == '.' || c == '_' || c == '-')) return false;
    }
    return strstr(p, "..") == nullptr;
}

static bool safeId(const char* p) {
    if (!p || !*p) return false;
    size_t n = strlen(p);
    if (n > 48) return false;
    for (size_t i = 0; i < n; i++) {
        char c = p[i];
        if (!(isalnum((unsigned char)c) || c == '_' || c == '-')) return false;
    }
    return true;
}

static void copyStr(char* dst, size_t n, const char* src) {
    if (!n) return;
    strncpy(dst, src ? src : "", n - 1);
    dst[n - 1] = 0;
}

// Find a JSON boolean by key (true/false). Returns defaultValue if key absent.
static bool jsonFindBool(const char* json, const char* key, bool defaultValue) {
    if (!json || !key) return defaultValue;
    String pat = String("\"") + key + "\"";
    int pos = String(json).indexOf(pat);
    if (pos < 0) return defaultValue;
    int colon = String(json).indexOf(':', pos + pat.length());
    if (colon < 0) return defaultValue;
    int i = colon + 1;
    while (json[i] == ' ' || json[i] == '\t' || json[i] == '\r' || json[i] == '\n') i++;
    if (strncmp(json + i, "true", 4) == 0) return true;
    if (strncmp(json + i, "false", 5) == 0) return false;
    return defaultValue;
}

Workers::Workers(NetworkManager& net, Sim800Manager& gsm, SDManager& sd, AudioOut& audio)
    : _net(net), _gsm(gsm), _sd(sd), _audio(audio) {
    _netQ = _alertQ = _uiQ = nullptr;
    _netTask = _alertTask = nullptr;
    _mux = portMUX_INITIALIZER_UNLOCKED;
    _emergencyBusy = false;
    _voiceBusy = false;
    _playBusy = false;
    _tripSyncPending = false;
    _lastTripActive = false;
    _pendingCount = 0;
    _nextPendingMs = 0;
    _nextRecoveryMs = RECOVERY_FIRST_MS;
    _recoveryBackoffMs = RECOVERY_FIRST_MS;
    _gpsOk = _gpsFail = _attOk = _attDropped = _attRetried = _photoOk = _photoFail = 0;
    _voiceOk = _voiceSaved = _voiceFail = _emergencies = _emergencyRejected = _uiDropped = _jobsDropped = 0;
}

bool Workers::begin() {
    bool ok = true;
    _netQ   = xQueueCreate(10, sizeof(NetJob));
    _alertQ = xQueueCreate(3,  sizeof(AlertJob));
    _uiQ    = xQueueCreate(12, sizeof(UiEvent));
    if (!_netQ || !_alertQ || !_uiQ) {
        Serial.println("[WORKERS] ERROR: queue creation failed");
        return false;
    }

    registerCallbacks();

    if (xTaskCreatePinnedToCore(alertEntry, "AlertTask", 8192, this, 2, &_alertTask, 0) != pdPASS) {
        _alertTask = nullptr;
        Serial.println("[WORKERS] ERROR: AlertTask not created: emergency SMS/call DISABLED");
        ok = false;
    }
    if (xTaskCreatePinnedToCore(netEntry, "NetTask", 10240, this, 1, &_netTask, 0) != pdPASS) {
        _netTask = nullptr;
        Serial.println("[WORKERS] ERROR: NetTask not created: MQTT and backend posts DISABLED");
        ok = false;
    }
    if (ok) Serial.println("[WORKERS] NetTask (core0, prio1, 10 KB) and AlertTask (core0, prio2, 8 KB) running");
    return ok;
}

void Workers::pushEvent(UiEventType t, const char* a, const char* b, const char* c) {
    if (!_uiQ) return;
    UiEvent ev;
    ev.type = t;
    copyStr(ev.a, sizeof(ev.a), a);
    copyStr(ev.b, sizeof(ev.b), b);
    copyStr(ev.c, sizeof(ev.c), c);
    if (xQueueSend(_uiQ, &ev, 0) != pdTRUE) _uiDropped++;
}

bool Workers::pollEvent(UiEvent& ev) {
    return _uiQ && xQueueReceive(_uiQ, &ev, 0) == pdTRUE;
}

bool Workers::pushNetJob(const NetJob& j) {
    if (!_netQ || !_netTask) { _jobsDropped++; return false; }
    if (xQueueSend(_netQ, &j, 0) != pdTRUE) { _jobsDropped++; return false; }
    return true;
}

bool Workers::enqueueEmergency(const char* busId, const char* lat, const char* lng) {
    if (!_alertQ || !_alertTask) {
        Serial.println("[EMERGENCY] AlertTask not running: SMS/call cannot be sent");
        return false;
    }
    bool wasBusy;
    portENTER_CRITICAL(&_mux);
    wasBusy = _emergencyBusy;
    if (!wasBusy) _emergencyBusy = true;
    portEXIT_CRITICAL(&_mux);
    if (wasBusy) { _emergencyRejected++; return false; }

    AlertJob j = {};
    j.type = AlertJob::EMERGENCY;
    copyStr(j.busId, sizeof(j.busId), busId);
    copyStr(j.lat, sizeof(j.lat), lat);
    copyStr(j.lng, sizeof(j.lng), lng);

    _gsm.requestAbort();
    if (xQueueSend(_alertQ, &j, 0) != pdTRUE) {
        _emergencyBusy = false;
        return false;
    }
    _emergencies++;
    return true;
}

bool Workers::enqueueAttendance(const char* busId, const char* uid, const char* type) {
    NetJob j = {};
    j.type = NetJob::ATTENDANCE;
    copyStr(j.busId, sizeof(j.busId), busId);
    copyStr(j.s1, sizeof(j.s1), uid);
    copyStr(j.s2, sizeof(j.s2), type);
    return pushNetJob(j);
}

bool Workers::enqueueGps(const char* busId, double lat, double lng, double speedKmh, bool moving) {
    NetJob j = {};
    j.type = NetJob::GPS;
    copyStr(j.busId, sizeof(j.busId), busId);
    j.lat = lat; j.lng = lng; j.speed = speedKmh; j.moving = moving;
    return pushNetJob(j);
}

bool Workers::enqueuePhoto(const char* requestId, String* base64) {
    if (!base64) return false;
    NetJob j = {};
    j.type = NetJob::PHOTO;
    copyStr(j.path, sizeof(j.path), requestId);
    j.str = base64;
    return pushNetJob(j);
}

bool Workers::enqueueVoiceUpload(int16_t* pcm, size_t bytes, uint32_t sampleRate, const char* busId) {
    if (!pcm || bytes == 0 || _voiceBusy) return false;
    NetJob j = {};
    j.type = NetJob::VOICE;
    copyStr(j.busId, sizeof(j.busId), busId);
    j.data = (uint8_t*)pcm;
    j.len = bytes;
    j.rate = sampleRate;
    _voiceBusy = true;
    if (!pushNetJob(j)) { _voiceBusy = false; return false; }
    return true;
}

bool Workers::enqueuePlayFetch(const char* broadcastId, const char* storagePath) {
    if (!safeAudioPath(storagePath)) return false;
    if (_audio.isBusy()) return false;
    NetJob j = {};
    j.type = NetJob::PLAY_FETCH;
    copyStr(j.s1, sizeof(j.s1), broadcastId ? broadcastId : "");
    copyStr(j.path, sizeof(j.path), storagePath);
    if (!pushNetJob(j)) return false;
    _playBusy = true;
    return true;
}

bool Workers::enqueueDeleteAudio(const char* broadcastId, const char* busId, bool all) {
    NetJob j = {};
    j.type = all ? NetJob::DELETE_ALL_AUDIO : NetJob::DELETE_AUDIO;
    copyStr(j.s1, sizeof(j.s1), broadcastId ? broadcastId : "");
    copyStr(j.busId, sizeof(j.busId), busId ? busId : "");
    return pushNetJob(j);
}

// ---------------------------------------------------------------------------------------------
// MQTT callbacks (NetTask)
// ---------------------------------------------------------------------------------------------

void Workers::registerCallbacks() {
    _net.setMessageCallback([this](String payload) {
        char msg[96];
        if (!jsonFindString(payload.c_str(), "message", msg, sizeof(msg))) {
            Serial.println("[MQTT] /request without a \"message\" field: ignored");
            return;
        }
        pushEvent(UE_SERVER_MESSAGE, msg);
    });

    _net.setCameraCallback([this](String payload) {
        char id[48];
        if (!jsonFindString(payload.c_str(), "requestId", id, sizeof(id)) || !id[0]) {
            Serial.println("[MQTT] /camera without a requestId: ignored");
            return;
        }
        char action[16];
        if (jsonFindString(payload.c_str(), "action", action, sizeof(action)) && strcmp(action, "CAPTURE") != 0) {
            Serial.printf("[MQTT] /camera action '%s' ignored\n", action);
            return;
        }
        pushEvent(UE_CAMERA_REQUEST, id);
    });

    _net.setAudioCallback([this](String payload) {
        char action[20];
        if (!jsonFindString(payload.c_str(), "action", action, sizeof(action))) {
            pushEvent(UE_RECORD_REQUEST, "");
            return;
        }
        if (strcmp(action, "RECORD") == 0) {
            pushEvent(UE_RECORD_REQUEST, "");
        } else if (strcmp(action, "PLAY_AUDIO") == 0) {
            char url[112];
            char id[48];
            char durStr[8] = "0";
            char timeLabel[12] = "";

            if (!jsonFindString(payload.c_str(), "url", url, sizeof(url)) || !safeAudioPath(url)) {
                Serial.println("[MQTT] PLAY_AUDIO with a missing/unsafe url: ignored");
                return;
            }
            if (!jsonFindString(payload.c_str(), "id", id, sizeof(id)) || !safeId(id)) {
                copyStr(id, sizeof(id), url);
            }
            jsonFindString(payload.c_str(), "durationSec", durStr, sizeof(durStr));
            jsonFindString(payload.c_str(), "timeLabel", timeLabel, sizeof(timeLabel));

            char meta[24];
            snprintf(meta, sizeof(meta), "%s|%s", durStr, timeLabel);
            pushEvent(UE_VOICE_RECEIVED, id, url, meta);
        } else if (strcmp(action, "DELETE_AUDIO") == 0) {
            char id[48];
            if (jsonFindString(payload.c_str(), "id", id, sizeof(id)) && safeId(id)) {
                pushEvent(UE_VOICE_DELETED, id, "");
            }
        } else if (strcmp(action, "CLEAR_ALL") == 0) {
            pushEvent(UE_VOICE_DELETED, "ALL", "");
        } else {
            Serial.printf("[MQTT] /audio action '%s' ignored\n", action);
        }
    });

    _net.setAdminCallCallback([this](String payload) {
        char action[24], number[24];
        if (!jsonFindString(payload.c_str(), "action", action, sizeof(action)) || strcmp(action, "WAKE_AND_CALL") != 0) {
            Serial.println("[MQTT] /commands: unknown action ignored");
            return;
        }
        if (!jsonFindString(payload.c_str(), "phoneNumber", number, sizeof(number)) || !number[0]) {
            Serial.println("[MQTT] WAKE_AND_CALL without phoneNumber: ignored");
            return;
        }
        if (!_alertQ || !_alertTask) { pushEvent(UE_ADMIN_CALL, "CALL FAILED", "Alert task off"); return; }
        AlertJob j = {};
        j.type = AlertJob::ADMIN_CALL;
        copyStr(j.number, sizeof(j.number), number);
        if (xQueueSend(_alertQ, &j, 0) == pdTRUE) pushEvent(UE_ADMIN_CALL, "ADMIN CALLING...", "");
        else                                      pushEvent(UE_ADMIN_CALL, "CALL FAILED", "Busy");
    });

    _net.setContactsUpdateCallback([this](String payload) {
        // contacts numbers array
        char items[5][24];
        int n = jsonFindStringArray(payload.c_str(), "numbers", &items[0][0], sizeof(items[0]), 5);
        String nums[5];
        for (int i = 0; i < n; i++) nums[i] = String(items[i]);
        _gsm.updateContacts(nums, n);

        // notification flags
        bool sms = jsonFindBool(payload.c_str(), "notifyBySms", true);
        bool call = jsonFindBool(payload.c_str(), "notifyByCall", true);
        _gsm.setNotifyMode(sms, call);

        // emergency SMS template
        char tmpl[81];
        if (jsonFindString(payload.c_str(), "emergencySmsText", tmpl, sizeof(tmpl))) {
            _gsm.setSmsTemplate(tmpl);
        } else {
            _gsm.setSmsTemplate("");
        }

        // SIM number
        char sim[16];
        if (jsonFindString(payload.c_str(), "simNumber", sim, sizeof(sim))) {
            _gsm.setSimNumber(sim);
        } else {
            _gsm.setSimNumber("");
        }
    });
}

// ---------------------------------------------------------------------------------------------
// NetTask
// ---------------------------------------------------------------------------------------------

void Workers::netEntry(void* arg)   { static_cast<Workers*>(arg)->netLoop(); }
void Workers::alertEntry(void* arg) { static_cast<Workers*>(arg)->alertLoop(); }

void Workers::netLoop() {
    NetJob j;
    uint32_t lastTripSync = 0;
    for (;;) {
        _net.loopMQTT();

        if (xQueueReceive(_netQ, &j, pdMS_TO_TICKS(20)) == pdTRUE) {
            switch (j.type) {
                case NetJob::GPS:              handleGps(j); break;
                case NetJob::ATTENDANCE:       handleAttendance(j); break;
                case NetJob::PHOTO:            handlePhoto(j); break;
                case NetJob::VOICE:            handleVoice(j); break;
                case NetJob::PLAY_FETCH:       handlePlayFetch(j); break;
                case NetJob::DELETE_AUDIO:
                case NetJob::DELETE_ALL_AUDIO: handleDeleteAudio(j); break;
            }
        }

        uint32_t now = millis();
        if (_tripSyncPending || (now - lastTripSync) > TRIP_SYNC_PERIOD) {
            _tripSyncPending = false;
            lastTripSync = now;
            handleTripSync();
        }

        retryPending(now);
        recoverStoredRecording(now);
    }
}

void Workers::handleTripSync() {
    if (!_net.isConnected()) return;
    String tripId;
    int code = 0;
    bool active = _net.fetchActiveTrip(_net.getBusId(), tripId, &code);
    if (code != 200) return;

    if (active != _lastTripActive) {
        _lastTripActive = active;
        pushEvent(UE_TRIP_STATE, active ? "1" : "0", tripId.c_str());
    }
}

void Workers::handleGps(const NetJob& j) {
    int code = 0;
    bool ok = _net.postGPS(String(j.busId), j.lat, j.lng, j.speed, j.moving ? "Moving" : "Stopped", &code);
    if (ok) _gpsOk++; else _gpsFail++;
}

void Workers::handleAttendance(const NetJob& j) {
    int code = 0;
    String name = _net.postAttendance(String(j.s1), String(j.s2), String(j.busId), &code);
    if (code == 201) {
        _attOk++;
        if (name != "") pushEvent(UE_STUDENT, name.c_str());
        return;
    }
    if (code >= 400 && code < 500) {
        _attDropped++;
        Serial.printf("[ATT] backend refused the scan (HTTP %d): not retried\n", code);
        return;
    }
    if (_pendingCount == MAX_PENDING_ATT) {
        memmove(&_pending[0], &_pending[1], sizeof(PendingAtt) * (MAX_PENDING_ATT - 1));
        _pendingCount--;
        _attDropped++;
    }
    PendingAtt& p = _pending[_pendingCount++];
    copyStr(p.busId, sizeof(p.busId), j.busId);
    copyStr(p.uid, sizeof(p.uid), j.s1);
    copyStr(p.type, sizeof(p.type), j.s2);
    p.queuedMs = millis();
    Serial.printf("[ATT] not delivered (code %d): queued for retry (%d waiting)\n", code, _pendingCount);
}

void Workers::retryPending(uint32_t now) {
    if (_pendingCount == 0 || (int32_t)(now - _nextPendingMs) < 0 || !_net.isConnected()) return;
    _nextPendingMs = now + PENDING_ATT_RETRY;

    PendingAtt p = _pending[0];
    if (now - p.queuedMs > PENDING_ATT_MAXAGE) {
        memmove(&_pending[0], &_pending[1], sizeof(PendingAtt) * (_pendingCount - 1));
        _pendingCount--;
        _attDropped++;
        return;
    }
    int code = 0;
    String name = _net.postAttendance(String(p.uid), String(p.type), String(p.busId), &code);
    _attRetried++;
    if (code == 201 || (code >= 400 && code < 500)) {
        memmove(&_pending[0], &_pending[1], sizeof(PendingAtt) * (_pendingCount - 1));
        _pendingCount--;
        if (code == 201) { _attOk++; if (name != "") pushEvent(UE_STUDENT, name.c_str()); }
        else _attDropped++;
    }
}

void Workers::handlePhoto(NetJob& j) {
    bool ok = false;
    if (j.str) {
        for (int attempt = 1; attempt <= 2 && !ok; attempt++) {
            int code = 0;
            ok = _net.uploadPhoto(String(j.path), *j.str, &code);
            if (!ok) {
                Serial.printf("[PHOTO] upload attempt %d failed (HTTP %d)\n", attempt, code);
                if (attempt < 2) vTaskDelay(pdMS_TO_TICKS(3000));
            }
        }
        delete j.str;
        j.str = nullptr;
    }
    if (ok) _photoOk++; else _photoFail++;
}

bool Workers::uploadWithRetry(const uint8_t* data, size_t len, uint32_t rate, const char* busId, int attempts, int* lastCode) {
    for (int a = 1; a <= attempts; a++) {
        int code = 0;
        bool ok = _net.uploadVoicePcm(String(busId), data, len, rate, &code);
        if (lastCode) *lastCode = code;
        if (ok) return true;
        Serial.printf("[VOICE] upload attempt %d/%d failed (HTTP %d)\n", a, attempts, code);
        if (a < attempts) vTaskDelay(pdMS_TO_TICKS(3000));
    }
    return false;
}

void Workers::handleVoice(NetJob& j) {
    char path[40] = {0};
    bool saved = _sd.isConnected() && _sd.saveRecording(j.data, j.len, path, sizeof(path));

    int code = 0;
    bool ok = uploadWithRetry(j.data, j.len, j.rate, j.busId, saved ? 1 : 2, &code);

    if (ok) {
        if (saved) _sd.removeFile(path);
        _voiceOk++;
        pushEvent(UE_AUDIO_RESULT, "AUDIO SENT!", "");
    } else if (saved) {
        _voiceSaved++;
        pushEvent(UE_AUDIO_RESULT, "UPLOAD FAILED", "Saved on SD, will retry");
    } else {
        _voiceFail++;
        pushEvent(UE_AUDIO_RESULT, "UPLOAD FAILED", _sd.isConnected() ? "SD save failed" : "No SD card, lost");
    }
    free(j.data);
    j.data = nullptr;
    _voiceBusy = false;
}

void Workers::recoverStoredRecording(uint32_t now) {
    if (!_sd.isConnected() || _voiceBusy || !_net.isConnected()) return;
    if ((int32_t)(now - _nextRecoveryMs) < 0) return;

    char path[40];
    if (!_sd.nextRecording(path, sizeof(path))) {
        _recoveryBackoffMs = RECOVERY_FIRST_MS;
        _nextRecoveryMs = now + RECOVERY_FIRST_MS;
        return;
    }
    size_t len = 0;
    uint8_t* buf = _sd.loadFile(path, len);
    if (!buf) { _nextRecoveryMs = now + _recoveryBackoffMs; return; }

    _voiceBusy = true;
    int code = 0;
    bool ok = uploadWithRetry(buf, len, 16000, _net.getBusId().c_str(), 1, &code);
    free(buf);
    _voiceBusy = false;

    if (ok) {
        _sd.removeFile(path);
        Serial.printf("[VOICE] recovered and uploaded %s\n", path);
        _recoveryBackoffMs = RECOVERY_FIRST_MS;
        _nextRecoveryMs = now + 5000;
    } else {
        _recoveryBackoffMs = min(_recoveryBackoffMs * 2, RECOVERY_MAX_MS);
        _nextRecoveryMs = now + _recoveryBackoffMs;
        Serial.printf("[VOICE] recovery of %s failed (HTTP %d); next try in %lu s\n", path, code, (unsigned long)(_recoveryBackoffMs / 1000));
    }
}

void Workers::handlePlayFetch(const NetJob& j) {
    int code = 0;
    size_t bytes = 0;
    uint8_t* pcm = _net.fetchPcm(j.path, MAX_PCM_BYTES, bytes, &code);
    if (!pcm) {
        char b[40];
        snprintf(b, sizeof(b), "Download failed (%d)", code);
        pushEvent(UE_PLAY_RESULT, "VOICE MESSAGE", b);
        _playBusy = false;
        return;
    }
    if (_audio.playPcm((int16_t*)pcm, bytes / 2, 16000, 255)) {
        pushEvent(UE_PLAY_RESULT, "PLAYING", j.s1);
    } else {
        free(pcm);
        pushEvent(UE_PLAY_RESULT, "SPEAKER BUSY", "");
    }
    _playBusy = false;
}

void Workers::handleDeleteAudio(const NetJob& j) {
    int code = 0;
    if (j.type == NetJob::DELETE_ALL_AUDIO) {
        bool ok = _net.deleteAllAudioBroadcasts(String(j.busId), &code);
        if (ok) pushEvent(UE_VOICE_DELETED, "ALL", "");
        else    pushEvent(UE_AUDIO_RESULT, "DELETE FAILED", "Retry online");
    } else {
        bool ok = _net.deleteAudioBroadcast(String(j.s1), &code);
        if (ok) pushEvent(UE_VOICE_DELETED, j.s1, "");
        else    pushEvent(UE_AUDIO_RESULT, "DELETE FAILED", "Retry online");
    }
}

// ---------------------------------------------------------------------------------------------
// AlertTask
// ---------------------------------------------------------------------------------------------

void Workers::alertLoop() {
    AlertJob j;
    for (;;) {
        if (xQueueReceive(_alertQ, &j, portMAX_DELAY) == pdTRUE) {
            if (j.type == AlertJob::EMERGENCY) runEmergency(j);
            else                               runAdminCall(j);
        }
    }
}

void Workers::runAdminCall(const AlertJob& j) {
    if (_emergencyBusy) {
        pushEvent(UE_ADMIN_CALL, "CALL SKIPPED", "Emergency active");
        return;
    }
    bool ok = _gsm.makeAdminCall(String(j.number));
    pushEvent(UE_ADMIN_CALL, ok ? "CALL PLACED" : "CALL FAILED", "");
}

void Workers::runEmergency(const AlertJob& j) {
    Diag::crumb("alert: start");
    double lat = String(j.lat).toDouble();
    double lng = String(j.lng).toDouble();
    String bus = String(j.busId);

    String eventId = "";
    bool backendRecorded = false;
    if (_net.isConnected()) {
        Diag::crumb("alert: backend");
        int code = 0;
        eventId = _net.postEmergency(bus, lat, lng, &code);
        backendRecorded = (code == 201);
    }

    Diag::crumb("alert: gsm");
    Sim800Manager::EmergencyReport rep = _gsm.triggerEmergency(bus, String(j.lat), String(j.lng));
    _emergencyBusy = false;

    const char* status;
    char l1[40], l2[40];
    if (rep.noContacts)                      { status = "no_contacts";  snprintf(l1, sizeof(l1), "NO CONTACTS SET");  snprintf(l2, sizeof(l2), "Set them in the app"); }
    else if (!rep.modemAlive)                { status = "modem_error";  snprintf(l1, sizeof(l1), "ALERT FAILED");    snprintf(l2, sizeof(l2), "GSM not answering"); }
    else if (!rep.networkOk)                 { status = "no_network";   snprintf(l1, sizeof(l1), "ALERT FAILED");    snprintf(l2, sizeof(l2), "No SIM / network"); }
    else if (rep.smsSent == rep.smsTotal && rep.call != Sim800Manager::CALL_FAILED)
                                             { status = "delivered";    snprintf(l1, sizeof(l1), "ALERT SENT");      snprintf(l2, sizeof(l2), "SMS %u/%u CALL OK", rep.smsSent, rep.smsTotal); }
    else if (rep.smsSent > 0 || rep.call != Sim800Manager::CALL_FAILED)
                                             { status = "partial";      snprintf(l1, sizeof(l1), "PARTIAL ALERT");   snprintf(l2, sizeof(l2), "SMS %u/%u CALL %s", rep.smsSent, rep.smsTotal, rep.call != Sim800Manager::CALL_FAILED ? "OK" : "NO"); }
    else                                     { status = "failed";       snprintf(l1, sizeof(l1), "ALERT FAILED");    snprintf(l2, sizeof(l2), "SMS 0/%u CALL NO", rep.smsTotal); }
    Serial.printf("[EMERGENCY] outcome: %s (SMS %u/%u, call=%d, tried=%u)\n", status, rep.smsSent, rep.smsTotal, (int)rep.call, (unsigned)rep.callTried);
    pushEvent(UE_ALERT_RESULT, l1, l2);

    for (int attempt = 0; !backendRecorded && attempt < 6; attempt++) {
        if (uxQueueMessagesWaiting(_alertQ) > 0) break;
        vTaskDelay(pdMS_TO_TICKS(10000));
        if (!_net.isConnected()) continue;
        int code = 0;
        eventId = _net.postEmergency(bus, lat, lng, &code);
        backendRecorded = (code == 201);
    }
    if (!backendRecorded) Serial.println("[EMERGENCY] backend alert NOT recorded (offline)");

    if (eventId != "") {
        _net.postAlertStatus(eventId, status);
    }
    Diag::crumb("alert: done");
}

String Workers::diagLine() {
    char b[384];
    snprintf(b, sizeof(b),
             "gps ok/fail=%lu/%lu att ok/drop/retry=%lu/%lu/%lu pend=%d photo ok/fail=%lu/%lu voice ok/saved/fail=%lu/%lu/%lu emerg=%lu rej=%lu uiDrop=%lu jobDrop=%lu stack net/alert=%u/%u",
             (unsigned long)_gpsOk, (unsigned long)_gpsFail, (unsigned long)_attOk, (unsigned long)_attDropped,
             (unsigned long)_attRetried, _pendingCount, (unsigned long)_photoOk, (unsigned long)_photoFail,
             (unsigned long)_voiceOk, (unsigned long)_voiceSaved, (unsigned long)_voiceFail,
             (unsigned long)_emergencies, (unsigned long)_emergencyRejected, (unsigned long)_uiDropped,
             (unsigned long)_jobsDropped,
             _netTask ? (unsigned)uxTaskGetStackHighWaterMark(_netTask) : 0u,
             _alertTask ? (unsigned)uxTaskGetStackHighWaterMark(_alertTask) : 0u);
    return String(b);
}
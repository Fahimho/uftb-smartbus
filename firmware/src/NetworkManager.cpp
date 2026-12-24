#include "NetworkManager.h"
#include "JsonLite.h"

static const uint32_t HTTP_CONNECT_TIMEOUT_MS = 4000;
static const uint32_t HTTP_TIMEOUT_MS         = 5000;
static const uint32_t HTTP_BIG_TIMEOUT_MS     = 20000;   // photo / voice uploads

static void configureHttp(HTTPClient& http, uint32_t totalTimeoutMs) {
    http.setConnectTimeout(HTTP_CONNECT_TIMEOUT_MS);
    http.setTimeout(totalTimeoutMs);
    http.setReuse(false);
}

NetworkManager::NetworkManager(const char* ssid, const char* password, const char* backendUrl, const char* mqttServer)
    : mqttClient(espClient) {
    this->ssid = ssid;
    this->password = password;
    this->backendUrl = backendUrl;
    this->mqttServer = mqttServer;
    this->_busId = "UNASSIGNED";
    _callbackInstalled = false;
    _lastWifiRetryMs = 0;
    _lastMqttAttemptMs = 0;
}

void NetworkManager::setBusId(String busId) {
    this->_busId = busId;
}

String NetworkManager::url(const char* path) const {
    return String(backendUrl) + path;
}

void NetworkManager::begin() {
    WiFi.setAutoReconnect(true);       // the stack re-associates by itself after a drop
    installMqttCallback();
    if (WiFi.status() == WL_CONNECTED) {
        Serial.print("[WiFi] Already Connected! IP: ");
        Serial.println(WiFi.localIP());
    } else {
        Serial.println("[WiFi] Not connected. WiFiManager should handle this.");
    }
}

bool NetworkManager::isConnected() { return WiFi.status() == WL_CONNECTED; }
String NetworkManager::getStatus() { return isConnected() ? "Online" : "Offline"; }

// ---------------------------------------------------------------------------------------------
// MQTT
// ---------------------------------------------------------------------------------------------

void NetworkManager::connectMQTT() {
    espClient.setInsecure();
    mqttClient.setServer(mqttServer, 8883);
    mqttClient.setBufferSize(512);          // PubSubClient default (256) silently drops bigger messages
    mqttClient.setSocketTimeout(5);         // seconds: a dead broker cannot block for long
    mqttClient.setKeepAlive(30);

    String clientId = "BusESP32-";
    clientId += String(random(0xffff), HEX);

    Serial.println("[MQTT] Attempting connection as " + _busId + "...");

    if (mqttClient.connect(clientId.c_str(), "SMART-BUS", "uftbsmartbus@")) {
        Serial.println("[MQTT] Connected to EMQX Cloud!");

        mqttClient.subscribe(("smartbus/" + _busId + "/request").c_str());
        mqttClient.subscribe(("smartbus/" + _busId + "/camera").c_str());
        mqttClient.subscribe(("smartbus/" + _busId + "/audio").c_str());
        mqttClient.subscribe(("smartbus/" + _busId + "/commands").c_str());
        mqttClient.subscribe(("smartbus/" + _busId + "/contacts").c_str());

        Serial.println("[MQTT] Subscribed to topics for " + _busId);
    } else {
        Serial.print("[MQTT] Failed, rc=");
        Serial.println(mqttClient.state());
    }
}

void NetworkManager::loopMQTT() {
    if (!isConnected()) {
        // Offline: nothing blocking is attempted. Nudge the Wi-Fi stack every 15 s.
        uint32_t now = millis();
        if (now - _lastWifiRetryMs > 15000) {
            _lastWifiRetryMs = now;
            WiFi.reconnect();
        }
        return;
    }
    if (!mqttClient.connected()) {
        uint32_t now = millis();
        if (_lastMqttAttemptMs == 0 || now - _lastMqttAttemptMs > 5000) {
            _lastMqttAttemptMs = now;
            connectMQTT();
        }
    } else {
        mqttClient.loop();
    }
}

void NetworkManager::installMqttCallback() {
    if (_callbackInstalled) return;
    _callbackInstalled = true;
    mqttClient.setCallback([this](char* topic, byte* payload, unsigned int length) {
        String message;
        message.reserve(length + 1);
        for (unsigned int i = 0; i < length; i++) message += (char)payload[i];
        String t = String(topic);
        String prefix = "smartbus/" + _busId + "/";

        if (t == prefix + "request" && onMessage) {
            onMessage(message);
        } else if (t == prefix + "camera" && onCamera) {
            onCamera(message);
        } else if (t == prefix + "audio" && onAudio) {
            onAudio(message);
        } else if (t == prefix + "commands" && onAdminCall) {
            onAdminCall(message);
        } else if (t == prefix + "contacts" && onContactsUpdate) {
            onContactsUpdate(message);
        }
    });
}

void NetworkManager::setMessageCallback(std::function<void(String)> callback) {
    onMessage = callback;
    installMqttCallback();
}

void NetworkManager::setCameraCallback(std::function<void(String)> callback) {
    onCamera = callback;
}

void NetworkManager::setAudioCallback(std::function<void(String)> callback) {
    onAudio = callback;
}

void NetworkManager::setAdminCallCallback(std::function<void(String)> callback) {
    onAdminCall = callback;
}

void NetworkManager::setContactsUpdateCallback(std::function<void(String)> callback) {
    onContactsUpdate = callback;
}

// ---------------------------------------------------------------------------------------------
// HTTP
// ---------------------------------------------------------------------------------------------

AttendanceResult NetworkManager::postAttendance(String uid, String type, String busId) {
    AttendanceResult r;
    r.code = -100;
    if (!isConnected()) return r;

    HTTPClient http;
    http.begin(url("/api/trips/attendance"));
    configureHttp(http, HTTP_TIMEOUT_MS);
    http.addHeader("Content-Type", "application/json");
    String payload = "{\"uid\":\"" + jsonEscape(uid) + "\",\"type\":\"" + jsonEscape(type) +
                     "\",\"busId\":\"" + jsonEscape(busId) + "\"}";

    int httpResponseCode = http.POST(payload);
    r.code = httpResponseCode;

    String body = "";
    if (httpResponseCode > 0) body = http.getString();

    if (httpResponseCode == 201) {
        // {"message":"Attendance recorded","eventId":"...","studentName":"Fahim",
        //  "type":"BOARDING"|"EXIT","alreadyScanned":false}
        r.name = jsonGetString(body, "studentName");
        r.type = jsonGetString(body, "type");
        r.alreadyScanned = (body.indexOf("\"alreadyScanned\":true") >= 0);
    } else if (httpResponseCode == 200) {
        // cooldown reject: {"message":"Already scanned","studentName":"...","type":"","alreadyScanned":true}
        r.name = jsonGetString(body, "studentName");
        r.alreadyScanned = (body.indexOf("\"alreadyScanned\":true") >= 0);
    } else if (httpResponseCode == 400) {
        // no active trip (backend returns { "error": "No active trip. Ignoring scan." })
        if (body.indexOf("No active trip") >= 0) {
            r.noTrip = true;
        } else {
            Serial.printf("[HTTP] attendance -> 400 body='%s'\n", body.c_str());
        }
    } else {
        Serial.printf("[HTTP] attendance -> %d\n", httpResponseCode);
    }

    http.end();
    return r;
}

bool NetworkManager::postGPS(String busId, double lat, double lng, double speed, String status, int* codeOut) {
    if (codeOut) *codeOut = -100;
    if (!isConnected()) return false;
    HTTPClient http;
    http.begin(url("/api/trips/gps"));
    configureHttp(http, HTTP_TIMEOUT_MS);
    http.addHeader("Content-Type", "application/json");

    String ipStr = WiFi.localIP().toString();
    String payload = "{\"busId\":\"" + jsonEscape(busId) + "\",\"lat\":" + String(lat, 6) + ",\"lng\":" + String(lng, 6) +
                     ",\"speed\":" + String(speed, 1) + ",\"status\":\"" + jsonEscape(status) + "\",\"ip\":\"" + ipStr + "\"}";

    int httpResponseCode = http.POST(payload);
    if (codeOut) *codeOut = httpResponseCode;
    http.end();
    return (httpResponseCode == 200);
}

String NetworkManager::postEmergency(String busId, double lat, double lng, int* codeOut) {
    if (codeOut) *codeOut = -100;
    if (!isConnected()) return "";
    HTTPClient http;
    http.begin(url("/api/emergency/alert"));
    configureHttp(http, HTTP_TIMEOUT_MS);
    http.addHeader("Content-Type", "application/json");

    String payload = "{\"busId\":\"" + jsonEscape(busId) + "\",\"lat\":" + String(lat, 6) + ",\"lng\":" + String(lng, 6) + "}";
    int httpResponseCode = http.POST(payload);
    if (codeOut) *codeOut = httpResponseCode;

    String eventId = "";
    if (httpResponseCode == 201) {
        eventId = jsonGetString(http.getString(), "eventId");
        if (eventId != "") Serial.println("[HTTP] Extracted eventId: " + eventId);
    } else {
        Serial.printf("[HTTP] emergency alert -> %d\n", httpResponseCode);
    }

    http.end();
    return eventId;
}

bool NetworkManager::postAlertStatus(String eventId, String status, int* codeOut) {
    if (codeOut) *codeOut = -100;
    if (!isConnected() || eventId == "") return false;

    HTTPClient http;
    http.begin(url("/api/emergency/alert-status"));
    configureHttp(http, HTTP_TIMEOUT_MS);
    http.addHeader("Content-Type", "application/json");

    String payload = "{\"eventId\":\"" + jsonEscape(eventId) + "\",\"status\":\"" + jsonEscape(status) + "\"}";
    int httpResponseCode = http.POST(payload);
    if (codeOut) *codeOut = httpResponseCode;
    http.end();

    Serial.printf("[WEBHOOK] Status '%s' sent for event %s. Code: %d\n", status.c_str(), eventId.c_str(), httpResponseCode);
    return (httpResponseCode == 200);
}

bool NetworkManager::uploadPhoto(const String& requestId, const String& base64Image, int* codeOut) {
    if (codeOut) *codeOut = -100;
    if (!isConnected()) return false;
    HTTPClient http;
    http.begin(url("/api/trips/photo/upload"));
    configureHttp(http, HTTP_BIG_TIMEOUT_MS);
    http.addHeader("Content-Type", "application/json");

    String payload;
    payload.reserve(base64Image.length() + requestId.length() + 48);   // one allocation, no regrowth
    payload += "{\"requestId\":\"";
    payload += jsonEscape(requestId);
    payload += "\",\"imageBase64\":\"";
    payload += base64Image;
    payload += "\"}";

    int httpResponseCode = http.POST(payload);
    if (codeOut) *codeOut = httpResponseCode;
    http.end();
    return (httpResponseCode == 200);
}

bool NetworkManager::uploadVoicePcm(const String& busId, const uint8_t* data, size_t length, uint32_t sampleRate, int* codeOut) {
    if (codeOut) *codeOut = -100;
    if (!isConnected()) return false;
    HTTPClient http;
    String u = url("/api/trips/voice/upload") + "?busId=" + busId + "&sampleRate=" + String(sampleRate);
    http.begin(u);
    configureHttp(http, HTTP_BIG_TIMEOUT_MS);
    http.addHeader("Content-Type", "application/octet-stream");
    int code = http.POST((uint8_t*)data, length);
    if (codeOut) *codeOut = code;
    http.end();
    return (code >= 200 && code < 300);
}

static String urlEncode(const char* s) {
    static const char* hex = "0123456789ABCDEF";
    String out;
    for (; *s; s++) {
        unsigned char c = (unsigned char)*s;
        if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') out += (char)c;
        else { out += '%'; out += hex[c >> 4]; out += hex[c & 15]; }
    }
    return out;
}

uint8_t* NetworkManager::fetchPcm(const char* storagePath, size_t capBytes, size_t& bytesOut, int* codeOut) {
    bytesOut = 0;
    if (codeOut) *codeOut = -100;
    if (!isConnected() || !storagePath || !*storagePath) return nullptr;

    HTTPClient http;
    http.begin(url("/api/trips/audio/pcm") + "?path=" + urlEncode(storagePath));
    configureHttp(http, 15000);                 // ffmpeg conversion happens on the server
    int code = http.GET();
    if (codeOut) *codeOut = code;
    if (code != 200) {
        Serial.printf("[HTTP] audio pcm -> %d\n", code);
        http.end();
        return nullptr;
    }

    int len = http.getSize();                   // the backend sends a Content-Length
    if (len <= 0) {
        Serial.println("[HTTP] audio pcm: response has no Content-Length");
        http.end();
        return nullptr;
    }
    size_t want = ((size_t)len < capBytes ? (size_t)len : capBytes) & ~(size_t)1;   // whole samples
    uint8_t* buf = (uint8_t*)ps_malloc(want);
    if (!buf) {
        Serial.println("[HTTP] audio pcm: PSRAM allocation failed");
        http.end();
        return nullptr;
    }

    WiFiClient* stream = http.getStreamPtr();
    size_t got = 0;
    uint32_t lastData = millis();
    uint32_t deadline = millis() + 30000;
    while (got < want && millis() < deadline && (uint32_t)(millis() - lastData) < 8000) {
        size_t avail = stream->available();
        if (avail) {
            size_t n = stream->readBytes(buf + got, min(avail, want - got));
            got += n;
            lastData = millis();
        } else if (!stream->connected()) {
            break;
        } else {
            vTaskDelay(pdMS_TO_TICKS(5));
        }
    }
    http.end();

    got &= ~(size_t)1;
    if (got == 0) { free(buf); return nullptr; }
    bytesOut = got;
    return buf;
}

bool NetworkManager::deleteAudioBroadcast(const String& id, int* codeOut) {
    if (codeOut) *codeOut = -100;
    if (!isConnected() || id == "") return false;
    HTTPClient http;
    http.begin(url("/api/trips/audio/") + id);
    configureHttp(http, HTTP_TIMEOUT_MS);
    int code = http.sendRequest("DELETE");
    if (codeOut) *codeOut = code;
    http.end();
    Serial.printf("[HTTP] delete broadcast %s -> %d\n", id.c_str(), code);
    return (code >= 200 && code < 300);
}

bool NetworkManager::deleteAllAudioBroadcasts(const String& busId, int* codeOut) {
    if (codeOut) *codeOut = -100;
    if (!isConnected() || busId == "") return false;
    HTTPClient http;
    http.begin(url("/api/trips/audio/bus/") + busId);
    configureHttp(http, HTTP_TIMEOUT_MS);
    int code = http.sendRequest("DELETE");
    if (codeOut) *codeOut = code;
    http.end();
    Serial.printf("[HTTP] delete all broadcasts for %s -> %d\n", busId.c_str(), code);
    return (code >= 200 && code < 300);
}

bool NetworkManager::fetchActiveTrip(const String& busId, String& tripIdOut, int* codeOut) {
    if (codeOut) *codeOut = -100;
    tripIdOut = "";
    if (!isConnected() || busId == "") return false;

    HTTPClient http;
    http.begin(url("/api/trips/active/") + busId);
    configureHttp(http, HTTP_TIMEOUT_MS);
    int code = http.GET();
    if (codeOut) *codeOut = code;
    if (code != 200) {
        http.end();
        return false;
    }

    String body = http.getString();
    http.end();

    bool active = false;
    if (body.indexOf("\"active\":true") >= 0) active = true;
    if (active) {
        int s = body.indexOf("\"tripId\":\"");
        if (s >= 0) {
            s += 10;
            int e = body.indexOf("\"", s);
            if (e > s) tripIdOut = body.substring(s, e);
        }
    }
    return active;
}
#include "Sim800Manager.h"
#include "ModemParse.h"

static const char* resultName(int r) {
    switch (r) {
        case 0: return "TIMEOUT";
        case 1: return "OK";
        case 2: return "ERROR";
        case 3: return "+CME ERROR";
        case 4: return "+CMS ERROR";
        case 5: return "PROMPT";
        case 6: return "NO CARRIER/BUSY";
    }
    return "?";
}

Sim800Manager::Sim800Manager(int rxPin, int txPin, ResourceManager* rm) {
    _rxPin = rxPin;
    _txPin = txPin;
    _serial = &Serial2;
    _rm = rm;
    _numberCount = 0;
    _mux = portMUX_INITIALIZER_UNLOCKED;
    memset(_numbers, 0, sizeof(_numbers));
    _notifyBySms = true;
    _notifyByCall = true;
    _smsTemplate[0] = 0;
    _simNumber[0] = 0;
    _alive = false;
    _sleepEnabled = false;
    _asleep = false;
    _simReady = false;
    _registered = false;
    _csq = -1;
    _atTimeouts = 0;
    _smsOk = _smsFail = _callOk = _callFail = 0;
    _rxLen = 0;
    _rx[0] = 0;
    _abort = false;
}

// ------------------------------------------------------------------------------------------
// Low level AT engine
// ------------------------------------------------------------------------------------------

void Sim800Manager::flushRx() {
    while (_serial->available()) _serial->read();
    _rxLen = 0;
    _rx[0] = 0;
}

Sim800Manager::Result Sim800Manager::collect(uint32_t timeoutMs, const char* expect) {
    uint32_t start = millis();
    while ((uint32_t)(millis() - start) < timeoutMs) {
        bool got = false;
        while (_serial->available()) {
            if (_rxLen >= sizeof(_rx) - 1) {
                size_t keep = sizeof(_rx) / 2;
                memmove(_rx, _rx + (_rxLen - keep), keep);
                _rxLen = keep;
            }
            _rx[_rxLen++] = (char)_serial->read();
            got = true;
        }
        _rx[_rxLen] = 0;

        if (got) {
            if (expect && strstr(_rx, expect)) return R_EXPECT;
            ModemFinal f = modemFinalResult(_rx);
            if (f == MF_CME || f == MF_CMS) {
                vTaskDelay(pdMS_TO_TICKS(40));
                while (_serial->available() && _rxLen < sizeof(_rx) - 1) _rx[_rxLen++] = (char)_serial->read();
                _rx[_rxLen] = 0;
                return f == MF_CMS ? R_CMS : R_CME;
            }
            if (f == MF_OK)        return R_RESULT_OK;
            if (f == MF_ERROR)     return R_ERROR;
            if (f == MF_NOCARRIER) return R_NOCARRIER;
        }
        vTaskDelay(pdMS_TO_TICKS(got ? 1 : 10));
    }
    _atTimeouts++;
    return R_TIMEOUT;
}

Sim800Manager::Result Sim800Manager::exchange(const char* cmd, uint32_t timeoutMs, const char* expect) {
    flushRx();
    _serial->print(cmd);
    _serial->print('\r');
    return collect(timeoutMs, expect);
}

void Sim800Manager::logFailure(const char* what, Result r) {
    char tail[80];
    size_t n = _rxLen;
    size_t from = n > 70 ? n - 70 : 0;
    size_t j = 0;
    for (size_t i = from; i < n && j < sizeof(tail) - 1; i++) {
        char c = _rx[i];
        tail[j++] = (c == '\r' || c == '\n') ? ' ' : c;
    }
    tail[j] = 0;
    Serial.printf("[SIM800] %s FAILED: %s | modem said: '%s'\n", what, resultName(r), tail);
}

bool Sim800Manager::probe(int tries, uint32_t perTryMs) {
    for (int i = 0; i < tries; i++) {
        Result r = exchange("AT", perTryMs);
        Serial.printf("[SIM800] probe %d -> %s (rxLen=%u, rx='%s')\n",
                      i + 1, resultName(r), (unsigned)_rxLen, _rx);
        if (r == R_RESULT_OK) return true;
    }
    return false;
}

// ------------------------------------------------------------------------------------------
// Lifecycle
// ------------------------------------------------------------------------------------------

bool Sim800Manager::begin() {
    _serial->setRxBufferSize(1024);
    _serial->begin(9600, SERIAL_8N1, _rxPin, _txPin);

    if (_rm) _rm->setModemDTR(false);
    vTaskDelay(pdMS_TO_TICKS(300));

    _alive = probe(6, 500);
    if (!_alive) {
        Serial.println("[SIM800] ERROR: no answer to AT. Check: modem power (it needs ~2 A bursts), "
                       "GPIO1/GPIO2 wiring (RX/TX not swapped), common ground, 2.8 V UART levels.");
        return false;
    }

    exchange("ATE0", 1000);
    if (exchange("AT+CMGF=1", 2000) != R_RESULT_OK) logFailure("AT+CMGF=1", R_ERROR);
    exchange("AT+CSCS=\"GSM\"", 2000);

    _simReady = simReady();
    readSignal();
    Serial.printf("[SIM800] up. SIM %s, CSQ=%d\n", _simReady ? "READY" : "NOT READY", _csq);

    // DTR is not wired on this build. Keep modem awake permanently so
    // AT+CPIN? / AT+CREG? work consistently at boot and after wake.
    _sleepEnabled = false;
    _asleep = false;
    Serial.println("[SIM800] modem sleep disabled (DTR not wired): modem stays awake");
    return true;
}

bool Sim800Manager::wakeModem() {
    if (_asleep && _rm) {
        _rm->setModemDTR(false);
        vTaskDelay(pdMS_TO_TICKS(150));
    }
    if (probe(5, 400)) {
        _asleep = false;
        _alive = true;
        return true;
    }
    if (_rm) {
        _rm->setModemDTR(true);
        vTaskDelay(pdMS_TO_TICKS(100));
        _rm->setModemDTR(false);
        vTaskDelay(pdMS_TO_TICKS(200));
    }
    if (probe(5, 400)) {
        _asleep = false;
        _alive = true;
        return true;
    }
    Serial.println("[SIM800] wake FAILED: modem does not answer AT");
    _alive = false;
    if (_sleepEnabled) {
        Serial.println("[SIM800] disabling DTR sleep: check the GPA6 -> DTR wire");
        _sleepEnabled = false;
    }
    return false;
}

bool Sim800Manager::sleepModem() {
    if (!_sleepEnabled || !_rm) return false;
    vTaskDelay(pdMS_TO_TICKS(50));
    bool ok = _rm->setModemDTR(true);
    _asleep = ok;
    return ok;
}

// ------------------------------------------------------------------------------------------
// SIM / network
// ------------------------------------------------------------------------------------------

bool Sim800Manager::simReady() {
    Result r = exchange("AT+CPIN?", 3000);
    bool ready = (r == R_RESULT_OK) && modemSimReady(_rx);
    if (!ready) logFailure("AT+CPIN?", r);
    return ready;
}

void Sim800Manager::readSignal() {
    int v = -1;
    if (exchange("AT+CSQ", 2000) == R_RESULT_OK && modemParseCsq(_rx, v)) _csq = v;
}

bool Sim800Manager::waitForNetwork(uint32_t timeoutMs) {
    _simReady = simReady();
    if (!_simReady) { _registered = false; return false; }

    uint32_t start = millis();
    while ((uint32_t)(millis() - start) < timeoutMs) {
        if (_abort) { Serial.println("[SIM800] operation aborted (emergency has priority)"); return false; }
        int stat = -1;
        if (exchange("AT+CREG?", 2000) == R_RESULT_OK && modemParseCreg(_rx, stat) && modemRegistered(stat)) {
            _registered = true;
            readSignal();
            return true;
        }
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
    _registered = false;
    return false;
}

// ------------------------------------------------------------------------------------------
// SMS
// ------------------------------------------------------------------------------------------

bool Sim800Manager::sendSMS(const char* number, const char* text) {
    if (exchange("AT+CMGF=1", 2000) != R_RESULT_OK) { logFailure("AT+CMGF=1", R_ERROR); return false; }

    char cmd[48];
    snprintf(cmd, sizeof(cmd), "AT+CMGS=\"%s\"", number);
    Result r = exchange(cmd, 5000, ">");
    if (r != R_EXPECT) {
        logFailure("AT+CMGS (no '>' prompt)", r);
        _serial->write((uint8_t)27);
        return false;
    }

    flushRx();
    _serial->print(text);
    _serial->write((uint8_t)26);

    r = collect(60000, nullptr);
    bool sent = (r == R_RESULT_OK) && modemSmsConfirmed(_rx);
    if (!sent) logFailure("SMS submit", r);
    return sent;
}

// ------------------------------------------------------------------------------------------
// Voice call
// ------------------------------------------------------------------------------------------

Sim800Manager::CallResult Sim800Manager::dial(const char* number, uint32_t ringMs) {
    char cmd[40];
    snprintf(cmd, sizeof(cmd), "ATD%s;", number);
    Result r = exchange(cmd, 20000);
    if (r != R_RESULT_OK) {
        logFailure("ATD", r);
        exchange("ATH", 3000);
        return CALL_FAILED;
    }

    CallResult best = CALL_FAILED;
    uint32_t start = millis();
    bool seenCall = false;
    while ((uint32_t)(millis() - start) < ringMs) {
        if (_abort) { Serial.println("[SIM800] call aborted (emergency has priority)"); break; }
        vTaskDelay(pdMS_TO_TICKS(1000));
        if (exchange("AT+CLCC", 2000) != R_RESULT_OK) continue;
        int stat = -1;
        if (!modemParseClcc(_rx, stat)) {
            if (seenCall) break;
            continue;
        }
        seenCall = true;
        if (stat == 0) {
            best = CALL_ANSWERED;
            break;                          // answered -> hang up now (saves credit)
        }
        else if (stat == 3 && best == CALL_FAILED) {
            best = CALL_RINGED;
        }
    }
    exchange("ATH", 3000);                  // hang up
    return best;
}

// ------------------------------------------------------------------------------------------
// Contacts & config
// ------------------------------------------------------------------------------------------

bool Sim800Manager::validNumber(const String& s, char* out, size_t outSize) {
    String t = s;
    t.trim();
    size_t len = t.length();
    if (len < 5 || len > 20 || len + 1 > outSize) return false;
    for (size_t i = 0; i < len; i++) {
        char c = t[i];
        if (!((c >= '0' && c <= '9') || (i == 0 && c == '+'))) return false;
        out[i] = c;
    }
    out[len] = 0;
    return true;
}

void Sim800Manager::updateContacts(String numbers[], int count) {
    char tmp[5][24];
    int n = 0;
    for (int i = 0; i < count && i < 5; i++) {
        if (validNumber(numbers[i], tmp[n], sizeof(tmp[n]))) n++;
        else Serial.printf("[SIM800] contact %d rejected (not a valid phone number)\n", i + 1);
    }
    portENTER_CRITICAL(&_mux);
    memcpy(_numbers, tmp, sizeof(_numbers));
    _numberCount = n;
    portEXIT_CRITICAL(&_mux);
    Serial.printf("[SIM800] Contacts updated: %d number(s) accepted.\n", n);
}

void Sim800Manager::setNotifyMode(bool sms, bool call) {
    _notifyBySms = sms;
    _notifyByCall = call;
    Serial.printf("[SIM800] Notify mode: SMS=%d Call=%d\n", (int)sms, (int)call);
}

void Sim800Manager::setSmsTemplate(const char* tmpl) {
    if (!tmpl) { _smsTemplate[0] = 0; return; }
    strncpy(_smsTemplate, tmpl, sizeof(_smsTemplate) - 1);
    _smsTemplate[sizeof(_smsTemplate) - 1] = 0;
    Serial.printf("[SIM800] SMS template set: '%s'\n", _smsTemplate);
}

void Sim800Manager::setSimNumber(const char* num) {
    if (!num) { _simNumber[0] = 0; return; }
    strncpy(_simNumber, num, sizeof(_simNumber) - 1);
    _simNumber[sizeof(_simNumber) - 1] = 0;
}

// ------------------------------------------------------------------------------------------
// Public workflows
// ------------------------------------------------------------------------------------------

Sim800Manager::EmergencyReport Sim800Manager::triggerEmergency(String busId, String lat, String lon) {
    EmergencyReport rep = {false, false, 0, 0, CALL_FAILED, false, 0};
    _abort = false;

    char nums[5][24];
    int count;
    portENTER_CRITICAL(&_mux);
    memcpy(nums, _numbers, sizeof(nums));
    count = _numberCount;
    portEXIT_CRITICAL(&_mux);

    if (count == 0) {
        Serial.println("[SIM800] ERROR: No emergency numbers configured!");
        rep.noContacts = true;
        return rep;
    }
    rep.smsTotal = (uint8_t)count;

    if (!wakeModem()) { return rep; }
    rep.modemAlive = true;

    if (!waitForNetwork(30000)) {
        Serial.println("[SIM800] ERROR: SIM not ready or not registered on the network.");
        sleepModem();
        return rep;
    }
    rep.networkOk = true;

    // Compose SMS body: <template or "EMERGENCY"> + "\nBus: <id>\nLat: <lat>, Lng: <lon>"
    String safeBus;
    for (size_t i = 0; i < busId.length() && i < 16; i++) {
        char c = busId[i];
        if (isalnum((unsigned char)c) || c == '-' || c == '_') safeBus += c;
    }
    bool noLoc = (lat == "0.0" && lon == "0.0");
    const char* baseText = (_smsTemplate[0] != 0) ? _smsTemplate : "EMERGENCY";
    char text[180];
    if (noLoc) snprintf(text, sizeof(text), "%s\nBus: %s\nLocation: GPS unavailable", baseText, safeBus.c_str());
    else       snprintf(text, sizeof(text), "%s\nBus: %s\nLat: %s, Lng: %s", baseText, safeBus.c_str(), lat.c_str(), lon.c_str());

    // 1) SMS to ALL contacts (if enabled): up to 2 attempts per contact
    if (_notifyBySms) {
        for (int i = 0; i < count; i++) {
            bool ok = false;
            for (int attempt = 1; attempt <= 2 && !ok; attempt++) {
                Serial.printf("[SIM800] SMS to contact %d (attempt %d)\n", i + 1, attempt);
                ok = sendSMS(nums[i], text);
                if (!ok) vTaskDelay(pdMS_TO_TICKS(1500));
            }
            if (ok) { rep.smsSent++; _smsOk++; Serial.printf("[SIM800] SMS to contact %d CONFIRMED (+CMGS)\n", i + 1); }
            else    { _smsFail++; Serial.printf("[SIM800] SMS to contact %d NOT confirmed\n", i + 1); }
        }
    } else {
        Serial.println("[SIM800] SMS disabled by config");
    }

    // 2) Call: per contact, up to 3 attempts (retry same number on CALL_FAILED).
    //    Stop at first RINGED/ANSWERED. If all attempts on a contact fail, move to next contact.
    if (_notifyByCall) {
        static const int CALL_ATTEMPTS_PER_CONTACT = 3;
        for (int i = 0; i < count; i++) {
            CallResult c = CALL_FAILED;
            for (int attempt = 1; attempt <= CALL_ATTEMPTS_PER_CONTACT; attempt++) {
                Serial.printf("[SIM800] Calling contact %d (attempt %d/%d)\n",
                              i + 1, attempt, CALL_ATTEMPTS_PER_CONTACT);
                rep.callTried++;
                c = dial(nums[i], 30000);   // 30 s per attempt
                rep.call = c;
                if (c != CALL_FAILED) {
                    _callOk++;
                    Serial.printf("[SIM800] Call to contact %d result: %s (attempt %d)\n",
                                  i + 1, c == CALL_ANSWERED ? "ANSWERED" : "RINGED (not answered)", attempt);
                    break;
                } else {
                    _callFail++;
                    Serial.printf("[SIM800] Call to contact %d FAILED (attempt %d/%d)\n",
                                  i + 1, attempt, CALL_ATTEMPTS_PER_CONTACT);
                    if (attempt < CALL_ATTEMPTS_PER_CONTACT) {
                        vTaskDelay(pdMS_TO_TICKS(1000));
                    }
                }
            }
            if (c != CALL_FAILED) {
                break;
            }
        }
    } else {
        Serial.println("[SIM800] Call disabled by config");
    }

    sleepModem();
    return rep;
}

bool Sim800Manager::makeAdminCall(String phoneNumber) {
    _abort = false;
    char num[24];
    if (!validNumber(phoneNumber, num, sizeof(num))) {
        Serial.println("[SIM800] admin call rejected: invalid phone number");
        return false;
    }
    if (!wakeModem()) return false;
    if (!waitForNetwork(20000)) {
        Serial.println("[SIM800] admin call: not registered on the network");
        sleepModem();
        return false;
    }
    CallResult c = dial(num, 15000);
    if (c == CALL_FAILED) _callFail++; else _callOk++;
    sleepModem();
    return c != CALL_FAILED;
}

String Sim800Manager::diagLine() {
    char b[200];
    snprintf(b, sizeof(b),
             "alive=%d sim=%d reg=%d csq=%d sleep=%d(asleep=%d) notify s/c=%d/%d sim#=%s sms ok/fail=%lu/%lu call ok/fail=%lu/%lu atTimeouts=%lu",
             (int)_alive, (int)_simReady, (int)_registered, _csq, (int)_sleepEnabled, (int)_asleep,
             (int)_notifyBySms, (int)_notifyByCall, _simNumber[0] ? _simNumber : "-",
             (unsigned long)_smsOk, (unsigned long)_smsFail,
             (unsigned long)_callOk, (unsigned long)_callFail,
             (unsigned long)_atTimeouts);
    return String(b);
}
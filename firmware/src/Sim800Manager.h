#pragma once
#include <Arduino.h>
#include <freertos/FreeRTOS.h>
#include "ResourceManager.h"

// SIM800L driver (UART2: GSM RX = GPIO1, TX = GPIO2, 9600 baud; GPS owns Serial1).
//
// Phase 2 rewrite of the internals (the public calls used by main.cpp are unchanged):
//  * every AT exchange waits for the real final result (OK / ERROR / +CME ERROR / +CMS ERROR /
//    prompt / timeout); nothing is reported as successful just because bytes were transmitted;
//  * SMS success == the modem answered "+CMGS: <ref>" followed by OK;
//  * a call is "placed" only after ATD returned OK, "ringing" only after +CLCC reported the
//    alerting state, "answered" only after +CLCC reported the active state;
//  * waits use vTaskDelay (the calling task sleeps, nothing busy-loops), every wait is bounded;
//  * sleep/wake uses the DTR line (MCP23017 GPA6) with AT+CSCLK=1. If DTR is not wired the line
//    is pulled LOW by the divider, so the modem simply never sleeps (safe).
//
// THREADING: all operations except updateContacts()/diagLine() must be called from ONE task
// (the alert worker, or setup() before the worker exists). Contacts are protected by a spinlock.
class Sim800Manager {
public:
    enum CallResult : uint8_t { CALL_FAILED = 0, CALL_RINGED = 1, CALL_ANSWERED = 2 };

    struct EmergencyReport {
        bool       modemAlive;     // modem answered AT after wake
        bool       networkOk;      // SIM ready + registered
        uint8_t    smsTotal;       // contacts configured
        uint8_t    smsSent;        // contacts for which +CMGS was confirmed
        CallResult call;           // best result across the fallback call loop
        bool       noContacts;     // nothing configured
        uint8_t    callTried;      // how many contacts were dialed
    };

    Sim800Manager(int rxPin, int txPin, ResourceManager* rm = nullptr);

    bool begin();                                   // true = modem answered AT

    // Called by main.cpp when MQTT receives new contacts / notification config
    void updateContacts(String numbers[], int count);
    void setNotifyMode(bool sms, bool call);        // default: both true
    void setSmsTemplate(const char* tmpl);          // max 80 chars; empty -> default "EMERGENCY"
    void setSimNumber(const char* num);             // for diagnostics / OLED display

    // Emergency Button: SMS to ALL contacts (if enabled), then call contacts in order
    // #1 -> #2 -> ... until one rings/answers (if enabled). Blocks the CALLING task.
    EmergencyReport triggerEmergency(String busId, String lat, String lon);

    // Admin via MQTT: call only. true = the call was placed and reached the ringing/active state.
    bool makeAdminCall(String phoneNumber);

    bool sleepModem();
    bool wakeModem();

    // Asks a running ADMIN call / network wait to stop early (an emergency is waiting).
    void requestAbort() { _abort = true; }

    String diagLine();

private:
    enum Result : int8_t { R_TIMEOUT = 0, R_RESULT_OK, R_ERROR, R_CME, R_CMS, R_EXPECT, R_NOCARRIER };

    int _rxPin;
    int _txPin;
    HardwareSerial* _serial;
    ResourceManager* _rm;

    // contacts (spinlock protected)
    char _numbers[5][24];
    int  _numberCount;
    portMUX_TYPE _mux;

    // notification config
    bool _notifyBySms;
    bool _notifyByCall;
    char _smsTemplate[81];
    char _simNumber[16];

    // state (alert task only)
    bool _alive;
    bool _sleepEnabled;
    bool _asleep;
    bool _simReady;
    bool _registered;
    int  _csq;
    uint32_t _atTimeouts;
    uint32_t _smsOk, _smsFail, _callOk, _callFail;

    volatile bool _abort;

    char   _rx[512];
    size_t _rxLen;

    void   flushRx();
    Result collect(uint32_t timeoutMs, const char* expect);
    Result exchange(const char* cmd, uint32_t timeoutMs, const char* expect = nullptr);
    void   logFailure(const char* what, Result r);

    bool   probe(int tries, uint32_t perTryMs);
    bool   simReady();
    bool   waitForNetwork(uint32_t timeoutMs);
    void   readSignal();
    bool   sendSMS(const char* number, const char* text);
    CallResult dial(const char* number, uint32_t ringMs);

    static bool validNumber(const String& s, char* out, size_t outSize);
};
#pragma once
// Pure parsing helpers for SIM800L replies (plain C, unit-tested on a PC).
#include <stdio.h>
#include <string.h>

enum ModemFinal { MF_NONE = 0, MF_OK, MF_ERROR, MF_CME, MF_CMS, MF_NOCARRIER };

// Classifies the final result code present in the accumulated reply, if any.
// An error code line ("+CME ERROR: 10") is a final result as soon as it is seen.
inline ModemFinal modemFinalResult(const char* rx) {
    if (strstr(rx, "+CME ERROR")) return MF_CME;
    if (strstr(rx, "+CMS ERROR")) return MF_CMS;
    if (strstr(rx, "\r\nOK\r\n"))    return MF_OK;
    if (strstr(rx, "\r\nERROR\r\n")) return MF_ERROR;
    if (strstr(rx, "NO CARRIER") || strstr(rx, "BUSY") ||
        strstr(rx, "NO DIALTONE") || strstr(rx, "NO ANSWER")) return MF_NOCARRIER;
    return MF_NONE;
}

// "+CREG: 0,1" -> stat 1. Returns true if a stat value was parsed.
inline bool modemParseCreg(const char* rx, int& stat) {
    const char* p = strstr(rx, "+CREG:");
    int n = 0, s = -1;
    if (p && sscanf(p, "+CREG: %d,%d", &n, &s) == 2) { stat = s; return true; }
    return false;
}
inline bool modemRegistered(int stat) { return stat == 1 || stat == 5; }   // home / roaming

// "+CSQ: 18,0" -> 18 (99 = unknown)
inline bool modemParseCsq(const char* rx, int& csq) {
    const char* p = strstr(rx, "+CSQ:");
    int v = -1, ber = 0;
    if (p && sscanf(p, "+CSQ: %d,%d", &v, &ber) >= 1) { csq = v; return true; }
    return false;
}

inline bool modemSimReady(const char* rx) { return strstr(rx, "+CPIN: READY") != nullptr; }

// "+CLCC: 1,0,3,0,0,"+88017...",145" -> stat 3. stat: 0 active, 2 dialling, 3 alerting (ringing),
// 6 disconnect. Returns false if there is no call line.
inline bool modemParseClcc(const char* rx, int& stat) {
    const char* p = strstr(rx, "+CLCC:");
    int idx = 0, dir = 0, s = -1;
    if (p && sscanf(p, "+CLCC: %d,%d,%d", &idx, &dir, &s) == 3) { stat = s; return true; }
    return false;
}

// SMS submission is confirmed only by "+CMGS: <ref>" together with the final OK.
inline bool modemSmsConfirmed(const char* rx) {
    return strstr(rx, "+CMGS:") != nullptr && strstr(rx, "\r\nOK\r\n") != nullptr;
}

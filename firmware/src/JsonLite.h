#pragma once
// Tiny JSON helpers for the few flat payloads the backend sends over MQTT / HTTP.
// Plain C (no Arduino types) so they can be unit-tested on a PC; Arduino String wrappers are at
// the bottom. Not a general JSON parser: it finds `"key":"value"` pairs and `"key":["a","b"]`.
#include <stddef.h>
#include <string.h>
#include <ctype.h>

// Finds the string value of `key` in a flat JSON object. Copies at most outSize-1 chars (always
// NUL-terminated). Returns false if the key is missing or its value is not a string.
inline bool jsonFindString(const char* json, const char* key, char* out, size_t outSize) {
    if (!json || !key || !out || outSize == 0) return false;
    out[0] = 0;
    char pat[48];
    size_t kl = strlen(key);
    if (kl + 3 > sizeof(pat)) return false;
    pat[0] = '"'; memcpy(pat + 1, key, kl); pat[kl + 1] = '"'; pat[kl + 2] = 0;

    const char* p = json;
    while ((p = strstr(p, pat)) != nullptr) {
        const char* q = p + kl + 2;
        while (*q && isspace((unsigned char)*q)) q++;
        if (*q != ':') { p += kl + 2; continue; }       // the text was a VALUE, not a key
        q++;
        while (*q && isspace((unsigned char)*q)) q++;
        if (*q != '"') return false;                    // not a string value
        q++;
        size_t n = 0;
        while (*q && *q != '"') {
            char c = *q++;
            if (c == '\\' && *q) {                      // minimal unescape
                char e = *q++;
                c = (e == 'n') ? '\n' : (e == 't') ? '\t' : e;
            }
            if (n + 1 < outSize) out[n++] = c;
        }
        out[n] = 0;
        return *q == '"';                               // false if the string was unterminated
    }
    return false;
}

// Finds `"key": ["a","b",...]` and copies up to maxN strings (each at most itemSize-1 chars).
// Returns the number of strings found (0 if the key/array is missing).
inline int jsonFindStringArray(const char* json, const char* key, char* items, size_t itemSize, int maxN) {
    if (!json || !key || !items || itemSize == 0 || maxN <= 0) return 0;
    char pat[48];
    size_t kl = strlen(key);
    if (kl + 3 > sizeof(pat)) return 0;
    pat[0] = '"'; memcpy(pat + 1, key, kl); pat[kl + 1] = '"'; pat[kl + 2] = 0;

    const char* p = strstr(json, pat);
    while (p) {
        const char* q = p + kl + 2;
        while (*q && isspace((unsigned char)*q)) q++;
        if (*q == ':') {
            q++;
            while (*q && isspace((unsigned char)*q)) q++;
            if (*q != '[') return 0;
            q++;
            int n = 0;
            while (*q && *q != ']' && n < maxN) {
                while (*q && *q != '"' && *q != ']') q++;
                if (*q != '"') break;
                q++;
                size_t len = 0;
                char* dst = items + (size_t)n * itemSize;
                while (*q && *q != '"') {
                    if (len + 1 < itemSize) dst[len++] = *q;
                    q++;
                }
                dst[len] = 0;
                if (*q == '"') q++;
                n++;
            }
            return n;
        }
        p = strstr(p + kl + 2, pat);
    }
    return 0;
}

// Escapes a string for use inside a JSON string literal (quotes, backslash, control chars).
inline size_t jsonEscapeInto(const char* in, char* out, size_t outSize) {
    size_t n = 0;
    if (outSize == 0) return 0;
    for (; in && *in; in++) {
        unsigned char c = (unsigned char)*in;
        const char* rep = nullptr;
        char buf[3] = {0, 0, 0};
        if (c == '"') rep = "\\\"";
        else if (c == '\\') rep = "\\\\";
        else if (c == '\n') rep = "\\n";
        else if (c == '\r') rep = "\\r";
        else if (c == '\t') rep = "\\t";
        else if (c < 0x20) continue;                    // drop other control characters
        else { buf[0] = (char)c; rep = buf; }
        size_t rl = strlen(rep);
        if (n + rl + 1 > outSize) break;
        memcpy(out + n, rep, rl);
        n += rl;
    }
    out[n] = 0;
    return n;
}

#ifdef ARDUINO
#include <Arduino.h>
inline String jsonGetString(const String& json, const char* key) {
    char buf[128];
    return jsonFindString(json.c_str(), key, buf, sizeof(buf)) ? String(buf) : String("");
}
inline String jsonEscape(const String& s) {
    char buf[160];
    jsonEscapeInto(s.c_str(), buf, sizeof(buf));
    return String(buf);
}

// Finds a JSON boolean by key (true/false). Returns defaultValue if the key is absent or its
// value is not a bare true/false literal. Works on flat JSON objects (same scope as the other
// helpers). Moved here from Workers.cpp so NetworkManager can also parse "alreadyScanned".
inline bool jsonFindBool(const char* json, const char* key, bool defaultValue) {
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
#endif
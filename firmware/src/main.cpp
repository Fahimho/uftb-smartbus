#include <Arduino.h>
#include <Wire.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>
#include <SPI.h>
#include <Preferences.h>
#include <WiFiManager.h>
#include <ArduinoOTA.h>
#include <WebServer.h>
#include <HTTPClient.h>
#include "driver/i2s.h"
#include "ResourceManager.h"
#include "RFIDManager.h"
#include "SDManager.h"
#include "InputManager.h"
#include "NetworkManager.h"
#include "GPSManager.h"
#include "CameraManager.h"
#include "Sim800Manager.h"
#include "Diag.h"
#include "Buzzer.h"
#include "UiPolicy.h"
#include "AudioOut.h"
#include "Workers.h"
#include <new>
#include "esp_system.h"

#define I2C_SDA 5
#define I2C_SCL 6
#define SD_CS 21
#define GPS_RX 44
#define GSM_RX 2
#define GSM_TX 1
#define SPK_LRC  3
#define SPK_BCLK 4
#define SPK_DIN  43

#define I2S_PDM_CLK 42
#define I2S_PDM_DATA 41
#define SAMPLE_RATE 16000
#define BYTES_PER_SAMPLE 2

const char* BACKEND_URL = "http://192.168.0.104:5000";
const char* MQTT_SERVER = "nf9aa1f2.ala.asia-southeast1.emqxsl.com";
String BUS_ID = "UNASSIGNED";
String g_simNumber = "";   // shown on OLED BUS INFO
Preferences preferences;

Adafruit_SSD1306 display(128, 64, &Wire, -1);
ResourceManager resMgr;
RFIDManager rfid(UINT8_MAX, resMgr);
SDManager sd(SD_CS, resMgr);
InputManager inputs(resMgr);
Buzzer buzzer(resMgr);
NetworkManager net("", "", BACKEND_URL, MQTT_SERVER);
GPSManager gps(GPS_RX, -1);
CameraManager camera;
Sim800Manager gsm(GSM_RX, GSM_TX, &resMgr);
AudioOut speaker(SPK_BCLK, SPK_LRC, SPK_DIN);
Workers workers(net, gsm, sd, speaker);

bool oledOk = false;
unsigned long lastOledActivity = 0;
const unsigned long OLED_TIMEOUT_MS = 20000;
volatile bool oledAwake = true;
unsigned long oledRestoreTime = 0;
bool oledShowingTemp = false;
bool homeVisible = false;

static uint32_t oledPushSkipped = 0;
static void oledPush() {
    if (!oledOk) return;
    if (!resMgr.lockI2C(250)) { oledPushSkipped++; return; }
    display.display();
    homeVisible = false;
    resMgr.unlockI2C();
}
static void oledCmd(uint8_t c) {
    if (!oledOk) return;
    if (!resMgr.lockI2C(250)) { oledPushSkipped++; return; }
    display.ssd1306_command(c);
    resMgr.unlockI2C();
}

// --- AUDIO STATE ---
enum AudioState { AUDIO_IDLE, AUDIO_RECORDING, AUDIO_UPLOADING };
AudioState audioState = AUDIO_IDLE;
volatile bool micBusy = false;
int16_t* audioBuffer = nullptr;
size_t samplesCaptured = 0;
unsigned long audioStateStart = 0;
unsigned long lastOledProgressUpdate = 0;
int RECORD_SECONDS = 30;
int speakerVolume = 80;

// --- VOICE INBOX (max 2 slots, FIFO) ---
struct VoiceSlot {
    bool     valid = false;
    String   id = "";
    String   url = "";
    uint32_t durationSec = 0;
    String   timeLabel = "";
    uint32_t receivedAtEpoch = 0;
    uint32_t receivedAtMs = 0;
    bool     viaEpoch = false;
};
VoiceSlot voiceSlots[2];

static const uint32_t VOICE_TTL_MS = 2UL * 60UL * 60UL * 1000UL;
static const int VOICE_DELETE_ALL = 0;
static const int VOICE_DELETE_1 = 1;
static const int VOICE_DELETE_2 = 2;

// --- MENU STATE ---
enum MenuScreen {
  SCREEN_MAIN, SCREEN_VOICE, SCREEN_TRIPS, SCREEN_PASSENGERS,
  SCREEN_SETTINGS, SCREEN_ADJUST_BRIGHTNESS, SCREEN_ADJUST_REC_DUR,
  SCREEN_CONFIRM_CLEAR, SCREEN_BUS_INFO,
  SCREEN_VOICE_INBOX, SCREEN_VOICE_DELETE_MENU, SCREEN_VOICE_CONFIRM,
  SCREEN_VOICE_PLAYING, SCREEN_VOICE_VOLUME
};
MenuScreen currentScreen = SCREEN_MAIN;
int menuCursor = 0;
int menuScroll = 0;
int brightnessValue = 128;
int pendingBrightness = 128;
int pendingRecDur = 30;
int pendingVolume = 80;
int deleteChoice = 0;
int playingSlotIdx = -1;
String recentNames[10];
int recentNamesCount = 0;
bool tripActive = false;

QueueHandle_t buttonQueue = NULL;

int getCenterX(String text, int textSize) {
    int charWidth = 6 * textSize;
    return (128 - (text.length() * charWidth)) / 2;
}

// --- FORWARD DECLARATIONS ---
void drawMainScreen();
void drawMenu(String title, String items[], int count);
void showTempMessage(String line1, String line2, int durationMs);
void wakeOled();
void sleepOled();
void registerActivity();
void startBeeps(int count, int duration, int gap);
void initPDM();
void startAudioRecording();
void updateAudioRecording();
void drawCurrentScreen();
void processButtonEvent(ButtonEvent ev);
void handleEmergency();
void apiStartTrip();
void apiEndTrip();
void saveBrightness(int val);
void saveRecDur(int val);
void saveVolume(int val);
void clearAllData();
void voicePushSlot(const String& id, const String& url, uint32_t dur, const String& timeLabel);
void voiceRemoveSlot(int idx);
void voiceRemoveById(const String& id);
void voiceClearAll();
void voicePruneExpired();
void voiceSaveNVS();
void voiceLoadNVS();
int  voiceCount();
void startVoicePlayback(int idx);
void stopVoicePlayback();

void drawMainScreen() {
    if (!oledOk) return;
    display.clearDisplay();
    display.drawRect(0, 0, 128, 20, SSD1306_WHITE);
    String topText = BUS_ID + " ONLINE";
    display.setTextSize(1);
    display.setTextColor(SSD1306_WHITE);
    display.setCursor(getCenterX(topText, 1), 6);
    display.print(topText);
    String ipStr = "IP: " + WiFi.localIP().toString();
    display.setCursor(getCenterX(ipStr, 1), 50);
    display.print(ipStr);
    oledPush();
    homeVisible = true;
    lastOledActivity = millis();
    oledShowingTemp = false;
}

void drawMenu(String title, String items[], int count) {
    if (!oledOk) return;
    display.clearDisplay();
    display.setTextSize(1);
    display.setTextColor(SSD1306_WHITE);
    display.setCursor(2, 0);
    display.print(title);

    const int VISIBLE = 6;
    if (menuCursor < menuScroll) menuScroll = menuCursor;
    if (menuCursor >= menuScroll + VISIBLE) menuScroll = menuCursor - VISIBLE + 1;

    for (int i = 0; i < VISIBLE; i++) {
        int idx = menuScroll + i;
        if (idx >= count) break;
        int y = 16 + (i * 8);
        if (idx == menuCursor) {
            display.fillRect(0, y, 128, 8, SSD1306_WHITE);
            display.setTextColor(SSD1306_BLACK);
        } else {
            display.setTextColor(SSD1306_WHITE);
        }
        display.setCursor(2, y);
        display.print(items[idx]);
    }
    oledPush();
}

void showTempMessage(String line1, String line2, int durationMs) {
    if (!oledOk) return;
    display.clearDisplay();
    display.setTextSize(1);
    display.setTextColor(SSD1306_WHITE);
    display.setCursor(0, 0);
    display.println(line1);
    if (line2 != "") display.println(line2);
    oledPush();
    oledRestoreTime = millis() + durationMs;
    oledShowingTemp = true;
    lastOledActivity = millis();
}

void wakeOled() {
    if (!oledOk) return;
    oledCmd(SSD1306_DISPLAYON);
    oledAwake = true;
    inputs.setDisplayAwake(true);
    lastOledActivity = millis();
    drawMainScreen();
}
void sleepOled() {
    if (!oledOk) return;
    inputs.setDisplayAwake(false);
    oledCmd(SSD1306_DISPLAYOFF);
    oledAwake = false;
}
void registerActivity() {
    lastOledActivity = millis();
    if (!oledAwake) wakeOled();
}
void startBeeps(int count, int duration, int gap) {
    buzzer.beep((uint8_t)count, (uint16_t)duration, (uint16_t)gap);
}

// --- VOICE INBOX FIFO + NVS ---
int voiceCount() {
    return (voiceSlots[0].valid ? 1 : 0) + (voiceSlots[1].valid ? 1 : 0);
}

void voiceSaveNVS() {
    preferences.begin("smartbus", false);
    preferences.putInt("vCount", voiceCount());
    preferences.putBool("v0Valid", voiceSlots[0].valid);
    preferences.putString("v0Id", voiceSlots[0].id);
    preferences.putString("v0Url", voiceSlots[0].url);
    preferences.putUInt("v0Dur", voiceSlots[0].durationSec);
    preferences.putString("v0Time", voiceSlots[0].timeLabel);
    preferences.putULong("v0Epoch", voiceSlots[0].receivedAtEpoch);
    preferences.putULong("v0Ms", voiceSlots[0].receivedAtMs);
    preferences.putBool("v0ViaEpoch", voiceSlots[0].viaEpoch);
    preferences.putBool("v1Valid", voiceSlots[1].valid);
    preferences.putString("v1Id", voiceSlots[1].id);
    preferences.putString("v1Url", voiceSlots[1].url);
    preferences.putUInt("v1Dur", voiceSlots[1].durationSec);
    preferences.putString("v1Time", voiceSlots[1].timeLabel);
    preferences.putULong("v1Epoch", voiceSlots[1].receivedAtEpoch);
    preferences.putULong("v1Ms", voiceSlots[1].receivedAtMs);
    preferences.putBool("v1ViaEpoch", voiceSlots[1].viaEpoch);
    preferences.end();
}

void voiceLoadNVS() {
    preferences.begin("smartbus", true);
    voiceSlots[0].valid = preferences.getBool("v0Valid", false);
    voiceSlots[0].id = preferences.getString("v0Id", "");
    voiceSlots[0].url = preferences.getString("v0Url", "");
    voiceSlots[0].durationSec = preferences.getUInt("v0Dur", 0);
    voiceSlots[0].timeLabel = preferences.getString("v0Time", "");
    voiceSlots[0].receivedAtEpoch = preferences.getULong("v0Epoch", 0);
    voiceSlots[0].receivedAtMs = preferences.getULong("v0Ms", 0);
    voiceSlots[0].viaEpoch = preferences.getBool("v0ViaEpoch", false);
    voiceSlots[1].valid = preferences.getBool("v1Valid", false);
    voiceSlots[1].id = preferences.getString("v1Id", "");
    voiceSlots[1].url = preferences.getString("v1Url", "");
    voiceSlots[1].durationSec = preferences.getUInt("v1Dur", 0);
    voiceSlots[1].timeLabel = preferences.getString("v1Time", "");
    voiceSlots[1].receivedAtEpoch = preferences.getULong("v1Epoch", 0);
    voiceSlots[1].receivedAtMs = preferences.getULong("v1Ms", 0);
    voiceSlots[1].viaEpoch = preferences.getBool("v1ViaEpoch", false);
    preferences.end();
    voicePruneExpired();
}

void voicePruneExpired() {
    unsigned long nowMs = millis();
    bool changed = false;
    for (int i = 0; i < 2; i++) {
        if (!voiceSlots[i].valid) continue;
        bool expired = false;
        if (nowMs - voiceSlots[i].receivedAtMs > VOICE_TTL_MS) expired = true;
        if (expired) {
            voiceSlots[i].valid = false;
            changed = true;
        }
    }
    if (changed) {
        if (!voiceSlots[0].valid && voiceSlots[1].valid) {
            voiceSlots[0] = voiceSlots[1];
            voiceSlots[1].valid = false;
        }
        voiceSaveNVS();
    }
}

void voicePushSlot(const String& id, const String& url, uint32_t dur, const String& timeLabel) {
    voiceSlots[1] = voiceSlots[0];
    voiceSlots[0].valid = true;
    voiceSlots[0].id = id;
    voiceSlots[0].url = url;
    voiceSlots[0].durationSec = dur;
    voiceSlots[0].timeLabel = timeLabel;
    voiceSlots[0].receivedAtMs = millis();
    voiceSlots[0].receivedAtEpoch = 0;
    voiceSlots[0].viaEpoch = false;
    voiceSaveNVS();
}

void voiceRemoveSlot(int idx) {
    if (idx < 0 || idx >= 2) return;
    if (idx == 0) {
        voiceSlots[0] = voiceSlots[1];
        voiceSlots[1].valid = false;
    } else {
        voiceSlots[1].valid = false;
    }
    voiceSaveNVS();
}

void voiceRemoveById(const String& id) {
    if (voiceSlots[0].valid && voiceSlots[0].id == id) { voiceRemoveSlot(0); return; }
    if (voiceSlots[1].valid && voiceSlots[1].id == id) { voiceRemoveSlot(1); return; }
}

void voiceClearAll() {
    voiceSlots[0].valid = false;
    voiceSlots[1].valid = false;
    voiceSaveNVS();
}

void startVoicePlayback(int idx) {
    if (idx < 0 || idx >= 2 || !voiceSlots[idx].valid) {
        showTempMessage("EMPTY SLOT", "", 1500);
        return;
    }
    if (micBusy) { showTempMessage("MIC BUSY", "", 1500); return; }
    if (speaker.isPlaying()) { showTempMessage("SPEAKER BUSY", "", 1500); return; }
    if (!workers.enqueuePlayFetch(voiceSlots[idx].id.c_str(), voiceSlots[idx].url.c_str())) {
        showTempMessage("PLAY FAILED", "Worker busy", 2000);
        return;
    }
    playingSlotIdx = idx;
    currentScreen = SCREEN_VOICE_PLAYING;
    drawCurrentScreen();
    startBeeps(1, 60, 0);
}

void stopVoicePlayback() {
    speaker.stop();
    startBeeps(1, 60, 0);
    playingSlotIdx = -1;
}

// --- AUDIO RECORDING ---
void initPDM() {
    i2s_config_t cfg = {
        .mode = (i2s_mode_t)(I2S_MODE_MASTER | I2S_MODE_RX | I2S_MODE_PDM),
        .sample_rate = SAMPLE_RATE,
        .bits_per_sample = I2S_BITS_PER_SAMPLE_16BIT,
        .channel_format = I2S_CHANNEL_FMT_ONLY_LEFT,
        .communication_format = I2S_COMM_FORMAT_STAND_I2S,
        .intr_alloc_flags = ESP_INTR_FLAG_LEVEL1,
        .dma_buf_count = 8,
        .dma_buf_len = 1024,
        .use_apll = false,
        .tx_desc_auto_clear = false,
        .fixed_mclk = 0
    };
    i2s_driver_install(I2S_NUM_0, &cfg, 0, NULL);
    i2s_pin_config_t pins = {
        .bck_io_num = I2S_PIN_NO_CHANGE,
        .ws_io_num = I2S_PDM_CLK,
        .data_out_num = I2S_PIN_NO_CHANGE,
        .data_in_num = I2S_PDM_DATA
    };
    i2s_set_pin(I2S_NUM_0, &pins);
}

void startAudioRecording() {
    if (audioState != AUDIO_IDLE) return;
    if (speaker.isPlaying()) { showTempMessage("SPEAKER BUSY", "Try again", 2000); return; }
    if (workers.voiceUploadBusy()) { showTempMessage("UPLOADING", "Previous audio", 2000); return; }
    size_t totalBytes = SAMPLE_RATE * RECORD_SECONDS * BYTES_PER_SAMPLE;
    audioBuffer = (int16_t*)ps_malloc(totalBytes);
    if (!audioBuffer) {
        showTempMessage("NO PSRAM", "Cannot record", 3000);
        return;
    }
    samplesCaptured = 0;
    micBusy = true;
    audioState = AUDIO_RECORDING;
    audioStateStart = millis();
    lastOledProgressUpdate = millis();
}

void updateAudioRecording() {
    if (audioState == AUDIO_IDLE) return;
    unsigned long now = millis();

    if (audioState == AUDIO_RECORDING) {
        size_t bytesRead = 0;
        size_t totalSamples = SAMPLE_RATE * RECORD_SECONDS;
        size_t bytesToRead = (totalSamples - samplesCaptured) * BYTES_PER_SAMPLE;
        if (bytesToRead > 2048) bytesToRead = 2048;
        i2s_read(I2S_NUM_0, (void*)((uint8_t*)audioBuffer + samplesCaptured * BYTES_PER_SAMPLE), bytesToRead, &bytesRead, pdMS_TO_TICKS(250));
        samplesCaptured += (bytesRead / BYTES_PER_SAMPLE);

        if (now - lastOledProgressUpdate > 1000) {
            lastOledProgressUpdate = now;
            int progress = (samplesCaptured * 100) / totalSamples;
            display.clearDisplay();
            display.setCursor(0, 0);
            display.println("RECORDING...");
            display.print("Progress: ");
            display.print(progress);
            display.println("%");
            oledPush();
        }

        if (samplesCaptured >= totalSamples || (now - audioStateStart > (unsigned long)(RECORD_SECONDS * 1000 + 3000))) {
            audioState = AUDIO_UPLOADING;
            display.clearDisplay();
            display.println("UPLOADING...");
            oledPush();
        }
    }
    else if (audioState == AUDIO_UPLOADING) {
        size_t bytes = samplesCaptured * BYTES_PER_SAMPLE;
        if (bytes == 0) {
            showTempMessage("NO AUDIO", "Mic gave no data", 3000);
            free(audioBuffer);
        } else if (workers.enqueueVoiceUpload(audioBuffer, bytes, SAMPLE_RATE, BUS_ID.c_str())) {
            showTempMessage("SENDING AUDIO", "Saving + upload", 2000);
        } else {
            showTempMessage("UPLOAD FAILED", "Network task busy", 3000);
            free(audioBuffer);
        }
        audioBuffer = nullptr;
        audioState = AUDIO_IDLE;
        micBusy = false;
    }
}

// --- API LOGIC ---
void apiStartTrip() {
    HTTPClient http;
    String url = String(BACKEND_URL) + "/api/trips/start";
    http.begin(url);
    http.addHeader("Content-Type", "application/json");
    String payload = "{\"busId\":\"" + BUS_ID + "\",\"operatorUid\":\"operator-bus\"}";
    int code = http.POST(payload);
    http.end();
    if (code == 201) {
        tripActive = true;
        showTempMessage("TRIP STARTED", "Success", 2000);
        startBeeps(1, 200, 100);
    } else if (code == 400) {
        tripActive = true;
        workers.requestTripStateSync();
        showTempMessage("ALREADY STARTED", "Synced with server", 2000);
        startBeeps(1, 150, 80);
    } else {
        showTempMessage("FAILED", "Code: " + String(code), 2000);
    }
}
void apiEndTrip() {
    HTTPClient http;
    String url = String(BACKEND_URL) + "/api/trips/end";
    http.begin(url);
    http.addHeader("Content-Type", "application/json");
    String payload = "{\"busId\":\"" + BUS_ID + "\"}";
    int code = http.POST(payload);
    http.end();
    if (code == 200) {
        tripActive = false;
        showTempMessage("TRIP ENDED", "Success", 2000);
        startBeeps(2, 100, 100);
    } else if (code == 400) {
        tripActive = false;
        workers.requestTripStateSync();
        showTempMessage("ALREADY ENDED", "Synced with server", 2000);
        startBeeps(2, 100, 80);
    } else {
        showTempMessage("FAILED", "Code: " + String(code), 2000);
    }
}

// --- SETTINGS ---
void saveBrightness(int val) {
    preferences.begin("smartbus", false);
    preferences.putInt("brightness", val);
    preferences.end();
    brightnessValue = val;
    oledCmd(SSD1306_SETCONTRAST);
    oledCmd(val);
}
void saveRecDur(int val) {
    preferences.begin("smartbus", false);
    preferences.putInt("recDuration", val);
    preferences.end();
    RECORD_SECONDS = val;
}
void saveVolume(int val) {
    if (val < 0) val = 0;
    if (val > 100) val = 100;
    speakerVolume = val;
    speaker.setVolume((uint8_t)val);
    preferences.begin("smartbus", false);
    preferences.putInt("spkVolume", val);
    preferences.end();
}
void clearAllData() {
    preferences.begin("smartbus", false);
    preferences.clear();
    preferences.end();
    showTempMessage("DATA CLEARED", "Rebooting...", 2000);
    delay(2000);
    ESP.restart();
}

// --- MENU DRAWING ---
void drawCurrentScreen() {
    if (!oledOk || !oledAwake) return;

    if (currentScreen == SCREEN_MAIN) {
        String items[] = {"1. Bus Info", "2. Voice Msgs", "3. Trips", "4. Settings"};
        drawMenu("MAIN MENU", items, 4);
    }
    else if (currentScreen == SCREEN_BUS_INFO) {
        display.clearDisplay();
        display.setCursor(0, 0);
        display.println("BUS INFO");
        display.println("");
        display.print("ID: "); display.println(BUS_ID);
        display.print("SIM: "); display.println(g_simNumber.length() ? g_simNumber : "Not set");
        display.print("IP: "); display.println(WiFi.localIP().toString());
        display.print("GPS: "); display.print(gps.getSatellites()); display.println(" sats");
        display.setCursor(0, 56);
        display.println("[SELECT to Back]");
        oledPush();
    }
    else if (currentScreen == SCREEN_VOICE) {
        char inboxLabel[24];
        snprintf(inboxLabel, sizeof(inboxLabel), "2. Voice Inbox (%d/2)", voiceCount());
        String items[] = {"1. Record New", String(inboxLabel), "3. Speaker Test", "4. Volume", "5. Back"};
        drawMenu("VOICE MESSAGES", items, 5);
    }
    else if (currentScreen == SCREEN_VOICE_INBOX) {
        char title[32];
        snprintf(title, sizeof(title), "VOICE INBOX (%d/2)", voiceCount());
        display.clearDisplay();
        display.setTextSize(1);
        display.setTextColor(SSD1306_WHITE);
        display.setCursor(2, 0);
        display.print(title);

        String lines[3];
        for (int i = 0; i < 2; i++) {
            if (voiceSlots[i].valid) {
                char l[24];
                const char* t = voiceSlots[i].timeLabel.length() ? voiceSlots[i].timeLabel.c_str() : "--:--";
                snprintf(l, sizeof(l), "#%d %s %us", i + 1, t, (unsigned)voiceSlots[i].durationSec);
                lines[i] = String(l);
            } else {
                lines[i] = "#" + String(i + 1) + " (empty)";
            }
        }
        lines[2] = "-- Delete --";

        for (int i = 0; i < 3; i++) {
            int cellY = 16 + i * 12;
            if (i == menuCursor) {
                display.fillRect(0, cellY, 128, 8, SSD1306_WHITE);
                display.setTextColor(SSD1306_BLACK);
            } else {
                display.setTextColor(SSD1306_WHITE);
            }
            display.setCursor(4, cellY);
            display.print(lines[i]);
        }
        display.setTextColor(SSD1306_WHITE);
        display.setCursor(2, 54);
        display.print("SEL:Play LONG:Back");
        oledPush();
    }
    else if (currentScreen == SCREEN_VOICE_DELETE_MENU) {
        String items[3];
        int n = 0;
        items[n++] = "Delete All";
        if (voiceSlots[0].valid) items[n++] = "Delete #1";
        if (voiceSlots[1].valid) items[n++] = "Delete #2";
        if (n == 1) {
            showTempMessage("NO VOICES", "Nothing to delete", 2000);
            currentScreen = SCREEN_VOICE_INBOX;
            menuCursor = 0;
            drawCurrentScreen();
            return;
        }
        drawMenu("DELETE VOICE", items, n);
    }
    else if (currentScreen == SCREEN_VOICE_CONFIRM) {
        display.clearDisplay();
        display.setCursor(0, 0);
        if (deleteChoice == VOICE_DELETE_ALL) {
            display.println("DELETE ALL?");
            display.println("2 slots on device");
            display.println("+ server");
        } else {
            display.print("DELETE #");
            display.println(deleteChoice);
            if (voiceSlots[deleteChoice - 1].valid) {
                display.print("Arr ");
                display.print(voiceSlots[deleteChoice - 1].timeLabel);
                display.print(" ");
                display.print(voiceSlots[deleteChoice - 1].durationSec);
                display.println("s");
            }
        }
        display.println("");
        display.println("SELECT: Yes");
        display.println("LONG:   No");
        oledPush();
    }
    else if (currentScreen == SCREEN_VOICE_PLAYING) {
        display.clearDisplay();
        display.setCursor(0, 0);
        display.print("PLAYING #");
        display.println(playingSlotIdx + 1);
        if (playingSlotIdx >= 0 && playingSlotIdx < 2 && voiceSlots[playingSlotIdx].valid) {
            display.print(voiceSlots[playingSlotIdx].timeLabel);
            display.print(" ");
            display.print(voiceSlots[playingSlotIdx].durationSec);
            display.println("s");
        } else {
            display.println("");
        }
        int pct = speaker.getProgress();
        int bars = (pct * 16) / 100;
        for (int i = 0; i < 16; i++) display.print(i < bars ? "#" : "-");
        display.print(" ");
        display.print(pct);
        display.println("%");
        display.setCursor(0, 48);
        display.println("SELECT: Stop");
        display.println("LONG:   Back");
        oledPush();
    }
    else if (currentScreen == SCREEN_VOICE_VOLUME) {
        display.clearDisplay();
        display.setCursor(0, 0);
        display.println("Volume");
        display.setCursor(0, 20);
        display.print("< ");
        display.print(pendingVolume);
        display.println("% >");
        display.setCursor(0, 56);
        display.println("SELECT to Save");
        oledPush();
    }
    else if (currentScreen == SCREEN_TRIPS) {
        String items[] = {tripActive ? "1. End Trip" : "1. Start Trip", "2. Student List", "3. Back"};
        drawMenu("TRIPS", items, 3);
    }
    else if (currentScreen == SCREEN_PASSENGERS) {
        display.clearDisplay();
        display.setCursor(0, 0);
        display.println("STUDENT LIST");
        if (recentNamesCount == 0) {
            display.println("No students onboard.");
        } else {
            display.print("Total: ");
            display.println(recentNamesCount);
            for (int i = 0; i < recentNamesCount && i < 4; i++) display.println(recentNames[i]);
            if (recentNamesCount > 4) {
                display.print("+");
                display.print(recentNamesCount - 4);
                display.println(" more");
            }
        }
        display.setCursor(0, 56);
        display.println("[SELECT to Back]");
        oledPush();
    }
    else if (currentScreen == SCREEN_SETTINGS) {
        String items[] = {"1. Brightness", "2. Rec Duration", "3. Clear All", "4. Reboot", "5. Back"};
        drawMenu("SETTINGS", items, 5);
    }
    else if (currentScreen == SCREEN_ADJUST_BRIGHTNESS) {
        display.clearDisplay();
        display.setCursor(0, 0);
        display.println("Brightness");
        display.setCursor(0, 20);
        display.print("< "); display.print(pendingBrightness); display.println(" >");
        display.setCursor(0, 56);
        display.println("SELECT to Save");
        oledPush();
        oledCmd(SSD1306_SETCONTRAST);
        oledCmd(pendingBrightness);
    }
    else if (currentScreen == SCREEN_ADJUST_REC_DUR) {
        display.clearDisplay();
        display.setCursor(0, 0);
        display.println("Rec Duration");
        display.setCursor(0, 20);
        display.print("< "); display.print(pendingRecDur); display.println("s >");
        display.setCursor(0, 56);
        display.println("SELECT to Save");
        oledPush();
    }
    else if (currentScreen == SCREEN_CONFIRM_CLEAR) {
        display.clearDisplay();
        display.setCursor(0, 0);
        display.println("CLEAR ALL DATA?");
        display.println("");
        display.println("This erases WiFi,");
        display.println("Bus ID, Settings");
        display.setCursor(0, 40);
        display.println("SHORT: Cancel");
        display.println("LONG: Wipe all");
        oledPush();
    }
}

// --- EMERGENCY ---
void handleEmergency() {
    Diag::crumb("emergency: start");
    buzzer.startEmergency();
    speaker.stop();
    if (audioState == AUDIO_RECORDING || audioState == AUDIO_UPLOADING) {
        if (audioBuffer) { free(audioBuffer); audioBuffer = nullptr; }
        audioState = AUDIO_IDLE;
        micBusy = false;
        Serial.println("[EMERGENCY] recording aborted");
    }
    playingSlotIdx = -1;

    if (oledOk) {
        registerActivity();
        display.clearDisplay();
        display.setTextSize(2);
        display.setCursor(0, 0);
        display.println("EMERGENCY!");
        oledPush();
        oledShowingTemp = true;
        oledRestoreTime = millis() + 5000;
    }

    bool fix = gps.hasFix();
    String latStr = fix ? String(gps.getLat(), 6) : "0.0";
    String lngStr = fix ? String(gps.getLng(), 6) : "0.0";
    if (!fix) Serial.println("[EMERGENCY] no valid GPS fix: location unknown");

    if (workers.enqueueEmergency(BUS_ID.c_str(), latStr.c_str(), lngStr.c_str())) {
        Diag::crumb("emergency: queued");
    } else if (workers.emergencyBusy()) {
        Serial.println("[EMERGENCY] already being handled: duplicate trigger ignored");
    } else {
        Serial.println("[EMERGENCY] ERROR: could not start the SMS/call sequence (alert task unavailable)");
        showTempMessage("ALERT NOT SENT", "Alert task off", 5000);
    }
}

static void showMainMenu() {
    currentScreen = SCREEN_MAIN;
    menuCursor = 0;
    menuScroll = 0;
    drawCurrentScreen();
    lastOledActivity = millis();
}

void processButtonEvent(ButtonEvent ev) {
    if (ev == BTN_EMERGENCY) { handleEmergency(); return; }
    if (!oledOk) return;

    switch (classifyNavEvent(ev, oledAwake, homeVisible)) {
        case PRESS_WAKE_TO_MENU: wakeOled(); showMainMenu(); return;
        case PRESS_DISMISS_HOME: showMainMenu(); return;
        case PRESS_IGNORE: return;
        case PRESS_NORMAL: break;
    }

    registerActivity();

    // ---- SELECT LONG ----
    if (ev == BTN_SELECT_LONG) {
        if (currentScreen == SCREEN_VOICE_CONFIRM) {
            startBeeps(1, 80, 0);
            currentScreen = SCREEN_VOICE_DELETE_MENU;
            menuCursor = 0;
            drawCurrentScreen();
            return;
        }
        if (currentScreen == SCREEN_VOICE_PLAYING) {
            stopVoicePlayback();
            currentScreen = SCREEN_VOICE_INBOX;
            menuCursor = 0;
            drawCurrentScreen();
            return;
        }
        if (currentScreen != SCREEN_MAIN &&
            currentScreen != SCREEN_ADJUST_BRIGHTNESS &&
            currentScreen != SCREEN_ADJUST_REC_DUR &&
            currentScreen != SCREEN_VOICE_VOLUME &&
            currentScreen != SCREEN_CONFIRM_CLEAR) {
            if (currentScreen == SCREEN_VOICE_INBOX || currentScreen == SCREEN_VOICE_DELETE_MENU) {
                currentScreen = SCREEN_VOICE;
                menuCursor = 0;
                drawCurrentScreen();
                startBeeps(1, 100, 50);
                return;
            }
            currentScreen = SCREEN_MAIN;
            menuCursor = 0;
            drawCurrentScreen();
        }
        startBeeps(1, 100, 50);
        return;
    }

    // ---- UP ----
    if (ev == BTN_UP) {
        if (currentScreen == SCREEN_ADJUST_BRIGHTNESS) {
            pendingBrightness = min(255, pendingBrightness + 10);
            drawCurrentScreen();
        } else if (currentScreen == SCREEN_ADJUST_REC_DUR) {
            pendingRecDur = min(60, pendingRecDur + 5);
            drawCurrentScreen();
        } else if (currentScreen == SCREEN_VOICE_VOLUME) {
            pendingVolume = min(100, pendingVolume + 10);
            drawCurrentScreen();
        } else if (currentScreen == SCREEN_PASSENGERS) {
            if (menuCursor > 0) { menuCursor--; drawCurrentScreen(); }
        } else if (currentScreen == SCREEN_CONFIRM_CLEAR) {
            // only LONG wipes
        } else if (currentScreen != SCREEN_BUS_INFO && currentScreen != SCREEN_VOICE_CONFIRM && currentScreen != SCREEN_VOICE_PLAYING) {
            if (menuCursor > 0) { menuCursor--; drawCurrentScreen(); }
        }
        registerActivity();
    }
    // ---- DOWN ----
    else if (ev == BTN_DOWN) {
        if (currentScreen == SCREEN_ADJUST_BRIGHTNESS) {
            pendingBrightness = max(0, pendingBrightness - 10);
            drawCurrentScreen();
        } else if (currentScreen == SCREEN_ADJUST_REC_DUR) {
            pendingRecDur = max(10, pendingRecDur - 5);
            drawCurrentScreen();
        } else if (currentScreen == SCREEN_VOICE_VOLUME) {
            pendingVolume = max(0, pendingVolume - 10);
            drawCurrentScreen();
        } else if (currentScreen == SCREEN_PASSENGERS) {
            if (menuCursor < recentNamesCount - 1) { menuCursor++; drawCurrentScreen(); }
        } else if (currentScreen != SCREEN_BUS_INFO && currentScreen != SCREEN_CONFIRM_CLEAR && currentScreen != SCREEN_VOICE_CONFIRM && currentScreen != SCREEN_VOICE_PLAYING) {
            int maxItems = 0;
            if (currentScreen == SCREEN_MAIN) maxItems = 4;
            else if (currentScreen == SCREEN_VOICE) maxItems = 5;
            else if (currentScreen == SCREEN_TRIPS) maxItems = 3;
            else if (currentScreen == SCREEN_SETTINGS) maxItems = 5;
            else if (currentScreen == SCREEN_VOICE_INBOX) maxItems = 3;
            else if (currentScreen == SCREEN_VOICE_DELETE_MENU) {
                maxItems = 1 + (voiceSlots[0].valid ? 1 : 0) + (voiceSlots[1].valid ? 1 : 0);
            }
            if (menuCursor < maxItems - 1) { menuCursor++; drawCurrentScreen(); }
        }
        registerActivity();
    }
    // ---- SELECT SHORT ----
    else if (ev == BTN_SELECT) {
        if (currentScreen == SCREEN_MAIN) {
            if (menuCursor == 0) currentScreen = SCREEN_BUS_INFO;
            else if (menuCursor == 1) currentScreen = SCREEN_VOICE;
            else if (menuCursor == 2) { currentScreen = SCREEN_TRIPS; workers.requestTripStateSync(); }
            else if (menuCursor == 3) currentScreen = SCREEN_SETTINGS;
            menuCursor = 0; menuScroll = 0;
            drawCurrentScreen();
        }
        else if (currentScreen == SCREEN_BUS_INFO) {
            currentScreen = SCREEN_MAIN; menuCursor = 0; drawCurrentScreen();
        }
        else if (currentScreen == SCREEN_VOICE) {
            if (menuCursor == 0) startAudioRecording();
            else if (menuCursor == 1) { currentScreen = SCREEN_VOICE_INBOX; menuCursor = 0; drawCurrentScreen(); }
            else if (menuCursor == 2) {
                if (micBusy || !speaker.playTone(440, 1200, pendingVolume)) showTempMessage("SPEAKER", "Busy / unavailable", 2000);
                else showTempMessage("SPEAKER TEST", "440 Hz tone...", 2000);
            }
            else if (menuCursor == 3) { pendingVolume = speakerVolume; currentScreen = SCREEN_VOICE_VOLUME; drawCurrentScreen(); }
            else { currentScreen = SCREEN_MAIN; menuCursor = 0; drawCurrentScreen(); }
        }
        else if (currentScreen == SCREEN_VOICE_INBOX) {
            if (menuCursor == 0 || menuCursor == 1) {
                startVoicePlayback(menuCursor);
            } else if (menuCursor == 2) {
                startBeeps(1, 150, 0);
                currentScreen = SCREEN_VOICE_DELETE_MENU;
                menuCursor = 0;
                drawCurrentScreen();
            }
        }
        else if (currentScreen == SCREEN_VOICE_DELETE_MENU) {
            int choice = -1;
            if (menuCursor == 0) choice = VOICE_DELETE_ALL;
            else if (menuCursor == 1) choice = voiceSlots[0].valid ? VOICE_DELETE_1 : -1;
            else if (menuCursor == 2) choice = voiceSlots[1].valid ? VOICE_DELETE_2 : -1;
            if (choice == -1) { showTempMessage("EMPTY SLOT", "", 1500); }
            else {
                deleteChoice = choice;
                currentScreen = SCREEN_VOICE_CONFIRM;
                drawCurrentScreen();
                startBeeps(1, 150, 0);
            }
        }
        else if (currentScreen == SCREEN_VOICE_CONFIRM) {
            startBeeps(2, 100, 80);
            if (deleteChoice == VOICE_DELETE_ALL) {
                if (!workers.enqueueDeleteAudio("", BUS_ID.c_str(), true)) {
                    startBeeps(3, 80, 60);
                    showTempMessage("DELETE FAILED", "Worker busy", 2000);
                }
            } else {
                int idx = deleteChoice - 1;
                if (voiceSlots[idx].valid) {
                    if (!workers.enqueueDeleteAudio(voiceSlots[idx].id.c_str(), BUS_ID.c_str(), false)) {
                        startBeeps(3, 80, 60);
                        showTempMessage("DELETE FAILED", "Worker busy", 2000);
                    }
                }
            }
            currentScreen = SCREEN_VOICE_INBOX;
            menuCursor = 0;
            drawCurrentScreen();
        }
        else if (currentScreen == SCREEN_VOICE_PLAYING) {
            stopVoicePlayback();
            currentScreen = SCREEN_VOICE_INBOX;
            menuCursor = 0;
            drawCurrentScreen();
        }
        else if (currentScreen == SCREEN_VOICE_VOLUME) {
            saveVolume(pendingVolume);
            currentScreen = SCREEN_VOICE;
            menuCursor = 3;
            drawCurrentScreen();
        }
        else if (currentScreen == SCREEN_TRIPS) {
            if (menuCursor == 0) {
                if (tripActive) apiEndTrip(); else apiStartTrip();
                delay(1000);
                drawCurrentScreen();
            } else if (menuCursor == 1) {
                currentScreen = SCREEN_PASSENGERS; menuCursor = 0; drawCurrentScreen();
            } else { currentScreen = SCREEN_MAIN; menuCursor = 0; drawCurrentScreen(); }
        }
        else if (currentScreen == SCREEN_PASSENGERS) {
            currentScreen = SCREEN_TRIPS; menuCursor = 1; workers.requestTripStateSync(); drawCurrentScreen();
        }
        else if (currentScreen == SCREEN_SETTINGS) {
            if (menuCursor == 0) { pendingBrightness = brightnessValue; currentScreen = SCREEN_ADJUST_BRIGHTNESS; drawCurrentScreen(); }
            else if (menuCursor == 1) { pendingRecDur = RECORD_SECONDS; currentScreen = SCREEN_ADJUST_REC_DUR; drawCurrentScreen(); }
            else if (menuCursor == 2) { currentScreen = SCREEN_CONFIRM_CLEAR; drawCurrentScreen(); }
            else if (menuCursor == 3) { ESP.restart(); }
            else { currentScreen = SCREEN_MAIN; menuCursor = 0; drawCurrentScreen(); }
        }
        else if (currentScreen == SCREEN_ADJUST_BRIGHTNESS) {
            saveBrightness(pendingBrightness);
            currentScreen = SCREEN_SETTINGS; menuCursor = 0; drawCurrentScreen();
        }
        else if (currentScreen == SCREEN_ADJUST_REC_DUR) {
            saveRecDur(pendingRecDur);
            currentScreen = SCREEN_SETTINGS; menuCursor = 1; drawCurrentScreen();
        }
        registerActivity();
    }
}

// --- SETUP ---
void setup() {
    Serial.begin(115200);
    delay(1000);
    Serial.println("\n========================================");
    Serial.println("UFTB SmartBus - FULL SYSTEM");
    Serial.println("========================================");

    Diag::begin();
    Diag::crumb("setup: resMgr");
    resMgr.begin();
    buzzer.begin();

    if (display.begin(SSD1306_SWITCHCAPVCC, 0x3C)) {
        oledOk = true;
        Serial.println("[OK] OLED found at 0x3C");
    } else if (display.begin(SSD1306_SWITCHCAPVCC, 0x3D)) {
        oledOk = true;
        Serial.println("[OK] OLED found at 0x3D");
    } else {
        Serial.println("[ERROR] OLED NOT found");
    }

    if (oledOk) {
        display.clearDisplay();
        display.setTextColor(SSD1306_WHITE);
        display.setTextSize(1);
        display.setCursor(0, 0);
        display.println("BOOTING...");
        oledPush();
    }

    Diag::crumb("setup: inputs");
    inputs.begin();

    buttonQueue = xQueueCreate(16, sizeof(ButtonEvent));
    if (buttonQueue == NULL) {
        Serial.println("[ERROR] Failed to create button queue!");
    } else if (!inputs.startTask(buttonQueue, 3, 0)) {
        Serial.println("[ERROR] Input task not running: buttons and emergency are DISABLED");
    }

    if (inputs.bootSelectHeld(1500)) {
        Serial.println("[FACTORY RESET] Wiping memory...");
        preferences.begin("smartbus", false);
        preferences.clear();
        preferences.end();
        delay(2000);
        ESP.restart();
    }

    preferences.begin("smartbus", false);
    BUS_ID = preferences.getString("busId", "");
    brightnessValue = preferences.getInt("brightness", 128);
    RECORD_SECONDS = preferences.getInt("recDuration", 30);
    speakerVolume = preferences.getInt("spkVolume", 80);
    g_simNumber = preferences.getString("simNumber", "");
    preferences.end();

    voiceLoadNVS();

    Serial.printf("[BOOT] busId from NVS: '%s'\n", BUS_ID.c_str());

    if (BUS_ID == "") {
        Serial.println("[SETUP] No Bus ID found. Starting Captive Portal...");
        WiFiManager wifiManager;
        wifiManager.setConfigPortalTimeout(300);
        wifiManager.startConfigPortal("SmartBus-Setup");
        WebServer server(80);
        if (oledOk) {
            display.clearDisplay();
            display.setCursor(0, 0);
            display.println("SETUP MODE");
            display.println("Open Browser to:");
            display.println(WiFi.localIP());
            oledPush();
        }
        server.on("/", HTTP_GET, [&]() {
            String html = "<html><body><h2>SmartBus Setup</h2>";
            html += "<form action='/save' method='GET'>";
            html += "Bus ID: <input type='text' name='busId' required><br><br>";
            html += "<input type='submit' value='Save & Reboot'></form></body></html>";
            server.send(200, "text/html", html);
        });
        server.on("/save", HTTP_GET, [&]() {
            if (!server.hasArg("busId")) { server.send(400, "text/plain", "Missing busId"); return; }
            String rawId = server.arg("busId");
            rawId.trim(); rawId.toUpperCase();
            rawId.replace("BUS-", ""); rawId.replace("BUS", "");
            char formattedId[10];
            sprintf(formattedId, "BUS-%02d", rawId.toInt());
            String newId = String(formattedId);
            preferences.begin("smartbus", false);
            size_t written = preferences.putString("busId", newId);
            String readBack = preferences.getString("busId", "");
            preferences.end();
            bool ok = (written == newId.length()) && (readBack == newId);
            if (!ok) {
                if (oledOk) {
                    display.clearDisplay();
                    display.setCursor(0, 0);
                    display.println("NVS WRITE FAILED");
                    display.println("");
                    display.println("Check flash.");
                    display.println("Retry in browser.");
                    oledPush();
                }
                server.send(500, "text/html", "<h1 style='color:red;'>NVS WRITE FAILED</h1><p>Try again.</p>");
                return;
            }
            BUS_ID = newId;
            server.send(200, "text/html", "<h1 style='color:green;'>Success! Rebooting...</h1>");
            delay(3000);
            ESP.restart();
        });
        server.begin();
        while (true) { server.handleClient(); delay(10); }
    }

    Serial.println("[WiFi] Connecting via WiFiManager autoConnect...");
    {
        WiFiManager wifiManager;
        wifiManager.setConnectTimeout(20);
        wifiManager.setConfigPortalTimeout(180);
        bool connected = wifiManager.autoConnect("SmartBus-Setup");
        if (connected) {
            Serial.print("[WiFi] Connected! IP: ");
            Serial.println(WiFi.localIP());
        } else {
            Serial.println("[WiFi] autoConnect failed; continuing without network.");
        }
    }

    if (oledOk) {
        oledCmd(SSD1306_SETCONTRAST);
        oledCmd(brightnessValue);
    }

    drawMainScreen();
    Serial.println("[SETUP] Operating as: " + BUS_ID);

    Wire.setClock(100000);
    SPI.begin(7, 8, 9, SD_CS);
    delay(500);
    if (rfid.begin()) Serial.println("[OK] MFRC522 RFID found.");
    else Serial.println("[ERROR] MFRC522 RFID NOT found.");
    delay(500);
    if (sd.begin()) Serial.println("[OK] microSD Card found.");
    else Serial.println("[ERROR] microSD Card NOT found.");
    delay(500);
    if (camera.begin()) Serial.println("[OK] Camera initialized.");
    else Serial.println("[ERROR] Camera failed.");

    initPDM();

    if (gsm.begin()) Serial.println("[OK] SIM800L answers AT.");
    else Serial.println("[ERROR] SIM800L not answering: SMS/calls will fail until it does.");
    net.setBusId(BUS_ID);
    net.begin();

    // Fetch emergency config once (sim number + notify flags + sms template)
    if (net.isConnected()) {
        HTTPClient http;
        String url = String(BACKEND_URL) + "/api/trips/config/" + BUS_ID;
        http.begin(url);
        http.setTimeout(4000);
        int code = http.GET();
        if (code == 200) {
            String body = http.getString();
            // use simple JSON extraction (no ArduinoJson dependency)
            int k = body.indexOf("\"simNumber\":\"");
            if (k >= 0) {
                int s = k + 13;
                int e = body.indexOf("\"", s);
                if (e > s) {
                    g_simNumber = body.substring(s, e);
                    preferences.begin("smartbus", false);
                    preferences.putString("simNumber", g_simNumber);
                    preferences.end();
                    gsm.setSimNumber(g_simNumber.c_str());
                }
            }
        }
        http.end();
    }

    ArduinoOTA.setHostname(BUS_ID.c_str());
    ArduinoOTA.setPassword("uftbsmartbus");
    ArduinoOTA.onStart([]() { Serial.println("[OTA] Update Starting..."); });
    ArduinoOTA.onEnd([]() { Serial.println("\n[OTA] Update Complete. Rebooting..."); });
    ArduinoOTA.onProgress([](unsigned int progress, unsigned int total) {
        Serial.printf("[OTA] Progress: %u%%\r", (progress / (total / 100)));
    });
    ArduinoOTA.onError([](ota_error_t error) {
        Serial.printf("[OTA] Error[%u]: ", error);
    });
    ArduinoOTA.begin();
    Serial.println("[OTA] Ready. Hostname: " + BUS_ID + ".local");

    speaker.setBlockedFlag(&micBusy);
    speaker.setVolume((uint8_t)speakerVolume);
    if (!speaker.begin()) Serial.println("[ERROR] Speaker playback task not running");
    if (!workers.begin()) Serial.println("[ERROR] Background workers not fully running");

    Diag::crumb("setup: gps");
    gps.begin();

    if (buttonQueue != NULL) {
        ButtonEvent pending;
        bool emergencyPending = false;
        while (xQueueReceive(buttonQueue, &pending, 0) == pdTRUE) {
            if (pending == BTN_EMERGENCY) emergencyPending = true;
        }
        if (emergencyPending) {
            Serial.println("[EMERGENCY] hold detected during boot: handling now");
            handleEmergency();
        }
    }

    Diag::printHeap("setup-done");
    Diag::crumb("loop");
    Serial.println("========================================\n");
}

// --- LOOP ---
void loop() {
    static uint32_t lastLoopStart = 0;
    static uint32_t maxLoopGapMs = 0;
    {
        uint32_t t = millis();
        if (lastLoopStart != 0 && (t - lastLoopStart) > maxLoopGapMs) maxLoopGapMs = t - lastLoopStart;
        lastLoopStart = t;
    }

    ArduinoOTA.handle();

    if (oledOk && oledAwake && !oledShowingTemp && audioState == AUDIO_IDLE && currentScreen != SCREEN_VOICE_PLAYING) {
        if (millis() - lastOledActivity > OLED_TIMEOUT_MS) sleepOled();
    }
    if (oledOk && oledShowingTemp && millis() > oledRestoreTime) {
        drawMainScreen();
    }

    if (currentScreen == SCREEN_VOICE_PLAYING && oledOk && oledAwake) {
        static uint32_t lastProg = 0;
        if (millis() - lastProg > 200) {
            lastProg = millis();
            if (!speaker.isPlaying()) {
                currentScreen = SCREEN_VOICE_INBOX;
                menuCursor = 0;
                playingSlotIdx = -1;
                drawCurrentScreen();
            } else {
                drawCurrentScreen();
            }
        }
    }

    ButtonEvent ev;
    while (buttonQueue != NULL && xQueueReceive(buttonQueue, &ev, 0) == pdTRUE) {
        processButtonEvent(ev);
    }

    updateAudioRecording();

    static uint32_t lastPrune = 0;
    if (millis() - lastPrune > 60000) {
        lastPrune = millis();
        voicePruneExpired();
    }

    {
        UiEvent ue;
        int handled = 0;
        while (handled++ < 6 && workers.pollEvent(ue)) {
            switch (ue.type) {
                case UE_SERVER_MESSAGE:
                    registerActivity();
                    startBeeps(5, 1000, 1000);
                    showTempMessage("NEW REQUEST:", String(ue.a), 5000);
                    break;
                case UE_CAMERA_REQUEST: {
                    String* img = new (std::nothrow) String(camera.captureBase64());
                    if (img && *img != "" && net.isConnected() && workers.enqueuePhoto(ue.a, img)) {
                        img = nullptr;
                    }
                    if (img) delete img;
                    break;
                }
                case UE_RECORD_REQUEST:
                    registerActivity();
                    startBeeps(3, 100, 200);
                    startAudioRecording();
                    break;
                case UE_ADMIN_CALL:
                    registerActivity();
                    showTempMessage(String(ue.a), String(ue.b), 3000);
                    break;
                case UE_STUDENT: {
                    // ue.a = student name (or UID fallback), ue.b = "BOARDING" | "EXIT"
                    String nm = String(ue.a);
                    if (nm.length() == 0 || nm == "Unknown") nm = "Unknown";
                    bool isExit = (String(ue.b) == "EXIT");
                    if (isExit) {
                        // Remove the student from the onboard list (and drop the count).
                        int found = -1;
                        for (int i = 0; i < recentNamesCount; i++) {
                            if (recentNames[i] == nm) { found = i; break; }
                        }
                        if (found >= 0) {
                            for (int k = found; k + 1 < recentNamesCount; k++) recentNames[k] = recentNames[k + 1];
                            recentNamesCount--;
                            if (recentNamesCount < 0) recentNamesCount = 0;
                        }
                        registerActivity();
                        showTempMessage("EXIT OK", nm, 2500);
                    } else {
                        // BOARDING (or empty type from an older backend -> treat as boarding).
                        bool present = false;
                        for (int i = 0; i < recentNamesCount; i++) {
                            if (recentNames[i] == nm) { present = true; break; }
                        }
                        if (!present) {
                            if (recentNamesCount < 10) {
                                recentNames[recentNamesCount++] = nm;
                            } else {
                                for (int i = 0; i < 9; i++) recentNames[i] = recentNames[i + 1];
                                recentNames[9] = nm;
                            }
                        }
                        registerActivity();
                        showTempMessage("BOARDING OK", nm, 2500);
                    }
                    if (currentScreen == SCREEN_PASSENGERS) drawCurrentScreen();
                    break;
                }
                case UE_ATTENDANCE_STATUS:
                    // ue.a = "Already scanned" | "No active trip", ue.b = student name (optional)
                    registerActivity();
                    startBeeps(1, 120, 0);   // short reject beep
                    showTempMessage(String(ue.a), String(ue.b), 2500);
                    break;
                case UE_ALERT_RESULT:
                case UE_AUDIO_RESULT:
                    registerActivity();
                    showTempMessage(String(ue.a), String(ue.b), 4000);
                    break;
                case UE_PLAY_RESULT:
                    registerActivity();
                    showTempMessage(String(ue.a), String(ue.b), 3000);
                    break;
                case UE_VOICE_RECEIVED: {
                    uint32_t dur = 0;
                    String timeLbl = "";
                    String meta = String(ue.c);
                    int sep = meta.indexOf('|');
                    if (sep >= 0) {
                        dur = (uint32_t)meta.substring(0, sep).toInt();
                        timeLbl = meta.substring(sep + 1);
                    }
                    voicePushSlot(String(ue.a), String(ue.b), dur, timeLbl);
                    registerActivity();
                    startBeeps(3, 100, 100);
                    char sub[24];
                    snprintf(sub, sizeof(sub), "%s %us", timeLbl.length() ? timeLbl.c_str() : "--:--", (unsigned)dur);
                    showTempMessage("NEW VOICE MSG", sub, 3000);
                    break;
                }
                case UE_VOICE_DELETED: {
                    String a = String(ue.a);
                    if (a == "ALL") {
                        voiceClearAll();
                        startBeeps(1, 250, 0);
                        showTempMessage("VOICES DELETED", "", 1500);
                    } else {
                        voiceRemoveById(a);
                        startBeeps(1, 250, 0);
                        showTempMessage("VOICE DELETED", "", 1500);
                    }
                    if (currentScreen == SCREEN_VOICE_INBOX || currentScreen == SCREEN_VOICE_DELETE_MENU) {
                        if (menuCursor > 2) menuCursor = 0;
                        drawCurrentScreen();
                    }
                    break;
                }
                case UE_TRIP_STATE: {
                    bool nowActive = (String(ue.a) == "1");
                    if (nowActive != tripActive) {
                        tripActive = nowActive;
                        if (currentScreen == SCREEN_TRIPS) drawCurrentScreen();
                    }
                    break;
                }
                default:
                    break;
            }
        }
    }

    if (rfid.scan()) {
        String uid = rfid.getLastUID();
        registerActivity();
        showTempMessage("SCANNING...", "UID: " + uid, 2000);
        // Backend is authoritative: it decides BOARDING / EXIT / ALREADY_SCANNED / NO_TRIP.
        // "BOARDING" here is only the legacy request field; the server ignores it.
        if (!workers.enqueueAttendance(BUS_ID.c_str(), uid.c_str(), "BOARDING")) {
            Serial.println("[RFID] attendance queue full: scan dropped");
        }
    }

    static unsigned long lastGps = 0;
    if (millis() - lastGps > 5000 && audioState == AUDIO_IDLE) {
        lastGps = millis();
        if (gps.hasFix() && net.isConnected()) {
            workers.enqueueGps(BUS_ID.c_str(), gps.getLat(), gps.getLng(), gps.getSpeed(), gps.getSpeed() > 2.0);
        }
    }

    static unsigned long lastHeartbeat = 0;
    if (millis() - lastHeartbeat > 10000) {
        lastHeartbeat = millis();
        Serial.printf("[Status] %s | WiFi: %s | OLED: %d (awake=%d) | Vol=%d | Trip=%d | SIM=%s\n", BUS_ID.c_str(), net.getStatus().c_str(), oledOk, (int)oledAwake, speakerVolume, (int)tripActive, g_simNumber.c_str());
        InputStats is = inputs.getStats();
        I2CStats i2 = resMgr.getI2CStats();
        Serial.printf("[Input] healthy=%d raw=0x%02X polls=%lu readFail=%lu maxGap=%lums up=%lu down=%lu sel=%lu long=%lu wake=%lu emerg=%lu qDrop=%lu stackFree=%luB\n",
                      (int)is.healthy, is.lastRaw, (unsigned long)is.polls, (unsigned long)is.readFailures,
                      (unsigned long)is.maxPollGapMs, (unsigned long)is.upCount, (unsigned long)is.downCount,
                      (unsigned long)is.selectShort, (unsigned long)is.selectLong, (unsigned long)is.wakeCount,
                      (unsigned long)is.emergencyCount, (unsigned long)is.queueDrops, (unsigned long)is.stackFreeBytes);
        Serial.printf("[I2C] lockTimeouts=%lu mcpReadFail=%lu mcpWriteFail=%lu mcpReconfig=%lu oledSkipped=%lu | loopMaxGap=%lums\n",
                      (unsigned long)i2.lockTimeouts, (unsigned long)i2.mcpReadFail, (unsigned long)i2.mcpWriteFail,
                      (unsigned long)i2.mcpReconfig, (unsigned long)oledPushSkipped, (unsigned long)maxLoopGapMs);
        BuzzerStats bz = buzzer.getStats();
        Serial.printf("[Buzzer] alarmState=%d beeps=%lu rejected=%lu emergencies=%lu ignored=%lu guardTrips=%lu writeFails=%lu\n",
                      (int)buzzer.alarmState(), (unsigned long)bz.beepRequests, (unsigned long)bz.beepsRejected,
                      (unsigned long)bz.emergencyStarts, (unsigned long)bz.emergencyIgnored,
                      (unsigned long)bz.guardTrips, (unsigned long)bz.writeFails);
        Serial.printf("[GPS] %s\n", gps.diagLine().c_str());
        Serial.printf("[GSM] %s\n", gsm.diagLine().c_str());
        Serial.printf("[AUDIO] %s\n", speaker.diagLine().c_str());
        Serial.printf("[WORKERS] %s | MQTT=%d | VoiceSlots=%d\n", workers.diagLine().c_str(), (int)net.mqttConnected(), voiceCount());
        Diag::printHeap("hb");
        maxLoopGapMs = 0;
    }

    vTaskDelay(pdMS_TO_TICKS(2));
}
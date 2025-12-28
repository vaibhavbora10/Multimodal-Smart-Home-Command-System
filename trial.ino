#include <Wire.h>
#include <SPI.h>
#include "Adafruit_VL53L1X.h"

// ---- NEW: Mic + WiFi UDP ----
#include <PDM.h>
#include <WiFiNINA.h>
#include <WiFiUdp.h>

// ---------- Pins (change if you wired differently) ----------
const uint8_t LIGHTS_PIN = 6;   // LED or relay for "lights"
const uint8_t FAN_PIN    = 7;   // transistor/relay driving your DC fan
const uint8_t BUZZER_PIN = 8;   // optional buzzer (doorbell)
bool printedIP = false;
unsigned long lastWiFiPrint = 0;

unsigned long lastTofPrint = 0;
const uint32_t TOF_PRINT_MS = 50;   // rate-limit TOF prints to reduce serial load

// ---------- ToF sensor ----------
Adafruit_VL53L1X vl53 = Adafruit_VL53L1X();

// ---------- Serial command buffer ----------
String inbuf;

// ---------- NEW: Non-blocking doorbell ----------
bool buzzerOn = false;
unsigned long buzzerOffAt = 0;

// ---------- NEW: WiFi / UDP CONFIG ----------
const char* WIFI_SSID = "MyOptimum 22f181";
const char* WIFI_PASS = "mauve-917-100";

// CHANGE THIS to your PC IPv4 (run ipconfig on Windows)
IPAddress PC_IP(192, 168, 1, 54);
const uint16_t PC_PORT = 5005;

WiFiUDP udp;
unsigned long lastWiFiAttempt = 0;

// ---------- NEW: Mic streaming CONFIG ----------
const int AUDIO_SR = 16000;

// 800 samples = 50 ms @ 16kHz (10-20 packets/sec is reasonable)
const int CHUNK_SAMPLES = 800;
int16_t pcm_isr[CHUNK_SAMPLES];
int16_t pcm_send[CHUNK_SAMPLES];

volatile int pcmBytesReady = 0;  // bytes ready in pcm_isr

void onPDMdata() {
  int bytesAvailable = PDM.available();
  if (bytesAvailable <= 0) return;

  // Read up to our buffer size
  int toRead = bytesAvailable;
  if (toRead > (int)sizeof(pcm_isr)) toRead = sizeof(pcm_isr);

  int bytesRead = PDM.read(pcm_isr, toRead);

  // Publish "latest chunk" (we may drop chunks if loop is busy; OK for command inference)
  pcmBytesReady = bytesRead;
}

void tryWiFiConnect() {
  if (WiFi.status() == WL_CONNECTED) return;

  unsigned long now = millis();
  if (now - lastWiFiAttempt < 5000) return; // retry every 5s
  lastWiFiAttempt = now;

  WiFi.begin(WIFI_SSID, WIFI_PASS);
}

void setup() {
  // I/O
  pinMode(LIGHTS_PIN, OUTPUT);
  pinMode(FAN_PIN,    OUTPUT);
  pinMode(BUZZER_PIN, OUTPUT);
  digitalWrite(LIGHTS_PIN, LOW);
  digitalWrite(FAN_PIN,    LOW);
  digitalWrite(BUZZER_PIN, LOW);

  // Serial + I2C
  Serial.begin(115200);
  while (!Serial) { delay(10); }      // wait for USB
  Wire.begin();                       // Nano RP2040: SDA=D20, SCL=D21

  Serial.println("INIT:VL53L1X...");

  if (!vl53.begin(0x29)) {
    Serial.println("ERR:VL53L1X not found at 0x29");
    while (1) delay(10);
  }
  vl53.startRanging();

  // ---- NEW: WiFi init (non-blocking retries in loop) ----
  tryWiFiConnect();
  udp.begin(0); // bind ephemeral local port for outgoing UDP

  // ---- NEW: PDM mic init ----
  PDM.onReceive(onPDMdata);
  PDM.setBufferSize(CHUNK_SAMPLES * 2);  // bytes
  // Optional: if your mic input is too quiet, try a gain value like 20-40
  // PDM.setGain(30);
  if (!PDM.begin(1, AUDIO_SR)) {
    Serial.println("ERR:PDM_BEGIN_FAIL");
  }

  Serial.println("READY");
}

void handleCmd(String cmd) {
  cmd.trim();
  cmd.toUpperCase();

  if (cmd == "PING") {
    Serial.println("PONG");
  }
  else if (cmd == "LIGHTS_ON") {
    digitalWrite(LIGHTS_PIN, HIGH);
  }
  else if (cmd == "LIGHTS_OFF") {
    digitalWrite(LIGHTS_PIN, LOW);
  }
  else if (cmd == "FAN_ON") {
    digitalWrite(FAN_PIN, HIGH);
  }
  else if (cmd == "FAN_OFF" || cmd == "FAN_STOP") {   // support both
    digitalWrite(FAN_PIN, LOW);
  }
  else if (cmd == "DOORBELL") {
    // non-blocking beep
    digitalWrite(BUZZER_PIN, HIGH);
    buzzerOn = true;
    buzzerOffAt = millis() + 200;
  }
  else if (cmd == "ALL_STOP") {
    digitalWrite(LIGHTS_PIN, LOW);
    digitalWrite(FAN_PIN, LOW);
    digitalWrite(BUZZER_PIN, LOW);
    buzzerOn = false;
  }

  // Always acknowledge what we received
  Serial.print("ACK:"); Serial.println(cmd);
}

void loop() {
  // ---- 0) Keep WiFi alive (non-blocking) ----
  if (WiFi.status() != WL_CONNECTED) {
    tryWiFiConnect();
  }

  // Print WiFi status + IP once connected
  if (WiFi.status() == WL_CONNECTED) {
    if (!printedIP) {
      Serial.print("WIFI:CONNECTED IP=");
      Serial.println(WiFi.localIP());
      printedIP = true;
    }
  } else {
    // optional: print status every 2 seconds while not connected
    if (millis() - lastWiFiPrint > 2000) {
      lastWiFiPrint = millis();
      Serial.print("WIFI:NOT_CONNECTED status=");
      Serial.println(WiFi.status());
    }
  }

  // ---- 0b) Non-blocking buzzer off ----
  if (buzzerOn && millis() >= buzzerOffAt) {
    digitalWrite(BUZZER_PIN, LOW);
    buzzerOn = false;
  }

  // ---- 1) NEW: STREAM MIC AUDIO OVER UDP ----
  if (WiFi.status() == WL_CONNECTED) {
    int nBytes = 0;

    // Atomically grab latest chunk size and copy data
    noInterrupts();
    nBytes = pcmBytesReady;
    if (nBytes > 0) {
      // Clamp to buffer size to stay safe
      if (nBytes > (int)sizeof(pcm_isr)) nBytes = sizeof(pcm_isr);
      memcpy(pcm_send, pcm_isr, nBytes);
      pcmBytesReady = 0;
    }
    interrupts();

    if (nBytes > 0) {
      udp.beginPacket(PC_IP, PC_PORT);
      udp.write((const uint8_t*)"AUD0", 4);
      udp.write((const uint8_t*)pcm_send, nBytes);
      udp.endPacket();
    }
  }

  // ---- 2) TOF DATA ----
  if (vl53.dataReady()) {
    uint16_t mm = vl53.distance();
    vl53.clearInterrupt();

    unsigned long now = millis();
    if (now - lastTofPrint >= TOF_PRINT_MS) {
      lastTofPrint = now;

      if (mm == 0 || mm == 65535 || mm > 4000) {
        Serial.println("TOF:ERR");
      } else {
        Serial.print("TOF:");
        Serial.println(mm);
      }
      delay(3000);
    }
  }

  // ---- 3) COMMAND READING ----
  while (Serial.available()) {
    char c = Serial.read();

    if (c == '\n' || c == '\r') {
      if (inbuf.length() > 0) {
        handleCmd(inbuf);
        inbuf = "";
      }
    } else {
      inbuf += c;
      if (inbuf.length() > 100) inbuf = "";
    }
  }
}
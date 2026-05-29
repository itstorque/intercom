#include <ESP8266WiFi.h>
#include <PubSubClient.h>
#include <WiFiClientSecure.h>

extern "C" {
uint16_t system_adc_read(void);
}

// ============================
// Config (Fill in your details)
// ============================
const char *WIFI_SSID = "YOUR_SSID";
const char *WIFI_PSWD = "YOUR_PASSWORD";
const char *MQTT_HOST = "33957c0d793845f88ad721227e4fac8c.s1.eu.hivemq.cloud";
const uint16_t MQTT_PORT = 8883; // Port 8883 for TLS/SSL
const char *MQTT_USER = "YOUR_MQTT_USERNAME";
const char *MQTT_PASS = "YOUR_MQTT_PASSWORD";
const char *ROOM_TOPIC = "walkie/demo/room1/audio";

const int PTT_PIN = 4;
const bool ALWAYS_TRANSMIT =
    true; // Set to true to continuously stream the potentiometer input

const uint16_t SAMPLE_RATE_HZ = 8000;
const uint16_t FRAME_SAMPLES = 160;
const uint16_t PLAYBACK_BUF_SAMPLES = 1600;
const uint16_t WATERMARK = 400;

// ============================
// Buffers & State
// ============================
// Playback Buffer (RX)
uint8_t playbackBuf[PLAYBACK_BUF_SAMPLES];
volatile uint16_t head = 0;
volatile uint16_t tail = 0;
volatile bool bufferReady = false;

// Double Buffers for Transmission (TX)
int16_t txBuf0[FRAME_SAMPLES];
int16_t txBuf1[FRAME_SAMPLES];
volatile int16_t *activeTxBuf = txBuf0;
volatile int16_t *volatile sendTxBuf = nullptr;
volatile uint16_t txIndex = 0;

// Multi-device tracking for the Serial Plotter
#define MAX_DEVICES 4
struct DeviceTrace {
  char id[32];
  bool active;
  uint32_t lastSeen;
};

DeviceTrace devices[MAX_DEVICES];
int16_t devQueues[MAX_DEVICES][320];
volatile uint16_t devHeads[MAX_DEVICES] = {0};
volatile uint16_t devTails[MAX_DEVICES] = {0};

int getDeviceSlot(const char *id) {
  // Try to find existing registered trace
  for (int i = 0; i < MAX_DEVICES; i++) {
    if (devices[i].active && strcmp(devices[i].id, id) == 0) {
      devices[i].lastSeen = millis();
      return i;
    }
  }
  // Register new device trace
  for (int i = 0; i < MAX_DEVICES; i++) {
    if (!devices[i].active) {
      strncpy(devices[i].id, id, sizeof(devices[i].id) - 1);
      devices[i].active = true;
      devices[i].lastSeen = millis();
      return i;
    }
  }
  return -1; // Slots full
}

char DEVICE_ID[32];                               // Unique client ID
uint8_t mqttTxPacket[2 + 32 + 4 + FRAME_SAMPLES]; // Pre-allocated

WiFiClientSecure wifiClient;
PubSubClient mqtt(wifiClient);

unsigned long lastReconnectAttempt = 0;

// ============================
// Mu-Law Codec Functions
// ============================
int16_t muLawToLinear(uint8_t mu) {
  mu = ~mu;
  int16_t sign = (mu & 0x80);
  int16_t exp = (mu >> 4) & 0x07;
  int16_t mantissa = mu & 0x0F;
  int16_t sample = ((mantissa << 4) + 0x08) << exp;
  return sign ? -(sample - 0x84) : (sample - 0x84);
}

#define BIAS 0x84
#define CLIP 32635

uint8_t linearToMuLaw(int16_t sample) {
  uint8_t sign = (sample < 0) ? 0x80 : 0x00;
  if (sample < 0) {
    sample = (sample == -32768) ? 32767 : -sample;
  }
  if (sample > CLIP) {
    sample = CLIP;
  }
  sample += BIAS;

  int16_t exponent = 7;
  for (int16_t expMask = 0x4000; (sample & expMask) == 0; expMask >>= 1) {
    exponent--;
  }
  int16_t mantissa = (sample >> (exponent + 3)) & 0x0F;

  return ~(sign | (exponent << 4) | mantissa);
}

// ============================
// Hardware Interrupt (Timer)
// ============================
void IRAM_ATTR onTimer() {
  // 1. Playback (RX)
  if (bufferReady && head != tail) {
    uint8_t mu = playbackBuf[tail];
    tail = (tail + 1) % PLAYBACK_BUF_SAMPLES;

    int16_t pcm = muLawToLinear(mu);
    // Still outputting to hardware Pin 14 in case speaker is connected
    analogWrite(14, (uint8_t)((pcm >> 8) + 128));

    uint16_t count =
        (head >= tail) ? (head - tail) : (PLAYBACK_BUF_SAMPLES - tail + head);
    if (count < 50)
      bufferReady = false;
  }

  // 2. Capture (TX) - Potentiometer on A0
  bool transmitting = ALWAYS_TRANSMIT || (digitalRead(PTT_PIN) == LOW);
  if (transmitting) {
    uint16_t adcVal = system_adc_read();

    // Center the 10-bit potentiometer input around 0 and scale to 16-bit signed
    // PCM
    int16_t sample = ((int16_t)adcVal - 512) * 64;

    activeTxBuf[txIndex++] = sample;
    if (txIndex >= FRAME_SAMPLES) {
      if (sendTxBuf == nullptr) {
        sendTxBuf = activeTxBuf;
        activeTxBuf = (activeTxBuf == txBuf0) ? txBuf1 : txBuf0;
      }
      txIndex = 0;
    }
  } else {
    txIndex = 0;
  }
}

// ============================
// Networking & MQTT
// ============================
void mqttCallback(char *topic, uint8_t *payload, unsigned int length) {
  if (length < 6)
    return;
  uint8_t idLen = payload[1];

  // Parse sender ID
  char sender_id[32];
  memset(sender_id, 0, sizeof(sender_id));
  if (idLen >= sizeof(sender_id))
    idLen = sizeof(sender_id) - 1;
  memcpy(sender_id, &payload[2], idLen);

  // Get device slot
  int slot = getDeviceSlot(sender_id);
  if (slot == -1)
    return; // Slots full

  unsigned int audioStart = 2 + idLen + 4;
  for (unsigned int i = audioStart; i < length; i++) {
    // Enqueue to physical output ring buffer - only for OTHER devices
    // This avoids playing self loopback out of the speaker (howling/feedback)
    if (strcmp(sender_id, DEVICE_ID) != 0) {
      uint16_t next = (head + 1) % PLAYBACK_BUF_SAMPLES;
      if (next != tail) {
        playbackBuf[head] = payload[i];
        head = next;
      }
    }

    // Enqueue decoded PCM to plotter buffer - for ALL devices (including self!)
    uint16_t plotNext = (devHeads[slot] + 1) % 320;
    if (plotNext != devTails[slot]) {
      devQueues[slot][devHeads[slot]] = muLawToLinear(payload[i]);
      devHeads[slot] = plotNext;
    }
  }

  // Only flag speaker playback ready for other devices
  if (strcmp(sender_id, DEVICE_ID) != 0) {
    uint16_t count =
        (head >= tail) ? (head - tail) : (PLAYBACK_BUF_SAMPLES - tail + head);
    if (count > WATERMARK)
      bufferReady = true;
  }
}

void publishAudioPacket(const int16_t *samples, uint16_t length) {
  uint8_t idLen = strlen(DEVICE_ID);

  static uint32_t seq = 0;
  mqttTxPacket[2 + idLen] = (seq >> 24) & 0xFF;
  mqttTxPacket[2 + idLen + 1] = (seq >> 16) & 0xFF;
  mqttTxPacket[2 + idLen + 2] = (seq >> 8) & 0xFF;
  mqttTxPacket[2 + idLen + 3] = seq & 0xFF;
  seq++;

  for (uint16_t i = 0; i < length; i++) {
    mqttTxPacket[2 + idLen + 4 + i] = linearToMuLaw(samples[i]);
  }

  uint16_t packetLen = 2 + idLen + 4 + length;
  mqtt.publish(ROOM_TOPIC, mqttTxPacket, packetLen);
}

bool connectMQTT() {
  Serial.print("Connecting to MQTT...");
  if (mqtt.connect(DEVICE_ID, MQTT_USER, MQTT_PASS)) {
    Serial.println("connected");
    mqtt.subscribe(ROOM_TOPIC);
    return true;
  }
  Serial.print("failed, rc=");
  Serial.println(mqtt.state());
  return false;
}

// ============================
// Setup and Loop
// ============================
void setup() {
  // 921600 Baud is high enough to write 8k samples/sec in ASCII without
  // stalling
  Serial.begin(921600);

  pinMode(PTT_PIN, INPUT_PULLUP);
  pinMode(14, OUTPUT);
  analogWriteRange(255);
  analogWriteFreq(8000);

  // Connect to WiFi
  Serial.print("Connecting to WiFi");
  WiFi.begin(WIFI_SSID, WIFI_PSWD);
  WiFi.setSleepMode(WIFI_NONE_SLEEP); // Disable Wi-Fi sleep for clean ADC reads
  while (WiFi.status() != WL_CONNECTED) {
    delay(500);
    Serial.print(".");
  }
  Serial.println("\nWiFi connected");

  // Generate unique device ID
  uint8_t mac[6];
  WiFi.macAddress(mac);
  snprintf(DEVICE_ID, sizeof(DEVICE_ID), "feather_%02X%02X", mac[4], mac[5]);
  Serial.print("Device ID: ");
  Serial.println(DEVICE_ID);

  // Initialize static MQTT packet template
  uint8_t idLen = strlen(DEVICE_ID);
  mqttTxPacket[0] = 1; // Mu-law
  mqttTxPacket[1] = idLen;
  memcpy(&mqttTxPacket[2], DEVICE_ID, idLen);

  wifiClient.setInsecure(); // Secure TLS, bypass CA validation for speed/RAM

  mqtt.setServer(MQTT_HOST, MQTT_PORT);
  mqtt.setCallback(mqttCallback);
  mqtt.setBufferSize(512);

  // ESP8266 Hardware Timer for 8kHz (125us interval)
  timer1_isr_init();
  timer1_attachInterrupt(onTimer);
  timer1_enable(TIM_DIV16, TIM_EDGE, TIM_LOOP);
  timer1_write(625);
}

void loop() {
  if (!mqtt.connected()) {
    unsigned long now = millis();
    if (now - lastReconnectAttempt > 5000) {
      lastReconnectAttempt = now;
      if (connectMQTT()) {
        lastReconnectAttempt = 0;
      }
    }
  } else {
    mqtt.loop();
  }

  // Timeout inactive devices (e.g., after 5 seconds of silence)
  for (int i = 0; i < MAX_DEVICES; i++) {
    if (devices[i].active && (millis() - devices[i].lastSeen > 5000)) {
      devices[i].active = false;
      devHeads[i] = 0;
      devTails[i] = 0;
    }
  }

  // Publish completed audio frames if ready
  if (sendTxBuf != nullptr) {
    int16_t *pcmFrame = (int16_t *)sendTxBuf;

    // Dynamic AGC
    int16_t peak = 0;
    for (uint16_t i = 0; i < FRAME_SAMPLES; i++) {
      int16_t val = abs(pcmFrame[i]);
      if (val > peak)
        peak = val;
    }

    static float featherGain = 1.5;
    if (peak > 0) {
      float targetPeak = 16384.0;
      float desiredGain = targetPeak / (float)peak;

      if (desiredGain < featherGain) {
        featherGain = featherGain * 0.7 + desiredGain * 0.3; // Fast decay
        if (featherGain < 1.0)
          featherGain = 1.0;
      } else {
        featherGain = featherGain * 0.98 + desiredGain * 0.02; // Slow attack
        if (featherGain > 10.0)
          featherGain = 10.0;
      }
    }

    for (uint16_t i = 0; i < FRAME_SAMPLES; i++) {
      float scaled = (float)pcmFrame[i] * featherGain;
      if (scaled > 32767.0)
        scaled = 32767.0;
      if (scaled < -32768.0)
        scaled = -32768.0;
      pcmFrame[i] = (int16_t)scaled;
    }

    publishAudioPacket(pcmFrame, FRAME_SAMPLES);
    sendTxBuf = nullptr;
  }

  // Check if we have samples to plot from any device trace
  bool haveSamples = false;
  for (int i = 0; i < MAX_DEVICES; i++) {
    if (devices[i].active && devTails[i] != devHeads[i]) {
      haveSamples = true;
      break;
    }
  }

  // Write aligned multi-device trace samples to the Serial Plotter
  if (haveSamples) {
    for (int i = 0; i < MAX_DEVICES; i++) {
      if (devices[i].active) {
        int16_t val = 0;
        if (devTails[i] != devHeads[i]) {
          val = devQueues[i][devTails[i]];
          devTails[i] = (devTails[i] + 1) % 320;
        }
        Serial.print(val);
        Serial.print(" ");
      }
    }
    Serial.println();
    delayMicroseconds(125); // Space samples by 125us (8kHz rate)
  }
}

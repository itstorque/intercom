#include <ESP8266WiFi.h>
#include <WiFiClientSecure.h>
#include <PubSubClient.h>

extern "C" {
  uint16_t system_adc_read(void);
}

// ============================
// Config (Fill in your details)
// ============================
const char* WIFI_SSID = "YOUR_SSID";
const char* WIFI_PSWD = "YOUR_PASSWORD";
const char* MQTT_HOST = "33957c0d793845f88ad721227e4fac8c.s1.eu.hivemq.cloud";
const uint16_t MQTT_PORT = 8883; // Port 8883 for TLS/SSL
const char* MQTT_USER = "YOUR_MQTT_USERNAME";
const char* MQTT_PASS = "YOUR_MQTT_PASSWORD";
const char* ROOM_TOPIC = "walkie/demo/room1/audio";

const int PTT_PIN = 4; // GPIO 4. Connect button between GPIO 4 and GND.
const bool ALWAYS_TRANSMIT = false; // Set to true to transmit continuously without a button

const uint16_t SAMPLE_RATE_HZ = 8000;
const uint16_t FRAME_SAMPLES = 160; // Aligned to 160 samples to match laptop.py
const uint16_t PLAYBACK_BUF_SAMPLES = 1600;
const uint16_t WATERMARK = 400; // Start playback only after 400 samples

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
volatile int16_t* activeTxBuf = txBuf0;
volatile int16_t* volatile sendTxBuf = nullptr;
volatile uint16_t txIndex = 0;

char DEVICE_ID[32]; // Unique client ID generated using MAC address
uint8_t mqttTxPacket[2 + 32 + 4 + FRAME_SAMPLES]; // Pre-allocated to avoid heap fragmentation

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
        // Map 16-bit PCM to 8-bit PWM (0-255)
        analogWrite(14, (uint8_t)((pcm >> 8) + 128));
        
        // Check watermark
        uint16_t count = (head >= tail) ? (head - tail) : (PLAYBACK_BUF_SAMPLES - tail + head);
        if (count < 50) bufferReady = false;
    }

    // 2. Capture (TX)
    bool transmitting = ALWAYS_TRANSMIT || (digitalRead(PTT_PIN) == LOW);
    if (transmitting) {
        // Fast SDK analog read of A0
        uint16_t adcVal = system_adc_read();
        
        // Center the signal (subtract DC offset around 512) and scale to 16-bit PCM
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
        txIndex = 0; // Clear partial buffers when not transmitting
    }
}

// ============================
// Networking & MQTT
// ============================
void mqttCallback(char* topic, uint8_t* payload, unsigned int length) {
    if (length < 6) return;
    uint8_t idLen = payload[1];
    
    // Filter out our own sent packets
    if (idLen == strlen(DEVICE_ID) && memcmp(&payload[2], DEVICE_ID, idLen) == 0) return;

    unsigned int audioStart = 2 + idLen + 4;
    for (unsigned int i = audioStart; i < length; i++) {
        uint16_t next = (head + 1) % PLAYBACK_BUF_SAMPLES;
        if (next != tail) {
            playbackBuf[head] = payload[i];
            head = next;
        }
    }
    
    // Trigger playback once we hit the watermark
    uint16_t count = (head >= tail) ? (head - tail) : (PLAYBACK_BUF_SAMPLES - tail + head);
    if (count > WATERMARK) bufferReady = true;
}

void publishAudioPacket(const int16_t* samples, uint16_t length) {
    uint8_t idLen = strlen(DEVICE_ID);
    
    // Add sequence number (big-endian 32-bit integer)
    static uint32_t seq = 0;
    mqttTxPacket[2 + idLen]     = (seq >> 24) & 0xFF;
    mqttTxPacket[2 + idLen + 1] = (seq >> 16) & 0xFF;
    mqttTxPacket[2 + idLen + 2] = (seq >> 8) & 0xFF;
    mqttTxPacket[2 + idLen + 3] = seq & 0xFF;
    seq++;
    
    // Convert to Mu-law and copy audio samples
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
    Serial.begin(115200);
    
    pinMode(PTT_PIN, INPUT_PULLUP);
    pinMode(14, OUTPUT);
    analogWriteRange(255);
    analogWriteFreq(8000);
    
    // Connect to WiFi
    Serial.print("Connecting to WiFi");
    WiFi.begin(WIFI_SSID, WIFI_PSWD);
    WiFi.setSleepMode(WIFI_NONE_SLEEP); // Disable sleep for low latency and cleaner ADC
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
    
    // Configure TLS Secure Client
    wifiClient.setInsecure(); // Skip certificate verification to avoid NTP time-sync requirements
    
    mqtt.setServer(MQTT_HOST, MQTT_PORT);
    mqtt.setCallback(mqttCallback);
    mqtt.setBufferSize(512); // Buffer must fit the audio packet (> 174 bytes)
    
    // ESP8266 Hardware Timer for 8kHz (125us interval)
    // TIM_DIV16 clock divider: 80MHz / 16 = 5MHz (5 ticks per microsecond)
    // 125 microseconds * 5 ticks/us = 625 ticks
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
    
    // Publish completed audio frames if ready
    if (sendTxBuf != nullptr) {
        int16_t* pcmFrame = (int16_t*)sendTxBuf;
        
        // Dynamic AGC
        int16_t peak = 0;
        for (uint16_t i = 0; i < FRAME_SAMPLES; i++) {
            int16_t val = abs(pcmFrame[i]);
            if (val > peak) peak = val;
        }
        
        static float featherGain = 1.5;
        if (peak > 0) {
            float targetPeak = 16384.0;
            float desiredGain = targetPeak / (float)peak;
            
            // Smooth the gain adjustment
            if (desiredGain < featherGain) {
                featherGain = featherGain * 0.7 + desiredGain * 0.3; // Fast decay
                if (featherGain < 1.0) featherGain = 1.0;
            } else {
                featherGain = featherGain * 0.98 + desiredGain * 0.02; // Slow attack
                if (featherGain > 10.0) featherGain = 10.0;
            }
        }
        
        // Apply gain & clip to valid range
        for (uint16_t i = 0; i < FRAME_SAMPLES; i++) {
            float scaled = (float)pcmFrame[i] * featherGain;
            if (scaled > 32767.0) scaled = 32767.0;
            if (scaled < -32768.0) scaled = -32768.0;
            pcmFrame[i] = (int16_t)scaled;
        }
        
        publishAudioPacket(pcmFrame, FRAME_SAMPLES);
        sendTxBuf = nullptr;
    }
}
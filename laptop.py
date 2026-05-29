import threading, struct, time, pyaudio, queue
import paho.mqtt.client as mqtt
from audio_lib.codecs import MuLawCodec, ADPCMCodec
from audio_lib.processor import AudioProcessor

import sys

# Configuration
MQTT_HOST = "33957c0d793845f88ad721227e4fac8c.s1.eu.hivemq.cloud"
MQTT_PORT = 8883

import os
from dotenv import load_dotenv
load_dotenv()

MQTT_USER = os.getenv("MQTT_USERNAME")
MQTT_PASS = os.getenv("MQTT_PASSWORD")

print(MQTT_USER, MQTT_PASS)
raise

ROOM_TOPIC = "walkie/demo/room1/audio"
MY_DEVICE_ID = sys.argv[1] if len(sys.argv) > 1 else "laptop_1"
SAMPLE_RATE = 8000
FRAME_SAMPLES = 160 
ENCODING_TYPE = 1 

audio_buffer = queue.Queue()
transmit_active = True  # Set to True to transmit audio automatically
running = True

codec = MuLawCodec() if ENCODING_TYPE == 1 else ADPCMCodec()
processor = AudioProcessor(SAMPLE_RATE)
p = pyaudio.PyAudio()
stream_out = p.open(format=pyaudio.paInt16, channels=1, rate=SAMPLE_RATE, output=True, frames_per_buffer=FRAME_SAMPLES)
stream_in = p.open(format=pyaudio.paInt16, channels=1, rate=SAMPLE_RATE, input=True, frames_per_buffer=FRAME_SAMPLES)

def play_audio_worker():
    while running:
        try:
            # Jitter Buffer: wait for data, then play immediately
            pcm_data = audio_buffer.get(timeout=0.1)
            stream_out.write(pcm_data)
        except (queue.Empty, Exception):
            continue

threading.Thread(target=play_audio_worker, daemon=True).start()

def on_message(client, userdata, msg):
    payload = msg.payload
    if len(payload) < 6: return
    # Header: [Type] [ID_Len] [ID] [Seq] [Data]
    id_len = payload[1]
    sender_id = payload[2:2+id_len].decode('utf-8', errors='ignore')
    if sender_id == MY_DEVICE_ID: return
    
    audio_data = payload[2+id_len+4:]
    audio_buffer.put(codec.decode(audio_data))

client = mqtt.Client()
client.tls_set()
if MQTT_USER and MQTT_PASS:
    client.username_pw_set(MQTT_USER, MQTT_PASS)
client.on_message = on_message
client.connect(MQTT_HOST, MQTT_PORT)
client.subscribe(ROOM_TOPIC)
client.loop_start()

def tx_loop():
    seq = 0
    while running:
        if transmit_active:
            try:
                raw = stream_in.read(FRAME_SAMPLES, exception_on_overflow=False)
                proc = processor.process(raw)
                enc = codec.encode(proc)
                packet = bytes([ENCODING_TYPE, len(MY_DEVICE_ID)]) + MY_DEVICE_ID.encode() + struct.pack('>I', seq) + enc
                client.publish(ROOM_TOPIC, packet, qos=0)
                seq += 1
            except Exception: pass
        else: time.sleep(0.01)

threading.Thread(target=tx_loop, daemon=True).start()
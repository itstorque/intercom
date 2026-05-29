import threading, struct, time, queue, sys
import numpy as np
import paho.mqtt.client as mqtt
from audio_lib.codecs import MuLawCodec
from collections import deque

# Import matplotlib safely
try:
    import matplotlib.pyplot as plt
    from matplotlib.animation import FuncAnimation
    from matplotlib.widgets import Slider
except ImportError:
    print("Error: matplotlib is required for laptop_debug.py.")
    print("Please run: pip3 install matplotlib")
    sys.exit(1)

# Configuration
MQTT_HOST = "33957c0d793845f88ad721227e4fac8c.s1.eu.hivemq.cloud"
MQTT_PORT = 8883

import os
from dotenv import load_dotenv
load_dotenv()

MQTT_USER = os.getenv("MQTT_USERNAME")
MQTT_PASS = os.getenv("MQTT_PASSWORD")

ROOM_TOPIC = "walkie/demo/room1/audio"
MY_DEVICE_ID = sys.argv[1] if len(sys.argv) > 1 else "laptop_debug"
SAMPLE_RATE = 8000
FRAME_SAMPLES = 160 
ENCODING_TYPE = 1 

codec = MuLawCodec()

# Buffer dictionary to store incoming samples for each device (200ms history)
PLOT_HISTORY = 1600
device_buffers = {}  # sender_id -> deque
device_lines = {}    # sender_id -> matplotlib line object
COLORS = ['#00ff66', '#ff3366', '#33ccff', '#ffcc00', '#ff99ff', '#99ff33']
color_index = 0
plot_lock = threading.Lock()

# Sine Wave Amplitude control
current_amplitude = 0.0
running = True

def on_message(client, userdata, msg):
    payload = msg.payload
    if len(payload) < 6: return
    
    # Header: [Type] [ID_Len] [ID] [Seq] [Data]
    id_len = payload[1]
    sender_id = payload[2:2+id_len].decode('utf-8', errors='ignore')
    
    audio_data = payload[2+id_len+4:]
    decoded_pcm = codec.decode(audio_data)
    samples = np.frombuffer(decoded_pcm, dtype=np.int16)
    
    # Push samples into plot buffer for this specific device
    with plot_lock:
        if sender_id not in device_buffers:
            device_buffers[sender_id] = deque([0] * PLOT_HISTORY, maxlen=PLOT_HISTORY)
        device_buffers[sender_id].extend(samples)

# Setup MQTT Client
client = mqtt.Client()
client.tls_set()
if MQTT_USER and MQTT_PASS:
    client.username_pw_set(MQTT_USER, MQTT_PASS)
client.on_message = on_message
client.connect(MQTT_HOST, MQTT_PORT)
client.subscribe(ROOM_TOPIC)
client.loop_start()

def tx_loop():
    global current_amplitude
    seq = 0
    phase_idx = 0
    freq = 440.0 # Standard A4 tone
    
    while running:
        # Generate sine wave frame
        t = (np.arange(FRAME_SAMPLES) + phase_idx) / SAMPLE_RATE
        # Keep phase continuous
        phase_idx += FRAME_SAMPLES
        
        # Calculate sine wave with the user-defined amplitude
        raw_samples = current_amplitude * np.sin(2 * np.pi * freq * t)
        pcm_data = raw_samples.astype(np.int16).tobytes()
        
        # Encode with existing Mu-law codec
        enc = codec.encode(pcm_data)
        
        # Build and publish packet
        packet = bytes([ENCODING_TYPE, len(MY_DEVICE_ID)]) + MY_DEVICE_ID.encode() + struct.pack('>I', seq) + enc
        client.publish(ROOM_TOPIC, packet, qos=0)
        seq += 1
        
        # sleep for ~20ms (frame duration) to simulate real-time stream
        time.sleep(0.020)

threading.Thread(target=tx_loop, daemon=True).start()

# ============================
# Matplotlib Visualization
# ============================
fig, ax = plt.subplots(figsize=(8, 5))
plt.subplots_adjust(bottom=0.25) # Make room for the slider at the bottom

ax.set_facecolor('#111111')
fig.patch.set_facecolor('#111111')
ax.set_ylim(-32768, 32767)
ax.set_xlim(0, PLOT_HISTORY)
ax.set_title("Incoming Audio Streams (Waveform Debug)", color='white')
ax.set_xlabel("Samples (200ms window)", color='white')
ax.set_ylabel("Amplitude", color='white')
ax.tick_params(colors='white')
ax.grid(True, color='#333333')

# Setup dynamic amplitude control slider
ax_amp = plt.axes([0.2, 0.08, 0.6, 0.04], facecolor='#222222')
amp_slider = Slider(
    ax=ax_amp,
    label='Tx Sine Amplitude ',
    valmin=0,
    valmax=32767,
    valinit=0,
    valfmt='%d',
    color='#00ff66'
)
amp_slider.label.set_color('white')
amp_slider.valtext.set_color('white')

def update_amplitude(val):
    global current_amplitude
    current_amplitude = float(val)

amp_slider.on_changed(update_amplitude)

def update(frame):
    global color_index
    if not running:
        plt.close(fig)
        return []
    
    with plot_lock:
        for sender_id, buffer in list(device_buffers.items()):
            if sender_id not in device_lines:
                color = COLORS[color_index % len(COLORS)]
                color_index += 1
                line, = ax.plot(np.arange(PLOT_HISTORY), np.zeros(PLOT_HISTORY), 
                                 color=color, lw=1.5, label=sender_id)
                device_lines[sender_id] = line
                ax.legend(loc='upper right', facecolor='#111111', edgecolor='#333333', labelcolor='white')
            
            device_lines[sender_id].set_ydata(list(buffer))
            
    return tuple(device_lines.values())

ani = FuncAnimation(fig, update, interval=20, blit=False, cache_frame_data=False)
plt.show()

# Clean up MQTT when window closes
running = False
client.loop_stop()
client.disconnect()
print("Disconnected. Exiting.")

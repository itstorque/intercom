import numpy as np
from scipy import signal

class AudioProcessor:
    def __init__(self, sample_rate=48000):
        nyquist = 0.5 * sample_rate
        self.b, self.a = signal.butter(4, [300/nyquist, 3400/nyquist], btype='band')
        self.zi = signal.lfilter_zi(self.b, self.a) * 0
        self.gain = 1.5

    def process(self, pcm_bytes):
        pcm_arr = np.frombuffer(pcm_bytes, dtype=np.int16).astype(np.float32)
        
        # 1. Filter out-of-band noise first
        filtered, self.zi = signal.lfilter(self.b, self.a, pcm_arr, zi=self.zi)
        
        # 2. Dynamic AGC
        peak = np.max(np.abs(filtered))
        if peak > 0:
            target_peak = 16384.0  # Target 50% of the 16-bit range
            desired_gain = target_peak / peak
            
            # Smooth the gain adjustment
            if desired_gain < self.gain:
                self.gain = max(1.0, self.gain * 0.7 + desired_gain * 0.3)  # Fast decay to prevent clipping
            else:
                self.gain = min(10.0, self.gain * 0.98 + desired_gain * 0.02)  # Slow attack to boost quiet parts
                
        # 3. Apply gain and clip to valid range
        scaled = np.clip(filtered * self.gain, -32768, 32767)
        return scaled.astype(np.int16).tobytes()
from .codecs import MuLawCodec, ADPCMCodec

class AudioEngine:
    def __init__(self, codec_type='mulaw'):
        codecs = {'mulaw': MuLawCodec(), 'adpcm': ADPCMCodec()}
        self.codec = codecs.get(codec_type)

    def encode(self, pcm_data): return self.codec.encode(pcm_data)
    def decode(self, encoded_data): return self.codec.decode(encoded_data)
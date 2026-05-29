import audioop # Built-in Python library for legacy codecs

class CodecBase:
    def encode(self, pcm_data): raise NotImplementedError
    def decode(self, encoded_data): raise NotImplementedError

class MuLawCodec(CodecBase):
    def encode(self, pcm_data): return audioop.lin2ulaw(pcm_data, 2)
    def decode(self, encoded_data): return audioop.ulaw2lin(encoded_data, 2)

class ADPCMCodec(CodecBase):
    def __init__(self): self.state = None
    def encode(self, pcm_data):
        encoded, self.state = audioop.lin2adpcm(pcm_data, 2, self.state)
        return encoded
    def decode(self, encoded_data):
        decoded, self.state = audioop.adpcm2lin(encoded_data, 2, self.state)
        return decoded
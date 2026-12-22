"""Loudness of a run's recorded sound (PS2X_AUDIO_OUT_DUMP=<file>), one number a second: python -I tools/test/loudness.py <file> ..."""
import array
import sys

for name in sys.argv[1:]:
    raw = open(name, "rb").read()
    data = raw[44:] if raw[:4] == b"RIFF" else raw
    s = array.array("h", data[:len(data) // 4 * 4])
    rate = 96000  # 48 kHz, two channels
    print(name.replace("\\", "/").split("/")[-1], " ".join(str(int((sum(x * x for x in s[i:i + rate:7]) / max(1, len(s[i:i + rate:7]))) ** 0.5)) for i in range(0, len(s), rate)))

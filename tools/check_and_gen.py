# check_and_gen.py — измерить громкость трека и сгенерировать громкий тест
import numpy as np, soundfile as sf

# 1. Измерение существующего файла
data, sr = sf.read(r"E:\music\music\track_48k.flac")
peak = np.max(np.abs(data))
print(f"track_48k.flac: sr={sr}, peak={peak:.5f} -> max_volume = {20*np.log10(peak + 1e-12):.1f} dBFS")

# 2. Громкий тестовый синус (440 Гц, ~-3 dBFS, 10 c, стерео 16 бит)
t = np.arange(int(48000 * 10)) / 48000.0
x = 0.7 * np.sin(2 * np.pi * 440.0 * t)
stereo = np.stack([x, x], axis=1).astype(np.float32)
# sf.write(r"E:\music\music\test_loud.flac", stereo, 48000, subtype="PCM_16")
sf.write(r"E:\music\music\test_loud.wav", stereo, 48000, subtype="PCM_16")
print("test_loud.flac записан: пик -3 dBFS")

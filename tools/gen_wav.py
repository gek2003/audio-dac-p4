import numpy as np, soundfile as sf
t = np.arange(48000 * 5) / 48000.0
x = (0.7 * np.sin(2 * np.pi * 440.0 * t)).astype(np.float32)
sf.write(r"E:\music\music\test_loud.wav", np.stack([x, x], axis=1), 48000, subtype="PCM_16")
print("test_loud.wav готов")

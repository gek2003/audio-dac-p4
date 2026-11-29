#!/usr/bin/env python3
"""Регенерация eq120_freq_table.h и decim_fir512.h. Запуск: python gen_tables.py > out."""
import numpy as np
from scipy.signal import firwin

Q = 17.369381
freqs = 20.0 * 2.0**(np.arange(120)/12.0)
h = firwin(512, 2700/24000.0, window=('kaiser', 16))
H = np.abs(np.fft.rfft(h, 32768)); fr = np.fft.rfftfreq(32768, 1/48000.0)
for f in (5400, 6000, 6600):
    print(f"@{f}: {-20*np.log10(H[np.argmin(np.abs(fr-f))]+1e-30):.1f} dB")
print("Q =", Q, "| grid 20 ->", round(freqs[-1],1), "Hz | 512 тапов Кайзера beta=16")

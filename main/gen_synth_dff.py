# gen_synth_dff.py — генератор synth_dsd64.dff (v3.12-p4i)
# Байт-в-байт воспроизводит эталон: 11 289 730 Б, MD5 32550d5f71796ae7189759d1fd3c11bf
import struct, math

DSD64_FS = 2822400
TONE_HZ  = 1000.0
AMP_CAL  = 0.13335   # тихая половина: RMS -17.5 dBFS
AMP_LOUD = 0.3126    # громкая половина

def gen_sine(amp_rms, rate, n_pairs):
    """ДС-модуляция: бит = разность соседних floor'ов кумулятива Q32."""
    a = amp_rms * math.sqrt(2.0) * 0.5
    w = 2.0 * math.pi * TONE_HZ / rate
    Q32 = 4294967296.0
    acc = 0
    prev = 0
    out = bytearray()
    for i in range(n_pairs):
        v = 0.5 + a * math.sin(w * 8.0 * i)
        inc = int(v * Q32)
        byte = 0
        for b in range(8):
            acc += inc
            f = acc >> 32
            if f - prev:
                byte |= 0x80 >> b
            prev = f
        out.append(byte)
        out.append(byte)  # интерлив L/R — байты одинаковые
    return bytes(out)

def build_dff(rate, codec_str, data):
    chnl_pay = 2 + 2 * 3                          # u16 + имена каналов
    cmpr_pay = 2 + len(codec_str.encode())
    prop_pay = 16 + 16 + (12 + chnl_pay) + (12 + cmpr_pay)
    total    = 12 + 4 + (12 + 4 + prop_pay) + (12 + len(data))

    f = bytearray()
    f += b"FRM8" + struct.pack(">Q", total - 12) + b"DSD "
    f += b"PROP" + struct.pack(">Q", 4 + prop_pay) + b"SND "
    f += b"VERS" + struct.pack(">Q", 4) + struct.pack(">I", 0x01050000)
    f += b"FS  " + struct.pack(">Q", 4) + struct.pack(">I", rate)
    f += b"CHNL" + struct.pack(">Q", chnl_pay) + struct.pack(">H", 2) + b"SL SR "
    f += b"CMPR" + struct.pack(">Q", cmpr_pay) + b"\x00" + bytes([len(codec_str.encode())]) + codec_str.encode()
    f += b"DSD " + struct.pack(">Q", len(data)) + data
    return bytes(f)

def main():
    rate  = DSD64_FS
    half  = rate // 8 * 8                  # пар на 8 секунд
    data  = gen_sine(AMP_CAL, rate, half)                 # тихая 8 с
    data += gen_sine(AMP_LOUD, rate, half)                # громкая 8 с
    blob  = build_dff(rate, "DSD coded (lossless)", data)

    with open("synth_dsd64.dff", "wb") as fh:
        fh.write(blob)
    print(f"synth_dsd64.dff: {len(blob)} Б (данные @130, {len(data)} Б)")

if __name__ == "__main__":
    main()

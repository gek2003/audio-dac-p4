import struct

FILENAME = "test_6ch_synthetic.dff"

def dump_channels():
    patterns = [0xAA, 0x55, 0xFF, 0x00, 0xCC, 0x33]
    samples_per_frame = 588
    channels = 6
    ch_names = ["FL", "FR", "C", "LFE", "SL", "SR"]

    with open(FILENAME, "rb") as f:
        f.seek(40)          # Заголовок
        f.seek(24, 1)      # CHNL чанк

        print("\n[DUMP] Первые 16 байт каждого канала (как видит декодер):")
        for ch in range(channels):
            data = f.read(samples_per_frame)
            preview = [hex(b) for b in data[:16]]
            print(f"{ch_names[ch]:4} | ожидаем {hex(patterns[ch]):4} | первые байты: {preview}")

if __name__ == "__main__":
    dump_channels()

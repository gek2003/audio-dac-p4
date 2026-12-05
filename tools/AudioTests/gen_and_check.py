import struct
import os

FILENAME = "test_6ch_synthetic.dff"

def generate_synthetic_dff():
    num_channels = 6
    frames_to_generate = 10
    samples_per_frame = 588
    patterns = [0xAA, 0x55, 0xFF, 0x00, 0xCC, 0x33]  # FL, FR, C, LFE, SL, SR

    with open(FILENAME, "wb") as f:
        # Заголовок DFF (40 байт)
        chnl_chunk_size = 24  # 4 (ID) + 8 (Size) + 12 (Data)
        data_size = num_channels * samples_per_frame * frames_to_generate
        total_payload = chnl_chunk_size + data_size

        header = bytearray()
        header.extend(b"DFF ")
        header.extend(struct.pack("<Q", total_payload))
        header.extend(b"DFF ")
        header.extend(struct.pack("<Q", total_payload))
        f.write(header)

        # CHNL чанк (24 байта)
        chnl_header = bytearray()
        chnl_header.extend(b"CHNL")
        chnl_header.extend(struct.pack("<Q", 12))  # Размер данных

        chnl_data = bytearray()
        for i in range(num_channels):
            chnl_data.extend(struct.pack("<H", i))  # u16, little endian

        f.write(chnl_header + chnl_data)

        # Данные
        for _ in range(frames_to_generate):
            for ch in range(num_channels):
                pattern_byte = bytes([patterns[ch]])
                f.write(pattern_byte * samples_per_frame)

    print(f"[OK] Файл '{FILENAME}' создан.")

def validate_synthetic_dff():
    patterns = [0xAA, 0x55, 0xFF, 0x00, 0xCC, 0x33]
    samples_per_frame = 588
    channels = 6

    with open(FILENAME, "rb") as f:
        f.seek(40)          # Пропуск заголовка DFF
        f.seek(24, 1)      # Пропуск CHNL чанка (4+8+12)

        print("[Проверка] Чтение первых 3 фреймов для верификации...")
        for frame in range(3):
            for ch in range(channels):
                data = f.read(samples_per_frame)
                if len(data) != samples_per_frame:
                    print(f"[FAIL] Недостаточно данных для канала {ch} во фрейме {frame}")
                    return False
                if any(b != patterns[ch] for b in data):
                    print(f"[FAIL] Канал {ch}, фрейм {frame}: ожидался {hex(patterns[ch])}, найдены другие байты.")
                    print(f"       Первые 10 байт: {[hex(b) for b in data[:10]]}")
                    return False
                print(f"[OK]   Фрейм {frame}, канал {ch} ({['FL','FR','C','LFE','SL','SR'][ch]}): {hex(patterns[ch])}")

    print("[OK] Все проверки пройдены.")
    return True

if __name__ == "__main__":
    generate_synthetic_dff()
    validate_synthetic_dff()

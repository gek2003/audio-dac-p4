import struct

def generate_synthetic_dff(filename="test_6ch_synthetic.dff"):
    # Параметры
    num_channels = 6
    frames_to_generate = 10
    samples_per_frame = 588  # Стандартный размер фрейма DSD
    
    # Паттерны для каждого канала (для легкой верификации)
    # FL, FR, C, LFE, SL, SR
    patterns = [0xAA, 0x55, 0xFF, 0x00, 0xCC, 0x33]

    with open(filename, "wb") as f:
        # --- 1. Заголовок DFF (40 байт) ---
        # ID: "DFF " (4 байта)
        # File Size: размер файла минус 8 байт (согласно спецификации DFF)
        # Stream ID: "DFF " (4 байта)
        # Stream Size: размер потока (равен File Size в нашем случае)
        
        # Расчет размеров
        chnl_chunk_size = 24  # 4 (ID) + 8 (Size) + 12 (Data)
        data_size = num_channels * samples_per_frame * frames_to_generate
        total_payload = chnl_chunk_size + data_size
        
        # File Size = Total Payload (так как это весь файл)
        # В спецификации DFF: File Size = размер файла - 8 байт. 
        # Но так как мы пишем только данные (без 8-байтного префикса самого файла в этой структуре),
        # мы просто пишем размер данных.
        
        header = bytearray()
        header.extend(b"DFF ")                  # ID
        header.extend(struct.pack("<Q", total_payload)) # File Size (Little Endian)
        header.extend(b"DFF ")                  # Stream ID
        header.extend(struct.pack("<Q", total_payload)) # Stream Size
        
        f.write(header)

        # --- 2. CHNL чанк (24 байта) ---
        # ID: "CHNL" (4 байта)
        # Size: 12 байт (6 каналов * 2 байта на индекс u16)
        # Data: 6 значений uint16 (0, 1, 2, 3, 4, 5)
        
        chnl_header = bytearray()
        chnl_header.extend(b"CHNL")
        chnl_header.extend(struct.pack("<Q", 12)) # Размер данных (12 байт)
        
        # Данные маппинга (u16, Little Endian)
        chnl_data = bytearray()
        for i in range(num_channels):
            chnl_data.extend(struct.pack("<H", i)) # <H = unsigned short (2 байта), Little Endian
            
        f.write(chnl_header + chnl_data)

        # --- 3. Данные (Синтетика) ---
        print(f"Генерация {frames_to_generate} фреймов для {num_channels} каналов...")
        
        for _ in range(frames_to_generate):
            for ch in range(num_channels):
                # Пишем 588 байт одного и того же паттерна для канала
                pattern_byte = bytes([patterns[ch]])
                f.write(pattern_byte * samples_per_frame)

    print(f"Файл '{filename}' успешно создан!")

if __name__ == "__main__":
    generate_synthetic_dff()

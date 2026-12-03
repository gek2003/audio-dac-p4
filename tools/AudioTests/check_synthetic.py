def validate_synthetic_dff(filename="test_6ch_synthetic.dff"):
    patterns = [0xAA, 0x55, 0xFF, 0x00, 0xCC, 0x33]
    samples_per_frame = 588
    channels = 6
    
    try:
        with open(filename, "rb") as f:
            # Пропускаем заголовок DFF (40 байт)
            f.seek(40)
            # Пропускаем CHNL чанк: 
            # 4 байта ID + 8 байт Size + 12 байт Data = 24 байта
            f.seek(24, 1) 
            
            print(f"Начинаем проверку данных в файле {filename}...")
            
            # Проверяем первые 3 фрейма (достаточно для валидации)
            for frame in range(3):
                for ch in range(channels):
                    data = f.read(samples_per_frame)
                    if len(data) != samples_per_frame:
                        print(f"❌ Ошибка: Недостаточно данных для канала {ch} во фрейме {frame}")
                        return False
                    
                    # Проверяем, что весь блок состоит из одного байта
                    if any(b != patterns[ch] for b in data):
                        print(f"❌ Ошибка в канале {ch} (ожидался {hex(patterns[ch])}): найдены другие байты!")
                        # Показываем первые 10 байт для отладки
                        print(f"   Первые байты: {[hex(b) for b in data[:10]]}")
                        return False
                    
                    print(f"✅ Фрейм {frame}, Канал {ch}: OK ({hex(patterns[ch])})")
                    
        print("🎉 Все проверки пройдены! Файл сгенерирован корректно.")
        return True
    except FileNotFoundError:
        print(f"❌ Файл {filename} не найден. Сначала запустите генератор.")
        return False

if __name__ == "__main__":
    validate_synthetic_dff()

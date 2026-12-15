# P2-19: сканер Xing/Info/VBRI — интеграция в decoder.c

## Статус
Host-тест (gcc -O2 -Wall -Wextra, харнесс со снапшотами): **PASS 10/10**.
Финальный код — `decoder_p219_fixed.c`, md5 `9e11046ccc` (1746 строк);
база `decoder.c`, md5 `2f0eb23c17`. Блок самодостаточен: типы + функции не
зависят от остального кода декодера, кроме `s_dec.xing` / `s_dec.url` в
функциях снапшота.

## 1. Автоматическая интеграция (один вызов)
```
python3 apply_p219.py main/decoder.c
```
Скрипт накладывает все 11 правок (8 вставок + 3 замены) якорным методом,
каждый якорь проверяется на единственность; итог сверяется с каноном
`9e11046ccc` до записи файла. Поведение:
- чистая база → rc=0, 11 правок, создаёт `decoder.c.bak` и `p219_report.txt`;
- уже патчен (md5 совпал) → rc=0, идемпотентно, файл не тронут;
- найден СТАРЫЙ сканер (маркер `vb_pos`) → rc=2, печатает перечень следов,
  файл не тронут — ручное разрешение (эталон: `decoder_p219_fixed.c`).

Карта правок (якоря в базе, все уникальные):
| # | Тип | Якорь | Вставка/замена |
|---|-----|-------|----------------|
| 0 | before `typedef struct {` | декларации сканера (`mp3_xing_*`, `xing_scan_t`) |
| 1 | after `size_t carry_len; /* [P3-EOS]…*/` | поле `xing` в `decoder_ctx_t` |
| 2 | after `return ESP_AUDIO_SIMPLE_DEC_TYPE_MP3;` | реализация сканера (BR-таблицы, parse/feed/finish/TOC/снапшот) |
| 3 | after `bool flushed = false; /* [P3-EOS]…*/` | активация сканера (только файлы, только MP3) |
| 4 | after `};` (ID3v2-блок) | EOS: незавершённый тег → `mp3_xing_finish()` |
| 5 | after `feed_len += take;` | `mp3_xing_feed(&s_dec.xing, data, take)` |
| 6 | after `snprintf(s_dec.url, …)` в `decoder_start` | `xing_snap_restore(&s_dec.xing, s_dec.url)` |
| 7 | replace `if (ftotal > 0) {` в progress_ext | приоритет: тег → info_bitrate → эмпирика |
| 8 | replace комментарий о seek | TOC-перемотка вместо чистой эмпирики |
| 9 | replace `if (played_ms > 2000 && …)` | `if (s_dec.xing.done && s_dec.xing.toc_ok)` → TOC-офсет |
| 10 | before `ESP_LOGI(TAG, "Seek: %lu мс…")` | `xing_snap_save(&s_dec.xing, url)` |

## 2. Что делает сканер
- Накапливает первые байты файла **отдельно от декодерного carry** (8 КБ
  внутри структуры, без heap-аллокаций) — «проедание» первого кадра между
  чанками невозможно (дефект v1 исправлен).
- ID3v2 любого размера: пропускается счётчиком (skip-режим), тег больше
  головы не ломает скан. `data_off = 10 + size (+10 при footer)`.
- Первый кадр подтверждается вторым sync по `frame_size`; в нём ищутся
  `Xing`/`Info` (смещение `4 + CRC + side_info`) и `VBRI` (офсет 36).
- Длительность: `frames × spf × 1000 / fs` (spf: 1152 MPEG1, 576 MPEG2/2.5).
- TOC (100 точек): `off = data_off + toc_interp/256 × (file_total − data_off)`,
  точность ~1 кадр; последняя точка неявно 256.
- Бюджет скана 256 КБ; голова полна без решения → `done` (без зависаний).
- Снапшот с ключом по URL переживает `decoder_stop()` при seek:
  `xing_snap_save(&s_dec.xing, url)` в `decoder_seek` (перед логом «Seek: …»),
  `xing_snap_restore(&s_dec.xing, s_dec.url)` в `decoder_start`
  (сразу после `snprintf(s_dec.url, …)`).
- Свет в cleanup не нужен: голова — массив внутри структуры, `memset(&s_dec, …)`
  в `decoder_start` безопасен **после** restore.

## 3. decoder_progress_ext — приоритет длительности
Порядок: тег (`mp3_xing_total_ms`) → info_bitrate → эмпирика consumed/played.
Реализовано заменой `if (ftotal > 0) {` (правка #7):
```c
    if (s_dec.xing.done && s_dec.xing.frames > 0 && s_dec.xing.fs > 0) {
        tm = mp3_xing_total_ms(&s_dec.xing);
    } else if (ftotal > 0) { … }
```

## 4. decoder_seek — TOC-первый
Порядок: TOC (`mp3_xing_seek_offset`) → эмпирика → info_bitrate (правки #8–#9).
В `decoder_seek` перед логом «Seek: …» вызывается `xing_snap_save()`.

## 5. Текст для docs/code_review_plan.md
Строка таблицы (после P2-18):
```
| P2-19 | MP3: Xing/Info/VBRI-сканер головы — честная длительность VBR + TOC-перемотка | готово (10/10, apply_p219.py) |
```
Раздел — см. `P2-19_plan_section.md`.

## 6. Host-тест (канон — каталог 16/)
```
gcc -O2 -Wall -Wextra harness.c -o harness        # + p219_part1.inc, p219_part2_fix.inc, expected.h
python3 gen_tests.py                              # 10 файлов t_1..t_10.mp3 + expected.json
for t in t_1..t_10: ./harness tests/$t.mp3 [chunk]  # сверка с expected.json
```
Кейсы: t_1 Xing VBR+TOC+ID3 1,5 КБ; t_2 Info CBR+CRC; t_3 VBRI; t_4 MPEG2 mono
22050; t_5 подача кусками 313 Б; t_6 без тега; t_7 ID3 20 КБ; t_8 обрезанный;
t_9 мусор; t_10 снапшот save/restore по URL. Эталоны — независимо по реальным
границам кадров. Итог прошлого прогона: **PASS 10/10**.

# Воспроизведение DST-верификации

Стенд: Linux, gcc, python3. Всё из распакованного проекта (audio_dac_p4).

## 1. Сборка C-бенча (из tools/)
    gcc -O2 -I. -Ibench_stubs -I../main dst_bench.c ../main/dst_dec.c -o /tmp/dst_bench -lm

(при отсутствии bench_stubs/esp_err.h, esp_log.h — создать минимальные стабы)

## 2. Контрольная точка декодера
    /tmp/dst_bench tools/testdata/dst-64fs44-2ch.dff --dsd /tmp/dff_out.dsd
Ожидание: ok=10 fail=0 resyncs=0; md5 дампа 185143ca4f799006221317f759c3423a
(= эталон tools/testdata/decoded_full.dsd, побайтно).

## 3. Полный пайплайн кросс-валидации
    python3 tools/AudioTests/final_pipeline.py --bench /tmp/dst_bench
Ожидание: lossless 10/10; walker 10/10; отличия шапки только в size-полях
FRM8 (байты 10..11) и DST (128..129); C-бенч на cross.dff: ok=10 fail=0
resyncs=0; дамп md5 185143ca4f799006221317f759c3423a — ПОБАЙТНО = эталон.

Режим сериализации таблиц — ТОЛЬКО coded (метод 0), опции выбора режима
в скрипте нет: coded: 46832/94080 = 50.2%; выигрыш против uncoded ровно
474 байта на 10 фреймов (uncoded — только референс-замер).

## 4. Примечание по эталонам
* decoded_full.dsd — основа регресса (критерий побайтового совпадения DSD).
* dst-64fs44-2ch.pcm — STALE: сгенерирован не из этого DFF (доказано в
  dst_final_report.md, п.3); в регресс не включать или перегенерировать.

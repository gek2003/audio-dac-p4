#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
final_pipeline.py — финальный скрипт кросс-валидации DST-пары.

Один запуск делает всё:
  1. Зеркальный разбор родных таблиц всех DSTF-фреймов (те же вызовы
     read_map/read_table в том же порядке, что и в decode_frame библиотеки).
  2. Пере-кодирование исходного DSD родными таблицами + lossless-проверка.
  3. Сборка кросс-DFF: родная шапка data[:FIRST_DSTF] + 10x make_dstf(payload),
     патч ровно двух size-полей (FRM8 и DST).
  4. Walker-проверка границ чанков и побайтная сверка шапки с оригиналом.
  5. Если задан --bench: прогон C-бенча на кросс-DFF и сверка дампа с эталоном.

Запуск:  python3 final_pipeline.py [--bench /tmp/dst_bench]
"""
import sys, os, hashlib, subprocess, argparse

PROJ = '/tmp/p4/audio_dac_p4'
sys.path.insert(0, os.path.join(PROJ, 'tools', 'AudioTests'))
import dst_rt_lib as L

DFF  = os.path.join(PROJ, 'tools', 'testdata', 'dst-64fs44-2ch.dff')
REF  = os.path.join(PROJ, 'tools', 'testdata', 'decoded_full.dsd')
CH   = 2
SPF  = 37632          # DSD-бит на канал (NOT байты: 9408*8)
RATE = 2822400

def md5(p): return hashlib.md5(open(p, 'rb').read()).hexdigest()

def find_dst_chunk(data):
    """Настоящий чанк DST: FRTE минус 12 байт (поиск строки ненадёжен —
    в PROP лежит текст 'DST Encoded')."""
    frte = data.find(b'FRTE')
    assert frte > 0, 'FRTE не найден'
    return frte - 12

def parse_tables(payload):
    """Зеркало разбора заголовка decode_frame: те же вызовы в том же порядке."""
    b = L.BR(payload)
    assert b.get(1) == 1, 'не сжатый фрейм'
    assert b.get(1) == 1 and b.get(1) == 1 and b.get(1) == 1, 'same-seg x3'
    same_map = b.get(1)
    felems, map_fe = L.read_map(b, CH)
    assert felems is not None, 'fsets map'
    if same_map:
        pelems, map_pe = felems, list(map_fe)
    else:
        pelems, map_pe = L.read_map(b, CH)
        assert pelems is not None, 'probs map'
    half_prob = [b.get(1) for _ in range(CH)]
    rt = L.read_table(b, felems, L.FSETS_CODE_PRED, 7, 9, True, 0)
    assert rt is not None, 'fsets table'
    flen, fcoeff = rt
    rt = L.read_table(b, pelems, L.PROBS_CODE_PRED, 6, 7, False, 1)
    assert rt is not None, 'probs table'
    plen, pcoeff = rt
    return same_map, map_fe, map_pe, flen, fcoeff, plen, pcoeff, half_prob

def walker_check(data):
    """Как decode_stream бенча: прыжок 12 + size + (size & 1)."""
    off, n, cnt = data.find(b'DSTF'), len(data), 0
    assert off > 0
    while off + 12 <= n:
        if data[off:off+4] != b'DSTF':
            return cnt, False
        sz = int.from_bytes(data[off+4:off+12], 'big')
        off += 12 + sz + (sz & 1)
        cnt += 1
    return cnt, off == n

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--bench', help='путь к собранному /tmp/dst_bench')
    args = ap.parse_args()
    # самонастройка: путь к бенчу по умолчанию — от местоположения скрипта
    if not args.bench:
        _here = os.path.dirname(os.path.abspath(__file__))  # .../tools/AudioTests
        _cand = os.path.join(_here, "..", "dst_bench")       # .../tools/dst_bench
        args.bench = os.path.abspath(_cand) if os.path.exists(_cand) else '/tmp/dst_bench'

    data = open(DFF, 'rb').read()
    ref  = open(REF, 'rb').read()
    assert len(ref) == 94080, 'эталон: ожидалось 94080 байт'

    # --- 1. фреймы из DFF ---
    dst_off = find_dst_chunk(data)
    frte = data.find(b'FRTE')
    body = data[frte+12+6:]                  # FRTE payload = 6 байт
    frames = L.extract_dstf_frames(body)
    print(f'DST chunk @0x{dst_off:X}, FRTE @0x{frte:X}, фреймов: {len(frames)}')
    assert len(frames) == 10, 'ожидалось 10 фреймов'

    # --- 2. пере-кодирование родными таблицами + lossless ---
    payloads, total_in, total_out = [], 0, 0
    for i, fr in enumerate(frames):
        dsd, err = L.decode_frame(fr, CH, SPF)
        assert dsd is not None, f'фрейм {i}: decode {err}'
        same_map, map_fe, map_pe, flen, fcoeff, plen, pcoeff, half = parse_tables(fr)
        spec = L.FrameSpec(CH, SPF, RATE, same_map, map_fe, map_pe,
                           flen, fcoeff, [False]*len(flen),
                           plen, pcoeff, [False]*len(plen), half)
        payload = L.encode_frame(spec, dsd)
        assert payload is not None, f'фрейм {i}: encode fail'
        dsd2, err2 = L.decode_frame(payload, CH, SPF)
        assert dsd2 == dsd, f'фрейм {i}: lossless FAIL'
        pad = len(payload) & 1
        total_in += 9408; total_out += len(payload)
        print(f'фрейм {i}: 9408 -> {len(payload)} Б ({len(payload)/9408:.3f}), lossless OK')
        payloads.append(payload)
    print(f'итого: {total_out}/{total_in} = {total_out/total_in:.3f} (сжатие {100-100*total_out/total_in:.1f}%)')

    # --- 3. сборка кросс-DFF ---
    first = data.find(b'DSTF')
    assert first == 148, f'первый DSTF @ {first}, ожидался 148'
    out = bytearray(data[:first])
    for p in payloads:
        out += L.make_dstf(p)
    dst_size = 18 + sum(12 + len(p) + (len(p) & 1) for p in payloads)
    out[4:12]    = (len(out) - 12).to_bytes(8, 'big')   # FRM8
    out[dst_off+4:dst_off+12] = dst_size.to_bytes(8, 'big')  # DST
    with open('cross.dff', 'wb') as f: f.write(bytes(out))
    print(f'cross.dff: {len(out)} Б (оригинал {len(data)}), DST size {dst_size}')

    # --- 4. walker + шапка ---
    cnt, ok_end = walker_check(bytes(out))
    print(f'walker: {cnt}/10 фреймов, конец файла: {"OK" if ok_end else "FAIL"}')
    assert cnt == 10 and ok_end
    diffs = [(i, data[i], out[i]) for i in range(first) if data[i] != out[i]]
    print('отличия шапки:', [(hex(i), hex(a), hex(b)) for i, a, b in diffs])
    assert all(4 <= i < 12 or dst_off <= i < dst_off+12 for i, _, _ in diffs), 'патчены только size-поля'

    # --- 5. C-бенч ---
    if args.bench:
        r = subprocess.run([args.bench, 'cross.dff', '--dsd', '/tmp/cross_out.dsd'],
                           capture_output=True, text=True)
        print(r.stdout.strip())
        m = md5('/tmp/cross_out.dsd'); refm = md5(REF)
        print(f'дамп: MD5 {m} | эталон: {refm} | {"ПОБАЙТНО OK" if m == refm else "MISMATCH"}')
        assert m == refm
        print('\nВЕРДИКТ: кросс-валидация закрыта (ok=10, дамп == эталон)')

if __name__ == '__main__':
    main()

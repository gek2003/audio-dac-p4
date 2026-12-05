#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
cut_and_verify.py — конвейер для реального SACD/DSD256 материала:
1) разбор шапки (dst_walk); 2) обрезка dsd_trimmer'ом до заданного размера;
3) сборка C-бенча (если нет); 4) контрольный декод обрезка; 5) MD5 дампа и
сверка с эталоном decoded_full.dsd (если вход — эталонный файл целиком).

Использование:
    python cut_and_verify.py input.dff [размер_МБ=50] [output.dff]
Выход: обрезанный файл + дамп DSD рядом (output_base.dsd).
"""
import sys, os, subprocess, hashlib

HERE = os.path.dirname(os.path.abspath(__file__))   # .../tools
def _bench_path():
    cand = os.path.join(HERE, 'dst_bench')
    return cand if os.path.exists(cand) else '/tmp/dst_bench'

def md5(p):
    h = hashlib.md5()
    with open(p, 'rb') as f:
        for b in iter(lambda: f.read(1 << 20), b''): h.update(b)
    return h.hexdigest()

def build_bench():
    bp = _bench_path()
    if os.path.exists(bp): return bp
    cmd = f'gcc -O2 -I{HERE} -I{HERE}/bench_stubs -I{os.path.join(HERE,"..","main")} ' \
          f'{HERE}/dst_bench.c {os.path.join(HERE,"..","main","dst_dec.c")} -o {bp} -lm'
    r = subprocess.run(cmd, shell=True, capture_output=True, text=True)
    if r.returncode != 0:
        print('СБОРКА БЕНЧА УПАЛА:'); print(r.stderr[-2000:]); sys.exit(1)
    print('бенч собран:', bp)
    return bp

def main():
    ap = sys.argv[1] if len(sys.argv) > 1 else None
    if not ap:
        print(__doc__); sys.exit(0)
    mb = int(float(sys.argv[2]) * 1000 * 1000) if len(sys.argv) > 2 else 50 * 1000 * 1000
    out = sys.argv[3] if len(sys.argv) > 3 else '/tmp/cut_out.dff'
    base, _ = os.path.splitext(out); dump = base + '.dsd'

    print('=== 1. Разбор исходника ===')
    subprocess.run([sys.executable, os.path.join(HERE, 'dst_walk.py'), ap])

    print('=== 2. Обрезка ===')
    import dsd_trimmer
    head = open(ap, 'rb').read(4)
    if head == b'FRM8':
        r = dsd_trimmer.trim_dff(ap, out, mb)
        n, dl, nfr = dsd_trimmer._verify_dff(out)
        print(f'DFF: {os.path.getsize(out)} байт, чанков {n}, фреймов {nfr}'
              + (f', kept={r}' if isinstance(r, int) else f', dsd {dl}'))
    elif head == b'DSD ':
        r = dsd_trimmer.trim_dsf(ap, out, mb)
        sc, dl = dsd_trimmer._verify_dsf(out)
        print(f'DSF: {os.path.getsize(out)} байт, sample_count {sc}, data {dl}')
    else:
        print(f'магия {head.hex()} — не DFF/DSF (возможно, кусок SACD-ISO)'); sys.exit(1)

    print('=== 3. Контрольный декод ===')
    bp = build_bench()
    r = subprocess.run([bp, out, '--dsd', dump], capture_output=True, text=True)
    print(r.stdout, r.stderr)

    print('=== 4. Итоги ===')
    if os.path.exists(dump):
        dm = md5(dump)
        print('дамп:', dump, os.path.getsize(dump), 'Б, MD5', dm)
        ref = os.path.join(HERE, 'testdata', 'decoded_full.dsd')
        if os.path.exists(ref):
            rm = md5(ref)
            rd = open(ref, 'rb').read(); cd = open(dump, 'rb').read()
            if rm == dm:
                print('дамп ПОБАЙТНО = эталон (полный матч)')
            elif len(cd) <= len(rd) and rd[:len(cd)] == cd:
                print(f'дамп = ПРЕФИКС эталона ({len(cd)}/{len(rd)} Б)')
            else:
                print('дамп ОТЛИЧАЕТСЯ от эталона')

if __name__ == '__main__':
    main()

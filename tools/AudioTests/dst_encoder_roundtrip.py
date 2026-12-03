#!/usr/bin/env python3
"""dst_encoder_roundtrip.py — драйвер раундтрип-тестов DST-энкодера.

Три кейса: энкодер из dst_rt_lib.py -> сжатый фрейм -> декодер
(Python-порт и, при наличии собранного C-харнесса, эталонный dst_dec.c)
-> побайтная сверка с исходным DSD.

Запуск:
  python3 dst_encoder_roundtrip.py [--c-harness путь/до/dst_rt_harness]
                                   [--out rt_cases.bin]
"""
import argparse
import os
import struct
import subprocess
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from dst_rt_lib import (FrameSpec, encode_frame, decode_frame,
                        make_dstf, extract_dstf_frames,
                        dsd_interleave_random)

SAMPLES = 37632
RATE = 2822400

_F16 = [-3, 5, -7, 11, -13, 17, -19, 23, -29, 31, -37, 41, -43, 47, -53, 59]
_P16 = [1, 2, 3, 5, 8, 13, 21, 34, 55, 89, 100, 110, 120, 126, 64, 32]
_F48 = _F16 + [3, -5, 7, -11, 13, -17, 19, -23, 29, -31, 37, -41, 43, -47, 53, -59,
               -2, 4, -6, 8, -10, 12, -14, 16, -18, 20, -22, 24, -26, 28, -30, 32]
_P32 = _P16 + [1, 2, 3, 5, 8, 13, 21, 34, 55, 89, 100, 110, 120, 126, 64, 32]


def case1():
    ch = 2
    spec = FrameSpec(ch, SAMPLES, RATE, True, [0] * ch, [0] * ch,
                     [16], [list(_F16)], [None],
                     [16], [list(_P16)], [None],
                     [0] * ch)
    return spec, dsd_interleave_random(ch, SAMPLES, 42)


def case2():
    ch = 6
    spec = FrameSpec(ch, SAMPLES, RATE, True, [0] * ch, [0] * ch,
                     [48], [list(_F48)], [None],
                     [32], [list(_P32)], [None],
                     [0] * ch)
    return spec, dsd_interleave_random(ch, SAMPLES, 7)


def case3():
    ch = 6
    spec = FrameSpec(ch, SAMPLES, RATE, False,
                     [0, 1, 0, 1, 0, 1], [0, 0, 1, 1, 0, 0],
                     [16, 48], [list(_F16), list(_F48)], [None, 1],
                     [16, 32], [list(_P16), list(_P32)], [None, 0],
                     [1, 0, 0, 0, 0, 0])
    return spec, dsd_interleave_random(ch, SAMPLES, 99)


CASES = [case1, case2, case3]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--c-harness', default=None)
    ap.add_argument('--out', default=None)
    args = ap.parse_args()
    here = os.path.dirname(os.path.abspath(__file__))
    out = args.out or os.path.join(here, 'rt_cases.bin')

    ok = 0
    blob = bytearray()
    for idx, fn in enumerate(CASES, 1):
        spec, dsd = fn()
        frame = encode_frame(spec, dsd)
        if frame is None:
            print('case %d: FAIL (encode: empty interval)' % idx)
            continue
        # контейнерный раундтрип: DSTF-чанк -> extract -> тот же фрейм
        chunks = extract_dstf_frames(make_dstf(frame))
        if len(chunks) != 1 or chunks[0] != frame:
            print('case %d: FAIL (dstf container)' % idx)
            continue
        dec, err = decode_frame(frame, spec.channels, spec.samples_per_frame)
        if err:
            print('case %d: FAIL (decode: %s)' % (idx, err))
            continue
        if dec != dsd:
            print('case %d: FAIL (mismatch)' % idx)
            continue
        ok += 1
        print('case %d: PASS, frame = %d bytes' % (idx, len(frame)))
        blob += struct.pack('<IIII', spec.channels, spec.samples_per_frame,
                            len(frame), len(dsd))
        blob += frame + dsd
    print('python roundtrip: %d/%d PASS' % (ok, len(CASES)))

    with open(out, 'wb') as f:
        f.write(bytes(blob))
    print('rt_cases.bin written: %d bytes' % len(blob))

    if args.c_harness:
        r = subprocess.run([args.c_harness, out], capture_output=True, text=True)
        sys.stdout.write(r.stdout)
        if r.stderr:
            sys.stderr.write(r.stderr)
        sys.exit(r.returncode)
    sys.exit(0 if ok == len(CASES) else 1)


if __name__ == '__main__':
    main()

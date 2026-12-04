#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
dst_walk.py — анализатор DFF (DSDIFF) и DSF: шапка, чанки, статистика
DST-фреймов. Понимает SACD-разкладку (фреймы внутри чанка 'DST ', FRTE =
u32 счётчик + u16 частота, чётный паддинг IFF) и топ-левел DSTF.

Улучшения: честный разбор CMPR (код сжатия + версия + комментарий),
расшифровка fs в имя ставки (DSD64/128/256/512, 44.1k и 48k семейства),
пометка «обрезан по EOF» с фактическими размерами.

Использование:
    python dst_walk.py file.dff [file2.dsf ...]
"""
import sys, struct, os

def _pad(size): return size & 1

DSD_RATES = {
    2822400:  'DSD64',
    3072000:  'DSD64 (48k-семейство)',
    5644800:  'DSD128',
    6144000:  'DSD128 (48k-семейство)',
    11289600: 'DSD256',
    12288000: 'DSD256 (48k-семейство)',
    22579200: 'DSD512',
    24576000: 'DSD512 (48k-семейство)',
}

def fs_name(fs):
    if fs in DSD_RATES:
        return DSD_RATES[fs]
    for base in (44100, 48000):
        if fs % base == 0:
            return f'DSD×{fs // base}'
    return f'нестандартная ставка'

def _chunks(d, pos, end, top=False):
    """Итератор по чанкам. Обрезанный по EOF хвост поджимается с пометкой."""
    while pos + 12 <= end:
        name = d[pos:pos + 4]
        size = int.from_bytes(d[pos + 4:pos + 12], 'big')
        trunc = pos + 12 + size > end
        if trunc:
            print(f'   ВНИМАНИЕ: файл обрезан по EOF: чанк {name.decode("latin1")} '
                  f'заявляет {size} Б, фактически {end - pos - 12} Б')
            size = end - pos - 12
        yield name, pos + 12, size, pos
        pos += 12 + size + _pad(size)

def _cmpr(off, size, d):
    """Честный разбор CMPR: тело = 4 Б код + u8 версия + NUL-терминированный комментарий
    (наблюдение на реальном SACD-файле: код='DSD ', ver=0x0f, "not compressed")."""
    if size < 5:
        print(f'        CMPR: слишком короткий ({size} Б)'); return
    code = d[off:off + 4].decode('latin1')
    ver = d[off + 4]
    comment = d[off + 5:off + size].split(b'\x00')[0].decode('latin1', 'replace')
    print(f'        сжатие: код={code!r} ver={ver} "{comment}"')

def walk_dff(path):
    d = open(path, 'rb').read()
    print(f'== {path} ({len(d)} байт)')
    if d[:4] != b'FRM8':
        print('   не FRM8, первые 16 байт:', d[:16].hex()); return
    print(f'   FRM8 form={d[12:16]!r}')
    ch = fs = None; frames = []; dsd_size = 0; truncated = False
    for name, off, size, dstart in _chunks(d, 16, len(d), top=True):
        print(f'   {dstart:10d} {name.decode("latin1"):5s} size={size}')
        if name == b'PROP':
            form = d[off:off+4].decode('latin1', 'replace')
            print(f'        PROP form={form!r}, внутренние чанки:')
            for iname, ioff, isize, _ in _chunks(d, off + 4, off + size):
                extra = ''
                if iname == b'FS  ' and isize >= 4:
                    fs = int.from_bytes(d[ioff:ioff+4], 'big')
                    extra = f' fs={fs} ({fs_name(fs)})'
                print(f'        inner {iname.decode("latin1"):5s} size={isize}{extra}')
        elif name == b'CMPR':
            _cmpr(off, size, d)
        elif name == b'CHNL' and size >= 2:
            ch = int.from_bytes(d[off:off+2], 'big'); print(f'        каналов: {ch}')
        elif name == b'DST ':
            for iname, ioff, isize, _ in _chunks(d, off, off + size):
                if iname == b'FRTE' and isize >= 6:
                    n = int.from_bytes(d[ioff:ioff+4], 'big')
                    fr = int.from_bytes(d[ioff+4:ioff+6], 'big')
                    print(f'        FRTE: счётчик={n} частота={fr}')
                elif iname == b'DSTF':
                    frames.append((ioff, isize))
        elif name == b'DSD ':
            dsd_size = size
    if frames:
        sizes = [s for _, s in frames]
        print(f'   DST-фреймов: {len(sizes)}, размер {min(sizes)}..{max(sizes)} Б,'
              f' суммарно {sum(sizes)}')
        first = frames[0][0]
        print(f'   первый фрейм @ {first}, начало: {d[first:first+8].hex()}'
              f' (bit7=0 несжатый / 1 сжатый)')
    if dsd_size:
        print(f'   сырой DSD: {dsd_size} Б ({dsd_size/1e6:.1f} МБ)')
    if fs:
        print(f'   sample rate: {fs} Гц ({fs_name(fs)})')
    if ch is not None:
        print(f'   каналов: {ch}')
    return ch, fs, frames, dsd_size

def walk_dsf(path):
    d = open(path, 'rb').read()
    print(f'== {path} ({len(d)} байт)')
    if d[:4] != b'DSD ' or d[12:16] != b'fmt ':
        print('   не DSF, первые 16 байт:', d[:16].hex()); return
    fmt = d[24:76]
    version, fmtid, chtype, ch, fs, bps = struct.unpack_from('<6I', fmt, 0)
    sample_count = struct.unpack_from('<Q', fmt, 24)[0]
    block = struct.unpack_from('<I', fmt, 32)[0]
    print(f'   версия={version} format_id={fmtid} (0=DSD raw, 1=DST)'
          f' каналов={ch} fs={fs} ({fs_name(fs)}) бит={bps}')
    print(f'   sample_count={sample_count} блок={block}')
    if d[76:80] == b'data':
        data_size = int.from_bytes(d[80:88], 'little')
        avail = len(d) - 88
        if data_size > avail:
            print(f'   ВНИМАНИЕ: файл обрезан по EOF: data заявляет {data_size} Б,'
                  f' фактически {avail} Б')
            data_size = avail
        print(f'   data: {data_size} Б ({data_size/1e6:.1f} МБ)')
    return fmtid, ch, fs

if __name__ == '__main__':
    if len(sys.argv) < 2:
        print(__doc__); sys.exit(0)
    for p in sys.argv[1:]:
        head = open(p, 'rb').read(4)
        if head == b'FRM8': walk_dff(p)
        elif head == b'DSD ': walk_dsf(p)
        else:
            print(f'== {p}: магия {head.hex()} — не DFF/DSF (возможно, кусок SACD-ISO)')

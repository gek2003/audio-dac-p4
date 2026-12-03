#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
dsd_trimmer.py — обрезка DFF (DSDIFF) и DSF до заданного размера, с корректной
правкой заголовков (размеры чанков, счётчик DST-фреймов, sample count).
Пригодно для подготовки тестовых фрагментов Super Hity (DFF, DSD256) и DSF
из sacd_extract. Обрезка идёт по границе интерливинга (кратна числу каналов),
поток остаётся валидным до конца обрезанного фрагмента.

Использование:
    python dsd_trimmer.py input.dff output.dff 50      # 50 МБ (десятичных)
    python dsd_trimmer.py input.dsf output.dsf 50
"""
import sys, struct

def _err(msg):
    print('ОШИБКА:', msg); sys.exit(1)

# ---------- DFF (FRM8-контейнер, big-endian, 64-бит размеры) ----------
def _dff_chunks(d):
    if d[:4] != b'FRM8':
        return None
    pos, end = 16, len(d)   # после FRM8(4) + size(8) + formtype(4)
    while pos + 12 <= end:
        name = d[pos:pos + 4]
        size = int.from_bytes(d[pos + 4:pos + 12], 'big')
        yield name, pos + 12, size
        pos += 12 + size

def trim_dff(src, dst, target_bytes):
    d = open(src, 'rb').read()
    if d[:4] != b'FRM8':
        _err('это не DFF (нет FRM8)')
    ch = None; dsd = None; frames = []
    for name, off, size in _dff_chunks(d):
        if name == b'CHNL' and size >= 2:
            ch = int.from_bytes(d[off:off + 2], 'big')
        if name == b'DSD ':
            dsd = (off, size)
        if name == b'DSTF':
            frames.append((off, size))
        if name == b'DSD ' and frames:   # DSTF уже кончились
            break
    ch = ch or 2
    out = bytearray(d[:16])              # FRM8 + size(заглушка) + 'DSD '

    if dsd:                              # --- сырой DSD (not compressed) ---
        off, size = dsd
        cut = min((target_bytes // ch) * ch, size)
        for name, coff, csize in _dff_chunks(d):
            if name == b'DSTI':
                continue                 # индекс будет невалиден после обрезки
            if name == b'DSD ':
                out += name + cut.to_bytes(8, 'big') + d[coff:coff + cut]
                break
            out += d[coff - 12:coff + csize]
    else:                                # --- DST-фреймы ---
        if not frames:
            _err('нет ни DSD-, ни DSTF-чанков')
        kept, acc = 0, 0
        for off, size in frames:
            if acc >= target_bytes: break
            kept += 1; acc += size
        for name, coff, csize in _dff_chunks(d):
            if name == b'DSTI':
                continue
            if name == b'FRTE':
                out += name + (8 + 4).to_bytes(8, 'big') + kept.to_bytes(4, 'big')
                continue
            if name == b'DSTF':
                fi = frames.index((coff, csize))
                if fi >= kept: break
            out += d[coff - 12:coff + csize]
    out[4:12] = (len(out) - 12).to_bytes(8, 'big')
    open(dst, 'wb').write(out)
    return cut if dsd else kept

def _verify_dff(path):
    d = open(path, 'rb').read()
    assert d[:4] == b'FRM8' and d[12:16] == b'DSD ', 'шапка'
    assert int.from_bytes(d[4:12], 'big') == len(d) - 12, 'размер FRM8'
    pos, n, dsd_len = 16, 0, 0
    while pos + 12 <= len(d):
        name = d[pos:pos + 4]
        size = int.from_bytes(d[pos + 4:pos + 12], 'big')
        assert pos + 12 + size <= len(d), f'чанк {name} вылезает за EOF'
        if name == b'DSD ': dsd_len = size
        n += 1; pos += 12 + size
    assert pos == len(d), 'мусор в конце файла'
    return n, dsd_len

# ---------- DSF (little-endian) ----------
def trim_dsf(src, dst, target_bytes):
    d = open(src, 'rb').read()
    if d[:4] != b'DSD ' or d[12:16] != b'fmt ':
        _err('это не DSF (нет DSD / fmt )')
    fmt = bytearray(d[24:76])            # payload fmt-чанка, 52 байта
    version, fmtid, chtype, ch, fs, bps = struct.unpack_from('<6I', fmt, 0)
    sample_count = struct.unpack_from('<Q', fmt, 24)[0]
    block = struct.unpack_from('<I', fmt, 32)[0]
    if d[76:80] != b'data':
        _err('нет data-чанка')
    data_size = int.from_bytes(d[80:88], 'little')
    step = block * ch
    cut = min((target_bytes // step) * step, data_size)
    if bps == 8:
        new_samples = cut // ch          # байт = сэмпл
    else:
        new_samples = cut * 8 // ch      # байт = 8 DSD-сэмплов
    struct.pack_into('<Q', fmt, 24, new_samples)
    out = bytearray()
    out += d[:4] + struct.pack('<Q', 12 + 60 + 8 + cut)  # размер файла − 12
    out += d[12:48] + bytes(fmt)         # шапка fmt + правленые поля
    out += d[60:80]                      # reserved(16) + 'data' + заглушка
    out += struct.pack('<Q', cut) + d[88:88 + cut]
    open(dst, 'wb').write(out)
    return cut

def _verify_dsf(path):
    d = open(path, 'rb').read()
    assert d[:4] == b'DSD ' and d[12:16] == b'fmt ', 'шапка'
    assert int.from_bytes(d[4:12], 'little') == len(d) - 12, 'размер файла'
    fmt = d[24:76]
    sample_count = struct.unpack_from('<Q', fmt, 24)[0]
    block = struct.unpack_from('<I', fmt, 32)[0]
    ch = struct.unpack_from('<I', fmt, 12)[0]
    assert d[76:80] == b'data', 'data-чанк'
    data_size = int.from_bytes(d[80:88], 'little')
    assert data_size % (block * ch) == 0, 'data не кратна блоку'
    exp = data_size // ch if struct.unpack_from('<I', fmt, 20)[0] == 8 else data_size * 8 // ch
    assert sample_count == exp, 'sample count'
    return sample_count, data_size

if __name__ == '__main__':
    if len(sys.argv) == 4:
        src, dst, mb = sys.argv[1], sys.argv[2], int(sys.argv[3]) * 1000 * 1000
        head = open(src, 'rb').read(4)
        if head == b'FRM8':
            r = trim_dff(src, dst, mb)
            n, dl = _verify_dff(dst)
            print(f'DFF обрезан: {len(open(dst,"rb").read())} байт, чанков {n}, DSD-данных {dl}')
        elif head == b'DSD ':
            r = trim_dsf(src, dst, mb)
            sc, dl = _verify_dsf(dst)
            print(f'DSF обрезан: {len(open(dst,"rb").read())} байт, sample_count {sc}, data {dl}')
        else:
            _err(f'неизвестная магия {head!r} — это не DFF и не DSF (возможно, кусок SACD-ISO)')
    else:
        print(__doc__)

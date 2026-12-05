#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
dsd_trimmer.py — обрезка DFF (DSDIFF) и DSF до заданного размера, с корректной
правкой заголовков (размеры чанков, счётчик DST-фреймов, sample count).
Поддерживает SACD-разкладку: DST-фреймы могут лежать НЕ топ-левелом, а внутри
чанка 'DST ' (FRTE = u32 счётчик + u16 частота, DSTF-сабчанки, чётный паддинг
IFF: каждый чанк на диске дополнен до чётной длины). FRTE пересобирается под
новое число фреймов.

Защита от «нечестного куска»: если вход обрезан по EOF (например, head-кусок
от dd/PowerShell), а в шапке остались исходные размеры — триммер определяет
это, печатает «внимание: вход обрезан…» и собирает валидный DFF с правлеными
размерами вместо записи за EOF. Обрезка сырого DSD идёт по границе
интерливинга (кратна числу каналов).

Использование:
    python dsd_trimmer.py input.dff output.dff 50      # 50 МБ (десятичных)
    python dsd_trimmer.py input.dsf output.dsf 50
"""
import sys, struct

def _err(msg):
    print('ОШИБКА:', msg); sys.exit(1)

def _pad(size):
    return size & 1            # чанк на диске дополнен до чётной длины

_warned = set()

def _check_trunc(d, name, off, size):
    """Если чанк заявляет больше байт, чем есть до EOF — вернуть фактический
    размер и напечатать предупреждение (один раз на чанк). Иначе None."""
    avail = len(d) - off
    if size > avail:
        key = (name, off)
        if key not in _warned:
            _warned.add(key)
            print(f'внимание: вход обрезан по EOF: чанк {name.decode("latin1")} '
                  f'заявляет {size} Б, фактически {avail} Б — правлю размеры')
        return avail
    return None

# ---------- DFF (FRM8-контейнер, big-endian, 64-бит размеры) ----------
def _dff_chunks(d):
    """Итератор по топ-левел чанкам с учётом паддинга:
    yield (name, off_payload, size_payload, off_disk_start, disk_len).
    Обрезанные по EOF хвосты поджимаются."""
    if d[:4] != b'FRM8':
        return None
    pos, end = 16, len(d)   # после FRM8(4) + size(8) + formtype(4)
    while pos + 12 <= end:
        name = d[pos:pos + 4]
        size = int.from_bytes(d[pos + 4:pos + 12], 'big')
        real = _check_trunc(d, name, pos + 12, size)
        if real is not None:
            size = real
        dl = 12 + size + _pad(size)
        dl = min(dl, end - pos)            # последний неполный кусок не заваливаем
        yield name, pos + 12, size, pos, dl
        pos += dl

def _dst_inner(d, off, size):
    """Итератор по сабчанкам чанка DST: yield (name, off_payload, size)."""
    ip, ipend = off, off + size
    while ip + 12 <= ipend:
        iname = d[ip:ip + 4]
        isize = int.from_bytes(d[ip + 4:ip + 12], 'big')
        real = _check_trunc(d, iname, ip + 12, isize)
        if real is not None:
            isize = real
        yield iname, ip + 12, isize
        ip += 12 + isize + _pad(isize)

def trim_dff(src, dst, target_bytes):
    d = open(src, 'rb').read()
    if d[:4] != b'FRM8':
        _err('это не DFF (нет FRM8)')
    ch = None; dsd = None; dst_chunk = None; frames = []; frte_freq = None
    for name, off, size, dstart, dl in _dff_chunks(d):
        if name == b'CHNL' and size >= 2:
            ch = int.from_bytes(d[off:off + 2], 'big')
        if name == b'DSD ':
            dsd = (dstart, dl, size)
            break                      # DSD-данные идут последними
        if name == b'DST ':
            dst_chunk = (dstart, dl, size)
            for iname, ioff, isize in _dst_inner(d, off, size):
                if iname == b'FRTE':
                    frte_freq = d[ioff + 4:ioff + 6]     # u16 частота (75 fps = 0x004b)
                elif iname == b'DSTF':
                    frames.append((dstart + 12 + (ioff - off), isize))
    ch = ch or 2
    out = bytearray(d[:16])              # FRM8 + size(заглушка) + 'DSD '

    if dsd:                              # --- сырой DSD (not compressed) ---
        dstart, dl, size = dsd
        cut = min((target_bytes // ch) * ch, size)
        for name, off, csize, dstart2, dl2 in _dff_chunks(d):
            if name == b'DSTI':
                continue                 # индекс будет невалиден после обрезки
            if name == b'DSD ':
                out += name + cut.to_bytes(8, 'big') + d[off:off + cut]
                if _pad(cut): out += b'\x00'
                break
            out += d[dstart2:dstart2 + dl2]      # внешний чанк целиком (с паддингом)
    else:                                # --- DST-фреймы ---
        if not frames:
            _err('нет ни DSD-, ни DST-фреймов')
        kept, acc = 0, 0
        for _, fsize in frames:
            if acc >= target_bytes: break
            kept += 1; acc += fsize
        for name, off, csize, dstart2, dl2 in _dff_chunks(d):
            if name == b'DSTI':
                continue
            if name == b'DST ':
                inner = bytearray()
                # FRTE: тело 6 байт — u32 счётчик + u16 частота (из исходника)
                body = kept.to_bytes(4, 'big') + (frte_freq or b'\x00\x4b')
                inner += b'FRTE' + len(body).to_bytes(8, 'big') + body
                if _pad(len(body)): inner += b'\x00'
                for fi, fstart, fsize in [(i, o, s) for i, (o, s) in enumerate(frames)]:
                    if fi >= kept: break
                    frag = d[fstart - 12:fstart - 12 + 12 + fsize + _pad(fsize)]
                    inner += frag
                if _pad(len(inner)): inner += b'\x00'
                out += b'DST ' + len(inner).to_bytes(8, 'big') + inner
                continue
            out += d[dstart2:dstart2 + dl2]      # внешний чанк целиком
    out[4:12] = (len(out) - 12).to_bytes(8, 'big')
    open(dst, 'wb').write(out)
    return cut if dsd else kept

def _verify_dff(path):
    d = open(path, 'rb').read()
    assert d[:4] == b'FRM8' and d[12:16] == b'DSD ', 'шапка'
    assert int.from_bytes(d[4:12], 'big') == len(d) - 12, 'размер FRM8'
    pos, n, dsd_len, nfr = 16, 0, 0, 0
    while pos + 12 <= len(d):
        name = d[pos:pos + 4]
        size = int.from_bytes(d[pos + 4:pos + 12], 'big')
        assert pos + 12 + size <= len(d), f'чанк {name} вылезает за EOF'
        if name == b'DSD ': dsd_len = size
        if name == b'DST ':
            for iname, ioff, isize in _dst_inner(d, pos + 12, size):
                if iname == b'DSTF': nfr += 1
        n += 1; pos += 12 + size + _pad(size)
    assert pos == len(d), 'мусор в конце файла'
    return n, dsd_len, nfr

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
    real = _check_trunc(d, b'data', 88, data_size)
    if real is not None:
        data_size = real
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
            n, dl, nfr = _verify_dff(dst)
            print(f'DFF обрезан: {len(open(dst,"rb").read())} байт, чанков {n}, фреймов {nfr}')
        elif head == b'DSD ':
            r = trim_dsf(src, dst, mb)
            sc, dl = _verify_dsf(dst)
            print(f'DSF обрезан: {len(open(dst,"rb").read())} байт, sample_count {sc}, data {dl}')
        else:
            _err(f'неизвестная магия {head!r} — это не DFF и не DSF (возможно, кусок SACD-ISO)')
    else:
        print(__doc__)

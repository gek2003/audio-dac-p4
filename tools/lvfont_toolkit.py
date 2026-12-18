# -*- coding: utf-8 -*-
"""
lvfont_toolkit.py — инструменты для работы со шрифтами LVGL (lv_font_fmt_txt).

Возможности:
  * парсинг *.c файла шрифта (lv_font_conv, --format lvgl): битмапы, glyph_dsc,
    cmaps, kern-классы, шапка font_dsc;
  * RLE-декодер — точный порт rle_next/get_bits из lv_font_fmt_txt.c
    (LV_FONT_FMT_TXT_COMPRESSED, с префильтром XOR и без);
  * RLE-энкодер — точный порт lib/font/compress.js из lv_font_conv
    (SKIP=1, COLLAPSED=10, счётчик 6 бит, кламп ран > 75 -> 75);
  * round-trip проверка всех глифов (декод -> ре-энкод -> сравнение байт);
  * поиск glyph_id по кодпоинту (все типы cmap), кернинг по классам;
  * ASCII-превью глифа; экспорт массивов обратно в C-литералы.

CLI:
  python lvfont_toolkit.py roundtrip <font.c> [font2.c ...]
  python lvfont_toolkit.py dump     <font.c> <unicode_hex>   # например 0x41
  python lvfont_toolkit.py glyphid  <font.c> <unicode_hex>
"""

import os
import re
import sys

# ============================== ПАРСЕР .C ФАЙЛА ==============================

_NUM = r"-?(?:0[xX][0-9a-fA-F]+|\d+)"


def _strip_comments(text):
    if text is None:
        return ""
    text = re.sub(r"/\*.*?\*/", "", text, flags=re.S)
    text = re.sub(r"//[^\n]*", "", text)
    return text


def _array_body(src, name):
    """Тело массива `NAME[] = { ... };` (сбалансированные скобки)."""
    m = re.search(r"\b" + re.escape(name) + r"\s*\[\s*\]\s*=\s*\{", src)
    if not m:
        return None
    i = m.end()
    depth, j = 1, i
    while depth > 0 and j < len(src):
        c = src[j]
        if c == "{":
            depth += 1
        elif c == "}":
            depth -= 1
        j += 1
    return src[i:j - 1]


def _named_arrays(src):
    """Все `static const TYPE NAME[] = { ... };` -> {name: [int, ...]}."""
    out = {}
    for m in re.finditer(r"(?:static\s+)?const\s+(?:lv_font_fmt_txt_)?"
                         r"u?int(8|16|32)_t\s+(\w+)\s*\[\s*\]\s*=\s*\{", src):
        width, name = m.group(1), m.group(2)
        i = m.end()
        depth, j = 1, i
        while depth > 0 and j < len(src):
            c = src[j]
            if c == "{":
                depth += 1
            elif c == "}":
                depth -= 1
            j += 1
        body = _strip_comments(src[i:j - 1])
        out[name] = [int(v, 0) for v in re.findall(_NUM, body)]
    return out


class Font:
    def __init__(self):
        self.path = None
        self.source = None          # исходный текст .c
        self.name = None            # имя lv_font_t (ui_font_ru_16 и т.п.)
        self.bpp = 4
        self.bitmap_format = None   # строка LV_FONT_FMT_TXT_...
        self.prefilter = False      # True для LV_FONT_FMT_TXT_COMPRESSED
        self.kern_scale = 16
        self.kern_classes = None
        self.bitmap = b""           # bytes
        self.glyph_dsc = []         # [ {bitmap_index, adv_w, box_w, box_h, ofs_x, ofs_y}, ... ]
        self.cmaps = []             # [ {range_start, range_length, glyph_id_start,
                                    #    unicode_list(name|None), glyph_id_ofs_list(name|None),
                                    #    list_length, type}, ... ]
        self.arrays = {}            # все именованные массивы из файла

    # ---------- работа с глифами ----------

    def seg_len(self, gid):
        """Длина сегмента битмапа глифа gid."""
        idx = [g["bitmap_index"] for g in self.glyph_dsc]
        start = idx[gid]
        end = idx[gid + 1] if gid + 1 < len(idx) else len(self.bitmap)
        return end - start

    def seg(self, gid):
        return self.bitmap[self.glyph_dsc[gid]["bitmap_index"]:
                           self.glyph_dsc[gid]["bitmap_index"] + self.seg_len(gid)]

    def glyph_pixels(self, gid):
        """Декодированные пиксели глифа: список строк (0..2**bpp-1)."""
        g = self.glyph_dsc[gid]
        vals = rle_decode(self.seg(gid), g["box_w"], g["box_h"], self.bpp,
                          prefilter=self.prefilter, in_len=self.seg_len(gid))
        return vals

    def find_glyph(self, unicode):
        """glyph_id по кодпоинту (порт get_glyph_dsc_id). 0 = не найден."""
        for cm in self.cmaps:
            rcp = unicode - cm["range_start"]
            if not (0 <= rcp < cm["range_length"]):
                continue
            t = cm["type"]
            if t.endswith("FORMAT0_TINY"):
                return cm["glyph_id_start"] + rcp
            if t.endswith("FORMAT0_FULL"):
                # gid_ofs_list[rcp] == 0 вне первой позиции = пропуск
                ofs = self.arrays[cm["glyph_id_ofs_list"]][rcp]
                if ofs == 0 and rcp != 0:
                    continue
                return cm["glyph_id_start"] + ofs
            if t.endswith("SPARSE_TINY") or t.endswith("SPARSE_FULL"):
                ul = self.arrays[cm["unicode_list"]]
                # bsearch: значения = rcp
                import bisect
                i = bisect.bisect_left(ul, rcp)
                if i < len(ul) and ul[i] == rcp:
                    if t.endswith("SPARSE_FULL"):
                        gid = cm["glyph_id_start"] + self.arrays[cm["glyph_id_ofs_list"]][i]
                    else:
                        gid = cm["glyph_id_start"] + i
                    return gid
            continue
        return 0

    def kern_value(self, gid_left, gid_right):
        """Кернинг по классам (lv_font_fmt_txt_kern_classes_t)."""
        if self.kern_classes is None:
            return 0
        kd = self.kern_classes
        left = self.arrays[kd["left_class_mapping"]][gid_left] if isinstance(
            kd["left_class_mapping"], str) and gid_left < len(self.arrays[kd["left_class_mapping"]]) else 0
        right = self.arrays[kd["right_class_mapping"]][gid_right] if isinstance(
            kd["right_class_mapping"], str) and gid_right < len(self.arrays[kd["right_class_mapping"]]) else 0
        if left > 0 and right > 0:
            vals = self.arrays[kd["class_pair_values"]]
            return vals[(left - 1) * kd["right_class_cnt"] + (right - 1)]
        return 0


def parse_font(path):
    f = Font()
    f.path = path
    src = open(path, encoding="utf-8", errors="replace").read()
    f.source = src
    f.name = (re.search(r"lv_font_t\s+(\w+)\s*=", src) or [None, None])[1]
    f.arrays = _named_arrays(src)

    body = _strip_comments(_array_body(src, "glyph_bitmap"))
    f.bitmap = bytes(int(v, 0) for v in re.findall(_NUM, body)) if body else b""

    body = _array_body(src, "glyph_dsc")
    for entry in re.findall(r"\{([^{}]*)\}", _strip_comments(body)):
        d = {k: int(v, 0)
             for k, v in re.findall(r"\.(\w+)\s*=\s*(" + _NUM + r")", entry)}
        f.glyph_dsc.append(d)

    body = _array_body(src, "cmaps")
    for entry in re.findall(r"\{([^{}]*)\}", _strip_comments(body)):
        d = {}
        for k, v in re.findall(r"\.(\w+)\s*=\s*([^,\n}]+)", entry):
            d[k.strip()] = v.strip()
        d["range_start"] = int(d["range_start"], 0)
        d["range_length"] = int(d["range_length"], 0)
        d["glyph_id_start"] = int(d["glyph_id_start"], 0)
        d["list_length"] = int(d["list_length"], 0)
        for k in ("unicode_list", "glyph_id_ofs_list"):
            d[k] = None if d[k] == "NULL" else d[k]
        f.cmaps.append(d)

    m = re.search(r"lv_font_fmt_txt_dsc_t\s+\w+\s*=\s*\{(.*?)\};", src, re.S)
    if m:
        h = _strip_comments(m.group(1))
        bpp = re.search(r"\.bpp\s*=\s*(" + _NUM + r")", h)
        bf = re.search(r"\.bitmap_format\s*=\s*(\w+)", h)
        ks = re.search(r"\.kern_scale\s*=\s*(" + _NUM + r")", h)
        kc = re.search(r"\.kern_classes\s*=\s*(\w+)", h)
        f.bpp = int(bpp.group(1), 0) if bpp else 4
        f.bitmap_format = bf.group(1) if bf else "LV_FONT_FMT_TXT_PLAIN"
        f.prefilter = (f.bitmap_format == "LV_FONT_FMT_TXT_COMPRESSED")
        f.kern_scale = int(ks.group(1), 0) if ks else 16
        # В font_dsc: .kern_dsc = &NAME (имя структуры), .kern_classes = 0|1 (флаг)
        kdsc = re.search(r"\.kern_dsc\s*=\s*&?(\w+)", h)
        is_kc = kc and kc.group(1) != "0" and kc.group(1) != "NULL"
        if kdsc and is_kc:
            km = re.search(r"lv_font_fmt_txt_kern_classes_t\s+" + re.escape(kdsc.group(1)) +
                           r"\s*=\s*\{(.*)\};", src, re.S)
            kd = {}
            if km:
                for k, v in re.findall(r"\.(\w+)\s*=\s*([^,\n}]+)", _strip_comments(km.group(1))):
                    kd[k.strip()] = v.strip()
                kd["left_class_cnt"] = int(kd["left_class_cnt"], 0)
                kd["right_class_cnt"] = int(kd["right_class_cnt"], 0)
                for k in ("class_pair_values", "left_class_mapping", "right_class_mapping"):
                    kd[k] = None if kd.get(k) == "NULL" else kd.get(k)
            f.kern_classes = kd
    return f


# ============================== RLE (декодер) ==============================
# Порт lv_font_fmt_txt.c: get_bits + rle_next + decompress.

SINGLE, REPEATED, COUNTER = 0, 1, 2

_OPA_TABLES = {
    2: [0, 85, 170, 255],
    3: [0, 36, 73, 109, 146, 182, 218, 255],
    4: [0, 17, 34, 51, 68, 85, 102, 119,
        136, 153, 170, 187, 204, 221, 238, 255],
}


def get_bits(data, in_len, bit_pos, ln):
    mask = (1 << ln) - 1
    byte_pos = bit_pos >> 3
    bit_pos &= 7
    if in_len != 0 and byte_pos >= in_len:
        return 0
    if bit_pos + ln > 8:
        if in_len != 0 and byte_pos + 1 >= in_len:
            return 0
        in16 = (data[byte_pos] << 8) + data[byte_pos + 1]
        return (in16 >> (16 - bit_pos - ln)) & mask
    return (data[byte_pos] >> (8 - bit_pos - ln)) & mask


def rle_next_all(data, n, bpp, in_len):
    """Порт rle_next: ровно n значений (0..2**bpp-1)."""
    out = []
    rdp, prev_v, count, state = 0, 0, 0, SINGLE
    for _ in range(n):
        if state == SINGLE:
            ret = get_bits(data, in_len, rdp, bpp)
            if rdp != 0 and prev_v == ret:
                count, state = 0, REPEATED
            prev_v, rdp = ret, rdp + bpp
        elif state == REPEATED:
            v = get_bits(data, in_len, rdp, 1)
            count += 1
            rdp += 1
            if v == 1:
                ret = prev_v
                if count == 11:
                    count = get_bits(data, in_len, rdp, 6)
                    rdp += 6
                    if count != 0:
                        state = COUNTER
                    else:  # счётчик 0 = конец повтора, читаем новое значение
                        ret = get_bits(data, in_len, rdp, bpp)
                        prev_v, rdp, state = ret, rdp + bpp, SINGLE
            else:
                ret = get_bits(data, in_len, rdp, bpp)
                prev_v, rdp, state = ret, rdp + bpp, SINGLE
        else:
            ret = prev_v
            count -= 1
            if count == 0:
                ret = get_bits(data, in_len, rdp, bpp)
                prev_v, rdp, state = ret, rdp + bpp, SINGLE
        out.append(ret)
    return out


def unfilter(vals, w, h):
    """Обратный префильтр: raw[y] = pf[y] ^ raw[y-1]."""
    rows = []
    prev = None
    for y in range(h):
        row = vals[y * w:(y + 1) * w]
        if prev is None:
            rows.append(list(row))
        else:
            rows.append([row[x] ^ prev[x] for x in range(w)])
        prev = rows[-1]
    return rows


def rle_decode(data, w, h, bpp, prefilter=True, in_len=None):
    """Декод сегмента в строки пикселей (сырые значения 0..2**bpp-1)."""
    if in_len is None:
        in_len = len(data)
    vals = rle_next_all(data, w * h, bpp, in_len)
    return unfilter(vals, w, h) if prefilter else [vals[y*w:(y+1)*w] for y in range(h)]


# ============================== RLE (энкодер) ==============================
# Порт lib/font/compress.js из lv_font_conv.

RLE_SKIP_COUNT = 1
RLE_BIT_COLLAPSED_COUNT = 10
RLE_COUNTER_BITS = 6
RLE_COUNTER_MAX = (1 << RLE_COUNTER_BITS) - 1
RLE_MAX_REPEATS = RLE_COUNTER_MAX + RLE_BIT_COLLAPSED_COUNT + 1  # 74


def _prefilter(rows):
    """pf[y] = raw[y] ^ raw[y-1]; первая строка без изменений."""
    out = []
    prev = None
    for row in rows:
        if prev is None:
            out.append(list(row))
        else:
            out.append([row[x] ^ prev[x] for x in range(len(row))])
        prev = row
    return out


def compress_rle(pixels, bpp):
    """RLE-энкодер, бит-в-бит совпадающий с lv_font_conv (compress.js)."""
    SKIP, COLLAPSED, CBITS = RLE_SKIP_COUNT, RLE_BIT_COLLAPSED_COUNT, RLE_COUNTER_BITS
    max_rep = RLE_COUNTER_MAX + COLLAPSED + 1  # 74

    items = []  # (value, bit_width)
    n, offset = len(pixels), 0
    while offset < n:
        p = pixels[offset]
        same = 1
        while offset + same < n and pixels[offset + same] == p:
            same += 1
        if same > max_rep + SKIP:  # кламп: 75
            same = max_rep + SKIP
        offset += same

        if same <= SKIP:
            items.append((p, bpp))
            continue
        items.append((p, bpp))     # head
        same -= SKIP
        if same <= COLLAPSED:      # ран 2..11: value, (n-2) единиц, ноль
            items.append((p, bpp))
            for i in range(same):
                items.append((1, 1) if i < same - 1 else (0, 1))
            continue
        same -= COLLAPSED + 1      # ран >= 12: value, 11 единиц, счётчик n-12
        items.append((p, bpp))
        for _ in range(COLLAPSED + 1):
            items.append((1, 1))
        items.append((same, CBITS))

    acc, bits, res = 0, 0, bytearray()
    for val, ln in items:
        acc = (acc << ln) | (val & ((1 << ln) - 1))
        bits += ln
        while bits >= 8:
            bits -= 8
            res.append((acc >> bits) & 0xFF)
    if bits:
        res.append((acc << (8 - bits)) & 0xFF)
    return bytes(res)


def encode_glyph(rows, bpp, prefilter=True):
    """prefilter -> RLE. rows: список строк пикселей."""
    flat = [p for row in _prefilter(rows) if True for p in row] if prefilter \
        else [p for row in rows for p in row]
    return compress_rle(flat, bpp)


# ============================== ВСПОМОГАТЕЛЬНОЕ ==============================

def ascii_preview(rows, charset=" .:-=+*#%@"):
    mx = max((max(r) for r in rows), default=0)
    if mx == 0:
        return "\n".join(" " * len(rows[0]) for _ in rows)
    chars = charset[:max(2, min(len(charset), mx + 1))]
    return "\n".join("".join(chars[min(p, len(chars) - 1) * (len(chars) - 1) // max(mx, 1)]
                             for p in row) for row in rows)


def to_c_bytes(data, per_line=16, indent="    "):
    """bytes -> C-литерал с переносами (в стиль lv_font_conv)."""
    hexs = ["0x%02x" % b for b in data]
    lines = []
    for i in range(0, len(hexs), per_line):
        lines.append(indent + ", ".join(hexs[i:i + per_line]) + ("," if i + per_line < len(hexs) else ""))
    return "\n".join(lines)


def roundtrip(path, verbose=True):
    """Декод каждого глифа -> ре-энкод -> сравнение с оригиналом."""
    f = parse_font(path)
    total = ok = 0
    bad = []
    for gid in range(len(f.glyph_dsc)):
        g = f.glyph_dsc[gid]
        w, h = g["box_w"], g["box_h"]
        seg = f.seg(gid)
        if len(seg) == 0:
            ok += 1
            continue
        rows = rle_decode(seg, w, h, f.bpp, prefilter=f.prefilter, in_len=len(seg))
        flat = [p for row in rows for p in row]
        re_enc = compress_rle(flat, f.bpp) if not f.prefilter else \
            compress_rle([p for row in _prefilter(rows) for p in row], f.bpp)
        total += 1
        if re_enc == seg:
            ok += 1
        else:
            bad.append((gid, len(seg), len(re_enc)))
    if verbose:
        print("%-28s bpp=%d fmt=%s glyphs=%d bitmap=%d  roundtrip: %d/%d ok%s" % (
            os.path.basename(path), f.bpp, f.bitmap_format.replace("LV_FONT_FMT_TXT_", ""),
            len(f.glyph_dsc), len(f.bitmap), ok, total,
            "" if not bad else "  BAD: " + ", ".join("%d(%d->%d)" % b for b in bad[:8])))
    return not bad, bad



# ============================== САМОПРОВЕРКА ==============================
# Золотые векторы из lv_font_conv/test/font/test_compress.js.

_GOLDEN = [
    ("pass through bpp=8", [0x1, 0x2, 0x3, 0x2], 8,
     bytes([0x1, 0x2, 0x3, 0x2])),
    ("pass through bpp=4", [0x1, 0x2, 0x3, 0x2], 4,
     bytes([0x12, 0x32])),
    ("pass through bpp=3", [0xFF, 0xF1, 0xFF], 3,
     bytes([0xE7, 0x80])),
    ("collapse to bit", [0x1, 0x3, 0x3, 0x3, 0x1], 4,
     bytes([0b00010011, 0b00111000, 0b01000000])),
    ("collapse 10+ repeats with counter", [0] * 14 + [0b11], 2,
     bytes([0b00001111, 0b11111110, 0b00010110])),
    ("split repeats if counter overflows", [0] * 76 + [3], 2,
     bytes([0b00001111, 0b11111111, 0b11111001, 0b10000000])),
]


def selftest(verbose=True):
    """Энкодер vs золотые векторы; декодер vs обратная сборка каждого вектора."""
    ok = True
    for name, data, bpp, expected in _GOLDEN:
        got = compress_rle(data, bpp)
        enc_ok = (got == expected)
        # декодер должен вернуть исходную последовательность (плюс паддинг-нули)
        vals = rle_next_all(got, len(data) + 8, bpp, len(got))
        dec_ok = (vals[:len(data)] == data)
        if verbose:
            print("%-38s enc=%s dec=%s" % (name, "OK" if enc_ok else "FAIL",
                                           "OK" if dec_ok else "FAIL"))
        ok &= enc_ok and dec_ok
    return ok


# ============================== CLI ==============================

def main(argv):
    if len(argv) < 3:
        print(__doc__)
        return 1
    cmd, paths = argv[1], argv[2:]
    if cmd == "selftest":
        return 0 if selftest() else 2
    if cmd == "roundtrip":
        allok = True
        for p in paths:
            ok, _ = roundtrip(p)
            allok &= ok
        return 0 if allok else 2
    if cmd == "dump":
        f = parse_font(paths[0])
        gid = f.find_glyph(int(paths[1], 0))
        if not gid:
            print("not found")
            return 1
        rows = f.glyph_pixels(gid)
        print("gid=%d box=%dx%d ofs=(%d,%d) seg=%d bytes" % (
            gid, f.glyph_dsc[gid]["box_w"], f.glyph_dsc[gid]["box_h"],
            f.glyph_dsc[gid]["ofs_x"], f.glyph_dsc[gid]["ofs_y"], f.seg_len(gid)))
        print(ascii_preview(rows))
        return 0
    if cmd == "glyphid":
        f = parse_font(paths[0])
        print(f.find_glyph(int(paths[1], 0)))
        return 0
    print(__doc__)
    return 1


if __name__ == "__main__":
    sys.exit(main(sys.argv))

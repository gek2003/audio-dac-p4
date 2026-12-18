# lvfont_toolkit.py — инструменты LVGL-шрифтов (lv_font_fmt_txt)

Проверен на бит-в-бит round-trip всех глифов шрифтов ui_font_ru_16/28/40.c
(bpp=4, LV_FONT_FMT_TXT_COMPRESSED: 15522 / 34354 / 59122 байт битмапов, 379 глифов).

## Что внутри
- `parse_font(path)` -> `Font`: битмапы, glyph_dsc, cmaps, kern-классы, шапка font_dsc.
- `rle_decode(data, w, h, bpp, prefilter=True, in_len=None)` — порт `rle_next`/`get_bits`
  из lv_font_fmt_txt.c (включая переход REPEATED->COUNTER на 11-м флаге и счётчик 0).
- `compress_rle(pixels, bpp)` — порт lib/font/compress.js из lv_font_conv:
  SKIP=1, COLLAPSED=10, счётчик 6 бит, кламп ран > 75 -> 75, padding нулями до байта.
- `encode_glyph(rows, bpp, prefilter=True)` — префильтр (XOR с предыдущей строкой) + RLE.
- `unfilter(vals, w, h)` — обратный префильтр.
- `Font.find_glyph(unicode)` — порт `get_glyph_dsc_id` (все типы cmap, SPARSE_TINY:
  unicode_list[i] = rcp, gid = glyph_id_start + i, список отсортирован под bsearch).
- `Font.kern_value(gid_l, gid_r)` — кернинг по классам.
- `Font.glyph_pixels(gid)` — декодированные пиксели (строки 0..2**bpp-1).
- `ascii_preview(rows)` — ASCII-рендер; `to_c_bytes(data)` — обратная генерация C-литерала.

## CLI
    python lvfont_toolkit.py selftest                           # 6 золотых векторов test_compress.js
    python lvfont_toolkit.py roundtrip font1.c [font2.c ...]   # проверка всех глифов
    python lvfont_toolkit.py dump     font.c 0x41              # ASCII-рендер глифа
    python lvfont_toolkit.py glyphid  font.c 0x2116            # id глифа

## Проверено
- golden-семантика сверена дословно с lv_font_fmt_txt.c (rle_next) и compress.js.
- round-trip: 377/377 непустых глифов x 3 шрифта = 100%.

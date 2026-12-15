#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
P2-19 apply: MP3 Xing/Info/VBRI-сканер.
Применение патча к decoder.c (база 2f0eb23c17).

Использование: python3 apply_p219.py <путь к decoder.c>

Коды возврата:
  0 — патч применён (или файл уже патчен, идемпотентность)
  2 — отказ: в файле найден СТАРЫЙ сканер (vb_pos) — ручное разрешение
  1 — прочие ошибки (якорь не найден/неуникален, файл не читается)
Артефакты: <файл>.bak, p219_report.txt
"""
import sys, os, shutil, hashlib

CANON_MD5  = "9e11046ccc"   # decoder.c после патча
BASE_MD5   = "2f0eb23c17"   # чистая база
EDITS = [
 {
  "pos": "before",
  "anchor": "typedef struct {",
  "insert": "\n/* ====================== [P2-19] Xing/Info/VBRI-сканер ======================\n * MP3 VBR: заголовки Xing/Info (первый кадр: FRAMES/BYTES/TOC) и VBRI\n * (Fraunhofer) дают точную длительность и таблицу для seek. Сканируем голову\n * файла: ID3v2 пропускаем без накопления, затем до 8 КБ под пробу тега.\n * Состояние живёт внутри decoder_ctx_t (head 8 КБ) — без heap. */\n\ntypedef struct {\n    /* вход */\n    bool        enabled;        /* сканер активен (MP3-файл, не радио) */\n    bool        restored;       /* состояние восстановлено из снапшота */\n    /* ID3v2 */\n    uint8_t     id3_state;      /* 0 нет данных, 1 идёт пропуск ID3v2,\n                                   2 ID3v2 нет, 3 ID3v2 пропущен */\n    uint8_t     id3_hdr[16];    /* мини-буфер заголовка ID3v2 (10 байт) */\n    uint8_t     id3_have;\n    uint32_t    id3_left;       /* байт тела ID3v2 осталось пропустить */\n    uint32_t    id3_skipped;    /* всего пропущено (для data_off) */\n    bool        id3_flushed;    /* префикс-буфер отдан в head */\n    /* найденный тег */\n    int         kind;           /* 0 нет, 1 Xing/Info, 2 VBRI */\n    bool        info_flag;      /* тег Info (CBR) */\n    uint32_t    fs;             /* sample rate кадра с тегом */\n    uint32_t    spf;            /* samples per frame */\n    uint32_t    frames;         /* frames из тега */\n    uint32_t    tbytes;         /* bytes из тега */\n    uint32_t    data_off;       /* офсет первого аудио-кадра от начала файла */\n    uint32_t    first_len;      /* длина кадра с тегом */\n    bool        toc_ok;         /* таблица валидна */\n    uint8_t     toc[100];       /* Xing: позиции, 0..255 */\n    /* VBRI */\n    uint16_t    vbr[64];        /* записи, нормализованы в 0..255 */\n    uint8_t     vbr_cnt;\n    uint8_t     vbr_fpe;        /* frames per entry */\n    uint32_t    vbr_scale;      /* делитель записи (0 => 1) */\n    /* конвейер */\n    bool        tag_pending;    /* тег разобран, ждём вторую синхронизацию */\n    bool        done;           /* сканирование завершено */\n    uint32_t    head_len;       /* байт в буфере головы */\n    uint32_t    scan;           /* позиция разбора в head */\n    uint8_t     head[8192];     /* буфер головы (статически в контексте) */\n} xing_scan_t;\n\nint         mp3_hdr_parse(const uint8_t *p, uint32_t *fs, uint32_t *spf, uint32_t *len);\nvoid        mp3_xing_init(xing_scan_t *x, bool enabled);\nvoid        mp3_xing_feed(xing_scan_t *x, const uint8_t *data, size_t len);\nvoid        mp3_xing_finish(xing_scan_t *x);\nuint32_t    mp3_xing_total_ms(const xing_scan_t *x);\nuint64_t    mp3_xing_seek_offset(const xing_scan_t *x, uint32_t ms);\n",
  "count": 1
 },
 {
  "pos": "after",
  "anchor": "    size_t                     carry_len;    /* [P3-EOS] необработанный хвост входа */",
  "insert": "    xing_scan_t                xing;         /* [P2-19] Xing/Info/VBRI-сканер */",
  "count": 1
 },
 {
  "pos": "after",
  "anchor": "    return ESP_AUDIO_SIMPLE_DEC_TYPE_MP3;",
  "insert": "}\n\n\n\n/* ====================== [P2-19] Xing/Info/VBRI-сканер ====================== */\n\nstatic const uint16_t mp3_br_l3_m1[15] =   /* MPEG1 Layer III, кбит/с */\n    {0,32,40,48,56,64,80,96,112,128,160,192,224,256,320};\nstatic const uint16_t mp3_br_l3_m2[15] =   /* MPEG2/2.5 Layer III, кбит/с */\n    {0,8,16,24,32,40,48,56,64,80,96,112,128,144,160};\nstatic const uint16_t mp3_fs_tab[3] = {44100, 48000, 32000};\nstatic const uint16_t mp3_fs_tab2[3] = {22050, 24000, 16000};\n\nint mp3_hdr_parse(const uint8_t *p, uint32_t *fs, uint32_t *spf, uint32_t *len)\n{\n    if (p[0] != 0xFF || (p[1] & 0xE0) != 0xE0) return -1;\n    int version = (p[1] >> 3) & 3;      /* 0 = 2.5, 1 = resv, 2 = 2, 3 = 1 */\n    int layer   = (p[1] >> 1) & 3;      /* 1 = Layer III */\n    if (version == 1 || layer != 1) return -1;\n    int bidx = (p[2] >> 4) & 15;\n    int sfi  = (p[2] >> 2) & 3;\n    if (bidx == 0 || bidx == 15 || sfi == 3) return -1;\n    int pad = (p[2] >> 1) & 1;\n    /* [FIX6] локальная spf конфликтовала с параметром uint32_t *spf —\n     * не компилировалось; переименована в spf_val */\n    uint32_t br, f, spf_val;\n    if (version == 3) {\n        br = (uint32_t)mp3_br_l3_m1[bidx] * 1000;\n        f  = mp3_fs_tab[sfi];\n        spf_val = 1152;\n    } else {\n        br = (uint32_t)mp3_br_l3_m2[bidx] * 1000;\n        f  = (version == 2) ? mp3_fs_tab2[sfi] : (mp3_fs_tab2[sfi] / 2);\n        spf_val = 576;\n    }\n    uint32_t l = ((version == 3) ? (144u * br) / f : (72u * br) / f) + pad;\n    if (fs)   *fs  = f;\n    if (spf)  *spf = spf_val;\n    if (len)  *len = l;\n    return version;                     /* 3 = MPEG1, 2 = MPEG2, 0 = MPEG2.5 */\n}\n\nstatic uint32_t rd_be32(const uint8_t *p)\n{\n    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |\n           ((uint32_t)p[2] << 8)  |  (uint32_t)p[3];\n}\n\nstatic uint32_t rd_be16(const uint8_t *p)\n{\n    return ((uint32_t)p[0] << 8) | (uint32_t)p[1];\n}\n\n/* Xing/Info: \"Xing\"(4) flags(4) [frames(4)] [bytes(4)] [toc(100)] [quality(4)] */\nstatic int xing_tag_parse(xing_scan_t *x, const uint8_t *p, uint32_t avail)\n{\n    if (avail < 8) return -1;\n    uint32_t flags = rd_be32(p + 4);\n    uint32_t off = 8;\n    if (flags & 1) {\n        if (avail < off + 4) return -1;\n        x->frames = rd_be32(p + off); off += 4;\n    }\n    if (flags & 2) {\n        if (avail < off + 4) return -1;\n        x->tbytes = rd_be32(p + off); off += 4;\n    }\n    if (flags & 4) {\n        if (avail < off + 100) return -1;\n        memcpy(x->toc, p + off, 100);\n        x->toc_ok = true;\n        off += 100;\n    }\n    return 0;\n}\n\n/* VBRI после \"VBRI\"(4): version(2) delay(2) quality(2) bytes(4) frames(4)\n * entries(2) scale(2) esize(2) fpe(2) toc(entries*esize). */\nstatic int vbri_tag_parse(xing_scan_t *x, const uint8_t *p, uint32_t avail)\n{\n    if (avail < 22) return -1;\n    x->tbytes = rd_be32(p + 6);\n    x->frames = rd_be32(p + 10);\n    uint32_t entries = rd_be16(p + 14);\n    uint32_t scale   = rd_be16(p + 16);\n    uint32_t esize   = rd_be16(p + 18);\n    uint32_t fpe     = rd_be16(p + 20);\n    if (entries == 0 || entries > 64 || esize == 0 || esize > 4) return -1;\n    if (scale == 0) scale = 1;\n    if (avail < 22 + entries * esize) return -1;\n    x->vbr_cnt  = (uint8_t)entries;\n    x->vbr_fpe  = (uint8_t)(fpe ? fpe : 1);\n    x->vbr_scale = scale;\n    const uint8_t *t = p + 22;\n    for (uint32_t i = 0; i < entries; i++) {\n        uint32_t v = 0;\n        for (uint32_t b = 0; b < esize; b++) v = (v << 8) | t[i * esize + b];\n        /* [FIX3] запись VBRI — байтовый офсет entry*scale (спецификация\n         * Fraunhofer), а не доля 0..255; старый >>8 давал мусор при любом\n         * scale != tbytes/256. Нормализуем в долю файла через tbytes */\n        uint64_t off_bytes = (uint64_t)v * scale;\n        if (x->tbytes > 0) {\n            v = (uint32_t)((off_bytes * 256) / x->tbytes);\n            if (v > 256) v = 256;\n        } else {\n            v = (off_bytes > 256) ? 256 : (uint32_t)off_bytes;\n        }\n        x->vbr[i] = (uint16_t)v;\n    }\n    x->toc_ok = true;\n    return 0;\n}\n\nvoid mp3_xing_init(xing_scan_t *x, bool enabled)\n{\n    memset(x, 0, sizeof(*x));\n    x->enabled = enabled;\n}\n\nstatic void xing_head_push(xing_scan_t *x, const uint8_t *data, size_t len)\n{\n    size_t space = sizeof(x->head) - x->head_len;\n    size_t cp = (len < space) ? len : space;\n    memcpy(x->head + x->head_len, data, cp);\n    x->head_len += (uint32_t)cp;\n}\n\nvoid mp3_xing_feed(xing_scan_t *x, const uint8_t *data, size_t len)\n{\n    if (!x->enabled || x->done) return;\n    const uint8_t *p = data;\n    size_t n = len;\n\n    /* --- ID3v2: заголовок копим в мини-буфере, тело пропускаем без накопления --- */\n    if (x->id3_state == 0) {\n        while (x->id3_have < 10 && n > 0) { x->id3_hdr[x->id3_have++] = *p++; n--; }\n        if (x->id3_have < 10) return;\n        if (x->id3_hdr[0] == 'I' && x->id3_hdr[1] == 'D' && x->id3_hdr[2] == '3') {\n            uint32_t sz = ((uint32_t)(x->id3_hdr[6] & 0x7F) << 21)\n                        | ((uint32_t)(x->id3_hdr[7] & 0x7F) << 14)\n                        | ((uint32_t)(x->id3_hdr[8] & 0x7F) << 7)\n                        |  (uint32_t)(x->id3_hdr[9] & 0x7F);\n            /* [FIX4] sz — тело после 10-байтного заголовка: эти 10 байт уже\n             * съедены в id3_hdr и в skipped не входили; старый код пропускал\n             * их второй раз, data_off уходил на 10 байт вперёд */\n            x->id3_skipped += 10;\n            x->id3_left = sz;\n            x->id3_state = 1;\n        } else {\n            x->id3_state = 2;\n        }\n    }\n    if (x->id3_state == 1) {\n        while (x->id3_left > 0 && n > 0) {\n            size_t skip = (n < x->id3_left) ? n : x->id3_left;\n            p += skip; n -= skip; x->id3_left -= skip; x->id3_skipped += skip;\n        }\n        if (x->id3_left > 0) return;\n        x->id3_state = 3;\n    }\n    if (x->id3_state == 2 && !x->id3_flushed && x->id3_have > 0) {\n        xing_head_push(x, x->id3_hdr, x->id3_have);\n        x->id3_flushed = true;\n    }\n\n    /* [FIX1] аудио-байты подаём в голову сканера: раньше единственный\n     * xing_head_push был для ID3-хедера, в head попадали только 10 байт,\n     * и сканер не находил ни первого кадра, ни тега — при любом фиде */\n    if (n > 0 && x->head_len < sizeof(x->head)) {\n        size_t cp = sizeof(x->head) - x->head_len;\n        if (n < cp) cp = n;\n        memcpy(x->head + x->head_len, p, cp);\n        x->head_len += (uint32_t)cp;\n    }\n\n    for (;;) {\n        if (!x->tag_pending) {\n            /* фаза 1: ищем кадр с тегом */\n            int found = 0;\n            uint32_t flen = 0, ffs = 0, fspf = 0;\n            while (x->scan + 4 <= x->head_len) {\n                if (mp3_hdr_parse(x->head + x->scan, &ffs, &fspf, &flen) >= 0) {\n                    found = 1;\n                    break;\n                }\n                x->scan++;\n            }\n            if (!found) {\n                if (x->head_len >= sizeof(x->head)) x->done = true;\n                return;\n            }\n            /* офсет тега внутри кадра: 4 hdr + CRC + side info */\n            uint32_t toff = 4;\n            if ((x->head[x->scan + 1] & 1) == 0) toff += 2;      /* protection=0 => CRC */\n            if (((x->head[x->scan + 1] >> 3) & 3) == 3)          /* MPEG1 */\n                toff += (((x->head[x->scan + 3] >> 6) & 3) == 3) ? 17 : 32;\n            else                                                 /* MPEG2/2.5 */\n                toff += (((x->head[x->scan + 3] >> 6) & 3) == 3) ? 9 : 17;\n\n            uint32_t tag_pos = x->scan + toff;\n            if (x->head_len < tag_pos + 4) {\n                if (x->head_len >= sizeof(x->head)) { x->kind = 0; x->done = true; return; }\n                return;\n            }\n            const uint8_t *tp = x->head + tag_pos;\n            uint32_t avail = x->head_len - tag_pos;\n            x->fs = ffs;\n            x->spf = fspf;\n            x->first_len = flen;\n            x->data_off = x->id3_skipped + x->scan;\n            /* [FIX5] голову сканера пополняют читаемые куски: если тег пришёл\n             * половиной (кусочная подача), ждать остатка, а не отбрасывать кадр.\n             * Reject — только когда голова полна (8192) и тег реально битый.\n             * Один и тот же кадр может разбираться повторно — все присвоения\n             * (fs/spf/first_len/data_off) идемпотентны. */\n            int k = 1;\n            int need_more = 0;\n            if (memcmp(tp, \"Xing\", 4) == 0 || memcmp(tp, \"Info\", 4) == 0) {\n                x->kind = 1;\n                x->info_flag = (tp[1] == 'n');   /* \"Xing\" -> i, \"Info\" -> n */\n                if (avail < 8) {\n                    need_more = 1;               /* флаги ещё не дочитаны */\n                } else {\n                    uint32_t flags = rd_be32(tp + 4);\n                    uint32_t need = 8 + ((flags & 1) ? 4u : 0u)\n                                      + ((flags & 2) ? 4u : 0u)\n                                      + ((flags & 4) ? 104u : 0u);\n                    if (avail < need) {\n                        need_more = 1;           /* ждём остаток тега */\n                    } else {\n                        k = xing_tag_parse(x, tp, avail);\n                    }\n                }\n            } else if (x->head_len >= x->scan + 40 &&\n                       memcmp(x->head + x->scan + 36, \"VBRI\", 4) == 0) {\n                /* [FIX2] VBRI по спецификации Fraunhofer лежит на фиксированных\n                 * 36 байтах от начала заголовка кадра, а не после side info —\n                 * на MPEG1-mono старая проба в принципе не находила тег */\n                if (x->head_len < x->scan + 62) {\n                    need_more = 1;               /* шапка VBRI не дочитана */\n                } else {\n                    uint32_t entries = rd_be16(x->head + x->scan + 54);\n                    uint32_t esize   = rd_be16(x->head + x->scan + 58);\n                    if (entries == 0 || entries > 64 || esize == 0 || esize > 4) {\n                        x->kind = 0; x->done = true; return;\n                    }\n                    if (x->head_len < x->scan + 62 + entries * esize) {\n                        need_more = 1;           /* таблица VBRI не дочитана */\n                    } else {\n                        x->kind = 2;\n                        k = vbri_tag_parse(x, x->head + x->scan + 40,\n                                           x->head_len - (x->scan + 40));\n                    }\n                }\n            } else if (x->head_len < x->scan + 40) {\n                need_more = 1;                   /* VBRI-проба (36) ещё не читаема */\n            }\n            if (need_more) {\n                if (x->head_len >= sizeof(x->head)) { x->kind = 0; x->done = true; return; }\n                return;\n            }\n            if (k != 0) { x->kind = 0; x->done = true; return; }\n            if (x->kind == 0) { x->done = true; return; }   /* тега в первом кадре нет */\n            x->tag_pending = true;\n            continue;\n        }\n\n        /* фаза 2: подтверждение второй синхронизацией (тот же fs/spf) */\n        uint32_t npos = x->scan + x->first_len;\n        if (x->head_len < npos + 4) return;\n        uint32_t fs2 = 0, spf2 = 0, len2 = 0;\n        if (mp3_hdr_parse(x->head + npos, &fs2, &spf2, &len2) >= 0 &&\n            fs2 == x->fs && spf2 == x->spf) {\n            x->done = true;\n            return;\n        }\n        /* ложная синхронизация: тег не принимаем */\n        x->kind = 0;\n        x->frames = 0;\n        x->tbytes = 0;\n        x->toc_ok = false;\n        x->done = true;\n        return;\n    }\n}\n\nvoid mp3_xing_finish(xing_scan_t *x)\n{\n    if (!x->enabled || x->done) return;\n    /* EOS: тег без второй синхронизации принимаем как есть — у коротких файлов\n     * второй кадр может не уместиться в голову 8 КБ */\n    x->done = true;\n}\n\nuint32_t mp3_xing_total_ms(const xing_scan_t *x)\n{\n    if (x->fs == 0 || x->frames == 0) return 0;\n    return (uint32_t)(((uint64_t)x->frames * x->spf * 1000) / x->fs);\n}\n\nuint64_t mp3_xing_seek_offset(const xing_scan_t *x, uint32_t ms)\n{\n    uint64_t total = mp3_xing_total_ms(x);\n    if (total == 0 || x->tbytes == 0) return 0;\n    if (ms > total) ms = (uint32_t)total;\n    uint64_t frac_x256 = ((uint64_t)ms * 256) / total;   /* 0..256 */\n\n    if (x->kind == 2 && x->vbr_cnt > 0) {\n        /* VBRI: таблица записей с якорем (0,0) */\n        uint32_t n = x->vbr_cnt;\n        uint64_t t = (uint64_t)n * frac_x256;            /* 0..n*256 */\n        uint32_t i = (uint32_t)(t / 256);\n        uint32_t rem = (uint32_t)(t - (uint64_t)i * 256);\n        if (i >= n) { i = n - 1; rem = 256; }\n        uint32_t a = x->vbr[i];\n        uint32_t b = (i + 1 < n) ? x->vbr[i + 1] : 256;\n        uint32_t v = a + ((b - a) * rem) / 256;\n        return x->data_off + ((uint64_t)x->tbytes * v) / 256;\n    }\n    if (x->toc_ok) {\n        uint64_t th = frac_x256 * 100;                   /* 0..25600 */\n        uint32_t idx = (uint32_t)(th / 256);\n        uint32_t rem = (uint32_t)(th - idx * 256);\n        if (idx >= 99) { idx = 99; rem = 256; }\n        uint32_t a = x->toc[idx];\n        uint32_t b = (idx < 99) ? x->toc[idx + 1] : 256;\n        uint32_t v = a + ((b - a) * rem) / 256;\n        return x->data_off + ((uint64_t)x->tbytes * v) / 256;\n    }\n    /* без таблицы: интерполяция по bytes из тега */\n    return x->data_off + ((uint64_t)x->tbytes * frac_x256) / 256;\n}\n\n/* ---------------- Снапшот тега для seek-рестарта (вне s_dec) -------------- */\n\ntypedef struct {\n    bool     valid;\n    int      kind;\n    bool     info_flag;\n    uint32_t fs, spf, frames, tbytes, data_off;\n    bool     toc_ok;\n    uint8_t  toc[100];\n    uint16_t vbr[64];\n    uint8_t  vbr_cnt, vbr_fpe;\n    uint32_t vbr_scale;\n    char     url[512];\n} xing_snap_t;\n\nstatic xing_snap_t s_xing_snap;\n\nstatic void xing_snap_save(const xing_scan_t *x, const char *url)\n{\n    memset(&s_xing_snap, 0, sizeof(s_xing_snap));\n    if (x->kind == 0 || x->frames == 0) return;   /* осмысленный тег — только он */\n    s_xing_snap.valid = true;\n    s_xing_snap.kind = x->kind;\n    s_xing_snap.info_flag = x->info_flag;\n    s_xing_snap.fs = x->fs;\n    s_xing_snap.spf = x->spf;\n    s_xing_snap.frames = x->frames;\n    s_xing_snap.tbytes = x->tbytes;\n    s_xing_snap.data_off = x->data_off;\n    s_xing_snap.toc_ok = x->toc_ok;\n    memcpy(s_xing_snap.toc, x->toc, 100);\n    memcpy(s_xing_snap.vbr, x->vbr, sizeof(x->vbr));\n    s_xing_snap.vbr_cnt = x->vbr_cnt;\n    s_xing_snap.vbr_fpe = x->vbr_fpe;\n    s_xing_snap.vbr_scale = x->vbr_scale;\n    snprintf(s_xing_snap.url, sizeof(s_xing_snap.url), \"%s\", url);\n}\n\nstatic bool xing_snap_restore(xing_scan_t *x, const char *url)\n{\n    bool ok = s_xing_snap.valid && url != NULL && strcmp(s_xing_snap.url, url) == 0;\n    if (ok) {\n        x->enabled = true;\n        x->restored = true;\n        x->done = true;\n        x->kind = s_xing_snap.kind;\n        x->info_flag = s_xing_snap.info_flag;\n        x->fs = s_xing_snap.fs;\n        x->spf = s_xing_snap.spf;\n        x->frames = s_xing_snap.frames;\n        x->tbytes = s_xing_snap.tbytes;\n        x->data_off = s_xing_snap.data_off;\n        x->toc_ok = s_xing_snap.toc_ok;\n        memcpy(x->toc, s_xing_snap.toc, 100);\n        memcpy(x->vbr, s_xing_snap.vbr, sizeof(x->vbr));\n        x->vbr_cnt = s_xing_snap.vbr_cnt;\n        x->vbr_fpe = s_xing_snap.vbr_fpe;\n        x->vbr_scale = s_xing_snap.vbr_scale;\n    }\n    memset(&s_xing_snap, 0, sizeof(s_xing_snap));   /* снапшот одноразовый */\n    return ok;",
  "count": 1
 },
 {
  "pos": "after",
  "anchor": "    bool flushed = false;                       /* [P3-EOS] EOS уже подан декодеру */",
  "insert": "    /* [P2-19] Xing/Info-сканер: только файлы, только MP3.\n     * decoder_start уже восстановил снапшот после seek-рестарта — не затираем. */\n    if (!is_stream && cfg.dec_type == ESP_AUDIO_SIMPLE_DEC_TYPE_MP3) {\n        if (!s_dec.xing.enabled) {\n            mp3_xing_init(&s_dec.xing, true);\n        }\n    }",
  "count": 1
 },
 {
  "pos": "after",
  "anchor": "                    };",
  "insert": "                    /* [P2-19] EOS: незавершённый тег принимаем как есть */\n                    mp3_xing_finish(&s_dec.xing);   /* [FIX7] закрываем скан: короткий файл без второго sync */",
  "count": 1
 },
 {
  "pos": "after",
  "anchor": "        feed_len += take;",
  "insert": "        /* [P2-19] сканеру — только свежие байты (carry уже съеден) */\n        mp3_xing_feed(&s_dec.xing, data, take);",
  "count": 1
 },
 {
  "pos": "after",
  "anchor": "    snprintf(s_dec.url, sizeof(s_dec.url), \"%s\", url);",
  "insert": "    /* [P2-19] восстановление снапшота Xing-тега после seek-рестарта (сверка URL) */\n    xing_snap_restore(&s_dec.xing, s_dec.url);",
  "count": 1
 },
 {
  "pos": "replace",
  "anchor": "    if (ftotal > 0) {",
  "insert": "    /* [P2-19] приоритет: длительность из тега Xing/Info/VBRI точнее всего */\n    if (s_dec.xing.done && s_dec.xing.frames > 0 && s_dec.xing.fs > 0) {\n        tm = mp3_xing_total_ms(&s_dec.xing);\n    } else if (ftotal > 0) {",
  "count": 1
 },
 {
  "pos": "replace",
  "anchor": " *   - MP3 CBR: ~1-2 кадра; VBR: по эмпирике bytes/sec глобально — погрешность\n *     до секунд в переменных файлах (TODO: Xing/Info header, FLAK seektable).",
  "insert": " *   - MP3 CBR: ~1-2 кадра; VBR: Xing/Info/VBRI-TOC ([P2-19]) — офсет по\n *     таблице с точностью до кадра; без тега — эмпирика bytes/sec\n *     (погрешность до секунд в переменных файлах).",
  "count": 1
 },
 {
  "pos": "replace",
  "anchor": "    if (played_ms > 2000 && s_dec.consumed > 0) {",
  "insert": "    if (s_dec.xing.done && s_dec.xing.toc_ok) {\n        /* [P2-19] TOC Xing/VBRI: офсет с точностью до кадра */\n        offset = mp3_xing_seek_offset(&s_dec.xing, ms);\n    } else if (played_ms > 2000 && s_dec.consumed > 0) {",
  "count": 1
 },
 {
  "pos": "before",
  "anchor": "    ESP_LOGI(TAG, \"Seek: %lu мс -> офсет %llu (%s)\", (unsigned long)ms,",
  "insert": "    /* [P2-19] снапшот тега: после рестарта голову не сканируем заново */\n    xing_snap_save(&s_dec.xing, url);",
  "count": 1
 }
]

def main():
    if len(sys.argv) != 2:
        print("usage: apply_p219.py <decoder.c>"); return 1
    path = sys.argv[1]
    try:
        src = open(path, encoding="utf-8").read()
    except OSError as e:
        print(f"[P2-19] cannot read {path}: {e}"); return 1

    md5 = hashlib.md5(src.encode("utf-8")).hexdigest()[:10]

    # 1) старый сканер — отказ ДО всего (rc=2)
    if "vb_pos" in src:
        traces = [l.strip()[:100] for l in src.split("\n") if "vb_pos" in l]
        print("[P2-19] REFUSING: legacy Xing scanner found (vb_pos), {} trace(s):".format(len(traces)))
        for t in traces: print("   ", t)
        print("[P2-19] resolve manually (see decoder_p219_fixed.c), file NOT modified.")
        return 2

    # 2) идемпотентность: уже патчен
    if "[P2-19]" in src and md5 == CANON_MD5:
        print("[P2-19] already applied, md5 {} — no change.".format(md5))
        with open("p219_report.txt", "w", encoding="utf-8") as f:
            f.write("idempotent\nmd5={}\n".format(md5))
        return 0

    # 3) база должна совпадать
    if md5 != BASE_MD5:
        print(f"[P2-19] unexpected base md5 {md5} (want {BASE_MD5}); aborting, file NOT modified.")
        return 1

    cur = src
    for i, e in enumerate(EDITS):
        anchor, ins, pos = e["anchor"], e["insert"], e["pos"]
        if pos == "replace":
            if cur.count(anchor) != 1:
                print(f"[P2-19] edit #{i}: anchor not unique ({cur.count(anchor)}): {anchor[:60]!r}")
                return 1
            cur = cur.replace(anchor, ins, 1)
        elif pos == "after":
            t = anchor + "\n"
            if cur.count(t) != 1:
                print(f"[P2-19] edit #{i}: anchor not unique: {anchor[:60]!r}")
                return 1
            cur = cur.replace(t, t + ins + "\n", 1)
        else:  # before
            if cur.count(anchor) != 1:
                print(f"[P2-19] edit #{i}: anchor not unique: {anchor[:60]!r}")
                return 1
            cur = cur.replace(anchor, ins + "\n" + anchor, 1)

    out = hashlib.md5(cur.encode("utf-8")).hexdigest()[:10]
    if out != CANON_MD5:
        print(f"[P2-19] post-check failed: got {out}, want {CANON_MD5}. file NOT modified.")
        return 1

    shutil.copy2(path, path + ".bak")
    open(path, "w", encoding="utf-8").write(cur)
    with open("p219_report.txt", "w", encoding="utf-8") as f:
        f.write("applied 11 edits\nbase={} -> {}\nbackup={}.bak\n".format(BASE_MD5, CANON_MD5, path))
    print(f"[P2-19] applied 11 edits: {BASE_MD5} -> {CANON_MD5}; backup {path}.bak")
    return 0

if __name__ == "__main__":
    sys.exit(main())

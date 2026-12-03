/*
 * dst_bench.c — host-бенчмарк DST-декодера (тестовая инфраструктура P2-5).
 *
 * Режимы:
 *   ./dst_bench                     — selftest: синтетический 3-фреймовый DFF
 *                                     (несжатые фреймы, тип 0x00), побайтная сверка
 *   ./dst_bench <file.dff>          — декод реального DFF: все DSTF-фреймы
 *   ./dst_bench <file.dff> --dsd out — декод реального DFF + дамп DSD-потока
 *
 * Формат DFF (ISO/IEC 14496-3 subpart 10): чанки с 64-битными big-endian
 * размерами; каждый чанк выравнивается до чётного размера (1 байт паддинга
 * при нечётном). Цикл декодирования учитывает паддинг: off += 12 + sz + (sz&1).
 *
 * Ресинк: при несовпадении тега сканирует вперёд до следующего DSTF
 * (защита от битых цепочек чанков), с логом «resync: skip N byte(s)».
 */
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <stdlib.h>
#include "dst_dec.h"

/* ---------------------- чтение big-endian полей --------------------------- */
static uint64_t rd64(const uint8_t *p){ uint64_t v=0; for(int i=0;i<8;i++) v=(v<<8)|p[i]; return v; }
static uint32_t rd32(const uint8_t *p){ uint32_t v=0; for(int i=0;i<4;i++) v=(v<<8)|p[i]; return v; }
static uint16_t rd16(const uint8_t *p){ return (uint16_t)((p[0]<<8)|p[1]); }

/* --------------------- построитель синтетического DFF --------------------- */
static const uint32_t TEST_FS      = 2822400; /* DSD64 */
static const unsigned TEST_CH      = 2;
static const unsigned TEST_FRAMES  = 3;
static const uint32_t FRAME_BITS   = 588u * (TEST_FS / 44100u);      /* 37632 бита/канал */
static const uint32_t FRAME_BYTES  = (FRAME_BITS/8u) * TEST_CH;      /* 9408 байт интерлива */
static const size_t   PROP_SIZE    = 81;                             /* нечётный — проверяет паддинг */

static void put_be64(uint8_t *p, uint64_t v){ for(int i=7;i>=0;i--) p[i]=(uint8_t)v, v>>=8; }
static void put_be32(uint8_t *p, uint32_t v){ for(int i=3;i>=0;i--) p[i]=(uint8_t)v, v>>=8; }
static void put_be16(uint8_t *p, uint16_t v){ p[0]=(uint8_t)(v>>8); p[1]=(uint8_t)v; }

/* паттерн синтетики: детерминированный счётчик, «плотность» не важна — несжатая ветка копирует байты */
static uint8_t pattern_byte(size_t k){ return (uint8_t)((k*13u + 7u) & 0xFFu); }

/* Сборка синтетического DFF в буфере. Возвращает длину. БуферCaller'а. */
static size_t synth_build(uint8_t *buf, size_t cap, uint8_t **expect_out)
{
    size_t off = 0;
    /* ожидаемый выход: TEST_FRAMES * FRAME_BYTES */
    uint8_t *expect = (uint8_t*)malloc((size_t)TEST_FRAMES * FRAME_BYTES);
    *expect_out = expect;

    /* --- FRM8 --- */
    memcpy(buf+off, "FRM8", 4); off += 4;
    /* размер заполним в конце */
    const size_t frm8_size_pos = off; off += 8;
    memcpy(buf+off, "DSD ", 4); off += 4;
    const size_t dsd_size_pos = off; off += 8;

    /* --- PROP (81 байт, нечётный -> паддинг 1) --- */
    memcpy(buf+off, "PROP", 4); off += 4;
    put_be64(buf+off, PROP_SIZE); off += 8;
    memcpy(buf+off, "DST ", 4); off += 4;
    put_be64(buf+off, PROP_SIZE-12); off += 8;
    /* внутренности DST: FSID u16, numFrames u64, numChannels u16, sampleRate u32,
       bitPerSample u16, channelType u16, channelID u16 — остаток нулями */
    {
        size_t body = 0; uint8_t tmp[64]; memset(tmp, 0, sizeof(tmp));
        put_be16(tmp+body, 1);            body += 2;  /* FSID */
        put_be64(tmp+body, TEST_FRAMES);  body += 8;  /* numFrames */
        put_be16(tmp+body, TEST_CH);      body += 2;  /* numChannels */
        put_be32(tmp+body, TEST_FS);      body += 4;  /* sampleRate */
        put_be16(tmp+body, 1);            body += 2;  /* bitPerSample */
        put_be16(tmp+body, 0);            body += 2;  /* channelType */
        put_be16(tmp+body, 0);            body += 2;  /* channelID */
        /* добиваем содержимое PROP до ровно PROP_SIZE (81): 12 заняли 'DST '+size */
        memcpy(buf+off, tmp, body); off += body;
        memset(buf+off, 0, PROP_SIZE-12-body); off += PROP_SIZE-12-body;
    }
    if (PROP_SIZE & 1) buf[off++] = 0;   /* паддинг */

    /* --- FRTE: count u64, rate u64 --- */
    memcpy(buf+off, "FRTE", 4); off += 4;
    put_be64(buf+off, 16); off += 8;     /* два u64-поля */
    put_be64(buf+off, TEST_FRAMES); off += 8;
    put_be64(buf+off, 75); off += 8;     /* frame rate 75 Гц */

    /* --- DSTF x TEST_FRAMES (несжатые, тип 0x00) --- */
    for (unsigned f=0; f<TEST_FRAMES; f++) {
        memcpy(buf+off, "DSTF", 4); off += 4;
        const size_t payload = 1 + FRAME_BYTES;    /* 1 байт заголовка + данные */
        put_be64(buf+off, payload); off += 8;
        buf[off++] = 0x00;                         /* несжатый фрейм: bit7=0, далее 1+6 нулей */
        for (uint32_t b=0; b<FRAME_BYTES; b++) {
            uint8_t v = pattern_byte((size_t)f*FRAME_BYTES + b);
            buf[off++] = v;
            expect[f*FRAME_BYTES + b] = v;         /* эталон — те же байты */
        }
        if (payload & 1) buf[off++] = 0;           /* паддинг чётности */
    }

    /* --- закрытие размеров FRM8/DSD --- */
    put_be64(buf+frm8_size_pos, off-8);   /* размер FRM8-чанка (включая 'DSD ' и тело) */
    put_be64(buf+dsd_size_pos, off-24);   /* размер DSD-чанка */

    return off;
}

/* ---------------------- универсальный парсер DSD-потока ------------------- */
typedef struct {
    dst_handle_t h;
    FILE *dump;
    uint64_t ok, fail;
    uint64_t resyncs;
    const uint8_t *expect;     /* для selftest: NULL если не сверяем */
    size_t expect_len, expect_pos;
} stream_ctx_t;

static int decode_stream(const uint8_t *p, size_t dsd_len, stream_ctx_t *st)
{
    uint8_t out[65536];
    size_t off = 0;

    while (off + 12 <= dsd_len) {
        const uint8_t *tag = p + off;
        if (memcmp(tag, "DSTF", 4) != 0) {
            /* ресинк: сканируем до следующего DSTF */
            size_t scan = off + 1;
            while (scan + 4 <= dsd_len && memcmp(p+scan, "DSTF", 4) != 0) scan++;
            if (scan + 4 > dsd_len) break;   /* больше фреймов нет */
            printf("resync: skip %zu byte(s)\n", scan - off);
            st->resyncs++;
            off = scan;
            continue;
        }
        uint64_t sz = rd64(p + off + 4);
        if (off + 12 + sz > dsd_len) { printf("DSTF #%llu усечён (sz=%llu), стоп\n", (unsigned long long)st->ok+st->fail, (unsigned long long)sz); break; }

        esp_err_t rc = dst_decode_frame(st->h, p + off + 12, (size_t)sz, out);
        if (rc == ESP_OK) {
            st->ok++;
            if (st->dump) fwrite(out, 1, 9408, st->dump);   /* frame_bytes: актуально для 2ch DSD64 */
            if (st->expect) {
                size_t n = FRAME_BYTES;
                if (st->expect_pos + n <= st->expect_len && memcmp(out, st->expect + st->expect_pos, n) == 0) {
                    /* фрейм совпал */
                } else {
                    st->fail++;  /* не должен случиться на selftest */
                }
                st->expect_pos += n;
            }
        } else {
            st->fail++;
        }
        off += 12 + (size_t)sz + (size_t)(sz & 1);   /* паддинг чётности DFF */
    }
    return 0;
}

/* ------------------------------- selftest --------------------------------- */
static int selftest(void)
{
    size_t cap = 4096 + (size_t)TEST_FRAMES * (12 + 1 + FRAME_BYTES + 1) + 256;
    uint8_t *buf = (uint8_t*)malloc(cap);
    uint8_t *expect = NULL;
    size_t n = synth_build(buf, cap, &expect);

    dst_handle_t h = dst_open(TEST_FS, TEST_CH);
    if (!h) { printf("FAIL: dst_open\n"); return 1; }

    /* позиция DSD-потока: после FRM8 (4+8) находим 'DSD ' и прыгаем за его размер */
    size_t off = 0;
    if (memcmp(buf, "FRM8", 4) != 0) { printf("FAIL: нет FRM8\n"); return 1; }
    off = 12;
    if (memcmp(buf+off, "DSD ", 4) != 0) { printf("FAIL: нет DSD-чанка\n"); return 1; }
    uint64_t dsd_size = rd64(buf+off+4);
    off += 12;
    /* внутри DSD: PROP -> FRTE -> DSTF... */
    if (memcmp(buf+off, "PROP", 4) != 0) { printf("FAIL: нет PROP\n"); return 1; }
    off += 12 + PROP_SIZE + (PROP_SIZE & 1);
    if (memcmp(buf+off, "FRTE", 4) != 0) { printf("FAIL: нет FRTE\n"); return 1; }
    off += 12 + 16;
    if (memcmp(buf+off, "DSTF", 4) != 0) { printf("FAIL: нет первого DSTF\n"); return 1; }

    stream_ctx_t st; memset(&st, 0, sizeof(st));
    st.h = h; st.expect = expect; st.expect_len = (size_t)TEST_FRAMES * FRAME_BYTES;

    decode_stream(buf + off, (size_t)dsd_size - (off - 24), &st);

    printf("selftest: fs=%u ch=%u ok=%llu fail=%llu\n",
           TEST_FS, TEST_CH, (unsigned long long)st.ok, (unsigned long long)st.fail);
    int pass = (st.ok == TEST_FRAMES && st.fail == 0);
    printf("%s\n", pass ? "PASS (побайтно)" : "FAIL");

    dst_close(h);
    free(buf); free(expect);
    return pass ? 0 : 1;
}

/* ----------------------------- реальный файл ------------------------------ */
/* Реальный формат (sacd_extract), конвенция размеров проверена по контрольным
   точкам: размер чанка = только payload (не включает ID и 8-байтовое поле).
   FRM8(payload 47552) -> 'DSD ' (маркер БЕЗ размера) -> FVER(4) -> PROP(74:
   'SND '(4)+u64 size + FS/CHNL/CMPR) -> DST(47434: FRTE(6) -> DSTF x N,
   u64-размеры, чётный паддинг). Файл 47564 = 12+47552. Первый DSTF @148. */
static int run_file(const char *path, const char *dump_path)
{
    FILE *f = fopen(path, "rb");
    if (!f) { printf("не открыл %s\n", path); return 1; }
    fseek(f, 0, SEEK_END); long fsz = ftell(f); fseek(f, 0, SEEK_SET);
    uint8_t *buf = (uint8_t*)malloc((size_t)fsz);
    if (fread(buf, 1, (size_t)fsz, f) != (size_t)fsz) { printf("чтение не полное\n"); fclose(f); return 1; }
    fclose(f);

    if (memcmp(buf, "FRM8", 4) != 0) { printf("не DFF-файл\n"); return 1; }
    if (memcmp(buf+12, "DSD ", 4) != 0) { printf("нет маркера DSD\n"); return 1; }

    size_t off = 16;                       /* за маркером 'DSD ' — размера нет */
    uint32_t fs = 2822400; unsigned ch = 2;
    const uint8_t *ds = NULL; size_t ds_len = 0;

    while (off + 12 <= (size_t)fsz) {
        uint64_t csz = rd64(buf + off + 4);
        if (memcmp(buf+off, "FVER", 4) == 0) {
            off += 12 + (size_t)csz;
        } else if (memcmp(buf+off, "PROP", 4) == 0) {
            const uint8_t *body = buf + off + 12;      /* 'SND '(4) + u64 sz + суб-чанки */
            size_t b = 12;                             /* за 'SND ' и его u64-размером */
            while (b + 12 <= (size_t)csz) {
                uint64_t ssz = rd64(body + b + 4);
                if      (memcmp(body+b, "FS  ", 4) == 0)  fs = rd32(body + b + 12);
                else if (memcmp(body+b, "CHNL", 4) == 0)  ch = rd16(body + b + 12);
                b += 12 + (size_t)ssz + (size_t)(ssz & 1);
            }
            off += 12 + (size_t)csz;
        } else if (memcmp(buf+off, "DST ", 4) == 0) {
            ds     = buf + off + 12 + 18;              /* payload: FRTE(12+6) -> DSTF... */
            ds_len = (size_t)csz - 18;
            break;
        } else {
            printf("неожиданный чанк %.4s @%zu\n", (const char*)(buf+off), off);
            return 1;
        }
    }
    if (!ds) { printf("DST-чанк не найден\n"); return 1; }

    printf("fs=%u ch=%u\n", fs, ch);
    dst_handle_t h = dst_open(fs, (uint8_t)ch);
    if (!h) { printf("FAIL: dst_open\n"); return 1; }

    FILE *dump = dump_path ? fopen(dump_path, "wb") : NULL;
    stream_ctx_t st; memset(&st, 0, sizeof(st));
    st.h = h; st.dump = dump;
    decode_stream(ds, ds_len, &st);
    printf("ok=%llu fail=%llu resyncs=%llu\n",
           (unsigned long long)st.ok, (unsigned long long)st.fail, (unsigned long long)st.resyncs);
    if (dump) { fclose(dump); printf("дамп: %s\n", dump_path); }

    dst_close(h);
    free(buf);
    return 0;
}

int main(int argc, char **argv)
{
    if (argc < 2) return selftest();
    const char *dump = NULL;
    if (argc >= 4 && strcmp(argv[2], "--dsd") == 0) dump = argv[3];
    return run_file(argv[1], dump);
}

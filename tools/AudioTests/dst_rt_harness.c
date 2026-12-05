/* dst_rt_harness.c — побайтная сверка DST-энкодера на эталонном декодере.
 *
 * Вход: rt_cases.bin — последовательность кейсов:
 *   u32 LE: channels, samples_per_frame, frame_len, dsd_len
 *   uint8 frame[frame_len]
 *   uint8 ref_dsd[dsd_len]            (интерлив: out[(i>>3)*ch + ch])
 * Для каждого кейса вызывается dst_decode_frame; результат сверяется
 * с ref_dsd побайтно. Отчёт: PASS/FAIL + первый расходящийся байт.
 *
 * Сборка: gcc -O2 -I. dst_rt_harness.c dst_dec.c -o dst_rt_harness
 * (dst_dec.c — эталонный декодер вашего дерева; при несовпадении API
 *  правится только блок адаптации ниже).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

#if defined(__has_include)
#  if __has_include("dst_dec.h")
#    include "dst_dec.h"
#    define H_HAVE_HEADER 1
#  endif
#endif

#ifndef H_HAVE_HEADER
/* ------------------------- БЛОК АДАПТАЦИИ -------------------------
 * Подставьте объявления из вашего dst_dec.c. Ниже — интерфейс, под
 * которым харнесс собирался в проверочном прогоне (API с хэндлом):
 *   void *dst_open(int channels, int frame_bytes);
 *   int   dst_decode_frame(void *h, const uint8_t *src, int src_len,
 *                          uint8_t *dst, int dst_len);
 *   void  dst_close(void *h);
 * Если сигнатуры вашего декодера отличаются — отредактируйте
 * run_case(); остальной код не трогайте.
 */
void *dst_open(int channels, int frame_bytes);
int   dst_decode_frame(void *h, const uint8_t *src, int src_len,
                       uint8_t *dst, int dst_len);
void  dst_close(void *h);
#define H_USE_HANDLE 1
#endif

static int run_case(const uint8_t *frame, uint32_t flen,
                    uint8_t *out, uint32_t dlen,
                    uint32_t ch, uint32_t spf)
{
#ifdef H_USE_HANDLE
    void *h = dst_open((int)ch, (int)(spf / 8 * ch));
    if (!h)
        return -2;
    int rc = dst_decode_frame(h, frame, (int)flen, out, (int)dlen);
    dst_close(h);
    return rc;
#else
    return dst_decode_frame(frame, (int)flen, out, (int)dlen, (int)ch, (int)spf);
#endif
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: %s rt_cases.bin\n", argv[0]);
        return 2;
    }
    FILE *f = fopen(argv[1], "rb");
    if (!f) { perror("rt_cases.bin"); return 2; }

    uint32_t total = 0, passed = 0;
    for (;;) {
        uint32_t hdr[4];
        if (fread(hdr, 4, 4, f) != 4)
            break;
        uint32_t ch = hdr[0], spf = hdr[1], flen = hdr[2], dlen = hdr[3];
        uint8_t *frame = (uint8_t *)malloc(flen ? flen : 1);
        uint8_t *ref   = (uint8_t *)malloc(dlen ? dlen : 1);
        uint8_t *out   = (uint8_t *)calloc(dlen ? dlen : 1, 1);
        if (!frame || !ref || !out) { fprintf(stderr, "oom\n"); return 2; }
        if (fread(frame, 1, flen, f) != flen ||
            fread(ref, 1, dlen, f) != dlen) {
            fprintf(stderr, "truncated case %u\n", total + 1);
            return 2;
        }
        total++;
        int rc = run_case(frame, flen, out, dlen, ch, spf);
        if (rc == 0 && dlen && memcmp(out, ref, dlen) == 0) {
            passed++;
            printf("case %u: PASS (%u bytes dsd)\n", total, dlen);
        } else {
            uint32_t pos = 0;
            while (pos < dlen && out[pos] == ref[pos])
                pos++;
            printf("case %u: FAIL (rc=%d, first mismatch at byte %u: got %02x, want %02x)\n",
                   total, rc, pos,
                   pos < dlen ? out[pos] : 0,
                   pos < dlen ? ref[pos] : 0);
        }
        free(frame); free(ref); free(out);
    }
    fclose(f);
    printf("total: %u/%u PASS\n", passed, total);
    return (total && passed == total) ? 0 : 1;
}

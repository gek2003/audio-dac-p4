/* dst_rt_harness_adapted.c — побайтная сверка DST-декодера на эталонных кейсах.
 *
 * Адаптация исходного dst_rt_harness.c под API декодера из main/dst_dec.c:
 *   dst_handle_t dst_open(uint32_t dsd_rate, uint8_t channels);
 *   esp_err_t    dst_decode_frame(dst_handle_t s, const uint8_t *data,
 *                                 size_t len, uint8_t *out);
 *   void         dst_close(dst_handle_t h);
 *
 * Отличия от оригинала (правится ТОЛЬКО блок адаптации и run_case()):
 *   - dst_open(dsd_rate, channels): dsd_rate вычисляется из
 *     samples_per_frame по формуле декодера
 *     dsd_rate = 44100 * samples_per_frame / 588;
 *   - dst_decode_frame() принимает 4 аргумента (без dst_len):
 *     длина выхода известна декодеру из контекста (frame_bytes).
 *
 * Вход: rt_cases.bin — последовательность кейсов:
 *   u32 LE: channels, samples_per_frame, frame_len, dsd_len
 *   uint8 frame[frame_len]
 *   uint8 ref_dsd[dsd_len]            (интерлив: out[(i>>3)*ch + ch])
 *
 * Сборка:
 *   gcc -O2 -I. -Ibench_stubs dst_rt_harness_adapted.c dst_dec.c -o dst_rt_harness
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

#include "dst_dec.h"

/* ------------------------- БЛОК АДАПТАЦИИ ------------------------- */
/* dst_decode_frame принимает 4 аргумента: длина выхода берётся
 * из контекста декодера (s->frame_bytes), поэтому параметр dlen
 * используется только для выделения буфера и сверки. */
#define H_USE_HANDLE 1

/* ------------------------------ run_case --------------------------- */

static int run_case(const uint8_t *frame, uint32_t flen,
                    uint8_t *out, uint32_t dlen,
                    uint32_t ch, uint32_t spf)
{
    /* dsd_rate = 44100 * samples_per_frame / 588 (см. dst_dec.c) */
    uint32_t dsd_rate = (uint32_t)((44100ULL * spf) / 588ULL);

    dst_handle_t h = dst_open(dsd_rate, (uint8_t)ch);
    if (!h)
        return -2;
    esp_err_t rc = dst_decode_frame(h, frame, (size_t)flen, out);
    dst_close(h);
    /* нормализация кода: 0 = ESP_OK, всё прочее — ошибка */
    return (rc == ESP_OK) ? 0 : (int)rc;
}

/* ------------------------------- main ------------------------------ */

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

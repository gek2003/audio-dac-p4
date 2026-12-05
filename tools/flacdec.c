/* flacdec.c — минимальный FLAC-декодер для хост-верификации тракта.
   Часть проекта audio-dac-p4. Лицензия — см. LICENSE в корне репозитория. */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

static uint8_t *B; static size_t FSZ;
static uint64_t bp; static int ER;

static inline int gb(void){
    size_t by = bp >> 3;
    if(by >= FSZ){ if(!ER) ER = 99; return 0; }
    int b = (B[by] >> (7 - (bp & 7))) & 1;
    bp++;
    return b;
}
static inline uint32_t rd(int n){
    uint32_t v = 0;
    for(int i = 0; i < n; i++) v = (v << 1) | (uint32_t)gb();
    return v;
}
static inline int32_t sext(uint32_t v, int bits){
    if(bits <= 0 || bits >= 32) return (int32_t)v;
    uint32_t m = 1u << (bits - 1);
    return (int32_t)((v ^ m) - m);
}
static uint8_t t8[256]; static uint16_t t16[256];
static void inittabs(void){
    for(int i=0;i<256;i++){
        uint8_t c = (uint8_t)i;
        for(int j=0;j<8;j++) c = (c & 0x80) ? (uint8_t)((c << 1) ^ 0x07) : (uint8_t)(c << 1);
        t8[i] = c;
        uint16_t d = (uint16_t)(i << 8);
        for(int j=0;j<8;j++) d = (d & 0x8000) ? (uint16_t)((d << 1) ^ 0x8005) : (uint16_t)(d << 1);
        t16[i] = d;
    }
}
static uint8_t crc8b(uint64_t s, uint64_t e){ uint8_t c=0; for(uint64_t p=s;p<e;p++) c = (uint8_t)(t8[c ^ B[p]]); return c; }
static uint16_t crc16b(uint64_t s, uint64_t e){ uint16_t c=0; for(uint64_t p=s;p<e;p++) c = (uint16_t)((c << 8) ^ t16[(c >> 8) ^ B[p]]); return c; }

static uint64_t read_utf8num(void){
    uint32_t b0 = rd(8);
    if(b0 < 0x80) return b0;
    int n; uint64_t v;
    if((b0 & 0xE0) == 0xC0){ n=1; v = b0 & 0x1F; }
    else if((b0 & 0xF0) == 0xE0){ n=2; v = b0 & 0x0F; }
    else if((b0 & 0xF8) == 0xF0){ n=3; v = b0 & 0x07; }
    else if((b0 & 0xFC) == 0xF8){ n=4; v = b0 & 0x03; }
    else if((b0 & 0xFE) == 0xFC){ n=5; v = b0 & 0x01; }
    else { ER = 21; return 0; }
    for(int i=0;i<n;i++){ uint32_t c = rd(8); if((c & 0xC0) != 0x80){ ER = 22; return 0; } v = (v << 6) | (c & 0x3F); }
    return v;
}

static int32_t RES[65536], SUB0[65536], SUB1[65536];
static int32_t COEF[33];

static int decode_residual(int order, int n, int32_t *out){
    int method = (int)rd(2);
    if(method > 1){ ER = 40; return -1; }
    int po = (int)rd(4);
    if((1u << po) > (uint32_t)n){ ER = 41; return -1; }
    int parts = 1 << po, base = n >> po, idx = 0;
    for(int p = 0; p < parts; p++){
        int psize = (p == parts-1) ? (n - base*(parts-1)) : base;
        if(p == 0) psize -= order;
        if(psize < 0){ ER = 43; return -1; }
        int kb = 4 + method;
        uint32_t k = rd(kb);
        if(k == (1u << kb) - 1){
            uint32_t k2 = rd(5);
            for(int i = 0; i < psize; i++) out[idx++] = sext(rd((int)k2), (int)k2);
        } else {
            for(int i = 0; i < psize; i++){
                uint32_t q = 0;
                while(!ER && gb() == 0){ if(++q > (1u<<28)){ ER = 44; return -1; } }
                if(ER) return -1;
                uint32_t raw = (q << k) | rd((int)k);
                out[idx++] = (raw & 1) ? -(int32_t)((raw + 1) >> 1) : (int32_t)(raw >> 1);
            }
        }
    }
    return 0;
}

static int decode_subframe(int n, int bps, int side, int32_t *out){
    uint32_t b8 = rd(8);
    if(b8 & 0x80){ ER = 50; return -1; }
    int t6 = (int)((b8 >> 1) & 0x3F);
    int wasted = 0;
    if(b8 & 1){
        while(!ER && gb() == 0){ if(++wasted > 63){ ER = 51; return -1; } }
        if(ER) return -1;
        wasted++;  /* unary value k-1 = zeros, so k = zeros+1 */
    }
    int sbps = bps - wasted + (side ? 1 : 0);
    if(sbps <= 0 || sbps > 32){ ER = 52; return -1; }
    if(t6 == 0){
        int32_t s = sext(rd(sbps), sbps);
        for(int i = 0; i < n; i++) out[i] = s;
    } else if(t6 == 1){
        for(int i = 0; i < n; i++) out[i] = sext(rd(sbps), sbps);
    } else if(t6 >= 8 && t6 <= 12){
        int order = t6 - 8;
        for(int i = 0; i < order; i++) out[i] = sext(rd(sbps), sbps);
        if(decode_residual(order, n, RES)) return -1;
        switch(order){
        case 0: for(int i=0;i<n;i++) out[i] = RES[i]; break;
        case 1: for(int i=1;i<n;i++) out[i] = RES[i-1] + out[i-1]; break;
        case 2: for(int i=2;i<n;i++) out[i] = RES[i-2] + 2*out[i-1] - out[i-2]; break;
        case 3: for(int i=3;i<n;i++) out[i] = RES[i-3] + 3*out[i-1] - 3*out[i-2] + out[i-3]; break;
        default: for(int i=4;i<n;i++) out[i] = RES[i-4] + 4*out[i-1] - 6*out[i-2] + 4*out[i-3] - out[i-4]; break;
        }
    } else if(t6 >= 32){
        int order = t6 - 31;
        if(order > n){ ER = 53; return -1; }
        for(int i = 0; i < order; i++) out[i] = sext(rd(sbps), sbps);
        int prec = (int)rd(4) + 1;
        int shift = (int)rd(5);
        for(int i = 0; i < order; i++) COEF[i] = sext(rd(prec), prec);
        if(decode_residual(order, n, RES)) return -1;
        for(int i = order; i < n; i++){
            int64_t s = 0;
            for(int j = 0; j < order; j++) s += (int64_t)COEF[j] * out[i - 1 - j];
            out[i] = RES[i - order] + (int32_t)(s >> shift);
        }
    } else { ER = 54; return -1; }
    if(wasted) for(int i = 0; i < n; i++) out[i] <<= wasted;
    return 0;
}

static int decode_frame(FILE *fo, int bps_stream, uint32_t max_bs, int *out_n){
    uint64_t fs = bp;
    uint32_t sync = rd(14);
    if(sync != 0x3FFE){ ER = 10; return -1; }
    rd(1); rd(1);
    int bsc = (int)rd(4), src = (int)rd(4), chm = (int)rd(4), bpc = (int)rd(3);
    rd(1);
    uint64_t fnum = read_utf8num();
    if(ER) return -1;
    int n = 0;
    if(bsc == 0) n = (int)max_bs;
    else if(bsc == 1) n = 192;
    else if(bsc >= 2 && bsc <= 5) n = 576 << (bsc - 2);
    else if(bsc == 6) n = (int)rd(8) + 1;
    else if(bsc == 7) n = (int)rd(16) + 1;
    else n = 256 << (bsc - 8);
    int ch, decorr = 0;
    if(chm <= 7) ch = chm + 1;
    else if(chm <= 10){ ch = 2; decorr = chm; }
    else { ER = 11; return -1; }
    if(bpc == 3 || bpc > 7){ ER = 12; return -1; }
    static const int btab[8] = {0,8,12,0,16,20,24,32};
    int fbps = (bpc == 0) ? bps_stream : btab[bpc];
    if(fbps == 0){ ER = 16; return -1; }
    /* CRC-8 of header */
    if(bp & 7){ ER = 13; return -1; }
    uint64_t hstart = fs >> 3, hcur = bp >> 3;
    uint8_t c8 = crc8b(hstart, hcur);
    uint8_t stored8 = (uint8_t)rd(8);
    if(c8 != stored8){ ER = 14; return -1; }

    int32_t *outs[2] = {SUB0, SUB1};
    int32_t *CUR[2] = {SUB0, SUB1};
    for(int c = 0; c < ch; c++){
        int side = (decorr == 8 && c == 1) || (decorr == 9 && c == 0) || (decorr == 10 && c == 1);
        if(decode_subframe(n, fbps, side, CUR[c])) return -1;
    }
    int32_t *L, *R;
    if(decorr == 8){ L = CUR[0]; R = CUR[1];
        for(int i=0;i<n;i++) R[i] = L[i] - R[i];
    } else if(decorr == 9){ L = CUR[0]; R = CUR[1];
        for(int i=0;i<n;i++) L[i] = R[i] - L[i];
    } else if(decorr == 10){ L = CUR[0]; R = CUR[1];
        for(int i=0;i<n;i++){
            int64_t mid = ((int64_t)L[i] << 1) | ((uint32_t)R[i] & 1);
            int32_t s = R[i];
            L[i] = (int32_t)((mid + s) >> 1);
            R[i] = (int32_t)((mid - s) >> 1);
        }
    } else { L = CUR[0]; R = CUR[1]; }
    while((bp & 7) && !ER) gb();
    if(ER) return -1;
    uint64_t fstart = fs >> 3, fend = bp >> 3;
    uint16_t c16 = crc16b(fstart, fend);
    uint16_t stored = (uint16_t)rd(16);
    if(c16 != stored){ ER = 15; return -1; }
    /* write PCM 24-bit LE interleaved */
    int bpl = (bps_stream + 7) / 8;
    for(int i = 0; i < n; i++){
        uint32_t vl = (uint32_t)L[i] & 0xFFFFFF, vr = (uint32_t)R[i] & 0xFFFFFF;
        fputc(vl & 0xFF, fo); fputc((vl >> 8) & 0xFF, fo); fputc((vl >> 16) & 0xFF, fo);
        fputc(vr & 0xFF, fo); fputc((vr >> 8) & 0xFF, fo); fputc((vr >> 16) & 0xFF, fo);
        (void)bpl;
    }
    *out_n = n;
    return 0;
}

int main(int argc, char **argv){
    inittabs();
    FILE *fi = fopen(argv[1], "rb");
    fseek(fi, 0, SEEK_END); long sz = ftell(fi); fseek(fi, 0, SEEK_SET);
    B = malloc(sz); fread(B, 1, sz, fi); fclose(fi); FSZ = (size_t)sz;
    if(!(B[0]==0x66 && B[1]==0x4C && B[2]==0x61 && B[3]==0x43)){ printf("ERR no fLaC\n"); return 2; }
    uint32_t sr, ch, bps; uint64_t total; uint8_t md5[16];
    uint64_t p = 32;
    for(;;){
        uint64_t blk = p;
        bp = p;
        uint32_t last = rd(1), type = rd(7), len = rd(24);
        if(type == 0){
            rd(16); uint32_t mxb = rd(16); rd(24); rd(24);
            sr = rd(20); ch = rd(3) + 1; bps = rd(5) + 1; total = rd(36);
            for(int i=0;i<16;i++) md5[i] = rd(8);
            printf("STREAMINFO sr=%u ch=%u bps=%u total=%llu maxbs=%u md5=", sr, ch, bps, (unsigned long long)total, mxb);
            for(int i=0;i<16;i++) printf("%02x", md5[i]);
            printf("\n");
        }
        p = blk + 32 + (uint64_t)len * 8;
        if(last) break;
    }
    bp = p;
    printf("audio starts at byte %llu\n", (unsigned long long)(p >> 3));
    FILE *fo = fopen(argv[2], "wb");
    uint64_t samples = 0; uint64_t frames = 0;
    int maxframes = (argc > 3) ? atoi(argv[3]) : 0;
    while(samples < total){
        int n = 0; ER = 0;
        if(decode_frame(fo, bps, 4096, &n)){ 
            printf("FAIL frame %llu ER=%d bit=%llu (byte %llu)\n", (unsigned long long)frames, ER, (unsigned long long)bp, (unsigned long long)(bp>>3));
            return 1;
        }
        samples += n; frames++;
        if(maxframes && frames >= maxframes) break;
        if((frames % 1000) == 0) printf("frame %llu samples %llu\n", (unsigned long long)frames, (unsigned long long)samples);
    }
    fclose(fo);
    printf("OK frames=%llu samples=%llu (expected %llu)\n", (unsigned long long)frames, (unsigned long long)samples, (unsigned long long)total);
    return 0;
}

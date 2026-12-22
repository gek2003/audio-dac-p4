#include <stdlib.h>
#include <string.h>
#include <opus.h>
#include "esp_log.h"
#include "sdkconfig.h"
#include "xz_opus.h"

static const char *TAG = "xz_opus";
static OpusEncoder *s_enc;
static OpusDecoder *s_dec;

esp_err_t xz_opus_init(void){
    int err;
    s_enc = malloc(opus_encoder_get_size(1));
    s_dec = malloc(opus_decoder_get_size(1));
    if (!s_enc || !s_dec) return ESP_ERR_NO_MEM;
    err = opus_encoder_init(s_enc, 16000, 1, OPUS_APPLICATION_VOIP);
    if (err){ ESP_LOGE(TAG, "enc init %d", err); return ESP_FAIL; }
    opus_encoder_ctl(s_enc, OPUS_SET_BITRATE(CONFIG_XZ_OPUS_BITRATE));
    opus_encoder_ctl(s_enc, OPUS_SET_COMPLEXITY(5));
    err = opus_decoder_init(s_dec, 16000, 1);
    if (err){ ESP_LOGE(TAG, "dec init %d", err); return ESP_FAIL; }
    return ESP_OK;
}

int xz_opus_encode(const int16_t *pcm16k, int n, uint8_t *out, int cap){
    if (!s_enc || n % 960) return -1;
    int frames = n / 960, total = 0;
    for (int i = 0; i < frames; i++){
        int w = opus_encode(s_enc, pcm16k + i * 960, 960, out + total, cap - total);
        if (w < 0){ ESP_LOGE(TAG, "enc %d", w); return -1; }
        total += w;
    }
    return total;
}

int xz_opus_decode(const uint8_t *in, int len, int16_t *out, int cap){
    if (!s_dec) return -1;
    int n = opus_decode(s_dec, in, len, out, cap, 0);
    if (n < 0) ESP_LOGE(TAG, "dec %d", n);
    return n;
}

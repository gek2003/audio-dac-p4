/* Обёртка esp-sr AFE V2 (AFE_TYPE_VC, "MR"). mic/ref — моно 48 кГц,
 * децимация 48k -> 16k полифазным FIR (95 отводов, окно Хэмминга, fc = 7.2 кГц,
 * подавление алиасинга на 8 кГц −45 дБ).
 * Референс может опаздывать или не приходить (плеер на паузе) — тогда ref заполняем нулями. */
#include <string.h>
#include <stdint.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "sdkconfig.h"
#include "esp_afe_sr_iface.h"
#include "esp_afe_config.h"
#include "esp_afe_sr_models.h"   /* esp_afe_handle_from_config объявлена здесь */
#include "xz_afe.h"
#include "esp_log.h"
#include "esp_heap_caps.h"

static void mem_report(const char *at)
{
    ESP_LOGI("MEMCHK", "[%s] internal=%u dma=%u dma_largest=%u psram=%u",
             at,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_DMA),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_DMA),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
}

static const char *TAG = "xz_afe";
#define XZ_ACC_MAX 16384

/* ======================= FIR-дециматор 48k -> 16k =======================
 * 95 отводов, окно Хэмминга, срез 7.2 кГц. Затухание: 8 кГц −45 дБ,
 * 9 кГц −63 дБ, 16 кГц −90 дБ. Полифазный: MAC только на выходной отсчёт.
 * Одинаковый фильтр в mic и ref — групповая задержка взаимно сокращается,
 * выравнивание каналов для AEC не страдает. */
#define FIR_TAPS 95
static const float fir_coefs[FIR_TAPS] = {
    0.0001675639f, -0.0003298359f, -0.0005954044f, -0.0003796843f,
    0.0002205695f,  0.0007607094f,  0.0007323348f, -0.0000000000f,
   -0.0009530383f, -0.0012817353f, -0.0004762347f,  0.0010342513f,
    0.0020043704f,  0.0013383574f, -0.0007969096f, -0.0027692472f,
   -0.0026515550f,  0.0000000000f,  0.0033297945f,  0.0043684496f,
    0.0015800696f, -0.0033380309f, -0.0062943994f, -0.0040932275f,
    0.0023770794f,  0.0080708623f,  0.0075663354f, -0.0000000000f,
   -0.0091736251f, -0.0118721873f, -0.0042483137f,  0.0089069291f,
    0.0167253502f,  0.0108721113f, -0.0063381822f, -0.0217081480f,
   -0.0206455175f,  0.0000000000f,  0.0263239815f,  0.0354403780f,
    0.0133680882f, -0.0300693980f, -0.0620925059f, -0.0460476970f,
    0.0325121313f,  0.1508676819f,  0.2574644948f,  0.3002459665f,
    0.2574644948f,  0.1508676819f,  0.0325121313f, -0.0460476970f,
   -0.0620925059f, -0.0300693980f,  0.0133680882f,  0.0354403780f,
    0.0263239815f,  0.0000000000f, -0.0206455175f, -0.0217081480f,
   -0.0063381822f,  0.0108721113f,  0.0167253502f,  0.0089069291f,
   -0.0042483137f, -0.0118721873f, -0.0091736251f, -0.0000000000f,
    0.0075663354f,  0.0080708623f,  0.0023770794f, -0.0040932275f,
   -0.0062943994f, -0.0033380309f,  0.0015800696f,  0.0043684496f,
    0.0033297945f,  0.0000000000f, -0.0026515550f, -0.0027692472f,
   -0.0007969096f,  0.0013383574f,  0.0020043704f,  0.0010342513f,
   -0.0004762347f, -0.0012817353f, -0.0009530383f, -0.0000000000f,
    0.0007323348f,  0.0007607094f,  0.0002205695f, -0.0003796843f,
   -0.0005954044f, -0.0003298359f,  0.0001675639f,
};

typedef struct {
    float hist[FIR_TAPS];
    int pos, cnt;
} fir3_t;

/* Кладёт один входной отсчёт 48к. Вернёт 1 и запишет *out, когда готов
 * выходной отсчёт 16к (каждый третий вход). */
static inline int fir3_push(fir3_t *f, int16_t x, int16_t *out){
    f->hist[f->pos] = (float)x;
    f->pos = (f->pos + 1) % FIR_TAPS;
    if (++f->cnt < 3) return 0;
    f->cnt = 0;
    float acc = 0.0f;
    for (int j = 0; j < FIR_TAPS; j++)
        acc += fir_coefs[j] * f->hist[(f->pos + j) % FIR_TAPS];
    if (acc >  32767.0f) acc =  32767.0f;
    if (acc < -32768.0f) acc = -32768.0f;
    *out = (int16_t)(acc >= 0 ? acc + 0.5f : acc - 0.5f);
    return 1;
}

/* ============================= AFE V2 ================================== */

typedef struct {
    bool started, enabled;
    const esp_afe_sr_iface_t *h;   /* v2: хендл константный */
    esp_afe_sr_data_t *d;          /* v2: операции принимают данные */
    int chunk;                     /* сэмплов на канал за кадр feed */
    int nch;                       /* каналов feed (для "MR" = 2) */
    int16_t mic_acc[XZ_ACC_MAX]; int mic_n;
    int16_t ref_acc[XZ_ACC_MAX]; int ref_n;
    int ref_ttl;                   /* тики «живости» референса */
    fir3_t micf, reff;             /* ФНЧ-дециматоры: у каждого своя история */
    int16_t *feed_buf;
    void (*out)(const int16_t *, int);
} xz_afe_t;
static xz_afe_t s;

static void try_feed(void){
    if (!s.h || !s.d || !s.enabled) return;
    while (s.mic_n >= s.chunk){
        bool ref_live = (s.ref_ttl > 0);
        for (int i = 0; i < s.chunk; i++){
            int16_t r = ref_live ? s.ref_acc[i] : 0;
            s.feed_buf[2*i + 0] = s.mic_acc[i];
            s.feed_buf[2*i + 1] = r;
        }
        memmove(s.mic_acc, s.mic_acc + s.chunk, (s.mic_n - s.chunk) * 2);
        s.mic_n -= s.chunk;
        if (ref_live){
            memmove(s.ref_acc, s.ref_acc + s.chunk, (s.ref_n - s.chunk) * 2);
            s.ref_n -= s.chunk;
            if (--s.ref_ttl == 0) s.ref_n = 0;
        }
        s.h->feed(s.d, s.feed_buf);                    /* v2: arg = afe_data */

        afe_fetch_result_t *res = s.h->fetch(s.d);     /* v2: fetch возвращает результат */
        if (res && res->ret_value != ESP_FAIL && s.out)
            s.out(res->data, res->data_size / 2);      /* data_size в байтах */
    }
}

esp_err_t xz_afe_start(void){
    mem_report("before_afe");
    if (s.h) return ESP_OK;
    afe_config_t *cfg = afe_config_init("MR", NULL, AFE_TYPE_VC,
#if defined(CONFIG_XZ_AFE_HIGH_PERF) && CONFIG_XZ_AFE_HIGH_PERF
        AFE_MODE_HIGH_PERF
#else
        AFE_MODE_LOW_COST
#endif
    );
    if (!cfg) return ESP_ERR_NO_MEM;
    cfg->vad_init = false;          /* VAD — свой, клиентский (PTT) */
    cfg->memory_alloc_mode = AFE_MEMORY_ALLOC_MORE_PSRAM;   /* буферы AFE — в PSRAM */
    cfg->aec_init = false;          /* ЭКСПЕРИМЕНТ: без AEC ради внутренней памяти; вернуть true, когда бюджет позволит */

    s.h = esp_afe_handle_from_config(cfg);
    s.d = s.h ? s.h->create_from_config(cfg) : NULL;
    afe_config_free(cfg);           /* v2: конфиг освобождается после создания */

    if (!s.h || !s.d){
        ESP_LOGE(TAG, "AFE create failed");
        if (s.d && s.h) s.h->destroy(s.d);   /* подчистить полу-созданный инстанс */
        s.h = NULL; s.d = NULL;
        return ESP_FAIL;
    }

    s.chunk = s.h->get_feed_chunksize(s.d);
    s.nch   = s.h->get_feed_channel_num(s.d);   /* = 2 для "MR" */
    s.feed_buf = heap_caps_malloc(s.chunk * s.nch * sizeof(int16_t), MALLOC_CAP_8BIT);
    if (!s.feed_buf){
        ESP_LOGE(TAG, "feed_buf alloc failed (%d bytes)", s.chunk * s.nch * 2);
        s.h->destroy(s.d);                   /* полная уборка */
        s.h = NULL; s.d = NULL;
        return ESP_ERR_NO_MEM;
    }

    memset(&s.micf, 0, sizeof(s.micf));
    memset(&s.reff, 0, sizeof(s.reff));
    s.mic_n = 0; s.ref_n = 0; s.ref_ttl = 0;
    s.started = true;
    ESP_LOGI(TAG, "AFE start: chunk=%d nch=%d", s.chunk, s.nch);
    return ESP_OK;
}

void xz_afe_stop(void){
    if (s.d && s.h) s.h->destroy(s.d);
    s.h = NULL; s.d = NULL;
    s.started = false; s.enabled = false;
    s.mic_n = 0; s.ref_n = 0; s.ref_ttl = 0;
    if (s.feed_buf){ heap_caps_free(s.feed_buf); s.feed_buf = NULL; }
}

void xz_afe_set_out(void (*out)(const int16_t *, int)){ s.out = out; }
void xz_afe_enable(bool en){ s.enabled = en; }

void xz_afe_push_mic(const int16_t *mono48, int n){
    if (!s.started || !s.enabled || n < 1) return;
    while (n-- > 0){
        int16_t y;
        if (fir3_push(&s.micf, *mono48++, &y)){
            if (s.mic_n >= XZ_ACC_MAX){ s.mic_n = 0; }
            s.mic_acc[s.mic_n++] = y;
        }
    }
    try_feed();
}

void xz_afe_push_ref(const int16_t *mono48, int n){
    if (!s.started || n < 1) return;
    s.ref_ttl = 10;              /* ~100 мс живости */
    while (n-- > 0){
        int16_t y;
        if (fir3_push(&s.reff, *mono48++, &y)){
            if (s.ref_n >= XZ_ACC_MAX){ s.ref_n = 0; }
            s.ref_acc[s.ref_n++] = y;
        }
    }
}

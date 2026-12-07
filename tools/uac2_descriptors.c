#include "tusb.h"

/* =============================================================================
 * uac2_descriptors.c — каркас UAC2 (фаза 2, этап 2) для ESP32-P4
 *
 * В UAC2 списка частот в дескрипторе AS-интерфейса НЕТ (в отличие от UAC1).
 * Хост узнаёт частоты запросами к Clock Source:
 *   GET_RANGE (список диапазонов) и GET_CUR (текущая), меняет — SET_CUR.
 * Поэтому «multi-rate дескриптор» = Clock Source + ДВА alt-настройки AS
 * (по одной на семейство частот — у них разный wMaxPacketSize) + обработчики.
 *
 * Геометрия (сверена по дампам реальных UAC2-устройств и макросам TinyUSB):
 *   Clock Source = 8, Input Terminal = 17, Feature Unit = 6+(ch+1)*4 = 18 (стерео),
 *   Output Terminal = 12, AS_GENERAL = 16, Type I = 6, EP_GENERAL = 8.
 * Питфолл FU: три независимых источника дают 18 байт для стерео, но некоторые
 * хосты читают FU с включённым bCSourceID (19). Если после bring-up громкость/
 * мьют с хоста не приходят при живом остальном — первый подозреваемый этот
 * байт; проверяется сравнением lsusb -v с фактической раскладкой.
 *
 * Композит с MSC: в standalone bNumInterfaces=2 (AC+AS). При добавлении в
 * композит — пересчитать bNumInterfaces, bFirstInterface в IAD и сдвинуть
 * номера интерфейсов (bInterfaceNumber) на количество интерфейсов MSC.
 *
 * Порядок запросов: Windows/ALSA делают SET_CUR(freq) до SET_INTERFACE(alt);
 * macOS — наоборот. Частоту применяем в SET_CUR, а в uac2_set_itf_cb только
 * сверяем alt с активной частотой (см. ниже).
 * ============================================================================= */

/* --- Константы сущностей --- */
#define UAC2_IT_USB     0x01   /* Input Terminal  (USB streaming)  */
#define UAC2_FU         0x02   /* Feature Unit                      */
#define UAC2_OT_SPK     0x03   /* Output Terminal (speaker)        */
#define UAC2_CLK        0x40   /* Clock Source                      */

/* --- Таблицы частот (референс для валидации и I2S) --- */
static const uint32_t rates_441[] = { 44100,  88200, 176400, 352800 };
static const uint32_t rates_48 [] = { 48000,  96000, 192000, 384000 };

static uint32_t rate_known(uint32_t fs)
{
    for (size_t i = 0; i < sizeof(rates_441)/sizeof(rates_441[0]); i++)
        if (rates_441[i] == fs) return 1;
    for (size_t i = 0; i < sizeof(rates_48)/sizeof(rates_48[0]); i++)
        if (rates_48[i] == fs) return 1;
    return 0;
}

/* --- Device / Device Qualifier (dual speed) --- */
const uint8_t uac2_dev_desc[18] = {
    0x12, 0x01, 0x00, 0x02,             /* bcdUSB 2.00 */
    0xEF, 0x02, 0x01,                   /* Misc/IAD, bMaxPacketSize0 ниже */
    64, 0x00,                           /* bMaxPacketSize0 */
    0x30, 0xC9,                         /* idVendor: Espressif (ЗАПОЛНИТЬ, если свой) */
    0x01, 0x00,                         /* idProduct: ЗАПОЛНИТЬ фактическим */
    0x00, 0x01,                         /* bcdDevice 1.00 */
    0x01, 0x02, 0x03,                   /* iManufacturer/iProduct/iSerial */
    0x01,                               /* bNumConfigurations */
};

const uint8_t uac2_dev_qual_desc[] = {
    0x0A, 0x06, 0x00, 0x02, 0xEF, 0x02, 0x01, 64, 0x00, 0x01,
};

/* --- Configuration: IAD + AC + AS(alt0/1/2) --- */
/* Порядок: CFG(9) IAD(8) ACstd(9) CS-AC(9) CLK(8) IT(17) FU(18) OT(12)
            ASalt0(9) ASalt1(53) ASalt2(53)            => wTotalLength = 205 */
const uint8_t uac2_cfg_desc[] = {

    /* Configuration */
    0x09, 0x02, 0xCD, 0x00, 0x02, 0x01, 0x00, 0x80, 0x32,

    /* IAD: Audio Function, 2 интерфейса (AC + AS) */
    0x08, 0x0B, 0x00, 0x02, 0x01, 0x00, 0x20, 0x00,

    /* Interface 0, alt 0: AudioControl */
    0x09, 0x04, 0x00, 0x00, 0x00, 0x01, 0x00, 0x20, 0x00,

    /* CS AC Header: bcdADC 2.00, category IO-box(0x08), wTotalLength = 64 */
    0x09, 0x24, 0x01, 0x00, 0x02, 0x08, 0x40, 0x00, 0x00,

    /* Clock Source: internal programmable (мы сами переключаем кварцы), freq RW, validity RO */
    0x08, 0x24, 0x0A, UAC2_CLK, 0x03, 0x07, 0x00, 0x00,

    /* Input Terminal (USB streaming), 2 канала FL|FR */
    0x11, 0x24, 0x02, UAC2_IT_USB,
    0x01, 0x01,                          /* wTerminalType 0x0101 */
    0x00, UAC2_CLK, 0x02,                /* bAssoc, bCSourceID, bNrChannels */
    0x03, 0x00, 0x00, 0x00,              /* bmChannelConfig FL|FR */
    0x00,                                /* iChannelNames */
    0x00, 0x00,                          /* bmControls: нет */
    0x00,                                /* iTerminal */

    /* Feature Unit: master mute+volume RW, канальные — нет */
    0x12, 0x24, 0x06, UAC2_FU, UAC2_IT_USB,
    0x0F, 0x00, 0x00, 0x00,              /* master: mute(0b11)|volume(0b11)<<2 */
    0x00, 0x00, 0x00, 0x00,              /* ch1: нет */
    0x00, 0x00, 0x00, 0x00,              /* ch2: нет */
    0x00,                                /* iFeature */

    /* Output Terminal (speaker) */
    0x0C, 0x24, 0x03, UAC2_OT_SPK,
    0x01, 0x03,                          /* wTerminalType 0x0301 */
    0x00, UAC2_FU, UAC2_CLK,
    0x00, 0x00,                          /* bmControls */
    0x00,                                /* iTerminal */

    /* Interface 1 alt 0: AS, нулевая полоса */
    0x09, 0x04, 0x01, 0x00, 0x00, 0x01, 0x02, 0x20, 0x00,

    /* ---- Interface 1 alt 1: семейство 44,1 кГц ---- */
    0x09, 0x04, 0x01, 0x01, 0x02, 0x01, 0x02, 0x20, 0x00,
    /* CS AS General */
    0x10, 0x24, 0x01, UAC2_IT_USB,       /* bTerminalLink */
    0x00,                                /* bmControls */
    0x01,                                /* bFormatType I */
    0x01, 0x00, 0x00, 0x00,              /* bmFormats: PCM */
    0x02, 0x03, 0x00, 0x00, 0x00, 0x00,  /* bNrChannels, bmChannelConfig, iChannelNames */
    /* Type I: 4 байта/субслот, 32 бита */
    0x06, 0x24, 0x02, 0x01, 0x04, 32,
    /* EP OUT: iso, asynchronous.
     * wMaxPacketSize = ceil(352800/8000) фреймов/мкадр = 45 * 8 Б (32бит*2кан) = 360.
     * Внимание: 352800/8000 = 44.1 — НЕЦЕЛОЕ, окр. вверх; 353 кратно слоту
     * не является и невалидно для Type I. */
    0x07, 0x05, 0x01, 0x05, 360, 0x00, 0x01,
    /* CS EP: lock delay в сэмплах */
    0x08, 0x25, 0x01, 0x00, 0x00, 0x02, 0x00, 0x00,
    /* EP IN feedback: iso, usage=feedback, 4 байта */
    0x07, 0x05, 0x81, 0x11, 0x04, 0x00, 0x01,

    /* ---- Interface 1 alt 2: семейство 48 кГц ---- */
    0x09, 0x04, 0x01, 0x02, 0x02, 0x01, 0x02, 0x20, 0x00,
    0x10, 0x24, 0x01, UAC2_IT_USB,
    0x00, 0x01,
    0x01, 0x00, 0x00, 0x00,
    0x02, 0x03, 0x00, 0x00, 0x00, 0x00,
    0x06, 0x24, 0x02, 0x01, 0x04, 32,
    /* wMaxPacketSize = ceil(384000/8000)*8 = 384 */
    0x07, 0x05, 0x01, 0x05, 384, 0x00, 0x01,
    0x08, 0x25, 0x01, 0x00, 0x00, 0x02, 0x00, 0x00,
    0x07, 0x05, 0x81, 0x11, 0x04, 0x00, 0x01,
};

/* --- Обработчик Clock Source: где и живут частоты --- */

/* GET_RANGE(Sampling Frequency Control): wNumSubRanges + {dMIN,dMAX,dRES} на диапазон */
static uint8_t clock_range_buf[2 + 2*12];
static uint8_t clock_range_len;

void uac2_build_clock_ranges(void)
{
    uint8_t *p = clock_range_buf;
    *p++ = 0x02; *p++ = 0x00;                       /* 2 поддиапазона */
    /* семейство 44,1: 44100 .. 352800 шаг 44100 */
    uint32_t v = 44100;  memcpy(p, &v, 4); p += 4;
    v = 352800;          memcpy(p, &v, 4); p += 4;
    v = 44100;           memcpy(p, &v, 4); p += 4;
    /* семейство 48: 48000 .. 384000 шаг 48000 */
    v = 48000;           memcpy(p, &v, 4); p += 4;
    v = 384000;          memcpy(p, &v, 4); p += 4;
    v = 48000;           memcpy(p, &v, 4);
    clock_range_len = 2 + 24;
}

void uac2_apply_frequency(uint32_t fs);   /* forward: определён ниже */

static volatile uint32_t s_current_fs = 48000;

/* GET/SET запросы к Clock Source. Подключается как
 * tud_audio_get_req_entity_cb / tud_audio_set_req_entity_cb (класс driver). */
bool uac2_entity_req(uint8_t rhport, tusb_control_request_t const *req, uint8_t *buf)
{
    if (req->bEntityID != UAC2_CLK) return false;   /* дальше — FU volume/mute */

    switch (req->bRequest) {
    case AUDIO_CS_REQ_CUR:                          /* GET_CUR: текущая частота, 4 байта LE */
        memcpy(buf, (const void*)&s_current_fs, 4);
        return tud_control_xfer(rhport, req, buf, 4);

    case AUDIO_CS_REQ_RANGE:                        /* GET_RANGE: 26-байтовый буфер */
        return tud_control_xfer(rhport, req, clock_range_buf, clock_range_len);
    }
    return false;
}

bool uac2_entity_set(uint8_t rhport, tusb_control_request_t const *req,
                     uint8_t const *buf)
{
    if (req->bEntityID != UAC2_CLK) return false;
    if (req->bRequest != AUDIO_CS_REQ_CUR) return false;

    uint32_t fs;
    memcpy(&fs, buf, 4);
    if (!rate_known(fs)) return false;              /* хосту SET Interface не последует */

    uac2_apply_frequency(fs);                       /* синхронно, без vTaskDelay > 10 мс */
    return true;
}

/* --- Колбэк переключения частоты --- */
/* Вызывается из контекста control transfer: быстрое, синхронное,
 * без vTaskDelay > 10 мс. */
void uac2_apply_frequency(uint32_t fs)
{
    bool fam_441 = 0;
    for (size_t i = 0; i < sizeof(rates_441)/sizeof(rates_441[0]); i++)
        fam_441 |= (rates_441[i] == fs);

    /* 1. Мьют DAC по I2C — щелчок исключён */
    arvin_set_mute(true);                           /* TODO: ваш_проект */

    /* 2. Переключение кварца: GPIO на мультиплексор осцилляторов */
    clk_sel_select(fam_441 ? OSC_22_5792 : OSC_24_576);  /* TODO: ваш_проект */
    vTaskDelay(pdMS_TO_TICKS(2));                   /* стабилизация генератора */

    /* 3. Перестройка I2S: sample_rate и mclk_multiple под 512fs.
     * В slave-режиме P4 ограничение bclk_div >= 8: для 384k/32
     * BCLK = 24,576 МГц — впритык; закладывайте разбиение в конфиг каналов */
    i2s_reconfigure(fs, I2S_MCLK_MULTIPLE_512);     /* TODO: ваш_проект */

    /* 4. Сброс FIFO конвейера: старые сэмплы другой частоты недопустимы */
    pipeline_flush();                               /* TODO: ваш_проект */

    /* 5. Feedback: fs * 2^13 / 8000 (high speed, K = 13).
     * Опорные значения: 48k -> 49152 (0xC000), 44.1k -> 45158,
     * 192k -> 196608, 384k -> 393216.
     * Путь B (I2S slave от внешнего кварца): не вычислять из номинала, а
     * мерить от фактического кристалла:
     *   fb = fs_ном * 8192 / 8000 * (f_факт / f_ном) — уход +-50 ppm
     * компенсируется. */
    uint32_t fb = (uint32_t)(((uint64_t)fs * 8192ULL + 4000) / 8000);
    tud_audio_fb_set(fb);

    s_current_fs = fs;
    arvin_set_mute(false);                          /* TODO: ваш_проект */
}

/* SET_INTERFACE на AS-интерфейсе: сверяем alt с активной частотой.
 * Хосты с разным порядком (Windows: SET_CUR до SET_INTERFACE; macOS: наоборот)
 * — здесь ловим случай, когда хост выставил alt раньше, чем прислал частоту. */
bool uac2_set_itf_cb(uint8_t rhport, tusb_control_request_t const *req,
                     uint16_t alt)
{
    (void)rhport; (void)req;
    if (alt == 0) return true;                      /* нулевая полоса — поток закрыт */
    bool fam_441 = 0;
    for (size_t i = 0; i < sizeof(rates_441)/sizeof(rates_441[0]); i++)
        fam_441 |= (rates_441[i] == s_current_fs);
    /* alt1 — семейство 44,1; alt2 — семейство 48. При расхождении —
     * повторно применяем текущую частоту (идемпотентно). */
    if ((alt == 1) != fam_441)
        uac2_apply_frequency(s_current_fs);
    return true;
}

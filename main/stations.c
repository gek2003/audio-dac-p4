/* stations.c — встроенный список радиостанций + хранение в NVS.
 *
 * Формат блоба NVS (v1): [0] = число станций, далее count записей
 * sizeof(station_t) байт (name[64] + url[256], 320 на запись).
 *
 * Устойчивость: блобы, оставшиеся от прошлых версий прошивки, разбираются,
 * если возможно; чужой/битый блоб спасается сканом по подстрокам
 * "http(s)://". Если после загрузки станций 0 — сеются пресеты (список
 * не может остаться пустым из-за мусора в NVS).
 *
 * ВАЖНО: блоб NVS лежит в статике, не на стеке таска LVGL — переполнение
 * стека при save() исключено.
 */

#include "stations.h"

#include <stdbool.h>
#include <string.h>
#include "esp_log.h"
#include "nvs.h"
#include "nvs_flash.h"

static const char *TAG = "stations";

#define STATIONS_NVS_NS  "stations"
#define STATIONS_NVS_KEY "stations"

#define BLOB_CAP (1 + STATIONS_MAX * (int)sizeof(station_t))

static station_t s_list[STATIONS_MAX];
static int       s_count;
static uint8_t   s_blob[BLOB_CAP];

static const station_t s_presets[] = {
    /* личные */
    { "Ретро FM",         "http://pub0301.101.ru:8443/stream/proxy/Air/MP3/256/stream01" },
    { "Авторадио",        "http://pub0202-101.streamguys1.com:80/autoradio_mp3" },
    { "Радио Дача",       "http://vdfm.ru/dacha.mp3" },
    { "Дорожное радио",   "http://stream.radiorada.ru/mp3" },
    /* Radio Paradise (FLAC) */
    { "RP Main Mix",      "http://stream.radioparadise.com/flac" },
    { "RP Mellow Mix",    "http://stream.radioparadise.com/mellow-flac" },
    { "RP Rock Mix",      "http://stream.radioparadise.com/rock-flac" },
    { "RP Eclectic",      "http://stream.radioparadise.com/eclectic-flac" },
    { "RP Global",        "http://stream.radioparadise.com/global-flac" },
    /* SomaFM */
    { "SomaFM U80s",      "http://ice1.somafm.com/u80s-256-mp3" },
    { "SomaFM 70s",       "http://ice1.somafm.com/seventies-320-mp3" },
    { "SomaFM Lush",      "http://ice1.somafm.com/lush-256-mp3" },
    { "SomaFM Groove",    "http://ice1.somafm.com/groovesalad-256-mp3" },
    { "SomaFM Blender",   "http://ice1.somafm.com/beatblender-128-mp3" },
    /* классика / джаз / попса */
    { "Mother Earth Kl",  "http://server9.streamserver24.com:18910/motherearth.klassik" },
    { "Cesnet D-dur",     "http://radio.cesnet.cz:8000/cro-d-dur.flac" },
    { "Radio Swiss Jazz", "http://stream.srg-ssr.ch/m/rsj/mp3_128" },
    { "Радио JAZZ",       "http://jfm.streamon.ru/jfm_mp3" },
    { "Европа Плюс",      "http://ep-track.hostingradio.ru:8025/ep256256.mp3" },
    { "Радио Эрмитаж",    "http://mediatron2.radiomap.ru:8000/hermitage128" },
};
#define PRESETS_N ((int)(sizeof(s_presets) / sizeof(s_presets[0])))

static int find_url(const char *url)
{
    if (!url) return -1;
    for (int i = 0; i < s_count; i++)
        if (strcmp(s_list[i].url, url) == 0) return i;
    return -1;
}

static void save(void)
{
    nvs_handle_t h;
    if (nvs_open(STATIONS_NVS_NS, NVS_READWRITE, &h) != ESP_OK) {
        ESP_LOGE(TAG, "NVS open failed");
        return;
    }
    s_blob[0] = (uint8_t)s_count;
    if (s_count > 0)
        memcpy(s_blob + 1, s_list, (size_t)s_count * sizeof(station_t));
    esp_err_t err = nvs_set_blob(h, STATIONS_NVS_KEY, s_blob,
                                 1 + (size_t)s_count * sizeof(station_t));
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    if (err != ESP_OK)
        ESP_LOGE(TAG, "NVS save failed: %s", esp_err_to_name(err));
}

static int seed_presets(void)
{
    s_count = PRESETS_N < STATIONS_MAX ? PRESETS_N : STATIONS_MAX;
    memcpy(s_list, s_presets, (size_t)s_count * sizeof(station_t));
    save();
    ESP_LOGI(TAG, "Первый запуск: засеяно пресетов: %d", s_count);
    return s_count;
}

static bool entry_ok(const station_t *st)
{
    return st->name[0] != '\0' &&
           (strncmp(st->url, "http://", 7) == 0 ||
            strncmp(st->url, "https://", 8) == 0);
}

/* Разбор блоба v1. Возвращает число валидных записей (0 — не наш формат). */
static int blob_parse(const uint8_t *buf, size_t len)
{
    if (len < 1) return 0;
    int cnt = buf[0];
    if (cnt <= 0 || cnt > STATIONS_MAX) return 0;
    if (len < 1 + (size_t)cnt * sizeof(station_t)) return 0;

    memcpy(s_list, buf + 1, (size_t)cnt * sizeof(station_t));
    for (int i = 0; i < cnt; i++) {
        s_list[i].name[sizeof(s_list[i].name) - 1] = '\0';
        s_list[i].url[sizeof(s_list[i].url) - 1]   = '\0';
    }
    int ok = 0;
    for (int i = 0; i < cnt; i++)
        if (entry_ok(&s_list[i])) s_list[ok++] = s_list[i];
    return ok;
}

/* Спасение чужого блоба: скан по "http(s)://" без выхода за границы.
 * Возвращает число восстановленных станций (с дедупликацией). */
static int blob_salvage(const uint8_t *buf, size_t len)
{
    int n = 0;
    size_t i = 0;
    while (i < len && n < STATIONS_MAX) {
        size_t scheme = 0;
        if (len - i >= 8 && memcmp(buf + i, "https://", 8) == 0)      scheme = 8;
        else if (len - i >= 7 && memcmp(buf + i, "http://", 7) == 0)  scheme = 7;
        else { i++; continue; }

        size_t start = i, j = i + scheme;
        while (j < len && j - start < sizeof(s_list[0].url) - 1 &&
               buf[j] >= 0x21 && buf[j] != '"')
            j++;

        station_t st;
        memset(&st, 0, sizeof(st));
        memcpy(st.url, buf + start, j - start);

        /* имя — из hostname */
        const uint8_t *host = buf + start + scheme;
        const uint8_t *hend = host;
        const uint8_t *stop = buf + j;
        while (hend < stop && *hend && *hend != '/' && *hend != ':')
            hend++;
        size_t hlen = (size_t)(hend - host);
        if (hlen > sizeof(st.name) - 1) hlen = sizeof(st.name) - 1;
        memcpy(st.name, host, hlen);

        if (entry_ok(&st) && find_url(st.url) < 0) {
            s_list[n++] = st;
        }
        i = j;
    }
    return n;
}

void stations_load(void)
{
    s_count = 0;

    nvs_handle_t h;
    esp_err_t err = nvs_open(STATIONS_NVS_NS, NVS_READONLY, &h);
    if (err != ESP_OK) {
        ESP_LOGI(TAG, "NVS: нет хранилища станций");
        seed_presets();
        return;
    }

    size_t len = 0;
    bool have = false;
    err = nvs_get_blob(h, STATIONS_NVS_KEY, NULL, &len);
    if (err == ESP_OK && len > 0 && len <= BLOB_CAP) {
        if (nvs_get_blob(h, STATIONS_NVS_KEY, s_blob, &len) == ESP_OK)
            have = true;
    }
    nvs_close(h);

    if (have) {
        int n = blob_parse(s_blob, len);
        if (n > 0) {
            s_count = n;
            ESP_LOGI(TAG, "Станций в NVS: %d", n);
            return;
        }
        n = blob_salvage(s_blob, len);
        if (n > 0) {
            s_count = n;
            save(); /* перезаписать блоб в чистый формат v1 */
            ESP_LOGW(TAG, "Восстановлено станций из NVS: %d (блоб был не в нашем формате)", n);
            return;
        }
    }

    ESP_LOGW(TAG, "NVS пуст или блоб не читается — сею пресеты");
    seed_presets();
}

int stations_count(void)
{
    return s_count;
}

const station_t *stations_get(int idx)
{
    if (idx < 0 || idx >= s_count) return NULL;
    return &s_list[idx];
}

int stations_add(const char *name, const char *url)
{
    if (!url || !*url) return -1;
    if (find_url(url) >= 0) return -2;
    if (s_count >= STATIONS_MAX) return -3;

    station_t *st = &s_list[s_count];
    memset(st, 0, sizeof(*st));
    if (name && *name) {
        strncpy(st->name, name, sizeof(st->name) - 1);
    } else {
        const char *h = strstr(url, "://");
        h = h ? h + 3 : url;
        strncpy(st->name, h, sizeof(st->name) - 1);
        char *slash = strchr(st->name, '/');
        if (slash) *slash = '\0';
    }
    strncpy(st->url, url, sizeof(st->url) - 1);

    save();
    return s_count++;
}

void stations_remove(int idx)
{
    if (idx < 0 || idx >= s_count) return;
    memmove(&s_list[idx], &s_list[idx + 1],
            (size_t)(s_count - idx - 1) * sizeof(station_t));
    s_count--;
    save();
}

const char *stations_name_from_url(const char *url)
{
    int i = find_url(url);
    return i >= 0 ? s_list[i].name : NULL;
}

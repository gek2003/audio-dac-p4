/**
 * @file stations.c
 * @brief Список радиостанций: встроенные пресеты + NVS-хранение.
 *
 * Формат блоба NVS — v1 (как в исходном проекте):
 *   byte 0      : количество станций N
 *   далее N     : station_t (имя 64 байта + url 256 байта, NUL-терминированы)
 *
 * Прочность:
 *  - блоб собирается в статическом буфере (не на стеке таска LVGL);
 *  - чтение строго по границам (got/end), чужой формат спасается
 *    сканом по "http://"/"https://", дубликаты отбрасываются;
 *  - пустой список невозможен: сеются пресеты.
 */

#include "stations.h"

#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <time.h>

#include "esp_log.h"
#include "nvs_flash.h"
#include "nvs.h"

static const char *TAG = "stations";

#define STATIONS_NVS_NS   "radio"
#define STATIONS_NVS_KEY  "stations"
#define BLOB_CAP          (1 + STATIONS_MAX * (int)sizeof(station_t))

/* Таблица встроенных пресетов (наименования как хочется видеть в списке).
 * Все потоки — MP3/FLAC (AAC не включаем, декодер платы не играет).
 * Мёртвые потоки в таблицу не включаем: pub0301.101.ru:8443 отвергает
 * соединения (проверено с ПК 21.12.2026) — удалён, миграция чистит его из NVS. */
static const station_t s_presets[] = {
    /* --- фавориты (RU) --- */
    { "Ретро FM",        "http://emgregion.hostingradio.ru:8064/moscow.retrofm.mp3"      },
    { "Радио Дача",      "http://listen.vdfm.ru:8000/dacha"                      },
    { "Дорожное радио",  "https://dorognoe.hostingradio.ru/dorognoe"                     },
    /* --- российские сети (все MP3) --- */
    { "Европа Плюс",     "https://europaplus.hostingradio.ru:8030/ep128"                 },
    { "Радио JAZZ",      "https://nashe1.hostingradio.ru/jazz-128.mp3"                   },
    { "Радио Эрмитаж",   "https://hermitage.hostingradio.ru/hermitage128.mp3"            },
    { "НАШЕ Радио",      "https://nashe1.hostingradio.ru/nashe-128.mp3"                  },
    { "Радио Шансон",    "https://chanson.hostingradio.ru:8041/chanson128.mp3"           },
    { "Русское Радио",   "https://rusradio.hostingradio.ru/rusradio128.mp3"              },
    { "Радио Максимум",  "https://maximum.hostingradio.ru/maximum128.mp3"                },
    /* --- Radio Paradise (FLAC) --- */
    { "RP Main Mix",      "http://stream.radioparadise.com/flac"                         },
    { "RP Mellow Mix",    "http://stream.radioparadise.com/mellow-flac"                  },
    { "RP Rock Mix",      "http://stream.radioparadise.com/rock-flac"                    },
    { "RP Eclectic",      "http://stream.radioparadise.com/eclectic-flac"                },
    { "RP Global",        "http://stream.radioparadise.com/global-flac"                  },
    /* --- SomaFM (MP3) --- */
    { "SomaFM U80s",      "http://ice1.somafm.com/u80s-256-mp3"                          },
    { "SomaFM 70s",       "http://ice1.somafm.com/seventies-320-mp3"                     },
    { "SomaFM Lush",      "http://ice1.somafm.com/lush-256-mp3"                          },
    { "SomaFM Groove",    "http://ice1.somafm.com/groovesalad-256-mp3"                   },
    { "SomaFM Blender",   "http://ice1.somafm.com/beatblender-128-mp3"                   },
    /* --- классика / джаз / попса --- */
    { "Mother Earth Kl",  "http://server9.streamserver24.com:18910/motherearth.klassik"  },
    { "Cesnet D-dur",     "http://radio.cesnet.cz:8000/cro-d-dur.flac"                   },
    { "Radio Swiss Jazz", "http://stream.srg-ssr.ch/m/rsj/mp3_128"                       },
};
#define PRESETS_COUNT (sizeof(s_presets) / sizeof(s_presets[0]))

static station_t s_list[STATIONS_MAX];
static int       s_count = 0;
static uint8_t   s_blob[BLOB_CAP];   /* статика: не зависит от размера стека таска LVGL */

static void save(void)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(STATIONS_NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "nvs_open: %s", esp_err_to_name(err));
        return;
    }
    if (s_count > STATIONS_MAX) s_count = STATIONS_MAX;
    s_blob[0] = (uint8_t)s_count;
    memcpy(s_blob + 1, s_list, (size_t)s_count * sizeof(station_t));
    err = nvs_set_blob(h, STATIONS_NVS_KEY, s_blob, 1 + (size_t)s_count * sizeof(station_t));
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    if (err != ESP_OK) ESP_LOGE(TAG, "save: %s", esp_err_to_name(err));
}

static void seed_presets(void)
{
    s_count = 0;
    for (size_t i = 0; i < PRESETS_COUNT && s_count < STATIONS_MAX; i++) {
        s_list[s_count] = s_presets[i];
        /* имя пресета гарантированно влезает в station_t.name */
        s_list[s_count].name[sizeof(s_list[s_count].name) - 1] = '\0';
        s_list[s_count].url [sizeof(s_list[s_count].url)  - 1] = '\0';
        s_count++;
    }
    save();
    ESP_LOGI(TAG, "Первый запуск: засеяно пресетов: %d", s_count);
}

static void copy_str(char *dst, size_t cap, const char *src)
{
    size_t i = 0;
    if (cap == 0) return;
    while (src && src[i] && i < cap - 1) { dst[i] = src[i]; i++; }
    dst[i] = '\0';
}

static bool url_exists(const char *url)
{
    if (!url) return false;
    for (int i = 0; i < s_count; i++)
        if (strcmp(s_list[i].url, url) == 0) return true;
    return false;
}

/* Миграция: старые URL пресетов (уже лежат в NVS) -> актуальные.
 * new_url == NULL означает "поток мёртв — запись из NVS удалить".
 * Мёртвые потоки (проверено 21.12.2026):
 *   - pub0202-101.streamguys1.com:80/autoradio_mp3  (таймауты);
 *   - pub0301.101.ru:8443/... (любые варианты)      (Connection reset). */
static const struct { const char *old_url; const char *new_url; } s_migrate[] = {
    { "http://pub0301.101.ru:8443/stream/proxy/Air/MP3/256/stream01",
      "http://emgregion.hostingradio.ru:8064/moscow.retrofm.mp3" },
    { "http://pub0202-101.streamguys1.com:80/autoradio_mp3",
      NULL },   /* удалить */
    { "https://pub0301.101.ru:8443/stream/air/mp3/256/100",
      NULL },   /* удалить */
    { "http://vdfm.ru/dacha.mp3",
      "http://listen.vdfm.ru:8000/dacha" },
    { "https://listen2.vdfm.ru:8000/dacha",
      "http://listen.vdfm.ru:8000/dacha" },   /* listen2 отдаёт 301 и TLS-сброс; P2-22: тест без TLS */
    { "https://listen.vdfm.ru:8000/dacha",
      "http://listen.vdfm.ru:8000/dacha" },   /* P2-22: тест без TLS */      
    { "http://stream.radiorada.ru/mp3",
      "https://dorognoe.hostingradio.ru/dorognoe" },
    { "http://ep-track.hostingradio.ru:8025/ep256256.mp3",
      "https://europaplus.hostingradio.ru:8030/ep128" },
    { "http://jfm.streamon.ru/jfm_mp3",
      "https://nashe1.hostingradio.ru/jazz-128.mp3" },
    { "http://mediatron2.radiomap.ru:8000/hermitage128",
      "https://hermitage.hostingradio.ru/hermitage128.mp3" },
};
#define MIGRATE_COUNT (sizeof(s_migrate) / sizeof(s_migrate[0]))

static void migrate_urls(void)
{
    int migrated = 0;
    for (int i = 0; i < s_count; i++) {
        for (size_t m = 0; m < MIGRATE_COUNT; m++) {
            if (strcmp(s_list[i].url, s_migrate[m].old_url) != 0) continue;
            if (s_migrate[m].new_url == NULL) {
                /* поток мёртв — запись удалить */
                for (int j = i; j < s_count - 1; j++) s_list[j] = s_list[j + 1];
                s_count--;
                i--;
                migrated++;
                break;
            }
            if (!url_exists(s_migrate[m].new_url)) {
                copy_str(s_list[i].url, sizeof(s_list[i].url), s_migrate[m].new_url);
                migrated++;
            } else {
                /* новая уже есть — дубль удалить */
                for (int j = i; j < s_count - 1; j++) s_list[j] = s_list[j + 1];
                s_count--;
                i--;
            }
            break;
        }
    }
    if (migrated) {
        save();
        ESP_LOGI(TAG, "Миграция URL станций: обновлено %d (станций теперь %d)", migrated, s_count);
    }
}

/* Спасение: блоб не в нашем формате. Достаём URL сканом по подстрокам. */
static void salvage_blob(const uint8_t *buf, size_t len)
{
    static const char *schemes[] = { "http://", "https://" };
    int found = 0;
    size_t pos = 0;

    s_count = 0;
    while (pos < len && s_count < STATIONS_MAX) {
        size_t best = len;
        for (size_t k = 0; k < sizeof(schemes) / sizeof(schemes[0]); k++) {
            const char *p = memchr(buf + pos, schemes[k][0], len - pos);
            while (p) {
                size_t off = (size_t)(p - (const char *)(buf + pos));
                if (off + strlen(schemes[k]) <= len - pos &&
                    memcmp(buf + pos + off, schemes[k], strlen(schemes[k])) == 0) {
                    if (pos + off < best) best = pos + off;
                    break;
                }
                p = memchr(p + 1, schemes[k][0], (len - pos) - off - 1);
            }
        }
        if (best >= len) break;

        size_t end = best;
        while (end < len && buf[end] != 0 && buf[end] != '"' && buf[end] != '\'' &&
               buf[end] != '\r' && buf[end] != '\n' && buf[end] != ' ' && buf[end] != ',' &&
               buf[end] != '}' && buf[end] != ']' && buf[end] != '<' && buf[end] != '>')
            end++;
        size_t ulen = end - best;
        if (ulen > 0 && ulen < sizeof(((station_t *)0)->url)) {
            char url[256];
            memcpy(url, buf + best, ulen);
            url[ulen] = '\0';
            if (!url_exists(url)) {
                /* имя — из hostname: между "//" и первым "/" или ":" */
                const char *h = strstr(url, "//");
                h = h ? h + 2 : url;
                char name[64];
                size_t n = 0;
                while (h[n] && h[n] != '/' && h[n] != ':' && n < sizeof(name) - 1) {
                    name[n] = h[n];
                    n++;
                }
                if (n == 0) { snprintf(name, sizeof(name), "Station %d", s_count + 1); n = strlen(name); }
                name[n] = '\0';
                copy_str(s_list[s_count].name, sizeof(s_list[s_count].name), name);
                copy_str(s_list[s_count].url,  sizeof(s_list[s_count].url),  url);
                s_count++;
                found++;
            }
        }
        pos = end;
    }

    if (found) {
        migrate_urls();
        save();
        ESP_LOGW(TAG, "Восстановлено станций из NVS: %d (блоб был не в нашем формате)", s_count);
    } else {
        ESP_LOGW(TAG, "NVS: читаемый блок не найден, сеем пресеты");
        seed_presets();
    }
}

static void load(void)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(STATIONS_NVS_NS, NVS_READONLY, &h);
    if (err != ESP_OK) {
        ESP_LOGI(TAG, "NVS: раздел 'radio' не открыт (%s) — посев", esp_err_to_name(err));
        seed_presets();
        return;
    }
    size_t len = BLOB_CAP;
    err = nvs_get_blob(h, STATIONS_NVS_KEY, s_blob, &len);
    nvs_close(h);
    if (err == ESP_ERR_NVS_NOT_FOUND || (err == ESP_OK && len == 0)) {
        seed_presets();
        return;
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "nvs_get_blob: %s — посев", esp_err_to_name(err));
        seed_presets();
        return;
    }

    /* Валидация формата v1: счётчик <= MAX и размер точно сходится. */
    uint8_t n = s_blob[0];
    if (n > STATIONS_MAX || (size_t)len != 1 + (size_t)n * sizeof(station_t)) {
        salvage_blob(s_blob, len);
        return;
    }

    /* Копируем записи, отсекая хвосты без NUL. */
    s_count = 0;
    for (int i = 0; i < n && s_count < STATIONS_MAX; i++) {
        const station_t *src = (const station_t *)(s_blob + 1 + i * sizeof(station_t));
        if (src->name[0] == '\0' || src->url[0] == '\0') continue;
        if (memchr(src->name, '\0', sizeof(src->name)) == NULL) continue;
        if (memchr(src->url,  '\0', sizeof(src->url))  == NULL) continue;
        if (url_exists(src->url)) continue;             /* дедуп */
        s_list[s_count] = *src;
        s_count++;
    }

    if (s_count == 0) {
        ESP_LOGW(TAG, "NVS: блоб пуст/прочитался в 0 станций — сеем пресеты");
        seed_presets();
        return;
    }
    migrate_urls();
    if (s_count != n) save();                            /* починить счётчик в NVS */
    ESP_LOGI(TAG, "Станций в NVS: %d", s_count);
}

void stations_load(void)
{
    load();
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
    if (!url || url[0] == '\0') return -1;
    if (s_count >= STATIONS_MAX) return -2;

    if (url_exists(url)) return -3;

    station_t *st = &s_list[s_count];
    if (name && name[0]) {
        copy_str(st->name, sizeof(st->name), name);
    } else {
        /* авто-имя из hostname: между "//" и первым "/" или ":" */
        const char *h = strstr(url, "//");
        h = h ? h + 2 : url;
        size_t n = 0;
        while (h[n] && h[n] != '/' && h[n] != ':' && n < sizeof(st->name) - 1) {
            st->name[n] = h[n];
            n++;
        }
        st->name[n] = '\0';
        if (n == 0) snprintf(st->name, sizeof(st->name), "Station %d", s_count + 1);
    }
    copy_str(st->url, sizeof(st->url), url);

    s_count++;
    save();
    return s_count - 1;
}

esp_err_t stations_remove(int idx)
{
    if (idx < 0 || idx >= s_count) return ESP_ERR_NOT_FOUND;
    for (int i = idx; i < s_count - 1; i++) s_list[i] = s_list[i + 1];
    s_count--;
    save();
    return ESP_OK;
}

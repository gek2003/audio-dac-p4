/* xiaozhi_client — FSM, WebSocket, клиентский VAD (push-to-talk), очередь TTS. */
#include <string.h>
#include <stdlib.h>
#include <math.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "freertos/queue.h"
#include "esp_log.h"
#include "esp_err.h"
#include "esp_websocket_client.h"
#include "cJSON.h"
#include "sdkconfig.h"
#include "xiaozhi_client.h"
#include "xz_opus.h"
#include "xz_afe.h"
#include "xz_protocol.h"

static const char *TAG = "xz";

#define XZ_FRAME_MS       60
#define XZ_FRAME_16K      (XZ_FRAME_MS * 16)      /* 960  сэмплов 16 кГц */
#define XZ_FRAME_48K      (XZ_FRAME_MS * 48)      /* 2880 сэмплов 48 кГц */
#define XZ_TTS_Q_FRAMES   24                      /* ~1.4 с очереди TTS */
#define XZ_SPEECH_MAX_MS  30000
#define XZ_DEFAULT_URL    "wss://api.tenclass.net/xiaozhi/v1/"

typedef struct { uint8_t *data; int len; } xz_tts_msg_t;

typedef struct {
    esp_websocket_client_handle_t ws;
    volatile xz_state_t st;
    SemaphoreHandle_t lock;
    char url[192], token[256], session[48];
    xz_music_hooks_t music;
    xz_tts_sink_t   tts;
    xz_state_cb_t   cb; void *cb_arg;
    /* PTT-детектор (клиентский VAD) */
    volatile bool listening, speech;
    int silence_ms, listen_ms;
    /* TTS */
    QueueHandle_t tts_q;
    volatile bool tts_stopped;
    TaskHandle_t  tts_task;
    /* сборка кадра 960 из кусков AFE */
    int16_t acc[XZ_FRAME_16K]; int acc_n;
} xz_t;

static xz_t s;

static void set_state(xz_state_t st){ s.st = st; if (s.cb) s.cb(st, s.cb_arg); }
static void music_pause(void) { if (s.music.pause)  s.music.pause();  }
static void music_resume(void){ if (s.music.resume) s.music.resume(); }
const char *xz_state_name(xz_state_t st){
    switch (st){
    case XZ_CONNECTING: return "CONNECTING";
    case XZ_READY:      return "READY";
    case XZ_LISTENING:  return "LISTENING";
    case XZ_SPEAKING:   return "SPEAKING";
    case XZ_ERROR:      return "ERROR";
    default:            return "IDLE";
    }
}

static void send_json(const char *j){
    if (s.ws && esp_websocket_client_is_connected(s.ws))
        esp_websocket_client_send_text(s.ws, j, strlen(j), pdMS_TO_TICKS(2000));
}

static void send_listen(const char *state, const char *mode){
    char buf[96];
    if (mode) snprintf(buf, sizeof buf,
        "{\"type\":\"listen\",\"state\":\"%s\",\"mode\":\"%s\"}", state, mode);
    else      snprintf(buf, sizeof buf,
        "{\"type\":\"listen\",\"state\":\"%s\"}", state);
    send_json(buf);
}

static void tts_flush(void){
    xz_tts_msg_t m;
    while (xQueueReceive(s.tts_q, &m, 0) == pdTRUE) free(m.data);
}

static void enter_ready(void){
    music_resume();
    set_state(XZ_READY);
    /* авто-продолжение диалога: сервер сам решает, слушать ли дальше */
    send_listen("start", "auto");
}

static void handle_text(const char *text, int len){
    char *tmp = malloc(len + 1);
    if (!tmp) return;
    memcpy(tmp, text, len); tmp[len] = 0;
    cJSON *root = cJSON_Parse(tmp);
    free(tmp);
    if (!root) return;
    const cJSON *t = cJSON_GetObjectItem(root, "type");
    const char *type = cJSON_IsString(t) ? t->valuestring : NULL;
    if (!type){ cJSON_Delete(root); return; }

    if (!strcmp(type, "hello")){
        const cJSON *sid = cJSON_GetObjectItem(root, "session_id");
        if (cJSON_IsString(sid)) snprintf(s.session, sizeof s.session, "%s", sid->valuestring);
        ESP_LOGI(TAG, "hello ok, session=%s", s.session);
        set_state(XZ_READY);
    } else if (!strcmp(type, "tts")){
        const cJSON *st = cJSON_GetObjectItem(root, "state");
        const char *stt = cJSON_IsString(st) ? st->valuestring : "";
        if (!strcmp(stt, "start")){
            s.listening = false; s.speech = false; s.tts_stopped = false;
            music_pause();               /* плеер молчит, пока говорит ассистент */
            set_state(XZ_SPEAKING);
        } else if (!strcmp(stt, "stop")){
            s.tts_stopped = true;        /* READY — когда очередь опустеет (tts_task) */
        } else if (!strcmp(stt, "abort")){
            tts_flush();
            s.tts_stopped = false;
            if (s.st == XZ_SPEAKING) enter_ready();
        }
    } else if (!strcmp(type, "stt")){
        const cJSON *tx = cJSON_GetObjectItem(root, "text");
        if (cJSON_IsString(tx)) ESP_LOGI(TAG, "stt: %s", tx->valuestring);
    } else if (!strcmp(type, "error")){
        const cJSON *m = cJSON_GetObjectItem(root, "message");
        ESP_LOGE(TAG, "server error: %s", cJSON_IsString(m) ? m->valuestring : "?");
        tts_flush();
        music_resume();
        set_state(XZ_ERROR);
    }
    cJSON_Delete(root);
}

static void ws_event(void *arg, esp_event_base_t base, int32_t id, void *data){
    esp_websocket_event_data_t *e = (esp_websocket_event_data_t *)data;
    switch (id){
    case WEBSOCKET_EVENT_CONNECTED:
        send_json(xz_proto_hello());
        break;
    case WEBSOCKET_EVENT_DATA:
        if (e->op_code == 0x01 && e->data_ptr && e->data_len)
            handle_text((const char *)e->data_ptr, e->data_len);
        else if (e->op_code == 0x02 && e->data_ptr && e->data_len)
            xz_ws_binary((const uint8_t *)e->data_ptr, e->data_len);
        break;
    case WEBSOCKET_EVENT_DISCONNECTED:
    case WEBSOCKET_EVENT_CLOSED:
        tts_flush();
        music_resume();
        if (s.st != XZ_IDLE) set_state(XZ_ERROR);
        break;
    default: break;
    }
}

/* --- uplink: выход AFE (16k) -> сборка 960 -> VAD -> Opus -> WS --- */
static void handle_frame(const int16_t *pcm){
    if (!s.listening || !s.ws || !esp_websocket_client_is_connected(s.ws)) return;
    int64_t sq = 0;
    for (int i = 0; i < XZ_FRAME_16K; i++) sq += (int32_t)pcm[i] * pcm[i];
    int rms = (int)sqrtf((float)sq / XZ_FRAME_16K);
    if (rms >= CONFIG_XZ_PTT_RMS_THR){
        s.silence_ms = 0;
        if (!s.speech){ s.speech = true; s.listen_ms = 0; }
    } else if (s.speech){
        s.silence_ms += XZ_FRAME_MS;
    }
    if (!s.speech) return;                       /* до старта речи тишину не шлём */

    uint8_t buf[400];
    int out = xz_opus_encode(pcm, XZ_FRAME_16K, buf + 1, (int)sizeof buf - 1);
    if (out > 0){
        buf[0] = 0x00;                           /* бинарный кадр: 0x00 + Opus */
        esp_websocket_client_send_bin(s.ws, (char *)buf, out + 1, pdMS_TO_TICKS(500));
    }
    s.listen_ms += XZ_FRAME_MS;
    if (s.silence_ms >= CONFIG_XZ_PTT_SILENCE_MS || s.listen_ms > XZ_SPEECH_MAX_MS){
        s.speech = false;
        send_listen("stop", NULL);
    }
}

static void afe_out(const int16_t *pcm, int n){
    while (n > 0){
        int c = n < (XZ_FRAME_16K - s.acc_n) ? n : (XZ_FRAME_16K - s.acc_n);
        memcpy(s.acc + s.acc_n, pcm, c * 2);
        s.acc_n += c; pcm += c; n -= c;
        if (s.acc_n == XZ_FRAME_16K){ s.acc_n = 0; handle_frame(s.acc); }
    }
}

/* --- TTS downlink: очередь Opus-кадров -> декодер -> 48k -> tts_sink --- */
static void tts_task(void *arg){
    static int16_t pcm16k[XZ_FRAME_16K];
    static int16_t pcm48k[XZ_FRAME_48K];
    for (;;){
        xz_tts_msg_t m;
        if (xQueueReceive(s.tts_q, &m, portMAX_DELAY) != pdTRUE) continue;
        int n = xz_opus_decode(m.data, m.len, pcm16k, XZ_FRAME_16K);
        free(m.data);
        if (n <= 0) continue;
        /* 16k -> 48k: линейная интерполяция x3 */
        for (int i = 0; i < XZ_FRAME_16K; i++){
            int16_t a = pcm16k[i];
            int16_t b = (i + 1 < XZ_FRAME_16K) ? pcm16k[i + 1] : a;
            int32_t d = b - a;
            pcm48k[3*i + 0] = a;
            pcm48k[3*i + 1] = a + d / 3;
            pcm48k[3*i + 2] = a + (2 * d) / 3;
        }
        if (s.tts.write) s.tts.write(pcm48k, XZ_FRAME_48K);
        if (uxQueueMessagesWaiting(s.tts_q) == 0){
            bool stopped = s.tts_stopped;
            if (stopped){ s.tts_stopped = false; enter_ready(); }
        }
    }
}

static void downlink_bin(const uint8_t *data, int len){
    if (len <= 0) return;
    xz_tts_msg_t m;
    m.data = malloc(len);
    if (!m.data) return;
    memcpy(m.data, data, len); m.len = len;
    if (xQueueSend(s.tts_q, &m, 0) != pdTRUE) free(m.data);   /* очередь полна — кадр теряем */
}

/* --- публичный API --- */
void xz_ui_connect(void){
    if (s.st == XZ_CONNECTING || s.st == XZ_READY ||
        s.st == XZ_LISTENING || s.st == XZ_SPEAKING) return;
    if (!s.url[0]){ set_state(XZ_ERROR); return; }
    if (s.ws){ esp_websocket_client_stop(s.ws); esp_websocket_client_destroy(s.ws); s.ws = NULL; }
    esp_websocket_client_config_t wsc = { 0 };
    wsc.uri = s.url;
    wsc.buffer_size = 4096;
    wsc.reconnect_timeout_ms = 5000;
    wsc.network_timeout_ms = 10000;
    static char hdr[320];
    snprintf(hdr, sizeof hdr, "Authorization: Bearer %s\r\n", s.token);
    wsc.headers = hdr;                 /* esp_websocket_client >= 1.2 */
    s.ws = esp_websocket_client_init(&wsc);
    if (!s.ws){ set_state(XZ_ERROR); return; }
    esp_websocket_register_events(s.ws, WEBSOCKET_EVENT_ANY, ws_event, NULL);
    esp_websocket_client_start(s.ws);
    set_state(XZ_CONNECTING);
}

void xz_ui_listen_toggle(void){
    if (s.st == XZ_READY){
        music_pause();
        s.listening = true; s.speech = false; s.silence_ms = 0; s.listen_ms = 0;
        xz_afe_enable(true);
        set_state(XZ_LISTENING);
        send_listen("start", "manual");
    } else if (s.st == XZ_LISTENING){
        s.listening = false; s.speech = false;
        send_listen("stop", NULL);
        xz_afe_enable(false);
        enter_ready();
    } else if (s.st == XZ_SPEAKING){
        /* прервать озвучку и сразу слушать */
        send_json("{\"type\":\"tts\",\"state\":\"abort\"}");
        tts_flush();
        s.tts_stopped = false;
        music_pause();               /* плеер остаётся на паузе */
        s.listening = true; s.speech = false; s.silence_ms = 0; s.listen_ms = 0;
        xz_afe_enable(true);
        set_state(XZ_LISTENING);
        send_listen("start", "manual");
    }
}

void xz_ui_listen_stop(void){
    if (s.st == XZ_LISTENING && s.speech){
        s.speech = false;
        send_listen("stop", NULL);
    }
}

void xz_mic_feed(const int16_t *mono, int n){ xz_afe_push_mic(mono, n); }
void xz_ref_feed(const int16_t *mono, int n){ xz_afe_push_ref(mono, n); }

esp_err_t xiaozhi_client_init(xz_state_cb_t cb, void *arg){
    memset(&s, 0, sizeof s);
    s.lock = xSemaphoreCreateMutex();
    s.tts_q = xQueueCreate(XZ_TTS_Q_FRAMES, sizeof(xz_tts_msg_t));
    s.cb = cb; s.cb_arg = arg;
    if (xz_cfg_get(s.url, sizeof s.url, s.token, sizeof s.token) < 0 || !s.url[0]){
        snprintf(s.url, sizeof s.url, XZ_DEFAULT_URL);
    }
    xz_opus_init();
    xz_afe_set_out(afe_out);
    xz_afe_start();
    xTaskCreate(tts_task, "xz_tts", 4096, NULL, 6, &s.tts_task);
    ESP_LOGI(TAG, "init: url=%s", s.url);
    return ESP_OK;
}

void xiaozhi_client_deinit(void){
    xz_afe_enable(false);
    if (s.ws){ esp_websocket_client_stop(s.ws); esp_websocket_client_destroy(s.ws); s.ws = NULL; }
    tts_flush();
    set_state(XZ_IDLE);
}

void xz_music_hooks_set(const xz_music_hooks_t *h){ if (h) s.music = *h; }
void xz_tts_sink_set(const xz_tts_sink_t *t){ if (t) s.tts = *t; }
xz_state_t xz_state_get(void){ return s.st; }

/* --- бинарный downlink из WS (обрабатываем только полезную нагрузку) --- */
void xz_ws_binary(const uint8_t *data, int len){
    if (len > 0 && data[0] == 0x00) downlink_bin(data + 1, len - 1);
}

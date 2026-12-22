#include <stdlib.h>
#include "cJSON.h"
#include "xz_protocol.h"

char *xz_proto_hello(void){
    cJSON *r = cJSON_CreateObject();
    cJSON_AddStringToObject(r, "type", "hello");
    cJSON_AddNumberToObject(r, "version", 1);
    cJSON_AddStringToObject(r, "transport", "websocket");
    cJSON *f = cJSON_CreateObject();
    cJSON_AddBoolToObject(f, "mqtt", false);
    cJSON_AddBoolToObject(f, "headers", true);
    cJSON_AddItemToObject(r, "features", f);
    cJSON *a = cJSON_CreateObject();
    cJSON_AddStringToObject(a, "format", "opus");
    cJSON_AddNumberToObject(a, "sample_rate", 16000);
    cJSON_AddNumberToObject(a, "channels", 1);
    cJSON_AddNumberToObject(a, "frame_duration", 60);
    cJSON_AddItemToObject(r, "audio_params", a);
    char *out = cJSON_PrintUnformatted(r);
    cJSON_Delete(r);
    return out;
}

char *xz_proto_listen(const char *state, const char *mode){
    cJSON *r = cJSON_CreateObject();
    cJSON_AddStringToObject(r, "type", "listen");
    cJSON_AddStringToObject(r, "state", state);
    if (mode) cJSON_AddStringToObject(r, "mode", mode);
    char *out = cJSON_PrintUnformatted(r);
    cJSON_Delete(r);
    return out;
}

char *xz_proto_tts(const char *state){
    cJSON *r = cJSON_CreateObject();
    cJSON_AddStringToObject(r, "type", "tts");
    cJSON_AddStringToObject(r, "state", state);
    char *out = cJSON_PrintUnformatted(r);
    cJSON_Delete(r);
    return out;
}

/*
 * ============================================================================
 *  dlna_renderer.c — DLNA/UPnP MediaRenderer: SSDP + описание + SOAP
 *  (см. dlna_renderer.h: список исправленных дефектов скелета)
 * ============================================================================
 */

#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <ctype.h>
#include <errno.h>
#include <strings.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_wifi.h"
#include "esp_efuse.h"
#include "esp_random.h"
#include "esp_netif.h"
#include "esp_netif_ip_addr.h"
#include "esp_http_server.h"
#include "lwip/sockets.h"

#include "dlna_renderer.h"
#include "dlna_hooks.h"

static const char *TAG = "dlna";

/* --- SSDP ----------------------------------------------------------------- */

#define SSDP_ADDR       "239.255.255.250"
#define SSDP_PORT       1900          /* и мультикаст-порт, и SOURCE-порт */
#define SSDP_MX         3             /* 0..MX*100 мс случайной задержки  */
#define SSDP_MAXAGE     1800          /* сек; alive повторяем каждые 15 мин */

#define SSDP_ALIVE_PERIOD_MS (15 * 60 * 1000)

#define ROOT_DESC_URI   "/description.xml"
#define SCPD_AVT_URI    "/scpd/AVTransport.xml"
#define SCPD_RCS_URI    "/scpd/RenderingControl.xml"
#define SCPD_CM_URI     "/scpd/ConnectionManager.xml"
#define CTRL_AVT_URI    "/ctrl/AVTransport"
#define CTRL_RCS_URI    "/ctrl/RenderingControl"
#define CTRL_CM_URI     "/ctrl/ConnectionManager"
#define EV_AVT_URI      "/avt/event"
#define EV_RCS_URI      "/rcs/event"
#define EV_CM_URI       "/cm/event"

static const char SRV_AVT[] = "urn:schemas-upnp-org:service:AVTransport:1";
static const char SRV_RCS[] = "urn:schemas-upnp-org:service:RenderingControl:1";
static const char SRV_CM[]  = "urn:schemas-upnp-org:service:ConnectionManager:1";
static const char DEV_TYPE[] = "urn:schemas-upnp-org:device:MediaRenderer:1";

static char s_uuid[64];      /* uuid:...-... (из MAC)                        */
static char s_usn[96];       /* uuid:...  (сокращённый USN, ниже наращивается) */
static char s_ip[INET_ADDRSTRLEN];
static char s_location[96];  /* http://<ip>/description.xml                  */
static httpd_handle_t s_server;
static volatile bool s_started;
static TaskHandle_t s_ssdp_task;

/* --- XML-утилиты ---------------------------------------------------------- */

/* Экранирование в XML-атрибут/текст */
static const char *xml_escape(const char *s, char *out, size_t outsz)
{
    size_t o = 0;
    for (; s && *s && o + 8 < outsz; s++) {
        const char *rep = NULL;
        if (*s == '&')       rep = "&amp;";
        else if (*s == '<')  rep = "&lt;";
        else if (*s == '>')  rep = "&gt;";
        else if (*s == '\"') rep = "&quot;";
        else if (*s == '\'') rep = "&apos;";
        if (rep) {
            size_t rl = strlen(rep);
            if (o + rl >= outsz) break;
            memcpy(out + o, rep, rl);
            o += rl;
        } else {
            out[o++] = *s;
        }
    }
    out[o] = '\0';
    return out;
}

/* Распаковка entities внутри значения SOAP-аргумента (ловушка «первого
 * фрагмента»: CP присылают &amp; &lt; &gt; &quot; &apos;) */
static void xml_unescape(const char *in, char *out, size_t outsz)
{
    size_t o = 0;
    for (; in && *in && o + 1 < outsz; in++) {
        if (*in == '&') {
            const char *r = NULL;
            if (!strncmp(in, "&amp;", 5))       { r = "&";  in += 4; }
            else if (!strncmp(in, "&lt;", 4))   { r = "<";  in += 3; }
            else if (!strncmp(in, "&gt;", 4))   { r = ">";  in += 3; }
            else if (!strncmp(in, "&quot;", 6)) { r = "\""; in += 5; }
            else if (!strncmp(in, "&apos;", 6)) { r = "'";  in += 5; }
            if (r) {
                out[o++] = *r;
                continue;
            }
        }
        out[o++] = *in;
    }
    out[o] = '\0';
}

/* Значение <name[ ...]>value</name> (в пределах limit байт) */
static bool xml_tag_value(const char *s, const char *name,
                          char *out, size_t outsz)
{
    char open[64], close[64];
    snprintf(open, sizeof(open), "<%s>", name);
    const char *p = strstr(s, open);
    if (!p) {
        /* вариант с атрибутами: <name ...> */
        snprintf(open, sizeof(open), "<%s ", name);
        p = strstr(s, open);
        if (!p) return false;
        p = strchr(p, '>');
        if (!p) return false;
    }
    p += strlen(open);
    snprintf(close, sizeof(close), "</%s>", name);
    const char *e = strstr(p, close);
    if (!e || (size_t)(e - p) >= outsz) return false;
    memcpy(out, p, e - p);
    out[e - p] = '\0';
    return true;
}

/* --- Собственный IP (дефект №4: только esp_netif, не from.sin_addr) ------- */

static void refresh_ip(void)
{
    esp_netif_t *netif = esp_netif_get_default_netif();
    s_ip[0] = '\0';
    if (netif) {
        esp_netif_ip_info_t info;
        if (esp_netif_get_ip_info(netif, &info) == ESP_OK && info.ip.addr != 0) {
            esp_ip4addr_ntoa(&info.ip, s_ip, sizeof(s_ip));
        }
    }
    if (s_ip[0] != '\0') {
        snprintf(s_location, sizeof(s_location), "http://%s%s", s_ip, ROOT_DESC_URI);
    } else {
        snprintf(s_location, sizeof(s_location), "%s", ROOT_DESC_URI);
    }
}

/* --- UDN/USN из MAC ------------------------------------------------------- */

static void build_ids(void)
{
    /* ESP32-P4: Wi-Fi MAC живёт на сопроцессоре C6 (esp-hosted), в eFuse его нет.
     * esp_read_mac(ESP_MAC_WIFI_STA) здесь не поддержан — даёт
     * "E system_api: 0 mac type is incorrect" и uuid:00000000-...
     * Берём MAC по Wi-Fi-интерфейсу (RPC к C6), фолбэк — базовый eFuse MAC. */
    uint8_t mac[6] = {0};
    if (esp_wifi_get_mac(WIFI_IF_STA, mac) != ESP_OK &&
        esp_efuse_mac_get_default(mac) != ESP_OK) {
        ESP_LOGW(TAG, "MAC недоступен - UUID рендерера будет нулевым");
    }
    snprintf(s_uuid, sizeof(s_uuid),
             "uuid:%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5],
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5],
             mac[0], mac[1], mac[2], mac[3]);
    snprintf(s_usn, sizeof(s_usn), "%s", s_uuid);
}

/* --- Device description --------------------------------------------------- */

static esp_err_t send_root_desc(httpd_req_t *req)
{
    refresh_ip();
    char esc_uuid[96];
    xml_escape(s_uuid, esc_uuid, sizeof(esc_uuid));
    char body[1536];
    int n = snprintf(body, sizeof(body),
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\r\n"
        "<root xmlns=\"urn:schemas-upnp-org:device-1-0\" "
        "xmlns:dlna=\"urn:schemas-dlna-org:device-1-0\">\r\n"
        "<specVersion><major>1</major><minor>0</minor></specVersion>\r\n"
        "<device>\r\n"
        "<deviceType>urn:schemas-upnp-org:device:MediaRenderer:1</deviceType>\r\n"
        "<friendlyName>P4 Audio DAC</friendlyName>\r\n"
        "<manufacturer>audio_dac_p4</manufacturer>\r\n"
        "<modelDescription>ESP32-P4 + ES9039Q2M renderer</modelDescription>\r\n"
        "<modelName>audio_dac_p4</modelName>\r\n"
        "<modelNumber>1.0</modelNumber>\r\n"
        "<UDN>%s</UDN>\r\n"
        "<dlna:X_DLNADOC xmlns:dlna=\"urn:schemas-dlna-org:device-1-0\">DMR-1.50</dlna:X_DLNADOC>\r\n"
        "<serviceList>\r\n"
        "<service>\r\n"
        "<serviceType>urn:schemas-upnp-org:service:AVTransport:1</serviceType>\r\n"
        "<serviceId>urn:upnp-org:serviceId:AVTransport</serviceId>\r\n"
        "<SCPDURL>" SCPD_AVT_URI "</SCPDURL>\r\n"
        "<controlURL>" CTRL_AVT_URI "</controlURL>\r\n"
        "<eventSubURL>" EV_AVT_URI "</eventSubURL>\r\n"
        "</service>\r\n"
        "<service>\r\n"
        "<serviceType>urn:schemas-upnp-org:service:RenderingControl:1</serviceType>\r\n"
        "<serviceId>urn:upnp-org:serviceId:RenderingControl</serviceId>\r\n"
        "<SCPDURL>" SCPD_RCS_URI "</SCPDURL>\r\n"
        "<controlURL>" CTRL_RCS_URI "</controlURL>\r\n"
        "<eventSubURL>" EV_RCS_URI "</eventSubURL>\r\n"
        "</service>\r\n"
        "<service>\r\n"
        "<serviceType>urn:schemas-upnp-org:service:ConnectionManager:1</serviceType>\r\n"
        "<serviceId>urn:upnp-org:serviceId:ConnectionManager</serviceId>\r\n"
        "<SCPDURL>" SCPD_CM_URI "</SCPDURL>\r\n"
        "<controlURL>" CTRL_CM_URI "</controlURL>\r\n"
        "<eventSubURL>" EV_CM_URI "</eventSubURL>\r\n"
        "</service>\r\n"
        "</serviceList>\r\n"
        "</device>\r\n"
        "</root>\r\n",
        esc_uuid);
    if (n < 0 || n >= (int)sizeof(body)) return ESP_FAIL;
    httpd_resp_set_type(req, "text/xml; charset=\"utf-8\"");
    return httpd_resp_send(req, body, n);
}

/* --- SCPD (минимальные, но валидные — без них часть CP отказывается) ------ */

static const char SCPD_AVT[] =
"<?xml version=\"1.0\" encoding=\"UTF-8\"?>\r\n"
"<scpd xmlns=\"urn:schemas-upnp-org:service-1-0\">\r\n"
"<specVersion><major>1</major><minor>0</minor></specVersion>\r\n"
"<actionList>\r\n"
"<action><name>SetAVTransportURI</name><argumentList>"
"<argument><name>InstanceID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_InstanceID</relatedStateVariable></argument>"
"<argument><name>CurrentURI</name><direction>in</direction><relatedStateVariable>AVTransportURI</relatedStateVariable></argument>"
"<argument><name>CurrentURIMetadata</name><direction>in</direction><relatedStateVariable>AVTransportURIMetaData</relatedStateVariable></argument>"
"</argumentList></action>\r\n"
"<action><name>Play</name><argumentList>"
"<argument><name>InstanceID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_InstanceID</relatedStateVariable></argument>"
"<argument><name>Speed</name><direction>in</direction><relatedStateVariable>TransportPlaySpeed</relatedStateVariable></argument>"
"</argumentList></action>\r\n"
"<action><name>Pause</name><argumentList>"
"<argument><name>InstanceID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_InstanceID</relatedStateVariable></argument>"
"</argumentList></action>\r\n"
"<action><name>Stop</name><argumentList>"
"<argument><name>InstanceID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_InstanceID</relatedStateVariable></argument>"
"</argumentList></action>\r\n"
"<action><name>Seek</name><argumentList>"
"<argument><name>InstanceID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_InstanceID</relatedStateVariable></argument>"
"<argument><name>Unit</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_SeekMode</relatedStateVariable></argument>"
"<argument><name>Target</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_SeekTarget</relatedStateVariable></argument>"
"</argumentList></action>\r\n"
"<action><name>GetTransportInfo</name><argumentList>"
"<argument><name>InstanceID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_InstanceID</relatedStateVariable></argument>"
"<argument><name>CurrentTransportState</name><direction>out</direction><relatedStateVariable>TransportState</relatedStateVariable></argument>"
"<argument><name>CurrentTransportStatus</name><direction>out</direction><relatedStateVariable>TransportStatus</relatedStateVariable></argument>"
"<argument><name>CurrentSpeed</name><direction>out</direction><relatedStateVariable>TransportPlaySpeed</relatedStateVariable></argument>"
"</argumentList></action>\r\n"
"<action><name>GetPositionInfo</name><argumentList>"
"<argument><name>InstanceID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_InstanceID</relatedStateVariable></argument>"
"<argument><name>Track</name><direction>out</direction><relatedStateVariable>CurrentTrack</relatedStateVariable></argument>"
"<argument><name>TrackDuration</name><direction>out</direction><relatedStateVariable>CurrentTrackDuration</relatedStateVariable></argument>"
"<argument><name>TrackMetaData</name><direction>out</direction><relatedStateVariable>CurrentTrackMetaData</relatedStateVariable></argument>"
"<argument><name>TrackURI</name><direction>out</direction><relatedStateVariable>CurrentTrackURI</relatedStateVariable></argument>"
"<argument><name>RelTime</name><direction>out</direction><relatedStateVariable>RelativeTimePosition</relatedStateVariable></argument>"
"<argument><name>TrackElapsedTime</name><direction>out</direction><relatedStateVariable>A_ARG_TYPE_Time</relatedStateVariable></argument>"
"</argumentList></action>\r\n"
"<action><name>GetMediaInfo</name><argumentList>"
"<argument><name>InstanceID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_InstanceID</relatedStateVariable></argument>"
"<argument><name>NrTracks</name><direction>out</direction><relatedStateVariable>NumberOfTracks</relatedStateVariable></argument>"
"<argument><name>MediaDuration</name><direction>out</direction><relatedStateVariable>CurrentMediaDuration</relatedStateVariable></argument>"
"<argument><name>CurrentURI</name><direction>out</direction><relatedStateVariable>AVTransportURI</relatedStateVariable></argument>"
"<argument><name>CurrentURIMetadata</name><direction>out</direction><relatedStateVariable>AVTransportURIMetaData</relatedStateVariable></argument>"
"<argument><name>NextURI</name><direction>out</direction><relatedStateVariable>NextAVTransportURI</relatedStateVariable></argument>"
"<argument><name>NextURIMetadata</name><direction>out</direction><relatedStateVariable>NextAVTransportURIMetaData</relatedStateVariable></argument>"
"<argument><name>PlayMedium</name><direction>out</direction><relatedStateVariable>PossiblePlaybackStorageMedia</relatedStateVariable></argument>"
"<argument><name>RecMedium</name><direction>out</direction><relatedStateVariable>PossibleRecordStorageMedia</relatedStateVariable></argument>"
"<argument><name>WriteStatus</name><direction>out</direction><relatedStateVariable>RecordStatus</relatedStateVariable></argument>"
"</argumentList></action>\r\n"
"<action><name>GetTransportSettings</name><argumentList>"
"<argument><name>InstanceID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_InstanceID</relatedStateVariable></argument>"
"<argument><name>PlayMode</name><direction>out</direction><relatedStateVariable>CurrentPlayMode</relatedStateVariable></argument>"
"<argument><name>RecQualityMode</name><direction>out</direction><relatedStateVariable>CurrentRecordQualityMode</relatedStateVariable></argument>"
"</argumentList></action>\r\n"
"</actionList>\r\n"
"<serviceStateTable>\r\n"
"<stateVariable sendEvents=\"no\"><name>TransportState</name><dataType>string</dataType>"
"<defaultValue>NO_MEDIA_PRESENT</defaultValue>"
"<allowedValueList><allowedValue>STOPPED</allowedValue><allowedValue>PLAYING</allowedValue>"
"<allowedValue>PAUSED_PLAYBACK</allowedValue><allowedValue>NO_MEDIA_PRESENT</allowedValue></allowedValueList></stateVariable>\r\n"
"<stateVariable sendEvents=\"no\"><name>TransportStatus</name><dataType>string</dataType><defaultValue>OK</defaultValue></stateVariable>\r\n"
"<stateVariable sendEvents=\"no\"><name>TransportPlaySpeed</name><dataType>string</dataType><defaultValue>1</defaultValue></stateVariable>\r\n"
"<stateVariable sendEvents=\"no\"><name>CurrentTrack</name><dataType>ui4</dataType><defaultValue>0</defaultValue></stateVariable>\r\n"
"<stateVariable sendEvents=\"no\"><name>CurrentTrackDuration</name><dataType>string</dataType><defaultValue>00:00:00</defaultValue></stateVariable>\r\n"
"<stateVariable sendEvents=\"no\"><name>CurrentMediaDuration</name><dataType>string</dataType><defaultValue>00:00:00</defaultValue></stateVariable>\r\n"
"<stateVariable sendEvents=\"no\"><name>CurrentTrackMetaData</name><dataType>string</dataType><defaultValue></defaultValue></stateVariable>\r\n"
"<stateVariable sendEvents=\"no\"><name>CurrentTrackURI</name><dataType>string</dataType><defaultValue></defaultValue></stateVariable>\r\n"
"<stateVariable sendEvents=\"no\"><name>RelativeTimePosition</name><dataType>string</dataType><defaultValue>00:00:00</defaultValue></stateVariable>\r\n"
"<stateVariable sendEvents=\"no\"><name>A_ARG_TYPE_Time</name><dataType>string</dataType></stateVariable>\r\n"
"<stateVariable sendEvents=\"no\"><name>NumberOfTracks</name><dataType>ui4</dataType><defaultValue>0</defaultValue></stateVariable>\r\n"
"<stateVariable sendEvents=\"no\"><name>CurrentPlayMode</name><dataType>string</dataType><defaultValue>NORMAL</defaultValue></stateVariable>\r\n"
"<stateVariable sendEvents=\"no\"><name>CurrentRecordQualityMode</name><dataType>string</dataType><defaultValue>NOT_IMPLEMENTED</defaultValue></stateVariable>\r\n"
"<stateVariable sendEvents=\"no\"><name>A_ARG_TYPE_InstanceID</name><dataType>ui4</dataType><defaultValue>0</defaultValue></stateVariable>\r\n"
"<stateVariable sendEvents=\"no\"><name>A_ARG_TYPE_SeekMode</name><dataType>string</dataType>"
"<allowedValueList><allowedValue>REL_TIME</allowedValue><allowedValue>ABS_TIME</allowedValue></allowedValueList></stateVariable>\r\n"
"<stateVariable sendEvents=\"no\"><name>A_ARG_TYPE_SeekTarget</name><dataType>string</dataType></stateVariable>\r\n"
"<stateVariable sendEvents=\"no\"><name>AVTransportURI</name><dataType>string</dataType></stateVariable>\r\n"
"<stateVariable sendEvents=\"no\"><name>AVTransportURIMetaData</name><dataType>string</dataType></stateVariable>\r\n"
"<stateVariable sendEvents=\"no\"><name>NextAVTransportURI</name><dataType>string</dataType></stateVariable>\r\n"
"<stateVariable sendEvents=\"no\"><name>NextAVTransportURIMetaData</name><dataType>string</dataType></stateVariable>\r\n"
"<stateVariable sendEvents=\"no\"><name>PossiblePlaybackStorageMedia</name><dataType>string</dataType><defaultValue>NETWORK</defaultValue></stateVariable>\r\n"
"<stateVariable sendEvents=\"no\"><name>PossibleRecordStorageMedia</name><dataType>string</dataType><defaultValue>NOT_IMPLEMENTED</defaultValue></stateVariable>\r\n"
"<stateVariable sendEvents=\"no\"><name>RecordStatus</name><dataType>string</dataType><defaultValue>NOT_IMPLEMENTED</defaultValue></stateVariable>\r\n"
"</serviceStateTable>\r\n"
"</scpd>\r\n";
static const char SCPD_RCS[] =
"<?xml version=\"1.0\" encoding=\"UTF-8\"?>\r\n"
"<scpd xmlns=\"urn:schemas-upnp-org:service-1-0\">\r\n"
"<specVersion><major>1</major><minor>0</minor></specVersion>\r\n"
"<actionList>\r\n"
"<action><name>GetVolume</name><argumentList>"
"<argument><name>InstanceID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_InstanceID</relatedStateVariable></argument>"
"<argument><name>Channel</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_Channel</relatedStateVariable></argument>"
"<argument><name>CurrentVolume</name><direction>out</direction><relatedStateVariable>Volume</relatedStateVariable></argument>"
"</argumentList></action>\r\n"
"<action><name>SetVolume</name><argumentList>"
"<argument><name>InstanceID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_InstanceID</relatedStateVariable></argument>"
"<argument><name>Channel</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_Channel</relatedStateVariable></argument>"
"<argument><name>DesiredVolume</name><direction>in</direction><relatedStateVariable>Volume</relatedStateVariable></argument>"
"</argumentList></action>\r\n"
"<action><name>GetVolumeDB</name><argumentList>"
"<argument><name>InstanceID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_InstanceID</relatedStateVariable></argument>"
"<argument><name>Channel</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_Channel</relatedStateVariable></argument>"
"<argument><name>CurrentVolume</name><direction>out</direction><relatedStateVariable>VolumeDB</relatedStateVariable></argument>"
"</argumentList></action>\r\n"
"<action><name>SetVolumeDB</name><argumentList>"
"<argument><name>InstanceID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_InstanceID</relatedStateVariable></argument>"
"<argument><name>Channel</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_Channel</relatedStateVariable></argument>"
"<argument><name>DesiredVolume</name><direction>in</direction><relatedStateVariable>VolumeDB</relatedStateVariable></argument>"
"<argument><name>ResetVolumeAfter</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_ResetVolumeAfter</relatedStateVariable></argument>"
"</argumentList></action>\r\n"
"<action><name>GetVolumeDBRange</name><argumentList>"
"<argument><name>InstanceID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_InstanceID</relatedStateVariable></argument>"
"<argument><name>Channel</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_Channel</relatedStateVariable></argument>"
"<argument><name>MinValue</name><direction>out</direction><relatedStateVariable>VolumeDB</relatedStateVariable></argument>"
"<argument><name>MaxValue</name><direction>out</direction><relatedStateVariable>VolumeDB</relatedStateVariable></argument>"
"</argumentList></action>\r\n"
"<action><name>GetMute</name><argumentList>"
"<argument><name>InstanceID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_InstanceID</relatedStateVariable></argument>"
"<argument><name>Channel</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_Channel</relatedStateVariable></argument>"
"<argument><name>CurrentMute</name><direction>out</direction><relatedStateVariable>Mute</relatedStateVariable></argument>"
"</argumentList></action>\r\n"
"<action><name>SetMute</name><argumentList>"
"<argument><name>InstanceID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_InstanceID</relatedStateVariable></argument>"
"<argument><name>Channel</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_Channel</relatedStateVariable></argument>"
"<argument><name>DesiredMute</name><direction>in</direction><relatedStateVariable>Mute</relatedStateVariable></argument>"
"</argumentList></action>\r\n"
"</actionList>\r\n"
"<serviceStateTable>\r\n"
"<stateVariable sendEvents=\"no\"><name>Volume</name><dataType>ui2</dataType>"
"<defaultValue>0</defaultValue>"
"<allowedValueRange><minimum>0</minimum><maximum>100</maximum><step>1</step></allowedValueRange></stateVariable>\r\n"
"<stateVariable sendEvents=\"no\"><name>VolumeDB</name><dataType>i2</dataType>"
"<defaultValue>0</defaultValue>"
"<allowedValueRange><minimum>-127</minimum><maximum>0</maximum><step>1</step></allowedValueRange></stateVariable>\r\n"
"<stateVariable sendEvents=\"no\"><name>Mute</name><dataType>boolean</dataType><defaultValue>0</defaultValue></stateVariable>\r\n"
"<stateVariable sendEvents=\"no\"><name>A_ARG_TYPE_InstanceID</name><dataType>ui4</dataType><defaultValue>0</defaultValue></stateVariable>\r\n"
"<stateVariable sendEvents=\"no\"><name>A_ARG_TYPE_Channel</name><dataType>string</dataType>"
"<allowedValueList><allowedValue>Master</allowedValue></allowedValueList></stateVariable>\r\n"
"<stateVariable sendEvents=\"no\"><name>A_ARG_TYPE_ResetVolumeAfter</name><dataType>boolean</dataType></stateVariable>\r\n"
"</serviceStateTable>\r\n"
"</scpd>\r\n";

static const char SCPD_CM[] =
"<?xml version=\"1.0\" encoding=\"UTF-8\"?>\r\n"
"<scpd xmlns=\"urn:schemas-upnp-org:service-1-0\">\r\n"
"<specVersion><major>1</major><minor>0</minor></specVersion>\r\n"
"<actionList>\r\n"
"<action><name>GetProtocolInfo</name><argumentList>"
"<argument><name>Source</name><direction>out</direction><relatedStateVariable>SourceProtocolInfo</relatedStateVariable></argument>"
"<argument><name>Sink</name><direction>out</direction><relatedStateVariable>SinkProtocolInfo</relatedStateVariable></argument>"
"</argumentList></action>\r\n"
"<action><name>GetCurrentConnectionIDs</name><argumentList>"
"<argument><name>ConnectionIDs</name><direction>out</direction><relatedStateVariable>CurrentConnectionIDs</relatedStateVariable></argument>"
"</argumentList></action>\r\n"
"<action><name>GetCurrentConnectionInfo</name><argumentList>"
"<argument><name>ConnectionID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_ConnectionID</relatedStateVariable></argument>"
"<argument><name>RcsID</name><direction>out</direction><relatedStateVariable>A_ARG_TYPE_RcsID</relatedStateVariable></argument>"
"<argument><name>AVTransportID</name><direction>out</direction><relatedStateVariable>A_ARG_TYPE_AVTransportID</relatedStateVariable></argument>"
"<argument><name>ProtocolInfo</name><direction>out</direction><relatedStateVariable>A_ARG_TYPE_ProtocolInfo</relatedStateVariable></argument>"
"<argument><name>PeerConnectionManager</name><direction>out</direction><relatedStateVariable>A_ARG_TYPE_ConnectionManager</relatedStateVariable></argument>"
"<argument><name>PeerConnectionID</name><direction>out</direction><relatedStateVariable>A_ARG_TYPE_ConnectionID</relatedStateVariable></argument>"
"<argument><name>Direction</name><direction>out</direction><relatedStateVariable>A_ARG_TYPE_Direction</relatedStateVariable></argument>"
"<argument><name>Status</name><direction>out</direction><relatedStateVariable>A_ARG_TYPE_ConnectionStatus</relatedStateVariable></argument>"
"</argumentList></action>\r\n"
"</actionList>\r\n"
"<serviceStateTable>\r\n"
"<stateVariable sendEvents=\"yes\"><name>SourceProtocolInfo</name><dataType>string</dataType></stateVariable>\r\n"
"<stateVariable sendEvents=\"yes\"><name>SinkProtocolInfo</name><dataType>string</dataType></stateVariable>\r\n"
"<stateVariable sendEvents=\"yes\"><name>CurrentConnectionIDs</name><dataType>string</dataType></stateVariable>\r\n"
"<stateVariable sendEvents=\"no\"><name>A_ARG_TYPE_ConnectionID</name><dataType>i4</dataType><defaultValue>0</defaultValue></stateVariable>\r\n"
"<stateVariable sendEvents=\"no\"><name>A_ARG_TYPE_RcsID</name><dataType>i4</dataType><defaultValue>0</defaultValue></stateVariable>\r\n"
"<stateVariable sendEvents=\"no\"><name>A_ARG_TYPE_AVTransportID</name><dataType>i4</dataType><defaultValue>0</defaultValue></stateVariable>\r\n"
"<stateVariable sendEvents=\"no\"><name>A_ARG_TYPE_ProtocolInfo</name><dataType>string</dataType></stateVariable>\r\n"
"<stateVariable sendEvents=\"no\"><name>A_ARG_TYPE_ConnectionManager</name><dataType>string</dataType></stateVariable>\r\n"
"<stateVariable sendEvents=\"no\"><name>A_ARG_TYPE_Direction</name><dataType>string</dataType>"
"<allowedValueList><allowedValue>Input</allowedValue><allowedValue>Output</allowedValue></allowedValueList></stateVariable>\r\n"
"<stateVariable sendEvents=\"no\"><name>A_ARG_TYPE_ConnectionStatus</name><dataType>string</dataType>"
"<allowedValueList><allowedValue>OK</allowedValue><allowedValue>ContentFormatMismatch</allowedValue>"
"<allowedValue>Inactive</allowedValue><allowedValue>PendingContentFormatMismatch</allowedValue>"
"<allowedValue>Pending</allowedValue></allowedValueList></stateVariable>\r\n"
"</serviceStateTable>\r\n"
"</scpd>\r\n";

static esp_err_t send_scpd(httpd_req_t *req)
{
    const char *body;
    if (!strcmp(req->uri, SCPD_AVT_URI))      body = SCPD_AVT;
    else if (!strcmp(req->uri, SCPD_RCS_URI)) body = SCPD_RCS;
    else if (!strcmp(req->uri, SCPD_CM_URI))  body = SCPD_CM;
    else return httpd_resp_send_404(req);
    httpd_resp_set_type(req, "text/xml; charset=\"utf-8\"");
    return httpd_resp_sendstr(req, body);
}
/* --- SOAP ----------------------------------------------------------------- */

#define SOAP_BODY_MAX 4096

/* Собрать и отправить успешный ответ */
static esp_err_t soap_ok(httpd_req_t *req, const char *svc, const char *action,
                         const char *args)
{
    char buf[2048];
    int n = snprintf(buf, sizeof(buf),
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\r\n"
        "<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\" "
        "s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\">\r\n"
        "<s:Body>\r\n"
        "<u:%sResponse xmlns:u=\"%s\">\r\n"
        "%s"
        "</u:%sResponse>\r\n"
        "</s:Body>\r\n"
        "</s:Envelope>\r\n",
        action, svc, args ? args : "", action);
    if (n < 0 || n >= (int)sizeof(buf)) return ESP_FAIL;
    httpd_resp_set_type(req, "text/xml; charset=\"utf-8\"");
    httpd_resp_set_hdr(req, "EXT", "");
    return httpd_resp_send(req, buf, n);
}

/* SOAP-ошибка UPnP: 401 invalid action, 501 action failed, 710 transition
 * not available и т.д. */
static esp_err_t soap_fault(httpd_req_t *req, int upnp_code, const char *desc)
{
    char buf[512];
    int n = snprintf(buf, sizeof(buf),
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\r\n"
        "<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\" "
        "s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\">\r\n"
        "<s:Body>\r\n"
        "<s:Fault>\r\n"
        "<faultcode>s:Client</faultcode>\r\n"
        "<faultstring>UPnPError</faultstring>\r\n"
        "<detail><UPnPError xmlns=\"urn:schemas-upnp-org:control-1-0\">\r\n"
        "<errorCode>%d</errorCode>\r\n"
        "<errorDescription>%s</errorDescription>\r\n"
        "</UPnPError></detail>\r\n"
        "</s:Fault>\r\n"
        "</s:Body>\r\n"
        "</s:Envelope>\r\n",
        upnp_code, desc ? desc : "");
    if (n < 0 || n >= (int)sizeof(buf)) return ESP_FAIL;
    httpd_resp_set_type(req, "text/xml; charset=\"utf-8\"");
    httpd_resp_set_status(req, "500 Internal Server Error");
    return httpd_resp_send(req, buf, n);
}

/* Прочитать тело запроса (до SOAP_BODY_MAX; длиннее — обрезаем) */
static esp_err_t read_soap_body(httpd_req_t *req, char *buf, size_t bufsz)
{
    size_t left = req->content_len;
    if (left > SOAP_BODY_MAX) return ESP_ERR_NO_MEM;
    size_t got = 0;
    while (got < left) {
        int r = httpd_req_recv(req, buf + got, left - got);
        if (r <= 0) return ESP_ERR_INVALID_SIZE;
        got += (size_t)r;
    }
    buf[got] = '\0';
    return ESP_OK;
}

/* Значение аргумента с распаковкой entities (ловушка №1 из плана: <&> в URL
 * или метаданных не рвёт разбор) */
static bool soap_arg(const char *body, const char *name, char *out, size_t outsz)
{
    char raw[1024];
    if (!xml_tag_value(body, name, raw, sizeof(raw))) return false;
    xml_unescape(raw, out, outsz);
    return true;
}

/* ms -> "H:MM:SS" (или "00:00:00" при unknown) */
static void fmt_hms(uint32_t ms, char *out, size_t outsz)
{
    if (ms == 0) {
        snprintf(out, outsz, "00:00:00");
        return;
    }
    uint32_t s = ms / 1000;
    snprintf(out, outsz, "%u:%02u:%02u",
             (unsigned)(s / 3600), (unsigned)((s / 60) % 60), (unsigned)(s % 60));
}

/* "HH:MM:SS(.fraction)" -> мс; false при кривом формате */
static bool parse_hms_ms(const char *s, uint32_t *ms)
{
    unsigned h = 0, m = 0, sec = 0;
    if (sscanf(s, "%u:%u:%u", &h, &m, &sec) != 3) return false;
    if (h > 99 || m > 59 || sec > 59) return false;
    *ms = ((uint32_t)h * 3600 + m * 60 + sec) * 1000;
    return true;
}

/* --- AVTransport ---------------------------------------------------------- */

static void avt_dispatch(httpd_req_t *req, const char *action, const char *body)
{
    char tmp[1024];

    if (!strcmp(action, "SetAVTransportURI")) {
        if (!soap_arg(body, "CurrentURI", tmp, sizeof(tmp)) || tmp[0] == '\0') {
            soap_fault(req, 716, "Invalid CurrentURI");
            return;
        }
        esp_err_t e;
        dlna_hooks_set_uri(tmp, &e);
        if (e == ESP_OK) soap_ok(req, SRV_AVT, action, NULL);
        else             soap_fault(req, 716, "Set URI failed");
        return;
    }
    if (!strcmp(action, "Play")) {
        esp_err_t e;
        dlna_hooks_play(&e);
        if (e == ESP_OK) soap_ok(req, SRV_AVT, action, NULL);
        else             soap_fault(req, 710, "Transition not available");
        return;
    }
    if (!strcmp(action, "Pause")) {
        dlna_hooks_pause();
        soap_ok(req, SRV_AVT, action, NULL);
        return;
    }
    if (!strcmp(action, "Stop")) {
        dlna_hooks_stop();
        soap_ok(req, SRV_AVT, action, NULL);
        return;
    }
    if (!strcmp(action, "Seek")) {
        char unit[32], target[32];
        if (!soap_arg(body, "Unit", unit, sizeof(unit)) ||
            !soap_arg(body, "Target", target, sizeof(target)) ||
            (strcasecmp(unit, "REL_TIME") && strcasecmp(unit, "ABS_TIME"))) {
            soap_fault(req, 710, "Unsupported Seek");
            return;
        }
        uint32_t ms = 0;
        if (!parse_hms_ms(target, &ms)) {
            soap_fault(req, 710, "Invalid Seek target");
            return;
        }
        esp_err_t e = dlna_hooks_seek(ms);
        if (e == ESP_OK)         soap_ok(req, SRV_AVT, action, NULL);
        else if (e == ESP_ERR_NOT_SUPPORTED) soap_fault(req, 710, "Seek not supported for this source");
        else                     soap_fault(req, 501, "Seek failed");
        return;
    }
    if (!strcmp(action, "GetTransportInfo")) {
        dlna_state_t st = dlna_hooks_get_state();
        const char *ts = (st == DLNA_PLAYING) ? "PLAYING"
                       : (st == DLNA_PAUSED)  ? "PAUSED_PLAYBACK"
                       : (st == DLNA_STOPPED) ? "STOPPED" : "NO_MEDIA_PRESENT";
        snprintf(tmp, sizeof(tmp),
                 "<CurrentTransportState>%s</CurrentTransportState>"
                 "<CurrentTransportStatus>OK</CurrentTransportStatus>"
                 "<CurrentSpeed>1</CurrentSpeed>", ts);
        soap_ok(req, SRV_AVT, action, tmp);
        return;
    }
    if (!strcmp(action, "GetPositionInfo")) {
        uint32_t pos = 0, total = 0;
        bool seekable = false;
        esp_err_t e;
        dlna_hooks_get_pos(&pos, &total, &seekable, &e);
        char dur[16], rel[16], esc_uri[600];
        fmt_hms(total, dur, sizeof(dur));
        if (e != ESP_OK) { snprintf(dur, sizeof(dur), "00:00:00"); snprintf(rel, sizeof(rel), "00:00:00"); }
        else fmt_hms(pos, rel, sizeof(rel));
        xml_escape(dlna_hooks_get_uri(), esc_uri, sizeof(esc_uri));
        snprintf(tmp, sizeof(tmp),
                 "<Track>1</Track>"
                 "<TrackDuration>%s</TrackDuration>"
                 "<TrackMetaData></TrackMetaData>"
                 "<TrackURI>%s</TrackURI>"
                 "<RelTime>%s</RelTime>"
                 "<TrackElapsedTime>%s</TrackElapsedTime>",
                 dur, esc_uri, rel, rel);
        soap_ok(req, SRV_AVT, action, tmp);
        return;
    }
    if (!strcmp(action, "GetMediaInfo")) {
        uint32_t pos = 0, total = 0;
        bool seekable = false;
        esp_err_t e;
        dlna_hooks_get_pos(&pos, &total, &seekable, &e);
        char dur[16];
        if (e != ESP_OK) snprintf(dur, sizeof(dur), "00:00:00");
        else fmt_hms(total, dur, sizeof(dur));
        const char *uri = dlna_hooks_get_uri();
        char esc_uri[600];
        xml_escape(uri, esc_uri, sizeof(esc_uri));
        const char *medium = (strncmp(uri, "file://", 7) == 0) ? "HDD" : "NETWORK";
        snprintf(tmp, sizeof(tmp),
                 "<NrTracks>1</NrTracks>"
                 "<MediaDuration>%s</MediaDuration>"
                 "<CurrentURI>%s</CurrentURI>"
                 "<CurrentURIMetadata></CurrentURIMetadata>"
                 "<NextURI></NextURI>"
                 "<NextURIMetadata></NextURIMetadata>"
                 "<PlayMedium>%s</PlayMedium>"
                 "<RecMedium>NOT_IMPLEMENTED</RecMedium>"
                 "<WriteStatus>NOT_IMPLEMENTED</WriteStatus>",
                 dur, esc_uri, medium);
        soap_ok(req, SRV_AVT, action, tmp);
        return;
    }
    if (!strcmp(action, "GetTransportSettings")) {
        snprintf(tmp, sizeof(tmp),
                 "<PlayMode>NORMAL</PlayMode>"
                 "<RecQualityMode>NOT_IMPLEMENTED</RecQualityMode>");
        soap_ok(req, SRV_AVT, action, tmp);
        return;
    }
    soap_fault(req, 401, "Invalid Action");
}

/* --- RenderingControl ----------------------------------------------------- */

static void rcs_dispatch(httpd_req_t *req, const char *action, const char *body)
{
    char tmp[512];
    char arg[64];

    if (!strcmp(action, "GetVolume")) {
        snprintf(tmp, sizeof(tmp), "<CurrentVolume>%d</CurrentVolume>",
                 dlna_hooks_get_volume_pct());
        soap_ok(req, SRV_RCS, action, tmp);
        return;
    }
    if (!strcmp(action, "SetVolume")) {
        if (!soap_arg(body, "DesiredVolume", arg, sizeof(arg))) {
            soap_fault(req, 402, "Invalid Args");
            return;
        }
        dlna_hooks_set_volume_pct(atoi(arg));
        soap_ok(req, SRV_RCS, action, NULL);
        return;
    }
    if (!strcmp(action, "GetVolumeDB")) {
        snprintf(tmp, sizeof(tmp), "<CurrentVolume>%d</CurrentVolume>",
                 dlna_hooks_get_volume_db());
        soap_ok(req, SRV_RCS, action, tmp);
        return;
    }
    if (!strcmp(action, "SetVolumeDB")) {
        if (!soap_arg(body, "DesiredVolume", arg, sizeof(arg))) {
            soap_fault(req, 402, "Invalid Args");
            return;
        }
        dlna_hooks_set_volume_db(atoi(arg));
        soap_ok(req, SRV_RCS, action, NULL);
        return;
    }
    if (!strcmp(action, "GetVolumeDBRange")) {
        snprintf(tmp, sizeof(tmp),
                 "<MinValue>-127</MinValue><MaxValue>0</MaxValue>");
        soap_ok(req, SRV_RCS, action, tmp);
        return;
    }
    if (!strcmp(action, "GetMute")) {
        snprintf(tmp, sizeof(tmp), "<CurrentMute>%d</CurrentMute>",
                 dlna_hooks_get_mute() ? 1 : 0);
        soap_ok(req, SRV_RCS, action, tmp);
        return;
    }
    if (!strcmp(action, "SetMute")) {
        if (!soap_arg(body, "DesiredMute", arg, sizeof(arg))) {
            soap_fault(req, 402, "Invalid Args");
            return;
        }
        dlna_hooks_set_mute(atoi(arg) != 0);
        soap_ok(req, SRV_RCS, action, NULL);
        return;
    }
    soap_fault(req, 401, "Invalid Action");
}

/* --- ConnectionManager ---------------------------------------------------- */

static void cm_dispatch(httpd_req_t *req, const char *action, const char *body)
{
    (void)body;
    char tmp[512];

    if (!strcmp(action, "GetProtocolInfo")) {
        snprintf(tmp, sizeof(tmp),
                 "<Source>*</Source>"
                 "<Sink>http-get:*:audio/mpeg:DLNA.ORG_PN=MP3;DLNA.ORG_OP=01,"
                 "http-get:*:audio/mp4:*,"
                 "http-get:*:audio/flac:*,"
                 "http-get:*:audio/x-flac:*,"
                 "http-get:*:audio/ogg:*,"
                 "http-get:*:audio/aac:*,"
                 "http-get:*:audio/x-wav:*,"
                 "http-get:*:audio/wav:*,"
                 "http-get:*:audio/dsd:*</Sink>");
        soap_ok(req, SRV_CM, action, tmp);
        return;
    }
    if (!strcmp(action, "GetCurrentConnectionIDs")) {
        snprintf(tmp, sizeof(tmp), "<ConnectionIDs>0</ConnectionIDs>");
        soap_ok(req, SRV_CM, action, tmp);
        return;
    }
    if (!strcmp(action, "GetCurrentConnectionInfo")) {
        snprintf(tmp, sizeof(tmp),
                 "<RcsID>0</RcsID><AVTransportID>0</AVTransportID>"
                 "<ProtocolInfo></ProtocolInfo>"
                 "<PeerConnectionManager></PeerConnectionManager>"
                 "<PeerConnectionID>-1</PeerConnectionID>"
                 "<Direction>Input</Direction><Status>OK</Status>");
        soap_ok(req, SRV_CM, action, tmp);
        return;
    }
    soap_fault(req, 401, "Invalid Action");
}

/* --- HTTP-обработчики ----------------------------------------------------- */

/* POST на controlURL: SOAPACTION-заголовок или fallback на <u:Action */
static esp_err_t ctrl_handler(httpd_req_t *req)
{
    char body[SOAP_BODY_MAX + 1];
    if (read_soap_body(req, body, sizeof(body)) != ESP_OK) {
        return soap_fault(req, 402, "Invalid body");
    }

    const char *svc = NULL;
    char soap_action[128] = "";

    char hdr[128];
    if (httpd_req_get_hdr_value_str(req, "SOAPACTION", hdr, sizeof(hdr)) == ESP_OK) {
        /* CP присылают SOAPACTION в кавычках: "urn:...#Play" — обрезаем */
        size_t hl = strlen(hdr);
        if (hl >= 2 && hdr[0] == '"' && hdr[hl-1] == '"') {
            hdr[hl-1] = '\0';
            memmove(hdr, hdr + 1, hl - 1);
        }
        char *hash = strchr(hdr, '#');
        if (hash) {
            snprintf(soap_action, sizeof(soap_action), "%s", hash + 1);
            *hash = '\0';
            if (!strcmp(hdr, SRV_AVT))      svc = SRV_AVT;
            else if (!strcmp(hdr, SRV_RCS)) svc = SRV_RCS;
            else if (!strcmp(hdr, SRV_CM))  svc = SRV_CM;
        }
    }
    /* Fallback: некоторые CP не присылают SOAPACTION — берём <u:Action xmlns:...> */
    if (svc == NULL) {
        const char *p = strstr(body, "<u:");
        if (p) {
            const char *a = p + 3;
            const char *sp = strchr(a, ' ');
            const char *gt = strchr(a, '>');
            if (gt && (!sp || sp > gt)) {
                size_t len = (size_t)(gt - a);
                if (len >= sizeof(soap_action)) len = sizeof(soap_action) - 1;
                memcpy(soap_action, a, len);
                soap_action[len] = '\0';
                char *resp = strstr(soap_action, "Response");
                if (resp) *resp = '\0';   /* <u:GetVolumeResponse ...> — уже ответ */
                /* определяем сервис по URI запроса */
                if (!strcmp(req->uri, CTRL_AVT_URI))      svc = SRV_AVT;
                else if (!strcmp(req->uri, CTRL_RCS_URI)) svc = SRV_RCS;
                else if (!strcmp(req->uri, CTRL_CM_URI))  svc = SRV_CM;
            }
        }
    }
    if (svc == NULL || soap_action[0] == '\0') {
        return soap_fault(req, 401, "Invalid Action");
    }

    ESP_LOGI(TAG, "SOAP %s#%s", svc, soap_action);
    if (svc == SRV_AVT)      avt_dispatch(req, soap_action, body);
    else if (svc == SRV_RCS) rcs_dispatch(req, soap_action, body);
    else                     cm_dispatch(req, soap_action, body);
    return ESP_OK;
}

/* description.xml */
static esp_err_t desc_handler(httpd_req_t *req)
{
    return send_root_desc(req);
}

/* Event-URI: дефект №3 — HTTP_SUBSCRIBE не существует; GENA не реализован,
 * честный 501: CP переходят на опрашивание (записано в плане). */
static esp_err_t event_handler(httpd_req_t *req)
{
    httpd_resp_set_status(req, "501 Not Implemented");
    httpd_resp_set_type(req, "text/plain");
    return httpd_resp_sendstr(req,
        "GENA SUBSCRIBE not implemented; poll GetTransportInfo/GetPositionInfo");
}

/* Unhandled URI */
static esp_err_t dlna_404(httpd_req_t *req)
{
    return httpd_resp_send_404(req);
}
/* --- SSDP ----------------------------------------------------------------- */

/* M-SEARCH-ответ уникастом на адрес спрашивающего (from.sin_addr), но с
 * SOURCE-портом 1900 — сокет уже привязан. LOCATION — только свой IP. */
static void ssdp_reply(int fd, const struct sockaddr_in *from, const char *st)
{
    refresh_ip();
    char pkt[512];
    /* USN: для device-ST и service-ST — uuid::ST */
    char usn_buf[160];
    snprintf(usn_buf, sizeof(usn_buf), "%s::%s", s_uuid, st);

    int n = snprintf(pkt, sizeof(pkt),
        "HTTP/1.1 200 OK\r\n"
        "CACHE-CONTROL: max-age=%d\r\n"
        "EXT:\r\n"
        "LOCATION: %s\r\n"
        "SERVER: ESP32-P4/1.0 UPnP/1.0 audio_dac_p4/1.0\r\n"
        "ST: %s\r\n"
        "USN: %s\r\n"
        "\r\n",
        SSDP_MAXAGE, s_location, st, usn_buf);
    if (n > 0) {
        sendto(fd, pkt, n, 0, (const struct sockaddr *)from, sizeof(*from));
    }
}

static bool st_matches(const char *st)
{
    return !strcmp(st, "ssdp:all") ||
           !strcmp(st, "upnp:rootdevice") ||
           !strcmp(st, DEV_TYPE) ||
           !strcmp(st, SRV_AVT) ||
           !strcmp(st, SRV_RCS) ||
           !strcmp(st, SRV_CM);
}

/* Уникаст-ответ на один M-SEARCH: ssdp:all — все пять ST, иначе один */
static void ssdp_reply_all(int fd, const struct sockaddr_in *from, const char *st)
{
    if (!strcmp(st, "ssdp:all")) {
        const char *all[] = { "upnp:rootdevice", DEV_TYPE, SRV_AVT, SRV_RCS, SRV_CM };
        for (size_t i = 0; i < sizeof(all) / sizeof(all[0]); i++) {
            ssdp_reply(fd, from, all[i]);
        }
    } else {
        ssdp_reply(fd, from, st);
    }
}

/* NOTIFY (alive/byebye) — мультикаст на 239.255.255.250:1900, SOURCE-порт
 * 1900 (дефект №5: не 0 — иначе пакеты дропаются принимающей стороной). */
static void ssdp_notify(int fd, bool alive)
{
    refresh_ip();
    const char *sts[] = { "upnp:rootdevice", DEV_TYPE, SRV_AVT, SRV_RCS, SRV_CM };
    struct sockaddr_in dst = {0};
    dst.sin_family = AF_INET;
    dst.sin_port = htons(SSDP_PORT);
    dst.sin_addr.s_addr = inet_addr(SSDP_ADDR);

    for (size_t i = 0; i < sizeof(sts) / sizeof(sts[0]); i++) {
        char usn_buf[160];
        snprintf(usn_buf, sizeof(usn_buf), "%s::%s", s_uuid, sts[i]);
        char pkt[512];
        int n = snprintf(pkt, sizeof(pkt),
            "NOTIFY * HTTP/1.1\r\n"
            "HOST: %s:%d\r\n"
            "CACHE-CONTROL: max-age=%d\r\n"
            "LOCATION: %s\r\n"
            "NT: %s\r\n"
            "NTS: ssdp:%s\r\n"
            "SERVER: ESP32-P4/1.0 UPnP/1.0 audio_dac_p4/1.0\r\n"
            "USN: %s\r\n"
            "\r\n",
            SSDP_ADDR, SSDP_PORT, SSDP_MAXAGE, s_location,
            sts[i], alive ? "alive" : "byebye", usn_buf);
        if (n > 0) {
            sendto(fd, pkt, n, 0, (struct sockaddr *)&dst, sizeof(dst));
        }
    }
    ESP_LOGI(TAG, "SSDP %s, ip=%s", alive ? "alive" : "byebye", s_ip);
}

/* Задача SSDP: приём M-SEARCH (шаг 1 теста: если сюда не доходит — multicast
 * не проходит lwIP на мосту P4<->C6) и повторные alive каждые 15 минут */
static void ssdp_task(void *arg)
{
    int fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (fd < 0) {
        ESP_LOGE(TAG, "ssdp socket: errno=%d", errno);
        vTaskDelete(NULL);
        return;
    }
    int on = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));

    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(SSDP_PORT);
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        ESP_LOGE(TAG, "ssdp bind %d: errno=%d", SSDP_PORT, errno);
        close(fd);
        vTaskDelete(NULL);
        return;
    }

    /* Первое объявление: живы и видимы сразу */
    ssdp_notify(fd, true);

    TickType_t last_alive = xTaskGetTickCount();
    char buf[1536];
    ESP_LOGI(TAG, "SSDP up, ip=%s", s_ip);

    for (;;) {
        struct sockaddr_in from = {0};
        socklen_t flen = sizeof(from);
        int n = recvfrom(fd, buf, sizeof(buf) - 1, 0,
                         (struct sockaddr *)&from, &flen);
        if (n < 0) {
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }
        buf[n] = '\0';

        /* периодический alive */
        if (xTaskGetTickCount() - last_alive >
            pdMS_TO_TICKS(SSDP_ALIVE_PERIOD_MS)) {
            ssdp_notify(fd, true);
            last_alive = xTaskGetTickCount();
        }

        if (strncasecmp(buf, "M-SEARCH", 8) != 0) continue;

        /* ST из запроса */
        const char *st = strstr(buf, "ST:");
        if (!st) st = strstr(buf, "st:");
        if (!st) continue;
        st += 3;
        while (*st == ' ') st++;
        char stbuf[128];
        size_t i = 0;
        while (st[i] && st[i] != '\r' && st[i] != '\n' && i < sizeof(stbuf) - 1) {
            stbuf[i] = st[i];
            i++;
        }
        stbuf[i] = '\0';

        if (!st_matches(stbuf)) continue;

        /* задержка по MX: случайные 0..MX*100 мс */
        vTaskDelay(pdMS_TO_TICKS(esp_random() % (SSDP_MX * 100)));
        ssdp_reply_all(fd, &from, stbuf);
        ESP_LOGI(TAG, "M-SEARCH %s <- %s", stbuf, inet_ntoa(from.sin_addr));
    }
}

/* --- Старт/стоп ----------------------------------------------------------- */

static esp_err_t register_uris(httpd_handle_t server)
{
    const httpd_uri_t uris[] = {
        { .uri = ROOT_DESC_URI, .method = HTTP_GET,  .handler = desc_handler  },
        { .uri = SCPD_AVT_URI,  .method = HTTP_GET,  .handler = send_scpd     },
        { .uri = SCPD_RCS_URI,  .method = HTTP_GET,  .handler = send_scpd     },
        { .uri = SCPD_CM_URI,   .method = HTTP_GET,  .handler = send_scpd     },
        { .uri = CTRL_AVT_URI,  .method = HTTP_POST, .handler = ctrl_handler  },
        { .uri = CTRL_RCS_URI,  .method = HTTP_POST, .handler = ctrl_handler  },
        { .uri = CTRL_CM_URI,   .method = HTTP_POST, .handler = ctrl_handler  },
        { .uri = EV_AVT_URI,    .method = HTTP_GET,  .handler = event_handler },
        { .uri = EV_RCS_URI,    .method = HTTP_GET,  .handler = event_handler },
        { .uri = EV_CM_URI,     .method = HTTP_GET,  .handler = event_handler },
    };
    for (size_t i = 0; i < sizeof(uris) / sizeof(uris[0]); i++) {
        if (httpd_register_uri_handler(server, &uris[i]) != ESP_OK) {
            ESP_LOGW(TAG, "handler %s не зарегистрирован", uris[i].uri);
            return ESP_ERR_INVALID_STATE;
        }
    }
    return ESP_OK;
}

esp_err_t dlna_renderer_start(httpd_handle_t server)
{
    if (s_started) return ESP_OK;
    if (server == NULL) return ESP_ERR_INVALID_STATE;

    build_ids();
    refresh_ip();
    if (s_ip[0] == '\0') {
        /* IP ещё не получен — SSDP-задача обновит LOCATION на каждом ответе */
        ESP_LOGW(TAG, "IP ещё не получен, ждём Wi-Fi");
    }

    esp_err_t err = register_uris(server);
    if (err != ESP_OK) return err;
    s_server = server;

    if (xTaskCreate(ssdp_task, "dlna_ssdp", 4096, NULL, 5, &s_ssdp_task) != pdPASS) {
        ESP_LOGE(TAG, "нет памяти под SSDP-задачу");
        return ESP_ERR_NO_MEM;
    }
    s_started = true;
    ESP_LOGI(TAG, "DLNA renderer: %s USN=%s", s_location, s_uuid);
    return ESP_OK;
}

esp_err_t dlna_renderer_stop(void)
{
    if (!s_started) return ESP_OK;
    if (s_ssdp_task) {
        vTaskDelete(s_ssdp_task);
        s_ssdp_task = NULL;
    }
    /* byebye: короткоживущий сокет */
    int fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (fd >= 0) {
        struct sockaddr_in addr = {0};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(SSDP_PORT);
        addr.sin_addr.s_addr = htonl(INADDR_ANY);
        (void)bind(fd, (struct sockaddr *)&addr, sizeof(addr));
        ssdp_notify(fd, false);
        close(fd);
    }
    s_started = false;
    return ESP_OK;
}

/*
 * ============================================================================
 *  dlna_renderer.h — DLNA/UPnP MediaRenderer (SSDP + SOAP) на веб-сервере P4
 *
 *  Протокольный слой: SSDP (M-SEARCH/NOTIFY), device-описание, SCPD, SOAP-
 *  диспетчер AVTransport/ConnectionManager/RenderingControl. О плеере не
 *  знает ничего — все операции через адаптер dlna_hooks.h.
 *
 *  Исправленные дефекты «первого фрагмента» (P2-8):
 *    1) soap_response()-заглушка с несуществующим action_name — убрана,
 *       рабочие soap_ok()/soap_fault() везде;
 *    2) опечатка httpd_resp_send_str_chunk -> httpd_resp_sendstr_chunk;
 *    3) HTTP_SUBSCRIBE не существует — event-URI регистрируются как HTTP_GET
 *       с честным 501 (CP переходят на опрашивание);
 *    4) LOCATION: только собственный IP через esp_netif_get_ip_info (не
 *       from.sin_addr и не 239.255.255.250);
 *    5) NOTIFY уходит с SOURCE-портом 1900 (не 0).
 *
 *  Запуск из app_main: dlna_renderer_start(web_ctrl_get_server()) — сервер
 *  уже должен быть поднят (web_ctrl_start()). Стоп — dlna_renderer_stop().
 * ============================================================================
 */

#pragma once

#include "esp_err.h"
#include "esp_http_server.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Регистрирует URIs и запускает SSDP-задачу. Идемпотентен: повторный вызов —
 * ESP_OK. server — хендл esp_http_server (порт 80, web_ctrl_get_server()).
 * Возвращает ESP_ERR_INVALID_STATE, если сервер не поднят. */
esp_err_t dlna_renderer_start(httpd_handle_t server);

/* Остановить SSDP (byebye + удаление задачи). Регистрацию URIs не снимает —
 * сервер общий с web_ctrl; повторный старт после stop возможен. */
esp_err_t dlna_renderer_stop(void);

#ifdef __cplusplus
}
#endif

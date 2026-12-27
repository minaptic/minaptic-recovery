#pragma once
/* The few ESP-IDF names minaptic_pairing.c uses */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

typedef int esp_err_t;
#define ESP_OK 0
#define ESP_FAIL -1
#define ESP_ERR_NO_MEM 0x101
#define ESP_ERR_NOT_FOUND 0x105
#define ESP_ERR_INVALID_STATE 0x103
#define ESP_ERR_NVS_NOT_FOUND 0x1102
#define esp_err_to_name(e) ((void)(e), "error")
#define ESP_LOGI(tag, ...) ((void)(tag))
#define ESP_LOGE(tag, ...) ((void)(tag))

typedef void *SemaphoreHandle_t;
extern int g_locked;
#define portMAX_DELAY 0
#define xSemaphoreCreateMutex()  ((void *)1)
#define vSemaphoreDelete(l)      ((void)(l))
#define xSemaphoreTake(l, t)     ((l) ? (void)g_locked++ : abort()) /* The real one asserts too */
#define xSemaphoreGive(l)        ((void)(l), g_locked--)

typedef void *esp_timer_handle_t;
typedef struct { void (*callback)(void *); void *arg; const char *name; } esp_timer_create_args_t;
esp_err_t esp_timer_create(const esp_timer_create_args_t *args, esp_timer_handle_t *out);
esp_err_t esp_timer_start_once(esp_timer_handle_t t, uint64_t us);
esp_err_t esp_timer_stop(esp_timer_handle_t t);
bool esp_timer_is_active(esp_timer_handle_t t);
int64_t esp_timer_get_time(void);
void esp_fill_random(void *buf, size_t len);

typedef int nvs_handle_t;
#define NVS_READONLY 0
#define NVS_READWRITE 1
esp_err_t nvs_open(const char *ns, int mode, nvs_handle_t *h);
esp_err_t nvs_get_str(nvs_handle_t h, const char *key, char *out, size_t *len);
esp_err_t nvs_set_str(nvs_handle_t h, const char *key, const char *val);
#define nvs_commit(h) ((void)(h), ESP_OK)
#define nvs_close(h)  ((void)(h))

typedef void *httpd_handle_t;
typedef struct { const char *origin, *auth, *query; int status; char body[128]; } httpd_req_t;
typedef struct { const char *uri; int method; esp_err_t (*handler)(httpd_req_t *); } httpd_uri_t;
enum { HTTP_POST, HTTP_GET };
enum { HTTPD_400_BAD_REQUEST = 400, HTTPD_401_UNAUTHORIZED = 401, HTTPD_403_FORBIDDEN = 403, HTTPD_404_NOT_FOUND = 404, HTTPD_500_INTERNAL_SERVER_ERROR = 500 };
size_t httpd_req_get_hdr_value_len(httpd_req_t *r, const char *name);
esp_err_t httpd_req_get_hdr_value_str(httpd_req_t *r, const char *name, char *out, size_t len);
esp_err_t httpd_req_get_url_query_str(httpd_req_t *r, char *out, size_t len);
esp_err_t httpd_query_key_value(const char *query, const char *name, char *out, size_t len);
esp_err_t httpd_resp_set_status(httpd_req_t *r, const char *status);
esp_err_t httpd_resp_send_err(httpd_req_t *r, int code, const char *msg);
esp_err_t httpd_resp_sendstr(httpd_req_t *r, const char *body);
esp_err_t httpd_register_uri_handler(httpd_handle_t s, const httpd_uri_t *uri);
#define httpd_resp_set_type(r, t)   ((void)(r))
#define httpd_resp_set_hdr(r, k, v) ((void)(r))

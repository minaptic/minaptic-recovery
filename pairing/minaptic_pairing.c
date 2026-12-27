#include "minaptic_pairing.h"

#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "nvs.h"

static const char *TAG = "MINAPTIC_PAIR";

#define NVS_NS       "minaptic_pair"
#define NVS_KEY      "key"
#define WAIT_US      (60 * 1000000ULL)  /* For the button press, then for the client to fetch the key */
#define ID_LEN       16
#define KEY_LEN      32     /* 128 bits as hex */
#define BEARER       "Bearer "

static char s_key[KEY_LEN + 1];     /* Empty until the first client pairs */
static enum { IDLE, WAITING, APPROVED } s_state;
static char s_id[ID_LEN + 1];      /* Of the request being handled */
static bool s_fetched;             /* The approved client has its key */
static int64_t s_deadline;
static esp_timer_handle_t s_timer;
static SemaphoreHandle_t s_lock;
static minaptic_pairing_cb_t s_cb;

/* Call these three with the lock held, so the events arrive in order */
static void notify(minaptic_pairing_event_t event)
{
    if (s_cb) s_cb(event);
}

static void restart_timer(void)
{
    s_deadline = esp_timer_get_time() + WAIT_US;
    esp_timer_stop(s_timer);
    esp_timer_start_once(s_timer, WAIT_US);
}

static void expire_if_due(void)
{
    if (s_state == IDLE || esp_timer_get_time() < s_deadline) return;
    if (s_state == WAITING) notify(MINAPTIC_PAIRING_EXPIRED);
    s_state = IDLE;
}

static void expired(void *arg)
{
    (void)arg;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    /* The button may have been pressed while this was waiting for the lock */
    expire_if_due();
    xSemaphoreGive(s_lock);
}

esp_err_t minaptic_pairing_init(minaptic_pairing_cb_t cb)
{
    s_cb = cb;
    s_lock = xSemaphoreCreateMutex();
    if (!s_lock) return ESP_ERR_NO_MEM;

    const esp_timer_create_args_t args = {.callback = expired, .name = "pairing"};
    esp_err_t err = esp_timer_create(&args, &s_timer);
    if (err != ESP_OK) {
        vSemaphoreDelete(s_lock);
        s_lock = NULL;
        return err;
    }

    nvs_handle_t h;
    err = nvs_open(NVS_NS, NVS_READONLY, &h);
    if (err == ESP_OK) {
        size_t len = sizeof(s_key);
        err = nvs_get_str(h, NVS_KEY, s_key, &len);
        nvs_close(h);
    }
    if (err != ESP_OK || strlen(s_key) != KEY_LEN) s_key[0] = '\0';
    if (err == ESP_ERR_NVS_NOT_FOUND) return ESP_OK;    /* Nobody has paired yet */
    if (err != ESP_OK) ESP_LOGE(TAG, "Reading the key failed: %s", esp_err_to_name(err));
    return err;
}

static esp_err_t save_key(const char *key)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) return err;
    err = nvs_set_str(h, NVS_KEY, key);
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    return err;
}

/* Wi-Fi is on whenever this runs, which esp_random() needs for real randomness */
static void random_hex(char *out, size_t len)
{
    uint8_t raw[KEY_LEN / 2];
    esp_fill_random(raw, len / 2);
    for (size_t i = 0; i < len / 2; i++) snprintf(out + 2 * i, 3, "%02x", raw[i]);
}

bool minaptic_pairing_approve(void)
{
    if (!s_lock) return false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    expire_if_due();
    bool approved = s_state == WAITING;
    if (approved) {
        s_state = APPROVED;
        s_fetched = false;
        restart_timer();
        notify(MINAPTIC_PAIRING_APPROVED);
    }
    xSemaphoreGive(s_lock);
    return approved;
}

esp_err_t minaptic_pairing_forget(void)
{
    if (!s_lock) return save_key("");
    xSemaphoreTake(s_lock, portMAX_DELAY);
    esp_err_t err = save_key("");
    if (err == ESP_OK) s_key[0] = '\0';
    esp_timer_stop(s_timer);
    if (s_state == WAITING) notify(MINAPTIC_PAIRING_EXPIRED);
    s_state = IDLE;
    xSemaphoreGive(s_lock);
    return err;
}

/* Browsers send Origin on every POST and our own clients don't, so this keeps web pages out */
static bool from_web_page(httpd_req_t *req)
{
    if (httpd_req_get_hdr_value_len(req, "Origin") == 0) return false;
    httpd_resp_send_err(req, HTTPD_403_FORBIDDEN, "Not available to web pages");
    return true;
}

static bool key_matches(const char *given)
{
    if (!s_lock || strlen(given) != KEY_LEN) return false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    uint8_t diff = s_key[0] == '\0';
    for (int i = 0; i < KEY_LEN; i++) diff |= (uint8_t)(given[i] ^ s_key[i]);
    xSemaphoreGive(s_lock);
    return diff == 0;
}

bool minaptic_pairing_authorize(httpd_req_t *req)
{
    if (from_web_page(req)) return false;

    char auth[sizeof(BEARER) + KEY_LEN] = "";
    if (httpd_req_get_hdr_value_str(req, "Authorization", auth, sizeof(auth)) == ESP_OK &&
        strncmp(auth, BEARER, strlen(BEARER)) == 0 && key_matches(auth + strlen(BEARER))) {
        return true;
    }
    httpd_resp_send_err(req, HTTPD_401_UNAUTHORIZED, "Not paired");
    return false;
}

static esp_err_t send_field(httpd_req_t *req, const char *name, const char *value)
{
    char json[KEY_LEN + 16];
    snprintf(json, sizeof(json), "{\"%s\":\"%s\"}", name, value);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_sendstr(req, json);
}

/* False if there is no id in the query. *id is then empty. */
static bool get_id(httpd_req_t *req, char id[ID_LEN + 1])
{
    char query[ID_LEN + 8] = "";
    bool given = httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_ERR_NOT_FOUND;
    if (httpd_query_key_value(query, "id", id, ID_LEN + 1) != ESP_OK) id[0] = '\0';
    return given;
}

/* Asks to pair. A client can choose the id, and then repeat the request if the reply gets lost. */
static esp_err_t pair_post_handler(httpd_req_t *req)
{
    if (from_web_page(req)) return ESP_OK;

    char id[ID_LEN + 1];
    bool named = get_id(req, id);
    if (named && strspn(id, "0123456789abcdef") != ID_LEN) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "The id must be 16 lowercase hex digits");
        return ESP_OK;
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);
    expire_if_due();
    bool repeated = named && s_state != IDLE && strcmp(id, s_id) == 0;
    bool started = s_state == IDLE || (s_state == APPROVED && s_fetched);
    if (repeated) {
        started = true;
    } else if (started) {
        if (!named) random_hex(id, ID_LEN);
        strcpy(s_id, id);
        s_state = WAITING;
        restart_timer();
        notify(MINAPTIC_PAIRING_REQUESTED);
    }
    xSemaphoreGive(s_lock);

    if (!started) {
        httpd_resp_set_status(req, "409 Conflict");
        return httpd_resp_sendstr(req, "Another request is waiting. Try again in a minute");
    }
    return send_field(req, "id", id);
}

/* Asks whether the button was pressed. Can be repeated, in case a reply gets lost. */
static esp_err_t pair_get_handler(httpd_req_t *req)
{
    char id[ID_LEN + 1], key[KEY_LEN + 1] = "";
    get_id(req, id);

    esp_err_t err = ESP_OK;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    expire_if_due();
    bool ours = s_state != IDLE && id[0] && strcmp(id, s_id) == 0;
    bool approved = ours && s_state == APPROVED;
    if (approved) {
        strcpy(key, s_key);
        if (!key[0]) {
            random_hex(key, KEY_LEN);
            err = save_key(key);
            if (err == ESP_OK) strcpy(s_key, key);
        }
    }
    xSemaphoreGive(s_lock);

    if (!ours) {
        httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "No such request. It may have expired");
        return ESP_OK;
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Saving the key failed: %s", esp_err_to_name(err));
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Saving the key failed");
        return ESP_OK;
    }
    if (!approved) return send_field(req, "state", "waiting");
    err = send_field(req, "key", key);
    if (err == ESP_OK) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        if (strcmp(id, s_id) == 0) s_fetched = true;
        xSemaphoreGive(s_lock);
    }
    return err;
}

esp_err_t minaptic_pairing_register(httpd_handle_t server)
{
    if (!s_lock) return ESP_ERR_INVALID_STATE;
    const httpd_uri_t post = {.uri = "/api/pair", .method = HTTP_POST, .handler = pair_post_handler};
    const httpd_uri_t get  = {.uri = "/api/pair", .method = HTTP_GET,  .handler = pair_get_handler};
    esp_err_t err = httpd_register_uri_handler(server, &post);
    return err == ESP_OK ? httpd_register_uri_handler(server, &get) : err;
}

void minaptic_pairing_add_status(cJSON *status)
{
    cJSON_AddBoolToObject(cJSON_AddObjectToObject(status, "pairing"), "required", true);
}

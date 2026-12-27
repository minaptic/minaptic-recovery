/* J=$IDF_PATH/components/json/cJSON; cc -Wall -Wextra -Werror -Ipairing/test/stubs -Ipairing/include -I$J pairing/test/test_pairing.c pairing/minaptic_pairing.c $J/cJSON.c -o /tmp/t && /tmp/t */
#include <stdio.h>
#include <stdlib.h>
#include "minaptic_pairing.h"
#include "stubs.h"

static int s_failures;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); s_failures++; } } while (0)

int g_locked;
static esp_timer_create_args_t s_timer;
static int64_t s_now = 5000000;
static int64_t s_alarm;         /* 0 when stopped */
static bool s_in_callback;
static char s_nvs[64];
static bool s_nvs_fails;
static bool s_nvs_unreadable;
static bool s_timer_fails;
static bool s_send_fails;
static uint8_t s_random = 1;
static httpd_uri_t s_uri[2];     /* By method */
static int s_events[3];

esp_err_t esp_timer_create(const esp_timer_create_args_t *a, esp_timer_handle_t *out) { if (s_timer_fails) return ESP_ERR_NO_MEM; s_timer = *a; *out = &s_timer; return ESP_OK; }
esp_err_t esp_timer_start_once(esp_timer_handle_t t, uint64_t us) { (void)t; CHECK(!s_alarm); s_alarm = s_now + (int64_t)us; return ESP_OK; }
esp_err_t esp_timer_stop(esp_timer_handle_t t) { (void)t; s_alarm = 0; return ESP_OK; }
bool esp_timer_is_active(esp_timer_handle_t t) { (void)t; return s_alarm > 0 || s_in_callback; } /* Like the real one */
int64_t esp_timer_get_time(void) { return s_now; }
void esp_fill_random(void *buf, size_t len) { memset(buf, s_random++, len); }

esp_err_t nvs_open(const char *ns, int mode, nvs_handle_t *h) { (void)ns; (void)mode; *h = 0; return ESP_OK; }
esp_err_t nvs_get_str(nvs_handle_t h, const char *key, char *out, size_t *len)
{
    (void)h; (void)key;
    if (s_nvs_unreadable) return ESP_FAIL;
    if (!s_nvs[0]) return ESP_ERR_NVS_NOT_FOUND;
    snprintf(out, *len, "%s", s_nvs);
    return ESP_OK;
}
esp_err_t nvs_set_str(nvs_handle_t h, const char *key, const char *val)
{
    (void)h; (void)key;
    if (s_nvs_fails) return ESP_FAIL;
    snprintf(s_nvs, sizeof(s_nvs), "%s", val);
    return ESP_OK;
}

static const char *header(httpd_req_t *r, const char *name) { return strcmp(name, "Origin") == 0 ? r->origin : r->auth; }
size_t httpd_req_get_hdr_value_len(httpd_req_t *r, const char *name) { const char *v = header(r, name); return v ? strlen(v) : 0; }
esp_err_t httpd_req_get_hdr_value_str(httpd_req_t *r, const char *name, char *out, size_t len)
{
    const char *v = header(r, name);
    if (!v) return ESP_FAIL;
    snprintf(out, len, "%s", v);
    return strlen(v) < len ? ESP_OK : ESP_FAIL;
}
esp_err_t httpd_resp_send_err(httpd_req_t *r, int code, const char *msg) { (void)msg; CHECK(!r->status); r->status = code; return ESP_OK; }
esp_err_t httpd_resp_sendstr(httpd_req_t *r, const char *body) { if (s_send_fails) return ESP_FAIL; if (!r->status) r->status = 200; snprintf(r->body, sizeof(r->body), "%s", body); return ESP_OK; }
esp_err_t httpd_register_uri_handler(httpd_handle_t s, const httpd_uri_t *u) { (void)s; s_uri[u->method] = *u; return ESP_OK; }
esp_err_t httpd_resp_set_status(httpd_req_t *r, const char *status) { r->status = atoi(status); return ESP_OK; }
esp_err_t httpd_req_get_url_query_str(httpd_req_t *r, char *out, size_t len)
{
    if (!r->query) return ESP_ERR_NOT_FOUND;
    snprintf(out, len, "%s", r->query);
    return strlen(r->query) < len ? ESP_OK : ESP_FAIL;
}
esp_err_t httpd_query_key_value(const char *q, const char *name, char *out, size_t len)
{
    size_t n = strlen(name);
    if (strncmp(q, name, n) != 0 || q[n] != '=') return ESP_FAIL;
    snprintf(out, len, "%s", q + n + 1);
    return strlen(q + n + 1) < len ? ESP_OK : ESP_FAIL;
}

static void on_event(minaptic_pairing_event_t e) { CHECK(g_locked == 1); s_events[e]++; } /* Locked, so events arrive in order */

/* Asks to pair. Returns the HTTP status, and the request id if it started. */
static int ask_as(const char *query, const char *origin, char *id)
{
    httpd_req_t r = {.origin = origin, .query = query};
    CHECK(s_uri[HTTP_POST].handler(&r) == ESP_OK);
    if (r.status == 200) CHECK(sscanf(r.body, "{\"id\":\"%16[0-9a-f]\"}", id) == 1 && strlen(id) == 16);
    return r.status;
}

static int ask(const char *origin, char *id) { return ask_as(NULL, origin, id); }

/* Returns the HTTP status, or 202 while waiting for the button */
static int fetch(const char *id, char *key)
{
    char query[64];
    snprintf(query, sizeof(query), "id=%s", id);
    httpd_req_t r = {.query = query};
    CHECK(s_uri[HTTP_GET].handler(&r) == ESP_OK);
    if (r.status != 200) return r.status;
    if (strcmp(r.body, "{\"state\":\"waiting\"}") == 0) return 202;
    CHECK(sscanf(r.body, "{\"key\":\"%32[0-9a-f]\"}", key) == 1 && strlen(key) == 32);
    return 200;
}

static void minute_passes(void)
{
    CHECK(s_alarm == s_now + 60000000);
    s_now = s_alarm;
    s_alarm = 0;
    s_in_callback = true;
    s_timer.callback(s_timer.arg);
    s_in_callback = false;
}

static int change(const char *origin, const char *scheme, const char *key)
{
    char auth[100];
    snprintf(auth, sizeof(auth), "%s%s", scheme, key);
    httpd_req_t r = {.origin = origin, .auth = auth};
    bool ok = minaptic_pairing_authorize(&r);
    CHECK(ok == (r.status == 0));
    return ok ? 200 : r.status;
}

int main(void)
{
    char id[20] = "", id2[20] = "", key[40] = "", again[40] = "", other[40] = "";
    /* A button press before init, or without it, is an everyday press */
    CHECK(!minaptic_pairing_approve());
    CHECK(minaptic_pairing_forget() == ESP_OK);
    CHECK(minaptic_pairing_register(NULL) == ESP_ERR_INVALID_STATE);

    /* Without a timer pairing stays off */
    s_timer_fails = true;
    CHECK(minaptic_pairing_init(on_event) == ESP_ERR_NO_MEM);
    CHECK(minaptic_pairing_register(NULL) == ESP_ERR_INVALID_STATE && !minaptic_pairing_approve());
    s_timer_fails = false;

    CHECK(minaptic_pairing_init(on_event) == ESP_OK);
    CHECK(minaptic_pairing_register(NULL) == ESP_OK);

    /* Nobody has paired, so nothing is accepted, and an empty key doesn't match the missing one */
    CHECK(change(NULL, "Bearer ", "") == 401);
    CHECK(change(NULL, "Bearer ", "00000000000000000000000000000000") == 401);
    httpd_req_t none = {0};
    CHECK(!minaptic_pairing_authorize(&none) && none.status == 401);

    /* An everyday press approves nothing, now or later */
    CHECK(!minaptic_pairing_approve());
    CHECK(fetch("", key) == 404);
    CHECK(ask("http://evil.example", id) == 403);
    CHECK(ask(NULL, id) == 200);
    CHECK(fetch(id, key) == 202);

    /* One request at a time, and only the client that asked gets the key */
    CHECK(ask(NULL, id2) == 409);
    CHECK(minaptic_pairing_approve());
    CHECK(!minaptic_pairing_approve());
    CHECK(fetch("0000000000000000", key) == 404 && fetch("", key) == 404);
    httpd_req_t no_id = {0};
    CHECK(s_uri[HTTP_GET].handler(&no_id) == ESP_OK && no_id.status == 404);

    /* A key that can't be saved isn't handed out. Fetching again works, also after a lost reply. */
    s_nvs_fails = true;
    CHECK(fetch(id, key) == 500);
    s_nvs_fails = false;
    CHECK(fetch(id, key) == 200);
    CHECK(fetch(id, again) == 200 && strcmp(key, again) == 0);
    minute_passes();
    CHECK(fetch(id, again) == 404);

    CHECK(change(NULL, "Bearer ", key) == 200);
    CHECK(change("http://evil.example", "Bearer ", key) == 403);
    CHECK(change(NULL, "", key) == 401);
    strcpy(other, key);
    other[31] = other[31] == '0' ? '1' : '0';
    CHECK(change(NULL, "Bearer ", other) == 401);
    strcpy(other, key);
    strcat(other, "0");
    CHECK(change(NULL, "Bearer ", other) == 401);

    /* A second client gets the same key, so the first keeps working. It can ask once the first has it. */
    CHECK(ask(NULL, id) == 200 && minaptic_pairing_approve());
    CHECK(ask(NULL, id2) == 409 && fetch(id, again) == 200);
    CHECK(ask(NULL, id2) == 200 && strcmp(id, id2) != 0);
    CHECK(fetch(id, again) == 404 && fetch(id2, again) == 202);
    CHECK(minaptic_pairing_approve() && fetch(id2, again) == 200 && strcmp(key, again) == 0);

    /* A request expires after a minute, and a later press doesn't approve it */
    CHECK(ask(NULL, id) == 200);
    minute_passes();
    CHECK(!minaptic_pairing_approve() && fetch(id, again) == 404);

    /* So does an approval nobody used, and then the next client can ask */
    CHECK(ask(NULL, id) == 200 && minaptic_pairing_approve());
    minute_passes();
    CHECK(fetch(id, again) == 404 && ask(NULL, id) == 200);
    minute_passes();

    /* A press just as it expires still counts */
    CHECK(ask(NULL, id) == 200 && minaptic_pairing_approve());
    s_timer.callback(s_timer.arg);
    CHECK(fetch(id, again) == 200);

    /* A client that names its request can repeat it if the reply got lost. Others still can't ask. */
    s_now += 60000000;
    s_alarm = 0;
    s_timer.callback(s_timer.arg);
    int asked = s_events[MINAPTIC_PAIRING_REQUESTED];
    CHECK(ask_as("id=0123456789abcdef", NULL, id) == 200 && strcmp(id, "0123456789abcdef") == 0);
    CHECK(ask_as("id=0123456789abcdef", NULL, id) == 200 && fetch(id, again) == 202);
    CHECK(s_events[MINAPTIC_PAIRING_REQUESTED] == asked + 1);
    CHECK(ask_as("id=0123456789abcde0", NULL, id2) == 409 && ask(NULL, id2) == 409);
    CHECK(minaptic_pairing_approve());
    CHECK(ask_as("id=0123456789abcdef", NULL, id) == 200 && fetch(id, again) == 200 && strcmp(key, again) == 0);
    minute_passes();
    CHECK(ask_as("id=", NULL, id) == 400 && ask_as("id=0123", NULL, id) == 400);
    CHECK(ask_as("id=0123456789abcde%22", NULL, id) == 400 && ask_as("id=0123456789abcde\"", NULL, id) == 400);

    /* A key that couldn't be sent wasn't fetched, so nobody else can take over the approval */
    CHECK(ask(NULL, id) == 200 && minaptic_pairing_approve());
    char query[32];
    snprintf(query, sizeof(query), "id=%s", id);
    httpd_req_t lost = {.query = query};
    s_send_fails = true;
    CHECK(s_uri[HTTP_GET].handler(&lost) == ESP_FAIL);
    s_send_fails = false;
    CHECK(ask(NULL, id2) == 409 && fetch(id, again) == 200);
    minute_passes();

    /* A late timer doesn't keep a request alive */
    CHECK(ask(NULL, id) == 200);
    s_now += 60000000;
    CHECK(!minaptic_pairing_approve() && fetch(id, again) == 404);
    s_alarm = 0;

    cJSON *st = cJSON_CreateObject();
    minaptic_pairing_add_status(st);
    char *json = cJSON_PrintUnformatted(st);
    CHECK(strcmp(json, "{\"pairing\":{\"required\":true}}") == 0);
    cJSON_free(json);
    cJSON_Delete(st);

    /* A key that can't be read is reported, and works again after a restart */
    s_nvs_unreadable = true;
    CHECK(minaptic_pairing_init(on_event) == ESP_FAIL);
    CHECK(change(NULL, "Bearer ", key) == 401);
    s_nvs_unreadable = false;

    /* The key survives a restart, but not a factory reset */
    CHECK(minaptic_pairing_init(on_event) == ESP_OK);
    CHECK(change(NULL, "Bearer ", key) == 200);
    CHECK(ask(NULL, id) == 200 && minaptic_pairing_approve());
    CHECK(minaptic_pairing_forget() == ESP_OK);
    CHECK(change(NULL, "Bearer ", key) == 401);
    CHECK(fetch(id, again) == 404);     /* Approved before the reset */
    CHECK(ask(NULL, id) == 200);
    CHECK(minaptic_pairing_forget() == ESP_OK);
    CHECK(!minaptic_pairing_approve()); /* Asked before the reset */
    CHECK(minaptic_pairing_init(on_event) == ESP_OK);
    CHECK(change(NULL, "Bearer ", key) == 401);
    CHECK(ask(NULL, id) == 200 && minaptic_pairing_approve());
    CHECK(fetch(id, again) == 200 && strcmp(key, again) != 0);

    CHECK(s_events[MINAPTIC_PAIRING_REQUESTED] == 13 && s_events[MINAPTIC_PAIRING_APPROVED] == 9);
    CHECK(s_events[MINAPTIC_PAIRING_EXPIRED] == 4 && g_locked == 0);

    printf(s_failures ? "%d failed\n" : "ok\n", s_failures);
    return s_failures != 0;
}

#include "minaptic_recovery.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "driver/gpio.h"
#include "esp_app_desc.h"
#include "esp_event.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"
#include "nvs.h"
#include "nvs_flash.h"

static const char *TAG = "MINAPTIC_REC";

#define XIAO_RF_SW_EN_GPIO GPIO_NUM_3
#define XIAO_ANT_SEL_GPIO  GPIO_NUM_14

#define WIFI_CONNECTED_BIT BIT0
#define WIFI_FAIL_BIT      BIT1

#define UNLOCK_MS          (10 * 60 * 1000)
#define POLL_MS            50
#define BUTTON_POLL_MS     20
#define UPLOAD_MAX_MS      (5 * 60 * 1000)     /* a slow client must not hold the server forever */
#define DRAIN_MAX_MS       5000

static minaptic_recovery_cfg_t s_cfg;
static volatile bool s_ota_in_progress = false;
static volatile bool s_unlocked = false;        /* a button press allows uploads for UNLOCK_MS */
static volatile TickType_t s_unlocked_at = 0;
static EventGroupHandle_t s_wifi_eg = NULL;
static bool s_sta_connected = false;
static char s_ip_str[20] = "192.168.4.1";
static char s_ssid_str[36] = "";
static int s_sta_retries = 0;

static bool button_unlocked(void)
{
    return s_unlocked && (xTaskGetTickCount() - s_unlocked_at) < pdMS_TO_TICKS(UNLOCK_MS);
}

static bool upload_allowed(void)
{
    return s_cfg.ota_without_button || button_unlocked();
}

/* Browsers send Origin on every POST. Accept only our own page, opened by IP address: comparing
 * with the Host header instead would let a site that points its name at this device through. */
static bool cross_site(httpd_req_t *req)
{
    char origin[96] = "", own[32];
    if (httpd_req_get_hdr_value_len(req, "Origin") == 0) return false;
    snprintf(own, sizeof(own), "http://%s", s_ip_str);
    if (httpd_req_get_hdr_value_str(req, "Origin", origin, sizeof(origin)) == ESP_OK &&
        strcasecmp(origin, own) == 0) return false;
    httpd_resp_send_err(req, HTTPD_403_FORBIDDEN, "Not available to other web sites. Open this page by its IP address");
    return true;
}

/* Closing with unread data resets the connection, and the browser loses the error we just sent */
static void drain_body(httpd_req_t *req)
{
    char buf[512];
    TickType_t start = xTaskGetTickCount();
    size_t left = req->content_len;
    while (left > 0 && (xTaskGetTickCount() - start) < pdMS_TO_TICKS(DRAIN_MAX_MS)) {
        int n = httpd_req_recv(req, buf, left < sizeof(buf) ? left : sizeof(buf));
        if (n <= 0) break;
        left -= n;
    }
}

static void json_escape(char *out, size_t len, const char *in)
{
    size_t o = 0;
    for (; *in && o + 2 < len; in++) {
        char c = (unsigned char)*in < 0x20 ? '?' : *in;
        if (c == '"' || c == '\\') out[o++] = '\\';
        out[o++] = c;
    }
    out[o] = '\0';
}

static void boot_ota0_if_valid(const char *reason)
{
    const esp_partition_t *ota0 = esp_partition_find_first(
        ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_OTA_0, NULL);
    esp_app_desc_t desc = {0};
    if (ota0 && esp_ota_get_partition_description(ota0, &desc) == ESP_OK) {
        ESP_LOGW(TAG, "%s -> rebooting into ota_0 (%s)", reason, desc.version);
        esp_ota_set_boot_partition(ota0);
        vTaskDelay(pdMS_TO_TICKS(200));
        esp_restart();
    }
}

static esp_err_t root_get_handler(httpd_req_t *req)
{
    static char page[2300];     /* only the one httpd task gets here */
    snprintf(page, sizeof(page),
        "<!DOCTYPE html><html><head><meta charset='utf-8'>"
        "<meta name='viewport' content='width=device-width,initial-scale=1'>"
        "<title>%s Recovery</title>"
        "<style>body{font-family:sans-serif;max-width:480px;margin:40px auto;padding:0 16px;"
        "background:#111;color:#eee}h1{color:#4fd1c5}button,input[type=submit]{background:#4fd1c5;"
        "color:#111;border:none;padding:10px 18px;border-radius:6px;font-weight:bold;cursor:pointer}"
        ".card{background:#1e1e1e;padding:16px;border-radius:8px;margin:16px 0}</style></head>"
        "<body><h1>%s Recovery Loader</h1>"
        "<p>Wi-Fi: %s (%s)</p>"
        "<p>%s</p>"
        "<div class='card'><h3>Upload Main Firmware (ota_0)</h3>"
        "<form id='f'><input type='file' id='bin' accept='.bin' required><br><br>"
        "<button type='submit'>Flash &amp; Reboot</button></form>"
        "<p id='msg'></p></div>"
        "<div class='card'><button onclick=\"fetch('/boot',{method:'POST'}).then(r=>r.text()).then(t=>alert(t))\">"
        "Boot Main App (ota_0)</button></div>"
        "<script>document.getElementById('f').onsubmit=async e=>{"
        "e.preventDefault();const f=document.getElementById('bin').files[0];if(!f)return;"
        "const m=document.getElementById('msg');try{"
        "const s=await(await fetch('/status')).json();"
        "if(!s.upload_allowed){m.textContent='Press the button on the device first, then upload.';return;}"
        "m.textContent='Uploading '+f.size+' bytes...';"
        "const r=await fetch('/ota',{method:'POST',body:f});"
        "m.textContent=await r.text();"
        "}catch(x){m.textContent='Lost contact with the device. Reload this page and try again.';}"
        "};</script></body></html>",
        s_cfg.product_name, s_cfg.product_name,
        s_sta_connected ? "STA" : "SoftAP", s_ip_str,
        upload_allowed() ? "Uploads are allowed."
                         : "To allow an update, press the button on the device, then upload within 10 minutes.");
    httpd_resp_set_type(req, "text/html");
    return httpd_resp_sendstr(req, page);
}

static esp_err_t status_get_handler(httpd_req_t *req)
{
    const esp_partition_t *ota0 = esp_partition_find_first(
        ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_OTA_0, NULL);
    esp_app_desc_t desc = {0};
    bool has_ota0 = (ota0 && esp_ota_get_partition_description(ota0, &desc) == ESP_OK);

    char ssid[72], json[400];
    json_escape(ssid, sizeof(ssid), s_ssid_str);
    snprintf(json, sizeof(json),
             "{\"product\":\"%s\",\"mode\":\"recovery\",\"wifi_mode\":\"%s\",\"ssid\":\"%s\","
             "\"ip\":\"%s\",\"ota0_present\":%s,\"ota0_version\":\"%s\",\"upload_allowed\":%s}",
             s_cfg.product_name,
             s_sta_connected ? "sta" : "ap",
             ssid,
             s_ip_str,
             has_ota0 ? "true" : "false",
             has_ota0 ? desc.version : "",
             upload_allowed() ? "true" : "false");
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, json);
}

static esp_err_t ota_post_handler(httpd_req_t *req)
{
    if (cross_site(req)) return ESP_FAIL;
    if (!upload_allowed()) {
        httpd_resp_send_err(req, HTTPD_403_FORBIDDEN, "Press the button on the device first, then upload");
        drain_body(req);
        return ESP_FAIL;
    }
    const esp_partition_t *ota0 = esp_partition_find_first(
        ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_OTA_0, NULL);
    if (!ota0) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "ota_0 partition not found");
        return ESP_FAIL;
    }

    if (req->content_len <= 0 || req->content_len > (int)ota0->size) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid firmware size");
        drain_body(req);
        return ESP_FAIL;
    }

    esp_ota_handle_t ota_handle = 0;
    esp_err_t err = esp_ota_begin(ota0, OTA_SIZE_UNKNOWN, &ota_handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_begin failed: %s", esp_err_to_name(err));
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "esp_ota_begin failed");
        return ESP_FAIL;
    }

    char *buf = malloc(4096);
    if (!buf) {
        esp_ota_abort(ota_handle);
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Out of memory");
        return ESP_FAIL;
    }

    s_ota_in_progress = true;
    int remaining = req->content_len;
    int timeouts = 0;
    TickType_t started = xTaskGetTickCount();
    while (remaining > 0) {
        int to_read = remaining > 4096 ? 4096 : remaining;
        int received = httpd_req_recv(req, buf, to_read);
        bool too_slow = (xTaskGetTickCount() - started) >= pdMS_TO_TICKS(UPLOAD_MAX_MS);
        if (received <= 0 || too_slow) {
            if (received == HTTPD_SOCK_ERR_TIMEOUT && !too_slow && ++timeouts < 3) {
                continue;
            }
            s_ota_in_progress = false;
            free(buf);
            esp_ota_abort(ota_handle);
            httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Receive timed out");
            return ESP_FAIL;
        }
        timeouts = 0;
        err = esp_ota_write(ota_handle, buf, received);
        if (err != ESP_OK) {
            s_ota_in_progress = false;
            free(buf);
            esp_ota_abort(ota_handle);
            httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "OTA write failed");
            return ESP_FAIL;
        }
        remaining -= received;
    }
    s_ota_in_progress = false;
    free(buf);

    err = esp_ota_end(ota_handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_end failed: %s", esp_err_to_name(err));
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid firmware image");
        return ESP_FAIL;
    }

    err = esp_ota_set_boot_partition(ota0);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_set_boot_partition failed: %s", esp_err_to_name(err));
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Failed to set boot partition");
        return ESP_FAIL;
    }

    httpd_resp_sendstr(req, "OTA OK! Rebooting into ota_0...");
    vTaskDelay(pdMS_TO_TICKS(500));
    esp_restart();
    return ESP_OK;
}

static esp_err_t boot_post_handler(httpd_req_t *req)
{
    if (cross_site(req)) return ESP_FAIL;
    const esp_partition_t *ota0 = esp_partition_find_first(
        ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_OTA_0, NULL);
    esp_app_desc_t desc = {0};
    if (!ota0 || esp_ota_get_partition_description(ota0, &desc) != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "No valid app in ota_0");
        return ESP_FAIL;
    }
    esp_err_t err = esp_ota_set_boot_partition(ota0);
    if (err != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Failed to set boot partition");
        return ESP_FAIL;
    }
    httpd_resp_sendstr(req, "Rebooting into ota_0...");
    vTaskDelay(pdMS_TO_TICKS(300));
    esp_restart();
    return ESP_OK;
}

static void start_http_server(void)
{
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.stack_size = 6144;
    config.lru_purge_enable = true;
    httpd_handle_t server = NULL;
    if (httpd_start(&server, &config) == ESP_OK) {
        httpd_uri_t root   = {.uri = "/",       .method = HTTP_GET,  .handler = root_get_handler};
        httpd_uri_t status = {.uri = "/status", .method = HTTP_GET,  .handler = status_get_handler};
        httpd_uri_t ota    = {.uri = "/ota",    .method = HTTP_POST, .handler = ota_post_handler};
        httpd_uri_t boot   = {.uri = "/boot",   .method = HTTP_POST, .handler = boot_post_handler};
        httpd_register_uri_handler(server, &root);
        httpd_register_uri_handler(server, &status);
        httpd_register_uri_handler(server, &ota);
        httpd_register_uri_handler(server, &boot);
        ESP_LOGI(TAG, "Recovery HTTP server started on http://%s/", s_ip_str);
    }
}

static void wifi_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        if (s_sta_retries < 3) {
            s_sta_retries++;
            esp_wifi_connect();
        } else if (s_wifi_eg) {
            xEventGroupSetBits(s_wifi_eg, WIFI_FAIL_BIT);
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *ev = (ip_event_got_ip_t *)data;
        snprintf(s_ip_str, sizeof(s_ip_str), IPSTR, IP2STR(&ev->ip_info.ip));
        s_sta_connected = true;
        if (s_wifi_eg) {
            xEventGroupSetBits(s_wifi_eg, WIFI_CONNECTED_BIT);
        }
    }
}

static bool load_saved_wifi(char *ssid, size_t ssid_len, char *pass, size_t pass_len)
{
    if (!s_cfg.wifi_nvs_ns || !s_cfg.wifi_nvs_ns[0]) return false;
    nvs_handle_t h;
    if (nvs_open(s_cfg.wifi_nvs_ns, NVS_READONLY, &h) != ESP_OK) return false;
    esp_err_t e1 = nvs_get_str(h, "ssid", ssid, &ssid_len);
    esp_err_t e2 = nvs_get_str(h, "pass", pass, &pass_len);
    nvs_close(h);
    return (e1 == ESP_OK && ssid[0] != '\0' && (e2 == ESP_OK || e2 == ESP_ERR_NVS_NOT_FOUND));
}

static void start_softap(void)
{
    uint8_t mac[6] = {0};
    esp_read_mac(mac, ESP_MAC_WIFI_SOFTAP);

    wifi_config_t wifi_cfg = {
        .ap = {
            .channel = 1,
            .max_connection = 4,
            .authmode = WIFI_AUTH_OPEN,
        },
    };
    snprintf((char *)wifi_cfg.ap.ssid, sizeof(wifi_cfg.ap.ssid),
             "%s-Recovery-%02X%02X", s_cfg.product_name, mac[4], mac[5]);
    wifi_cfg.ap.ssid_len = strlen((char *)wifi_cfg.ap.ssid);
    snprintf(s_ssid_str, sizeof(s_ssid_str), "%s", (char *)wifi_cfg.ap.ssid);
    snprintf(s_ip_str, sizeof(s_ip_str), "192.168.4.1");

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_AP));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &wifi_cfg));
    ESP_ERROR_CHECK(esp_wifi_start());
    ESP_LOGI(TAG, "SoftAP fallback started: SSID=%s (http://192.168.4.1/)", s_ssid_str);
}

static void start_wifi(void)
{
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();
    esp_netif_create_default_wifi_ap();

    wifi_init_config_t init_cfg = WIFI_INIT_CONFIG_DEFAULT();
    init_cfg.nvs_enable = 0;    /* don't let the driver keep its own copy of the password */
    ESP_ERROR_CHECK(esp_wifi_init(&init_cfg));

    char ssid[33] = {0};
    char pass[65] = {0};
    if (load_saved_wifi(ssid, sizeof(ssid), pass, sizeof(pass))) {
        s_wifi_eg = xEventGroupCreate();
        ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, NULL));
        ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_handler, NULL));

        wifi_config_t sta_cfg = {0};
        memcpy(sta_cfg.sta.ssid, ssid, strnlen(ssid, sizeof(sta_cfg.sta.ssid)));
        memcpy(sta_cfg.sta.password, pass, strnlen(pass, sizeof(sta_cfg.sta.password)));
        sta_cfg.sta.threshold.authmode = pass[0] ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;

        ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
        if (esp_wifi_set_config(WIFI_IF_STA, &sta_cfg) != ESP_OK) {
            ESP_LOGW(TAG, "Saved Wi-Fi details are invalid; using SoftAP");
            start_softap();
            return;
        }
        ESP_ERROR_CHECK(esp_wifi_start());

        ESP_LOGI(TAG, "Connecting to saved Wi-Fi STA '%s' for LAN OTA...", ssid);
        EventBits_t bits = xEventGroupWaitBits(
            s_wifi_eg, WIFI_CONNECTED_BIT | WIFI_FAIL_BIT,
            pdFALSE, pdFALSE, pdMS_TO_TICKS(10000));
        if (bits & WIFI_CONNECTED_BIT) {
            snprintf(s_ssid_str, sizeof(s_ssid_str), "%s", ssid);
            ESP_LOGI(TAG, "LAN recovery ready at http://%s/", s_ip_str);
            return;
        }
        ESP_LOGW(TAG, "STA connect failed; falling back to SoftAP");
        esp_wifi_stop();
    }

    start_softap();
}

/* Runs from before Wi-Fi starts, so a press while it is still connecting counts */
static void button_task(void *arg)
{
    /* A button already down at boot (stuck, or still held from the app) isn't a request to unlock */
    bool ignore_press = gpio_get_level(s_cfg.button_gpio) == 0;
    uint32_t hold_ms = 0;
    while (1) {
        vTaskDelay(pdMS_TO_TICKS(BUTTON_POLL_MS));
        if (gpio_get_level(s_cfg.button_gpio) == 0) {
            hold_ms += BUTTON_POLL_MS;
            if (hold_ms >= 3000 && !ignore_press) {
                boot_ota0_if_valid("Button held 3s");
                ignore_press = true;
            }
            continue;
        }
        /* Two low readings in a row: one alone could be noise */
        if (hold_ms >= 2 * BUTTON_POLL_MS && !ignore_press) {
            s_unlocked_at = xTaskGetTickCount();
            s_unlocked = true;
            ESP_LOGW(TAG, "Button pressed: uploads allowed for 10 minutes");
        } else if (s_unlocked && !button_unlocked()) {
            s_unlocked = false;     /* or it would unlock again when the tick counter wraps */
        }
        hold_ms = 0;
        ignore_press = false;
    }
}

void minaptic_recovery_run(const minaptic_recovery_cfg_t *cfg)
{
    s_cfg = *cfg;
    if (!s_cfg.product_name || !s_cfg.product_name[0]) {
        s_cfg.product_name = "Minaptic";
    }
    uint32_t idle_timeout_ms = s_cfg.idle_timeout_sec * 1000U;

    ESP_LOGW(TAG, "=== %s FACTORY RECOVERY LOADER ===", s_cfg.product_name);

    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    if (s_cfg.xiao_rf_switch) {
        gpio_config_t rf_cfg = {
            .pin_bit_mask = (1ULL << XIAO_RF_SW_EN_GPIO) | (1ULL << XIAO_ANT_SEL_GPIO),
            .mode = GPIO_MODE_OUTPUT,
        };
        gpio_config(&rf_cfg);
        gpio_set_level(XIAO_RF_SW_EN_GPIO, 0);
        gpio_set_level(XIAO_ANT_SEL_GPIO, 0);
    }

    if (s_cfg.led_gpio >= 0) {
        gpio_config_t led_cfg = {
            .pin_bit_mask = (1ULL << s_cfg.led_gpio),
            .mode = GPIO_MODE_OUTPUT,
        };
        gpio_config(&led_cfg);
    }

    if (s_cfg.button_gpio >= 0) {
        gpio_config_t btn_cfg = {
            .pin_bit_mask = (1ULL << s_cfg.button_gpio),
            .mode = GPIO_MODE_INPUT,
            .pull_up_en = GPIO_PULLUP_ENABLE,
        };
        gpio_config(&btn_cfg);
        vTaskDelay(pdMS_TO_TICKS(10));      /* let the pull-up settle */
        if (xTaskCreate(button_task, "button", 3072, NULL, 5, NULL) != pdPASS) {
            ESP_LOGE(TAG, "Button task failed to start; uploads stay locked");
        }
    }

    start_wifi();
    start_http_server();

    uint32_t idle_ms = 0;
    uint32_t led_ms = 0;
    bool led_on = false;
    while (1) {
        led_ms += POLL_MS;
        if (s_cfg.led_gpio >= 0 && led_ms >= 500) {
            led_ms = 0;
            led_on = !led_on;
            gpio_set_level(s_cfg.led_gpio, led_on ? 1 : 0);
        }

        if (s_ota_in_progress || button_unlocked()) {
            idle_ms = 0;
        } else if (idle_timeout_ms > 0) {
            idle_ms += POLL_MS;
            if (idle_ms >= idle_timeout_ms) {
                boot_ota0_if_valid("Recovery idle timeout");
                idle_ms = 0;
            }
        }

        vTaskDelay(pdMS_TO_TICKS(POLL_MS));
    }
}

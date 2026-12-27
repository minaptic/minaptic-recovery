#pragma once

#include <stdbool.h>
#include "cJSON.h"
#include "esp_err.h"
#include "esp_http_server.h"

typedef enum {
    MINAPTIC_PAIRING_REQUESTED, /* A client wants to pair: blink the LED until one of the others */
    MINAPTIC_PAIRING_APPROVED,
    MINAPTIC_PAIRING_EXPIRED,   /* Nobody pressed the button in time */
} minaptic_pairing_event_t;

/* For showing the state on the LED. Must not block or call the functions below. */
typedef void (*minaptic_pairing_cb_t)(minaptic_pairing_event_t event);

/* Call after nvs_flash_init(). cb may be NULL. If only reading the saved key failed, this returns
 * the error but pairing still works, and pairing again replaces the key. */
esp_err_t minaptic_pairing_init(minaptic_pairing_cb_t cb);

/* Call first when the button is pressed. Returns true if the press approved a waiting client,
 * and then the press should do nothing else. */
bool minaptic_pairing_approve(void);

/* Call first in every handler that changes something. If it returns false, it has already
 * sent the error, so return ESP_OK without sending anything else. */
bool minaptic_pairing_authorize(httpd_req_t *req);

/* Adds POST and GET /api/pair. They use two URI handler slots. */
esp_err_t minaptic_pairing_register(httpd_handle_t server);

/* Adds the "pairing" object to the GET /api/status reply */
void minaptic_pairing_add_status(cJSON *status);

/* Call on factory reset, unless it erases all of NVS and restarts. Every client has to pair again. */
esp_err_t minaptic_pairing_forget(void);

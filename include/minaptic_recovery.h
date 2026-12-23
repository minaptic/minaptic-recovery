#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    const char *product_name;   /* e.g. "PilotLight", "EarShot", "EyeShot" */
    const char *wifi_nvs_ns;    /* Optional NVS namespace storing "ssid"/"pass" for LAN STA OTA */
    int led_gpio;               /* Optional 1 Hz heartbeat LED GPIO, or -1 for none */
    int button_gpio;            /* Optional active-low button GPIO (hold 3s -> boot ota_0), or -1 */
    uint32_t idle_timeout_sec;  /* Auto-boot valid ota_0 after idle timeout (default 300; 0 disables) */
    bool xiao_rf_switch;        /* Enable XIAO ESP32-C6 external RF switch (GPIO3/GPIO14) */
} minaptic_recovery_cfg_t;

/* Runs the hardened Minaptic factory recovery loader (does not return). */
void minaptic_recovery_run(const minaptic_recovery_cfg_t *cfg);

#ifdef __cplusplus
}
#endif

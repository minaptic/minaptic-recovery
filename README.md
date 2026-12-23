# minaptic-recovery

Shared ESP-IDF factory recovery and HTTP OTA component for Minaptic ESP32 devices (PilotLight, EarShot, EyeShot).

## Behavior

- Connects to saved home Wi-Fi STA credentials from NVS (`wifi_nvs_ns` / `ssid`, `pass`) for direct LAN OTA when available, and falls back to an open `<Product>-Recovery-XXXX` SoftAP (`http://192.168.4.1/`) if STA fails or no credentials exist.
- Exposes `GET /`, `GET /status`, `POST /ota` (writes `ota_0` and reboots), and `POST /boot`.
- Aborts stalled uploads after 3 consecutive socket timeouts (~15 s) with `lru_purge_enable` enabled so dropped clients never hang the HTTP server.
- Supports an optional 1 Hz heartbeat LED, 3 s button hold to exit back to `ota_0`, and an automatic idle timeout fallback to `ota_0`.

## Usage

Add `minaptic-recovery` to `EXTRA_COMPONENT_DIRS` in your `recovery/CMakeLists.txt` (or reference it via `idf_component.yml`), require `minaptic-recovery` in `recovery/main/CMakeLists.txt`, and call `minaptic_recovery_run(&cfg)` from `app_main()`.

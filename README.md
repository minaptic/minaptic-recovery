# minaptic-recovery

Shared ESP-IDF factory recovery and HTTP OTA component for Minaptic ESP32 devices (PilotLight, EarShot, EyeShot).

## Behavior

- Connects to saved home Wi-Fi STA credentials from NVS (`wifi_nvs_ns` / `ssid`, `pass`) for direct LAN OTA when available, and falls back to an open `<Product>-Recovery-XXXX` SoftAP (`http://192.168.4.1/`) if STA fails or no credentials exist.
- Exposes `GET /`, `GET /status`, `POST /ota` (writes `ota_0` and reboots), and `POST /boot`.
- Refuses uploads until someone presses the device's button, then allows them for 10 minutes. Images aren't signed, so this press is what stops anyone else on the network from replacing the firmware. Boards with no button must set `ota_without_button`, which gives that protection up.
- Refuses `POST` requests that come from other web sites. Open the page by IP address, not by a host name.
- Aborts stalled uploads after 3 consecutive socket timeouts (~15 s) with `lru_purge_enable` enabled and any upload after 5 minutes, so a dropped or slow client never hangs the HTTP server.
- Supports an optional 1 Hz heartbeat LED, 3 s button hold to exit back to `ota_0`, and an automatic idle timeout fallback to `ota_0` (paused while uploads are unlocked).

## Usage

Add `minaptic-recovery` to `EXTRA_COMPONENT_DIRS` in your `recovery/CMakeLists.txt` (or reference it via `idf_component.yml`), require `minaptic-recovery` in `recovery/main/CMakeLists.txt`, and call `minaptic_recovery_run(&cfg)` from `app_main()`.

## Pairing

[`pairing/`](pairing/README.md) is a separate component for the main firmware. It makes changes over Wi-Fi need a key, which a client gets once someone presses the button on the device.

## License

MIT. See [LICENSE](LICENSE).

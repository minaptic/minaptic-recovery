# pairing

Shared ESP-IDF component that decides who may change a Minaptic device over Wi-Fi. The app and Home Assistant use the same protocol for every device.

## Protocol

1. The client makes up an id of 16 lowercase hex digits, sends `POST /api/pair?id=…` and gets `{"id":"…"}`. The device blinks its LED. If the reply gets lost, sending the same id again is safe. Without an id, the device picks one.
2. Someone presses the button on the device within 60 seconds.
3. The client polls `GET /api/pair?id=…`. It gets `{"state":"waiting"}` until the press, then `{"key":"…"}`.
4. The client sends `Authorization: Bearer <key>` with every other `POST`.

| Reply | Meaning |
| :--- | :--- |
| `401` on any `POST` | The key is missing or wrong. Pair again. |
| `409` on `POST /api/pair` | Another client is pairing. Try again in a minute. |
| `404` on `GET /api/pair` | The request expired. Start again. |
| `403` | Web pages can't control the device. |

`GET` requests need no key. `GET /api/status` includes `"pairing":{"required":true}`. Firmware without this component leaves it out, and clients then send no key.

All clients share one key per device. A factory reset replaces it.

## Adding it to a device

1. In the project's `CMakeLists.txt`, before `project.cmake` is included, add the `pairing` folder to `EXTRA_COMPONENT_DIRS`. Then add `pairing` to `REQUIRES` in `main/CMakeLists.txt`.
2. Call `minaptic_pairing_init()` after `nvs_flash_init()`, and `minaptic_pairing_register()` after `httpd_start()`.
3. Start every handler that changes something with `if (!minaptic_pairing_authorize(req)) return ESP_OK;`.
4. On a button press, call `minaptic_pairing_approve()` first. If it returns true, the press approved a client and should do nothing else. If the press has something urgent to do, such as silencing an alarm, do that and don't call it.
5. Use the callback to blink the LED while a client waits.
6. Call `minaptic_pairing_add_status()` when building the status reply.
7. On factory reset, erase all of NVS and restart, or call `minaptic_pairing_forget()`.

## What it doesn't cover

- The key is sent unencrypted. Someone who can capture traffic on your network can copy it.
- The device can't tell who is asking. Press the button only if you started pairing yourself.
- The recovery loader and Bluetooth setup have their own button checks.

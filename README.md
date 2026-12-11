# ESP32 Captive Portal

An offline captive portal demo for the ESP32. The board hosts its own Wi-Fi network, a login page, and a public activity dashboard.

## Build

Run `pio run` from the project directory with PlatformIO installed. The target board is `esp32dev`.

## Local pages

- [Portal](http://192.168.4.1/) — uses the demo account `admin` / `admin`. Signing in dismisses the login prompt for the current connection.
- [Dashboard](http://192.168.4.1/dashboard) — shows the latest 48 events and up to 64 devices. Both histories survive restarts and replace their oldest entries when full.

Use the demo account. The public activity history records the username and result of each login attempt.

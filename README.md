**English** | [Русский](README.ru.md)

# PocketWatch

Firmware and a web control panel for the Waveshare ESP32-S3-Touch-AMOLED-1.75C smartwatch board.

The project includes a round 466 × 466 AMOLED display, touch controls, apps and games, diagnostics, Bluetooth connectivity with Android, Wi-Fi, weather forecasts, and a DeepSeek chat with voice input.

## Quick start

### Web control panel

1. On Windows, run [Watch-Windows.bat](Watch-Windows.bat) or open [docs/index.html](docs/index.html) in a recent version of Chrome or Edge.
2. Connect the watch via USB or Bluetooth and wait for its settings to load.
3. To update firmware, open the Flash / Update tab ( «Прошить / обновить» ) and connect the watch using USB. Do not disconnect the cable until the process finishes.

For firmware updates, the browser downloads esptool-js over the Internet. Flashing overwrites the existing device firmware. Watch settings are retained during a normal update.

### Building the firmware

Install ESP-IDF 5.5 with the components listed in [firmware/main/idf_component.yml](firmware/main/idf_component.yml), then open an ESP-IDF terminal.

On Linux or macOS, run from the project root:

    ./tools/release.sh

On Windows, run in ESP-IDF PowerShell:

    .\tools\build.ps1

The scripts build the ESP32-S3 application and update the firmware package for the web panel. The first build requires access to the ESP-IDF component registry. You do not need to connect the watch to build the firmware.

## Features

- Watch face, application menu, themes, clock, stopwatch and games.
- Touch AMOLED display, accelerometer, gyroscope and power management.
- Bluetooth LE connection with Android and the diagnostics panel.
- Wi-Fi, Open-Meteo weather and time zone settings.
- DeepSeek chat, Reasoner mode, and voice input through Deepgram or Groq.
- USB and Bluetooth console with telemetry and battery logging.
- Browser-based firmware updates over USB.

Configure Wi-Fi and API credentials through the panel or watch. Never commit real keys or passwords or paste them in public Issues.

## Project structure

| Path | Purpose |
| --- | --- |
| [firmware/](firmware/) | ESP-IDF project, components, board configuration and flash partition table. |
| [firmware/main/](firmware/main/) | Watch startup, display, Bluetooth, power, weather, Wi-Fi and AI. |
| [ui/](ui/) | LVGL interface, watch face, apps, games and fonts. |
| [docs/](docs/) | Web panel, diagnostics console and firmware package. |
| [tools/](tools/) | Binary image build and packaging scripts. |
| [tests/](tests/) | Standalone checks for device and panel code. |
| [docs/architecture.md](docs/architecture.md) | Brief project architecture guide. |
| [CONTRIBUTING.md](CONTRIBUTING.md) | Contribution and build guidelines. |

## Web panel and firmware

To run the panel locally, copy the entire [docs/](docs/) directory. [index.html](docs/index.html) uses [watch-link.js](docs/watch-link.js), and [docs/firmware/firmware.js](docs/firmware/firmware.js) contains the firmware images. [tools/pack_web.py](tools/pack_web.py) creates the package from build outputs; do not edit it by hand.

Connecting the watch requires a browser that supports Web Serial or Web Bluetooth. In the diagnostics console, send the `config` command to request settings and verify the connection.

## Battery diagnostics

The diagnostics tab can export a minute-by-minute charge and power consumption log. The CSV contains voltage, battery charge and the fraction of time the screen was on. To compare battery life, begin logging with a fully charged watch and export the log after use.

## License

MIT — see [LICENSE](LICENSE).

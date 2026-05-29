# Castle Weather RLCD Logger

PlatformIO firmware for a **Waveshare ESP32-S3-RLCD-4.2 / ESP32-S3-RLCD-4.2-EN** black-and-white reflective LCD weather station/logger.

The firmware connects to the open Wi-Fi network `NETGEAR-5G-2` first, then falls back to the configured secured network if needed. It fetches Open-Meteo forecast data for the Castle Drive site in Boise, displays a dashboard styled after a monochrome weather station, writes forecast snapshots plus ML-ready training rows to the TF/microSD card, and polls the Heroku Garden Controller API for real watering activity.

## What it logs

The firmware stores versioned forecasts instead of overwriting them. That allows later model training against local observations and forecast-drift features.

It writes:

```text
/weather/config.json
/weather/raw/YYYY-MM-DD/forecast_HHMMSS.json
/weather/logs/forecast_snapshots.jsonl
/weather/ml/hourly_forecast_rows.csv
/weather/ml/forecast_deltas.csv
/weather/obs/local_obs.jsonl
/weather/state/last_meta.json
/weather/watering/logs/state_polls.jsonl
/weather/watering/logs/runs.jsonl
/weather/watering/logs/runs.csv
/weather/watering/logs/schedule_snapshots.jsonl
```


## Local access point and device-hosted web dashboard

The firmware now hosts its own Wi-Fi access point while also connecting to the configured upstream Wi-Fi network. Default AP credentials:

```text
SSID: CastleWeather
Password: castleweather
```

Connect to that network and open:

```text
http://192.168.4.1/dashboard
```

The device also serves the same dashboard on its station IP after it joins your Wi-Fi network. The serial log prints both the AP IP and the station IP.

The hosted dashboard is intentionally browser-stateless: it does **not** use browser `localStorage` or IndexedDB for history. It reads history from the ESP32/SD card endpoints:

```text
/api/latest
/api/history/hourly.csv
/api/history/snapshots
/api/history/watering/runs
/api/history/watering/polls
/api/settings
```

The settings page is at:

```text
/settings
```

It lets you edit Wi-Fi, fallback Wi-Fi, AP SSID/password, weather location, poll intervals, Garden Controller URLs/auth, and water-model parameters. Settings are written to `/weather/config.json` on the SD card. If you change AP or Wi-Fi credentials, reconnect to the new network after saving.

## Displayed dashboard

The screen is rendered as a 400×300 landscape dashboard on the 300×400 native panel. It uses a white background with black line/text graphics.

- Large current weather icon and temperature
- Feels-like temperature and condition text
- Five-day forecast strip with small weather icons, high/low, and rain probability
- Sunrise/sunset, wind, humidity, UV index, pressure, onboard SHTC3 temperature, and onboard RH
- Main 48-hour graph: temperature line plus rain-probability bars
- Water strip with ET0, rain, deficit, and gross irrigation
- Bottom status bar with time, Wi-Fi, SD, and fetch counts

When watering is active, the display automatically switches to a watering activity screen. When the controller reports that watering is off, the display switches back to weather. The watering screen is driven by the controller state API, not by schedule inference, so manual runs are captured.

## Hardware assumptions

Target board: Waveshare ESP32-S3-RLCD-4.2 / ESP32-S3-RLCD-4.2-EN.

| Function | GPIO |
|---|---:|
| LCD DC/RS | 5 |
| LCD CLK | 11 |
| LCD MOSI | 12 |
| LCD CS | 40 |
| LCD RESET | 41 |
| I2C SDA | 13 |
| I2C SCL | 14 |
| SDMMC CMD | 21 |
| SDMMC CLK | 38 |
| SDMMC D0 | 39 |
| KEY button | 18 |
| Battery ADC | 4 |

## Build

Install PlatformIO, then run:

```bash
pio run
```

Upload:

```bash
pio run -e esp32-s3-rlcd-4p2 -t upload
```

Serial monitor:

```bash
pio device monitor -e esp32-s3-rlcd-4p2 -b 115200
```

## PlatformIO environment

The project uses `pioarduino/platform-espressif32` so Arduino-ESP32 3.x APIs are available. The sketch uses `SD_MMC.setPins()` for the board's custom SDMMC pin mapping.

Main environment:

```ini
[env:esp32-s3-rlcd-4p2]
platform = https://github.com/pioarduino/platform-espressif32/releases/download/stable/platform-espressif32.zip
board = esp32-s3-devkitc-1
framework = arduino
```


## Dashboard layout

The active dashboard is intentionally sparse for the 400x300 reflective LCD:

- No location/title header at the top.
- Clock and date sit in the upper-right corner.
- Current condition icon and temperature sit in the upper-left.
- Five-day forecast uses a compact strip under the clock.
- Metrics use a two-column grid with smaller icons and open whitespace.
- The 48-hour temperature/rain chart is isolated on the right so graph axes and labels do not collide with the metrics.
- ET0/rain/deficit/irrigation values are in the bottom strip.

## Orientation

The default build flag is:

```ini
-DCASTLE_ROTATION=1
```

If the dashboard is upside down, change only that flag to `-DCASTLE_ROTATION=0`, rebuild, and upload.

## Libraries

Configured in `platformio.ini`:

- ArduinoJson
- Adafruit SHTC3 Library
- Adafruit BusIO
- FT-tele ST7305 Mono TFT library from GitHub

## SD card setup

Format the card FAT32. Either:

1. Copy `sdcard/weather/config.json` to `/weather/config.json` on the SD card, or
2. Let the firmware create `/weather/config.json` on first boot.

The default config is:

```json
{
  "wifi_ssid": "NETGEAR-5G-2",
  "wifi_password": "",
  "fallback_wifi_ssid": "riverhouse",
  "fallback_wifi_password": "set-on-your-card",
  "ap_enabled": true,
  "ap_ssid": "CastleWeather",
  "ap_password": "castleweather",
  "web_enabled": true,
  "web_hostname": "castle-weather",
  "address": "5707 W Castle Dr, Boise, ID 83703",
  "latitude": 43.665,
  "longitude": -116.258,
  "timezone": "America/Boise",
  "tz_rule": "MST7MDT,M3.2.0,M11.1.0",
  "poll_minutes": 30,
  "display_minutes": 5,
  "garden_api_enabled": true,
  "garden_api_base": "https://garden-controller-896690a38ea4.herokuapp.com",
  "garden_state_path": "/gui/state",
  "garden_auth_header": "<full Authorization header value>",
  "garden_referer_path": "/gui",
  "garden_api_token": "",
  "garden_device_id": "garden-relay-6",
  "garden_poll_seconds": 60,
  "garden_schedule_refresh_minutes": 30,
  "crop_kc": 1.0,
  "open_water_factor": 1.05,
  "irrigation_efficiency": 0.8,
  "display_area_sqft": 100.0
}
```

## Garden controller API integration

The firmware polls the Heroku Garden Controller every 60 seconds by default using the GUI JSON endpoint, because this app's `/api/state` route is protected by `x-api-token` while the working browser request uses Basic auth:

```text
GET https://garden-controller-896690a38ea4.herokuapp.com/gui/state
Authorization: Basic ...
Referer: https://garden-controller-896690a38ea4.herokuapp.com/gui
```

The Authorization header value is configurable through `/weather/config.json`:

```json
"garden_state_path": "/gui/state",
"garden_auth_header": "Basic <base64-value>",
"garden_referer_path": "/gui"
```

The firmware does not print the Authorization value to serial logs. It only prints whether auth mode is `basic`, `x-api-token`, or `none`.

The GUI state response is used as the source of truth for watering activity. The firmware treats all of these runtime fields as possible active-water signals: top-level `reportedRelays`, `masterValveState`, `spigotRun`, `currentRun`, `zoneRuns`, plus `deviceTelemetry.relays`, `deviceTelemetry.currentRun`, `deviceTelemetry.zoneRuns`, `deviceTelemetry.spigotRun`, and `deviceTelemetry.masterValveOn`. It also watches `currentRun.activeZoneCount` and `zoneRuns[].relayOn`. It does not infer watering from the schedule because the controller can run manually.

This build prints an explicit serial trace for every garden poll. A healthy boot now shows lines like:

```text
[STATUS] fetching garden controller
[WATER] poll requested; enabled=true, base=https://garden-controller-896690a38ea4.herokuapp.com, interval=60s
[WATER] GET https://garden-controller-896690a38ea4.herokuapp.com/gui/state auth=basic
[WATER] HTTP 200 from /gui/state
[WATER] JSON parsed from /gui/state; reportedRelays=6, schedules=25, telemetry=yes
[WATER] signals: root reportedRelays=6, telemetry relays=6, root zoneRuns=0, telemetry zoneRuns=5, currentRun.active=false, activeZoneCount=0, masterValveOn=false
[WATER] state: watering off; active=no; activeCount=0; schedules=25
[WATER] poll written to /weather/watering/logs/state_polls.jsonl
[STATUS] garden controller OK
```

If the GUI endpoint returns `HTTP 401`, update `garden_auth_header` in `/weather/config.json`. If no `[WATER]` lines appear at all, the installed firmware is not this build.

If you later switch back to a token-protected API endpoint, set:

```json
"garden_state_path": "/api/state",
"garden_auth_header": "",
"garden_api_token": "your-token-here"
```

Watering logs are written under:

```text
/weather/watering/logs/state_polls.jsonl
/weather/watering/logs/runs.jsonl
/weather/watering/logs/runs.csv
/weather/watering/logs/schedule_snapshots.jsonl
```

`runs.csv` records `start` and `stop` events with key, label, source, observed start time, observed duration, remaining seconds when available, and the schedule context for that channel.


### Watering activity detection fix

The off-state JSON currently returns `currentRun.active=false`, `currentRun.activeZoneCount=0`, all `reportedRelays[].state=off`, all `deviceTelemetry.relays[].state=off`, `zoneRuns[].active=false`, `zoneRuns[].relayOn=false`, `masterValveOn=false`, and `spigotRun.active=false`. The display now checks the inverse of those same runtime fields on every 60-second poll. A run is considered active if any zone relay is `on`, any zone run has `active=true` or `relayOn=true`, `currentRun.active=true`, `currentRun.activeZoneCount>0`, `spigotRun.active=true`, `masterValveState.state=on`, or `masterValveOn=true`.

Schedules are still displayed and logged, but schedules never cause the display to switch into watering mode by themselves.

## Model-training intent

`hourly_forecast_rows.csv` is the main training table. Join it later against measured values from a rain gauge, exposed local air sensor, soil sensor, or evaporation pan by target time and lead time.

`forecast_deltas.csv` captures how the forecast changed from the previous issue to the current issue for overlapping target hours. These deltas are useful predictors for address-specific correction models.

## Notes

- Open Wi-Fi with a captive portal will not work unless the portal is already cleared.
- ET0 is reference evapotranspiration, not literal pond/pan evaporation. The firmware estimates open-water loss as `ET0 * open_water_factor`.
- Battery voltage is approximate and should be calibrated with a meter.
- The project is structured as a normal PlatformIO repository. CI is included in `.github/workflows/platformio.yml`.

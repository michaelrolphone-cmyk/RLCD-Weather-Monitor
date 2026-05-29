# SD Card Layout

Format the TF/microSD card as FAT32. The firmware writes weather data under `/weather`.

Seed file included in this repository:

```text
sdcard/weather/config.json
```

Copy the `weather` folder from `sdcard/` to the root of the SD card, or let the firmware create the default config on first boot.

Runtime layout:

```text
/weather/config.json
/weather/raw/YYYY-MM-DD/forecast_HHMMSS.json
/weather/logs/forecast_snapshots.jsonl
/weather/ml/hourly_forecast_rows.csv
/weather/ml/forecast_deltas.csv
/weather/obs/local_obs.jsonl
/weather/state/last_meta.json
```

## Files

### `/weather/config.json`

Editable field configuration. The firmware reads this file on boot.

### `/weather/raw/YYYY-MM-DD/forecast_HHMMSS.json`

Full raw Open-Meteo forecast response for each poll. These are the source-of-truth snapshots.

### `/weather/logs/forecast_snapshots.jsonl`

One compact JSON object per successful forecast poll.

### `/weather/ml/hourly_forecast_rows.csv`

ML-ready table: one row per issue time and forecast target hour.

### `/weather/ml/forecast_deltas.csv`

Forecast drift table comparing overlapping target hours between consecutive forecast issues.

### `/weather/obs/local_obs.jsonl`

Local onboard observation rows from the SHTC3 sensor plus approximate battery voltage.

### `/weather/watering/logs/state_polls.jsonl`

One compact JSON object per Garden Controller `/api/state` poll. This is the raw activity audit stream used to prove whether the API said watering was active or off at each 60-second check.

### `/weather/watering/logs/runs.jsonl`

Start/stop transition events for observed watering runs. These are based on reported controller state, not on the schedule.

### `/weather/watering/logs/runs.csv`

Spreadsheet-friendly start/stop events with key, zone/spigot label, source field, observed start time, observed duration, remaining seconds when available, and schedule context.

### `/weather/watering/logs/schedule_snapshots.jsonl`

A new schedule snapshot is written only when the schedule returned by the API changes.

## Device-hosted web dashboard

The browser dashboard served by the ESP32 does not write history to the browser. It reads the SD-backed files above through these local HTTP endpoints:

```text
/api/latest
/api/history/hourly.csv
/api/history/snapshots
/api/history/watering/runs
/api/history/watering/polls
/api/settings
```

Settings changed through `/settings` are written back to `/weather/config.json`.

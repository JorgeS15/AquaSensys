# AquaSensys — technical reference

Everything an installer or developer needs: every `config.json` key, the pump
protection rules, the Home Assistant entities and the update mechanism. For an
overview of the product, see the [README](../README.md); for what changed in
each firmware version, the [CHANGELOG](../CHANGELOG.md).

## Configuration (`config.json` on the SD card)

Every setting lives in `config.json` on the SD card, and every key is optional:
a missing or unreadable key falls back to the default listed here. Most can also
be changed from the web UI, under **Settings**.

### The unit itself

| Key | Values | Default | Meaning |
|---|---|---|---|
| `device_type` | `"M"`, `"C"` | `"C"` | `M` = Monitor, `C` = Controller. |
| `connection_size` | `"3/4"`, `"1"` | `"3/4"` | Water connection size, in inches. Selects the flow sensor K-factor. |
| `device_id` | `[a-z0-9-]`, ≤ 32 chars | by type | Names the MQTT topics, the Home Assistant entities and the mDNS host. **Must differ on every unit.** |
| `device_name` | text, ≤ 48 chars | by type | Display name in Home Assistant and on the dashboard. |

### Device identity

Every unit runs the same firmware binary, so the identity comes from
`config.json` rather than from the build. Left blank, `device_id` and
`device_name` default by device type:

| `device_type` | `device_id` | `device_name` | Model | Dashboard header |
|---|---|---|---|---|
| `C` | `aquasensys` | AquaSensys C3 | AquaSensys C3 | AquaSensys C3 |
| `M` | `aquasensys-m` | AquaSensys M | AquaSensys Monitor | AquaSensys M |

So one Controller and one Monitor need no configuration. **Two units of the
same type must each be given their own `device_id`**: with a shared id they
publish into the same Home Assistant entities, and a Monitor will remove the
motor switches belonging to the Controller it is impersonating. A `device_name`
you set replaces the dashboard header too.

The MQTT client id is `<device_id>-<last 3 MAC bytes>`, so two boards never
knock each other off the broker, even if misconfigured with the same id.
Changing `device_id` creates a new device in Home Assistant; changing either
key reboots the unit, since topics and the mDNS name are built at startup.

### Sensor calibration

Offsets are added to the converted reading and are stored in `config.json`.

| Key | Unit | Default | Meaning |
|---|---|---|---|
| `pressure_offset` | bar | `0` | Added to both pressure sensors. |
| `pressure_in_offset`, `pressure_out_offset` | bar | `0` | Per-sensor zero, written by **Calibrate pressure** on the Diagnostics page (run it with the system depressurised). |
| `temp_offset` | °C | `0` | Added to the water temperature. Set under **Settings → System Parameters**. |
| `current_offset_l1` … `_l3` | mA | `0` | Per-phase zero, written by **Calibrate current** on the Diagnostics page (run it with the pump stopped). |

`temp_offset` only takes effect from v3.4.10; before that the setting existed
but was never applied. Units that still carried the old unused default of 0.16
have it reset to 0 the first time they boot v3.4.10, so their readings don't
shift. Any other value is kept.

Current is measured as the RMS over two whole mains cycles, around the measured
mean, so it is accurate without calibration; the residual noise (~40 mA) sits
below the 0.1 A display floor. Offsets saved before v3.4.6 were measured the old
way and are discarded once (`current_cal_method` records which method produced
the saved offsets). A Controller then recalibrates at boot, with its motor
output held off. A Monitor never calibrates at boot, because it doesn't drive the pump and can't know it is
stopped.

### Pressure sensors and filter alarm

Sensor 1 (inlet) sits on the mains, before the filter, and is the one the
pump control uses. An optional sensor 2 (outlet) sits after the filter; with
both fitted, the difference between them is the pressure drop across the
filter, which rises as it clogs. Set under **Settings → Pressure Sensors**.

| Key | Default | Meaning |
|---|---|---|
| `dual_pressure_sensors` | `false` | `true` when sensor 2 is fitted after the filter. |
| `filter_alarm_enabled` | `true` | Flag the filter as clogged when the drop gets too high. Only used with two sensors. |
| `filter_dp_warning` | `0.5` | Drop across the filter, in bar, that counts as clogged. |
| `filter_min_flow_lpm` | `5` | The drop is only judged above this flow, in L/min. |
| `filter_alarm_delay_s` | `30` | The drop must stay above the limit this many seconds before the alarm fires, and below it as long before it clears. |

With no water moving the filter shows no drop, clogged or not, so the alarm is
judged on the flow rather than on the pump state — which also makes it work on
Monitor units. Below the minimum flow the drop isn't judged: a filter already
marked clogged stays clogged, otherwise it reads "no flow". The delay keeps a
short pressure spike, such as the pump starting, from raising the alarm. The
alarm is a warning only: it never stops the pump.

With two sensors MQTT publishes `pressure_out`, `filter_dp` and, when the alarm
is on, `filter_clogged` (a "problem" binary sensor in Home Assistant). These
entities appear or disappear the next time the unit connects to the broker.

### Flow rate

The sensors follow the datasheet form `F = K × Q + offset`, where `F` is the
pulse frequency in Hz and `Q` the flow in L/min — so `Q = (F − offset) / K`.

| `connection_size` | K | offset | Pulses per litre |
|---|---|---|---|
| `3/4` | 6.6 | 0 | 396 |
| `1` | 8.0 | −4 | ~476 |

The exact constant is printed on the sensor body and differs between YF-B
variants, so both numbers can be overridden per device without reflashing:

| Key | Default | Meaning |
|---|---|---|
| `flow_k_factor` | `0` | `K`. `0` means "use the default for `connection_size`". |
| `flow_k_offset` | `0` | The constant term, in Hz. Only read when `flow_k_factor > 0`. |

### Flow input noise

The flow input is counted by a GPIO interrupt, so anything that makes the line
oscillate is counted as water. A signal edge that crosses the ESP32's input
threshold slowly will do exactly that: bursts of ~730 kHz have been observed in
the field, against ~130 Hz for a real 20 L/min — the count then measures how
fast the ESP32 can service interrupts, not how much water is flowing.

Two settings bound the damage:

| Key | Default | Meaning |
|---|---|---|
| `flow_debounce_us` | `500` | Edges closer together than this are ignored. 500 µs allows up to ~133 L/min on a 3/4" connection. |
| `max_flow_lpm` | `150` | A sample above this is discarded and the previous reading kept. |

`flow_glitches` (edges rejected) and `flow_rejected` (whole samples discarded)
are published in the diagnostics, so a noisy install is visible rather than
silently wrong.

If those counters keep climbing, the cause is electrical, not firmware:

- The pin is configured as plain `INPUT`. **Never `INPUT_PULLDOWN`** — the YF-B
  output is push-pull and usually reaches the ESP32 through a 5 V → 3.3 V level
  converter that already pulls the line up through ~10 kΩ. The ESP32's internal
  ~45 kΩ pull-down divides that to ~2.7 V against a 2.475 V input threshold,
  leaving ~0.2 V of margin — close enough to oscillate.
- An RC low-pass at the pin (1 kΩ in series, 100 nF to GND) cuts off around
  1.6 kHz: it passes the sensor's full scale comfortably and kills the ringing.
  Unlike the software debounce, it also stops the interrupts from reaching the
  CPU at all.
- Use shielded cable for the sensor, routed away from pump and mains wiring.

## Device type

A **Controller** (`"C"`) is the full module: it reads the sensors and drives the
pump motor from the pressure thresholds, the main switch and the manual override.

A **Monitor** (`"M"`) only measures. All motor control logic is disabled:

- The motor output stays de-energised; `controlMotor()` makes no decision.
- No dry-run watchdog, no overcurrent or phase-imbalance trip, no runtime counter.
- `/command` returns HTTP 409, and the dashboard hides the motor controls.
- MQTT publishes sensors only — no motor, main-power or override switches. The
  error state is still reported, as a read-only binary sensor, and follows the
  live reading instead of latching.
- The status LED shows only healthy (green heartbeat) or error (red blink).

Changing `device_type` reboots the device, since it changes the MQTT entities
that are advertised.

## Pump protection (Controller)

In automatic mode the pump starts at `min_pressure` and stops at `max_pressure`
(defaults 2.5 and 3.5 bar). These faults stop it and latch the error:

| Fault | Trips when | Active in manual mode |
|---|---|---|
| Pressure out of range | below `fault_min_pressure` or above `fault_max_pressure` (defaults 1 and 5 bar) | no |
| Dry run | motor on with no flow for `dry_run_seconds` (default 10) | no |
| Overcurrent | total current above `max_current` (default 15 A) | **yes** |
| Phase imbalance | phases differ by more than `max_phase_imbalance` (default 3 A) | **yes** |

All four limits are in Settings → *Fault limits* (from 3.6.20) and apply at
once. The pressure limits must stay outside the start/stop band
(`fault_min_pressure` below `min_pressure`, `fault_max_pressure` above
`max_pressure`), or the pump would trip on every start; Settings refuses such
a pair. The firmware keeps each value in a usable range (`fault_min_pressure`
0–10 bar, `fault_max_pressure` above it and at most 16 bar, `dry_run_seconds`
3–600). On a Monitor the pressure limits drive its pressure alarm.

Manual mode overrides the pressure logic, not the motor's own protection:
low pressure and no flow are expected while an operator primes or refills an
empty system, but an electrical fault stops the motor whoever is commanding it.

A latched fault is cleared by turning the main switch back on, or by switching
the error off from Home Assistant. If the cause is still there, it trips again.

On boot the motor output is held off from reset, and no fault is judged and no
control decision is made until the sensors have produced a first real reading.

The firmware runs as separate FreeRTOS tasks, so none of them waits on another
(from 3.6.15):

| Task | Priority | Runs | Does |
|---|---|---|---|
| control | 4 (highest) | every 20 ms | protections and the motor output; nothing else drives the motor |
| leds | 3 | every 10 ms | the status LED |
| sensors | 2 | every second | flow and ADC readings, filter, leak, water total, dry run, runtime |
| loop | 1 | continuously | WiFi, time, logging, web UI and MQTT updates |

A WiFi outage, a slow SD card or a busy web page does not delay the
protections, and the LED's heartbeat blink no longer drops out while the
sensors are read.

A watchdog checks the tasks every second. If the control task stops for 10 s,
or the sensor task or the main loop for 30 s, the unit restarts, rather than
leaving the web UI and MQTT answering with frozen readings while the pump
control and protections are stopped. The reason for the last start
(`power_on`, `restart`, `control_stall`, `sensor_stall`, `loop_stall`,
`crash`, `brownout`, …) is published as **Last Reset Reason**, in
`/api/device` (`reset_reason`), and in `/logs/events.csv`.

### Pump short-cycling

A pump that starts many times an hour usually means a pressure tank that has
lost its air charge, or a leak, and it wears the motor and the relay. The
Controller counts the starts made by the automatic control (not in manual
mode) over the last hour. Above `short_cycle_max_starts` it raises the
**Short Cycling** alarm:

- by default as a warning: the dashboard shows it in *System status*, and it
  goes once the rate drops;
- with `short_cycle_stop_pump`, as a latched error that stops the pump until
  the error is cleared. Clearing it also forgets the starts counted so far.

| Key | Default | Meaning |
|---|---|---|
| `short_cycle_max_starts` | `20` | Automatic starts in an hour before the alarm, `1`–`120`. `0` turns it off. |
| `short_cycle_stop_pump` | `false` | The alarm also stops the pump. |

Home Assistant gets **Pump Starts (last hour)** and the **Short Cycling**
alarm; the dashboard shows the starts in the last hour next to the motor
runtime.

## Home Assistant (MQTT)

Each unit publishes its entities through MQTT discovery under its `device_id`,
with its readings on `homeassistant/<id>/state`. It connects with a last will on
`homeassistant/<id>/availability`: the broker publishes `offline` there once the
unit stops answering (within ~25 s), and every entity points at that topic, so Home
Assistant shows a dead unit as unavailable rather than frozen on its last state.

Flow is published as a volume flow rate in L/min with long-term statistics,
so it can be chosen as the **Water flow rate** of a water source in the Energy
dashboard. Pressure, temperature and the filter pressure drop also keep
long-term statistics. **Water Total** is the volume through the flow sensor in
litres (`device_class: water`, `state_class: total_increasing`), which the
Energy dashboard lists under **Water consumption**. With two pressure sensors, they appear as **Pressure In**
(before the filter) and **Pressure Out** (after it); with one, as **Pressure**.

Faults have one `problem` binary sensor per cause, so notifications and
automations can tell them apart: **Pressure Out of Range** on every unit, and
on a Controller **Dry Run**, **Overcurrent**, **Phase Imbalance** and
**Short Cycling**.
**System Error** stays as the summary of all of them. On a Controller the
causes latch with the error and clear with it; on a Monitor the pressure alarm
follows the reading. Each cause, and the error being cleared, is written to
`/logs/events.csv`, and the dashboard names the cause in *System status*.

Each unit also has a **Firmware** update entity (state on
`homeassistant/<id>/update/state`), which appears under **Settings → Updates**
when a newer release is out; **Install** there runs the update described under
[Updating a unit](#updating-a-unit). The **Check for Firmware Update** button
checks GitHub straight away.

## Water total

The unit adds up the water through the flow sensor from the flow rate it
measures every second, so the total matches the flow it shows. It is kept on
the SD card in `/runtime.json` (`water_total_l`, with the Controller's
`motor_runtime_s`), saved every minute while either changes and before a clean
restart (a reboot, an update). A power cut loses at most the last minute. The
file is written to `/runtime.tmp` and renamed, and the unit reads the `.tmp`
copy if a power cut came between the two.

`POST /api/water_total` with `litres=<value>` (form field or query string)
sets the total, for example to match the house water meter or to start again
from 0. Home Assistant treats a lower value as a new meter, so its statistics
stay correct.

The dashboard shows the total under the flow rate.

## Leak alarm

The unit watches the flow for water that doesn't stop. Two rules, each on its
own:

- **Continuous flow**: the water hasn't stopped for `leak_max_minutes`. Normal
  use stops now and then; a dripping tap, a running cistern or a burst pipe
  doesn't. A gap shorter than 30 s (a pulse missed at a very low flow) doesn't
  count as stopping.
- **Quiet hours** (optional): between `leak_quiet_start` and
  `leak_quiet_end`, local time, water has been flowing for
  `leak_quiet_minutes`. The window may cross midnight. It needs the time
  (see [Time and logs](#time-and-logs)); without it this rule waits.

The alarm clears once the water has been stopped for 30 s. Each alarm and its
end are written to `/logs/events.csv`.

| Key | Default | Meaning |
|---|---|---|
| `leak_alarm_enabled` | `true` | Leak alarm on or off. |
| `leak_max_minutes` | `60` | Minutes of flow without stopping. `0` turns this rule off. |
| `leak_quiet_enabled` | `false` | Use the quiet hours rule. |
| `leak_quiet_start`, `leak_quiet_end` | `"01:00"`, `"06:00"` | The quiet hours, `HH:MM`. |
| `leak_quiet_minutes` | `5` | Minutes of flow inside the quiet hours. |
| `leak_stop_pump` | `false` | Controller: a leak alarm also stops the pump, as a latched error, until it is cleared. |

Home Assistant gets a **Water Leak** binary sensor (`moisture`; on means a
leak) and **Continuous Flow Time**, the minutes the water has been running
without stopping. The dashboard shows the alarm on the flow card, and a
warning once the water has run for 10 minutes.

## Password

`admin_password` (empty by default) protects every action. When it is set,
any request that changes something needs HTTP Basic authentication as user
`admin`: every method but `GET`, `HEAD` and `OPTIONS`, so the settings, the
pump commands, restart, factory reset, calibration, updates (automatic and
manual), uploads and `POST /api/water_total`. The browser asks for it the
first time and remembers it until it is closed. Readings, the pages and the
live updates stay open, and so does Home Assistant, which uses MQTT and the
broker's own login.

From the command line: `curl -u admin:<password> -X POST http://<unit>/reboot`.

It is set, changed or removed in Settings → Password (the change itself needs
the current password). `GET /api/config` only says whether one is set
(`admin_password_set`). If it is forgotten, take out the SD card and delete
the `admin_password` line from `config.json`.

`config.json` is never served as a file (it holds the WiFi and MQTT
passwords): `GET /config.json` answers 403, with or without a password.

## Backup and export

Settings → *Logs and backup*:

- **Readings (CSV)**: choose the days and download one CSV of them (the day
  files joined under one header). Also links to `/logs/events.csv`,
  `/logs/unsynced.csv` and the old `/log.csv` when they exist
  (`GET /api/logs` lists them, and the years that have day files).
- **Download backup**: `GET /api/config/backup` returns `config.json`. It
  includes the WiFi, MQTT and admin passwords only when an admin password is
  set (and then needs it); otherwise they are left out.
- **Restore from a backup**: sends the file as `POST /api/config`. By default
  the unit keeps its own name, ID and sensor calibration, so a backup from
  another unit doesn't give two units the same ID. A backup without the WiFi
  password keeps this unit's WiFi network. If the WiFi or the device type
  changes, the unit restarts.

## Time and logs

The unit sets its clock over NTP once it has WiFi, and keeps it in step every
hour. Without internet (or before the first answer) the time is unknown and
log lines carry only the uptime.

| Key | Default | Meaning |
|---|---|---|
| `timezone` | `"WET0WEST,M3.5.0/1,M10.5.0"` | Time zone, as a POSIX TZ string. The default is Portugal (Lisbon, Madeira), with summer time. Settings offers a list; *Other* takes any POSIX string. |
| `ntp_server` | `"pool.ntp.org"` | Time server: a name or an IP address, for example the router's. Empty uses `pool.ntp.org`. |

Both apply as soon as they are saved, without a restart. `/api/device` reports
the unit's time (`time`, empty until the first sync) and `time_synced`.

Readings are written every `log_interval_minutes` (default 5; `0` turns
logging off) to `/logs/YYYY/YYYY-MM-DD.csv`, one file a day by local date (a
month in one file from 3.6.12 to 3.6.17), or to `/logs/unsynced.csv` while
the time is unknown. A day is about 25 KB at the default interval. Columns:

```
time,epoch,uptime_s,pressure_in,pressure_out,flow_lpm,water_temp,current_l1,current_l2,current_l3,motor,water_total_l
```

`time` is local (`2026-11-25 14:03:12`, empty when unknown), `epoch` is UTC
seconds (`0` when unknown), `motor` is `1`/`0`, and an empty `water_temp`
means no reading. Events (each start, and from 3.6.13 the alarms) go to
`/logs/events.csv` as `time,epoch,uptime_s,event,detail`.

Firmware before 3.6.12 wrote `/log.csv` (uptime only); it is left as it was.

The dashboard's **History** card draws these files: pressure (both sensors),
flow, water temperature and, on a Controller, the three phase currents, over
the last 24 hours or 7 days, with the value at any point on hover. It needs
nothing but the unit (no Home Assistant, no internet), and only shows
readings logged once the time was known.

## Updating a unit

There are two halves: the **firmware**, in the ESP32's flash, and the **web UI**,
served from the SD card. A release carries both (`aquasensys-firmware-*.bin` and
`sd-assets.zip`).

### Automatic updates (v3.6.0 and later)

The unit asks GitHub for the latest release two minutes after it connects to
WiFi, and then every `update_check_hours`:

| Key | Default | Meaning |
|---|---|---|
| `update_check_hours` | `12` | Hours between checks, `1`–`720`. `0` checks only when asked. |

When a newer release is out, the dashboard shows **"Firmware vX is available"**,
and Home Assistant lists the unit under **Settings → Updates**. Nothing is
installed until someone presses **Install** in either place. The unit then:

1. downloads `sd-assets.zip` to the SD card, checking its size and SHA-256;
2. downloads the firmware into the spare OTA slot, checked against the
   release's SHA-256 — the running firmware is untouched until the restart;
3. replaces the web UI from the archive (staged and CRC-checked, as below);
4. restarts — a Controller's pump stops for the restart and then resumes on
   its own. The dashboard reloads itself on the new version.

A failure in step 1 or 2 is reported on the dashboard and leaves the unit
exactly as it was. Should step 3 fail, the new firmware starts with the
previous web UI and then fetches its own, as described next.

**Rollback (v3.6.6 and later).** A new firmware starts on trial, and is kept
once it has been connected to WiFi for 30 seconds. If it restarts before that
(a crash, the loop watchdog, a power cut) or has no WiFi for 10 minutes, the
bootloader goes back to the previous firmware, and the update notice says so.
This applies to updates through the firmware update page as well. While a
firmware is on trial, another update is refused. A unit updated while the
WiFi network is down therefore returns to its previous version; install the
update again once the network is back.

The log interval and the update check interval can be set under **Settings →
System Parameters** (v3.6.7), or in `config.json`.

Versions 3.6.0 to 3.6.3 cannot complete the check ("Unreadable answer from
GitHub: IncompleteInput"). A unit on one of them needs the firmware of v3.6.4
or later uploaded once by hand, through its firmware update page; from then
on the check works, and the web UI follows by itself.

### Web UI and firmware stay in step (v3.6.2 and later)

Each release's `sd-assets.zip` carries `ui_version.txt`, the firmware version
its pages belong to. At boot the unit reads it from the SD card; if it names
another version, or is missing, the unit fetches `sd-assets.zip` from its own
release (`v<version>-build<n>`, which CI builds into the firmware) 30 seconds
after WiFi comes up, and installs it like an upload. A failed attempt is
retried every hour. So the pages always match the firmware: after an update
whose web UI step failed, after a USB flash, or with a card taken from another
unit. `/api/update` shows both (`current`, `build`, `ui_version`).

This also means an `sd-assets.zip` from a *different* release, uploaded by
hand, is replaced by the matching one at the next boot. A firmware built
locally (no build number) never fetches anything.

**Check for updates** under the firmware version on the dashboard, or the
**Check for Firmware Update** button in Home Assistant, checks straight away.
The checks use GitHub's public API without a key, which allows 60 requests an
hour per internet connection — far more than any number of units will make.

`GET /api/update` returns the update state; `POST /api/update/check` and
`POST /api/update/install` do what they say.

**Update log (v3.6.10 and later).** Each step of a check, a download or an
install is written, with the uptime and the free memory, to `/update.log` on
the SD card, served at `http://<unit>/update.log`. At every start it records
the version and the reset reason and, if the unit restarted in the middle of
an update, the phase it was in. Over 16 KB it moves to `/update.old.log`.

### Flash layout and the one-time USB flash

From v3.6.0 the firmware is built for the `min_spiffs` partition scheme: two
1.875 MB app slots, where `default` had 1.25 MB. HTTPS (and the root
certificates it needs) took the firmware to 1.40 MB, past the old slots. The
128 KB SPIFFS partition that remains is unused: everything lives on the SD card.

A partition table can only be written over USB, so **a unit on v3.5.0 or older
must be flashed once over USB** with `aquasensys-full-*.bin`. The release notes
explain how, from a browser or with esptool. `config.json`, the web UI and the
logs are on the SD card and survive it. Uploading v3.6.0 or later through the
old update page is refused ("Not enough space") and the unit keeps running the
version it had.

### Manual updates

Still available, for a unit without internet access:

1. **Firmware** — flash `aquasensys-firmware-*.bin` from the release through the
   device's firmware update page (OTA).
2. **Web UI** — upload `sd-assets.zip` from the same release through the
   device's `/upload` page. Your `config.json` is never overwritten.

Uploads are staged: each file is written to `<name>.part` and only replaces the
live one once it has arrived intact, and a ZIP is replaced as a whole only after
every file in it has passed its CRC check. A failed or interrupted upload
reports an error and leaves the existing web UI exactly as it was.

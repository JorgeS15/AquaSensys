# AquaSensys v4 firmware

For the Monitor Board v4.8.7 (ESP32-WROOM-32E) and the Control Boards C3 (three
phases, from v4.8.7) and C1 (single phase, from v4.9.5), both with an STM32G031K8T6.
One ESP32 image and one STM32 image serve every unit. The v3 firmware stays in `code/`.

> **Nothing here has run on hardware.** The control code passes its tests against
> simulated motors, and both firmwares compile. Follow the bench checklist below
> before connecting a pump. The C3 carries 400 V, the C1 230 V, heatsink included.

| Folder | What it is |
|---|---|
| `esp32-m/` | Monitor Board, ESP-IDF 6.1: sensors, web, MQTT, microSD, updates |
| `esp32-m/components/pump_logic/` | When the pump runs, and the ESP32 side of the link |
| `esp32-m/sd/` | Web UI, goes on the microSD card |
| `stm32-c/` | Control Boards C1 and C3: soft start, relays, motor protection |
| `shared/` | The serial protocol, compiled into both |
| `tests/` | Runs the real control code on a PC with a simulated motor |

## Building

```sh
cd firmware/stm32-c && cmake --preset release && cmake --build --preset release
cd ../esp32-m && idf.py build                  # the STM32 image goes inside this one
cd ../tests && cmake -S . -B build && cmake --build build && ctest --test-dir build -j4
```

`stm32-c` opens in STM32CubeIDE, or VS Code with the STM32Cube extension, as a CMake
project. It uses ST's low-layer drivers, fetched from ST's repositories. There is no
CubeMX `.ioc` file: the pins and timers are set in `Core/Src/board.c`.

GitHub Actions builds all of it (`build-v4.yml`). The artifact
`aquasensys-v4-test-build` has the firmware for an update (`aquasensys-m.bin`), the
full image for a first flash over serial at 0x0 (`aquasensys-m-full.bin`) and the web UI.

## C1 or C3

The STM32 finds out at power-on which board it is on, and tells the ESP32. "The C3" in
the code and in the rest of this file means the Control Board, whichever it is.

| | C1 | C3 |
|---|---|---|
| Jumper JP1 | grounds PC14 | grounds PC15 |
| Phases | 1, motor to neutral | 3, no neutral |
| Motor | 1 to 16 A | 0.3 to 5 A |
| Current sensor | ACS724 65 A, fixed | ACS725 20 A or 30 A (`current_sensor`) |

- JP1 is a solder jumper that the board's own copper already sets, so an assembled board
  needs nothing done to it.
- A missing jumper, both sides bridged, or a jumper that does not fit the board (the
  STM32 looks for the current sensors of phases 2 and 3) all block the motor, with the
  fault `wrong_board`. The scale of the current sensors differs three times between the
  boards: with the wrong one the overload protection would not work.
- The STM32 refuses motor settings outside its own board's limits, whatever the ESP32 sends.
- On the C1 the two relays are in parallel: if only one closes, nothing shows it. A
  welded relay or shorted triac runs the motor at once and is reported, but the board
  cannot stop it: that takes the breaker upstream.
- A single-phase motor with a starting capacitor may not get going under the start limit
  of 2.5 times the rated current. Not known until it is tried.

## How it behaves

- The main switch arms the pump. Any fault switches it off, and only switching it on
  again clears the fault.
- After a power cut the main switch comes back on by itself if it was on
  (`auto_resume`, on by default), about 10 seconds after power returns and only if the
  sensors read well and the C3 reports no fault. After a crash, a brownout or a fault it
  stays off. A dip too short to restart the unit but long enough to trip the C3 (over
  about 0.2 s) counts as a fault.
- The ENABLE line (GPIO25) and a heartbeat on the serial link must both be there for
  the C3 to drive the motor. If either goes, the C3 stops the motor by itself.
- Before every start a C3 fires each triac alone for 60 ms. On a sound board nothing
  flows; a welded relay or a shorted triac shows up as current and stops the start.
- With the relays closed, a fault first hands the current to the triacs, so the relays
  open without an arc. Losing ENABLE or the link, or a fault of the control itself, cuts
  everything at once.
- The start is held at 2.5 times the rated current. The C3 also estimates the heat in
  the triacs and trips, or delays the next start, when they are too hot.
- The C3 stores no settings. The ESP32 sends them, so every C3 runs the same image.
- The C3 firmware travels inside the ESP32's. When the versions differ and the main
  switch is off, the ESP32 programs the C3.
- The C3 measures its own board with an NTC next to the relays and
  sends it to the ESP32: Diagnostics, `/selftest` and Home Assistant show it. It is only
  a reading, nothing trips on it, and it is not the temperature of the triacs.
- OUT1, OUT2 and the relay have no function yet and stay off.

## Differences from v3

- `max_current`, `max_phase_imbalance`, the `current_offset_*` keys and
  `flow_debounce_us` are gone. The motor settings replace them (see `main/config.hpp`),
  and the C3 finds the zero of the current sensors by itself.
- `min_pressure` must be at least 1 bar: below that the pump is in fault.
- The 12 bar sensor is read as 0.5 to 4.5 V over its range. v3 uses a different slope.
- Uploads send the file as the request body, not as a form.
- `config.json` is not served over HTTP, because it holds the passwords.
- In Home Assistant the error is a read-only sensor. Switching the main switch on
  clears it.

## Bench checklist

With the C3 connected the Monitor Board's jack stays **empty**: the C3 powers it.

1. Monitor Board alone, 5 V jack: flash, `/selftest`, sensors, microSD, Wi-Fi.
2. Both boards, **no mains**, 5 V from a bench supply on the C3: the C3 gets
   programmed and shows as connected in Diagnostics. A brand-new STM32 may need its
   first programming over SWD.
3. Mains, no motor, through an isolation transformer or RCD and a small breaker:
   compare voltages with a multimeter and set `voltage_gain`. Check the frequency.
4. Measure the delay of the ZMPT transformers with an oscilloscope (differential
   probe) and set `phase_shift_deg`.
5. Three lamps in star instead of the motor: watch the ramp, the relays closing with
   no gap, and the stop. Pull the ribbon cable during a run: everything must go off.
6. Cut the mains while the lamps are on, wait, and restore it: it must resume. Repeat
   with a cut of about half a second and note what it does.
   Measure how long the relays take to open after the coil is switched off. It must be
   well under `RELAY_OPEN_MS` (40 ms) in `soft_starter.c`; shorten that if it can be,
   because a jammed 5 A motor heats the triacs close to their limit in that time.
7. With everything cold, compare the board temperature with a thermometer. Then the 1.5 A motor: rated current from its plate, short runs, measure the start
   current, triac and snubber temperature. The triac limits in `soft_starter.c` (40 J to
   trip, 15 J to restart) come from a simulation: correct them with what you measure. Then set `phase_order`.
8. Trip each protection on purpose once: a phase missing, dry run, blocked supply.
9. Only then a larger motor. Above about 14 A RMS the 20 A sensors saturate; for
   motors near 5 A fit the 30 A version and set `current_sensor`.
10. On a C1, all of the above with one lamp, then a small motor. Check the current against
   a clamp meter, measure the triac and the heatsink at 16 A, and correct `triac_c1` in
   `soft_starter.c`. The heatsink is live.

## Releases

Not published yet. The updater only looks at tags `v4.*`, with the assets
`aquasensys-v4-m-*.bin` and `sd-assets-v4.zip`. **A v4 release must be marked as a
pre-release, never "latest"**: units on v3 install whatever is latest.

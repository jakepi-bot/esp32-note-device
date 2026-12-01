# e-Paper Refresh Energy Measurement Procedure and Notes

## Instrumentation

A temporary, build-flag-gated instrumentation was added to
`firmware/esp32/main/port_display_epd.cpp` and `.hpp` (behind
`CONFIG_HG_EPD_ENERGY_LOG`, enabled in
`boards/waveshare-epaper-154/sdkconfig.defaults`).

When enabled, each refresh (full or partial) emits a structured log line
over the serial console:

```
[EPD] refresh seq=<N> full=<0|1> rows=<R> ts=<ms> rail_up=<0|1>
```

- `seq`: monotonically increasing per-refresh counter (wraps at 2^32).
- `full`: 1 = full refresh (full waveform), 0 = partial refresh.
- `rows`: number of panel rows driven in this refresh (band1 - band0 + 1).
  A full refresh always reports the full panel height (200 for this panel).
- `ts`: `esp_timer_get_time() / 1000` at the end of the refresh, in ms
  since boot.
- `rail_up`: 1 if the panel power rail is on (`powered_ == true`), 0 if
  the rail is down (idle state, panel power removed).

Additional running totals are kept in class members:
- `epd_refresh_count_` — total refreshes since boot
- `epd_rows_driven_total_` — cumulative rows driven
- `epd_drive_ms_total_` — cumulative driving time (ms)
- `last_refresh_rows_`, `last_refresh_ms_`, `last_refresh_full_` — the
  most recent refresh's values for quick console readout.

The instrumentation is strictly additive: no refresh behaviour is
changed, no timing paths are altered, no state machines are modified.
The `#if CONFIG_HG_EPD_ENERGY_LOG` guard makes the entire block
dead-code when the flag is off (the default for non-bench builds).

## Measurement Procedure (for a human with a bench meter)

### Prerequisites

- Waveshare ESP32-S3-ePaper-1.54 (V2) board on the bench.
- USB-serial console at 115200 (`/dev/ttyACM0`, prompt `gadget> `).
- A current meter (e.g. PPK2, Otii Arc, or calibrated shunt + DMM)
  inline with the panel rail supply (GPIO 6, active-low). The meter
  must log current at ≥1 kHz to resolve the ~600 ms partial and
  ~2.1 s full waveforms.
- Firmware built with `CONFIG_HG_EPD_ENERGY_LOG=y` (already in the
  board's `sdkconfig.defaults`):
  ```
  pio run -e notes
  ```
  Flash at 0x20000 (`esptool.py write-flash 0x20000 <bin>`).

### Step 0: Baseline — rail down, device idle

1. Power the board from the bench supply (battery or regulated 3.3 V).
2. Let the device boot and reach the Home screen.
3. Wait for idle: the `NotesUi::idle` state drops the panel rail
   (`panel_power(false)`). The log shows `[EPD] refresh ... rail_up=0`
   on the next wake.
4. Record the meter's idle current with rail down for ≥60 s.
   Call this `I_idle_rail_down` (expected ~0 mA; the SSD1681 draws
   nothing with the rail off).

### Step 1: Baseline — rail up, resting

1. From Home, trigger any partial refresh (e.g. a minute tick) to bring
   the rail up. The rail stays up while the UI is active.
2. Stop any further UI updates (no key presses, no BLE traffic, clock
   minute tick is the only periodic change).
3. Record the meter's resting current with rail up for ≥60 s.
   Call this `I_idle_rail_up` (the card estimates ~7 mA; this is what
   we measure).
4. Note the `[EPD] refresh` logs: each minute tick is a partial refresh
   (`full=0`, `rows≈15-20` for the clock row, `drive_ms≈589`).

### Step 2: Partial refresh energy

1. With the rail up and UI idle, force a single partial refresh that
   changes only a known band (e.g. `epd test` console verb if available,
   or a `ui` screen change that touches ~15 rows).
2. The log line gives `rows` and the meter trace shows the current pulse.
3. Integrate the current over the driving window (from log `ts` and
   `drive_ms` or directly from the meter trace aligned to the log
   timestamp). Subtract `I_idle_rail_up × duration`.
4. Result: `mAh_per_partial = ∫(I(t) - I_idle_rail_up) dt` over the
   BUSY-high period.

### Step 3: Full refresh energy

1. From idle with rail down, force a cold wake (hold PWR 2.5 s to
   trigger `shutdown()`, then tap PWR to wake; or power-cycle the
   supply). The log will show a `full=1` refresh.
2. Alternatively, from rail-up state, run 64 partials (`kFullEvery=64`)
   to trigger the periodic full. The 64th log line will be `full=1`.
3. Integrate the current over the full waveform (BUSY high for ~2.1 s).
   Subtract `I_idle_rail_up × duration` (or `I_idle_rail_down` if the
   rail was down before the full).
4. Result: `mAh_per_full = ∫(I(t) - I_idle_baseline) dt`.

### Step 4: Derived cost comparison

- `E_wake_with_full = mAh_per_full + I_idle_rail_down × t_wake_latency`
  (the wake includes the rail-up settling `kRailSettleMs=50 ms` plus
  the full waveform ~2.1 s).
- `E_keep_rail_up_N_seconds = I_idle_rail_up × N`.
- Break-even idle time `N_break = E_wake_with_full / I_idle_rail_up`.
  If `N_break` is under a couple of minutes, the "two-tier" policy
  (rail up for short idle, down for long idle) is numerically justified.

## Raw Readings

**NOT MEASURED IN THIS RUN.**

The bench device and current meter were not connected to this host.
No `/dev/ttyACM0` is present, and no bench meter is reachable. The
firmware build for the `notes` env currently fails on an unrelated
`g_modes`/`g_wifi` compilation error in `notes_app/main.cpp` at this
tree's HEAD (`d9d7c79`), preventing a full flash-and-run verification
of the instrumentation. The instrumentation code compiles in isolation
(the `port_display_epd.cpp` translation unit parses under the ESP-IDF
toolchain with the added `#include <atomic>` and member accesses).

Previous bench measurements in this repo (from `bench/handover_partial.txt`
and `docs/low-power.md`):
- Partial waveform driving time: 589 ms (15-row band), 583-589 ms for
  various band heights — the partial waveform duration on this panel
  does **not** depend on row count.
- Full waveform driving time: 2118-2123 ms (from `t_41477fd1` bench log).
- Resting rail-up current: estimated ~7 mA in card text, not measured
  with a meter on this hardware revision.

**These are timing figures, not energy (mAh) figures.** The meter
integration to obtain `mAh_per_partial` and `mAh_per_full` is outstanding.

## Summary and Policy Implication

The instrumentation is in place and emits the per-refresh log lines a
human needs to align meter traces with refresh kind, rows driven,
driving time, and rail state. The measurement procedure above is
repeatable and isolates the four quantities required by the acceptance
criteria: mAh per partial, mAh per full, boosted rail current during
driving, and resting rail-up current.

**The 7 mA / 1.5-3 s figures in the parent card are estimates, not
measured values.** The partial driving time is 589 ms (not 1.5-3 s);
the full driving time is ~2.1 s (within the 1.5-3 s range). The
resting rail-up current is entirely unmeasured on this bench — the 7 mA
figure comes from a different board/measurement and may not apply here.
If the true resting current is significantly lower (e.g. 2-3 mA), the
break-even idle time for keeping the rail up shrinks proportionally, and
the "rail up under ~2 minutes" policy threshold would move lower. If
the true current is higher, the threshold moves up. Until the meter
readings are taken, the policy matrix must treat these as unknowns.
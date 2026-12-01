# 24-hour standby: plan

## The budget

320 mAh cell, 24 hours → **13.3 mA average at the cell terminals**. That is a lenient
number: a sleeping ESP32-S3 with its peripherals down draws one or two orders of
magnitude less. The requirement is not hard, it is unmeasured.

Night run of 2026-11-30: 81% → 0% in 8.4 h, about **29 mA average**, dead at 11 h.
The chip was asleep the whole time (`msleep=60000` in 96% of rows). So the ~29 mA is
a board-level load that sleeps through light sleep.

## What is actually known

- The chip sleeps its full minute, every minute. Light sleep works.
- The drain is therefore external to the chip: a rail, a codec, a card, a controller.
- An A/B run with the speaker codec force-closed went flat (+25 to −17 mV/h). The
  same thing built into the idle path later did **not** reproduce it, and no log
  row recorded which state it was in, so the two runs cannot be reconciled.
- Deep sleep is unusable on this board as built: the supply latch is GPIO 17, the
  wake is a reset, the pad hold dies with it, the latch opens, and the board is
  dark before the app runs. Three cell tests ended that way. USB tests pass because
  the cable back-feeds the rail, so they prove nothing.
- BOOT (GPIO 0) can never be a deep-sleep wake: it is the ROM strap, and a wake with
  it held lands in download mode.

## The one question nobody has answered

What does the audio path and the rest of the board actually do on the cell while
idle? Every measurement so far inferred the state from the build instead of logging
it. Per-row `audio=` / `codec=` / `released=` is now in the log; nothing has read it
on the cell yet.

## Plan

### Step 1 — Build the probe (no hardware needed)

`powerprobe on` runs 20-minute phases and writes `phase=` into every row:

| phase | codec | BLE | SD | wake period |
|-------|-------|-----|----|-------------|
| A `base` | down | up | up | 60 s |
| B `codecup` | forced up | up | up | 60 s |
| C `rest` | down | deinit | host down | 600 s |

Two rounds, 2 h total, one unplug. Comparing slopes *within one run and one voltage
region* removes every confound the earlier attempts suffered from: same cell, same
temperature, same build.

Product logging moves from 60 s to 600 s (`bench` restores 60 s). Logging every minute
costs a wake, a card write and a status build 1440 times a day, and it is the thing
the device does most while "idle".

Deliverable: mA per phase. That number decides Step 3.

Gate: host tests pass; the bench shows rows carrying `phase=` as it cycles.

### Step 2 — One 2-hour unplug

Read: (a) does closing the codec move the needle (B−A), (b) what does the candidate
rest state actually cost (C). If C is under the 13.3 mA budget with margin, the
doze path is enough and deep sleep becomes optional.

### Step 3 — Make the chosen state the only state

Whatever wins, the idle path must reach it without a console verb, and no other code
may undo it. Audit every `AudioPath::wake()` caller for stray wakes.

In parallel, the deep-sleep wake stub, because it is the difference between "just
under the budget" and "weeks of standby": an RTC-resident function registered with
`esp_set_deep_sleep_wake_stub()` that re-drives the latch GPIO17 before the ROM runs,
so the rail never drops. Verified on the cell — five 60 s cycles, five survivals —
never on USB. If the stub cannot hold the rail, deep sleep stays off and Step 2's
numbers carry the requirement alone.

### Step 4 — 24-hour soak

Full charge, unplug, 24 h, plug in. Passing means: at least 20% left, every row
shows the intended rest state, and a note recorded afterwards still uploads.

## Wake UX (decision)

Recommended: doze for the first ten minutes (instant wake on either key), then deep
sleep (PWR wakes, cold boot to Home, then BOOT records). A device picked up while
warm feels instant; one left overnight lasts weeks. If Step 2 shows the doze already
meets the budget with margin, doze-only wins on UX and the deep path is not shipped.

Two presses from deep sleep is the cost, and it is unavoidable on this board: the
key that would be natural to press is the ROM strap pin.

## Rules this plan follows

- No conclusion from a state that was not logged.
- No deep-sleep result from a USB test.
- No 20-minute verdict on the battery percentage: voltage recovers, so compare
  slopes over hours, or compare phases inside one run.
- Every change lands with a host test.

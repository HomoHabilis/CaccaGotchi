# Battery test

How fast the board drains its battery, and how long it lasts, measured the
same way every time, so each power optimisation can be compared with the
runs before it. Nothing needs to run on the Mac during the test.

```bash
. tools/dev/env.sh
tools/battery/battery_test.py run --note "what this firmware changes"
# ... unplug when the battery icon is full, plug back in 4+ hours later:
tools/battery/battery_test.py collect
```

1. **Plug the board into the Mac** and `run`: it builds the battery-test
   firmware (`tools/dev/build.sh --battery`), flashes it with
   `tools/dev/flash_app.py --no-assets` (Wi-Fi and the pet are kept), arms
   the test and exits.
2. **Leave it plugged in until the top bar's battery icon is full** (the
   "Charging NN%" text gives way to the pet's name). The board notes it.
3. **Unplug it.** The test starts on its own and the board records to its
   flash: a record a minute for 6 hours, then every 5 minutes. The Mac can
   sleep, go away, anything.
4. **Plug it back in at least 4 hours later and `collect`.** It ends the
   test, reads the log over USB and writes the report. Longer is fine: the
   board keeps recording until it is plugged in, or until the battery
   reaches 3.5 V, where it powers itself off (it then starts again when
   plugged in, and `collect` still works).
5. **Commit** `tools/battery/runs/*.csv`, `results.csv` and `chart_<profile>.svg`.

What a run measures:

- **Drain rate** (`mv_per_h`), always from the first 4 hours: how fast the
  voltage falls, with its uncertainty, compared with the previous run of the
  same profile. This is the figure to compare two builds with.
- **Battery life** (`hours`, `end=cutoff`): only when the run went all the
  way to 3.5 V (a day or more). Do it now and then.

Before the first run on a board, `tools/battery/check_log_area.py` (reads
only) checks that the log area is free: past the end of the app stored in the
spare slot. To try the whole chain quickly: `run`, unplug a few minutes,
plug back in, `collect --dry` (prints the report and what the log holds,
projected to 24 hours, without writing the results).

Used the pet during a run? The report sees it: after the board first
dozes, nothing wakes it in profile `rest` but its owner, so it counts the
wake-ups (`wakeups`, `awake_min`, `talk_min`; under 3 minutes awake is the
daily update check, left out) and files such a run as `light-use` instead of
`rest`, compared with its own kind. It says how fast the battery goes with
real use and where the time went. `--series` (on `run`, `collect` or
`report`) sets the label by hand.

Profile `rest` by default (never touched: the doze floor, where the battery
spends most of its life). `battery_test.py list` prints every run by profile.
`battery_test.py run --watch` stays and follows the run live over Wi-Fi
(only while the board's Wi-Fi is on), if you want to see it.

## This board

A 250 mAh Li-ion cell (installed 2026-12-09). Its charger stops at full charge rather than
holding the cell at 4.2 V: plugged in and full, the reading settles ~80 mV
below the charging voltage (about 4.07 V on this board's ADC). The firmware
counts the battery full when, on USB power and above 4.0 V, two samples in a
row are 40 mV below the charging peak (1-2 minutes after the charger stops),
or the voltage has stayed flat an hour when plugged in already full.

Wake word always on, it lasts about 4 hours from full to 3.5 V (~61 mA on
average with 5% of the time talking). Talking nonstop (`talk` profile, 92% of
the time in conversation) it lasts about 1.5 hours (~158 mA). Solved together:
listening for the wake word ~56 mA, talking ~167 mA.

Dozing (`rest` profile, untouched overnight: wake word and Wi-Fi off, light
sleep) it went from 4.03 V to 3.98 V in 7.8 hours, most of it the cell
settling after the charge: once settled, ~3 mV an hour, about 0.5% an hour
(~2 mA, between 1 and 4 mA: near full the cell curve is flat and was measured
under a 56 mA load, so a few mV map to a wide range of charge). At that rate a
full battery would doze about 5 days. With the screen redrawn only when
something visible changes and the panel asleep between redraws, a second
night (11 hours) settled at ~2.4 mV an hour (~1.5 mA): about 25% less, though
within the noise of one night against one night. For a sharper figure, doze a day or two
and then drain with `listen` to the cut-off: what the listening part no longer
finds is what the dozing used.

The firmware's estimated draw (battery page) uses these: 167, 56 and 2 mA, and
~15 mA (an estimate) for the wake word off with Wi-Fi still on.
Its voltage curve (charge used, from that run) is the firmware's battery %
(`kCellCurve`), and `pct()` in `battery_test.py`: 3.90 V 28% used, 3.80 V
56%, 3.70 V 82%, 3.60 V 93%. Remeasure it once the cell has aged.

## What the board does

The battery-test build is the **release configuration** plus the dev
console and the recorder (`tools/dev/sdkconfig.battery`): light sleep, CPU
clocks, Wi-Fi power save, watchdogs and logging are as released. The
recorder (`firmware/main/dev/battery_test.cc`) wakes once a minute for the
first 6 hours, then every 5 minutes (`--period`), reads the battery (mean of
64 ADC reads), and appends a 16-byte record to flash: the last 64 KB of the OTA
slot that is not running, unused space that `flash_app.py` never touches.
The test state is in NVS, so a crash reboot resumes the run (counted as
`reboots`).

While running, the board counts as on battery (`usbpower off`) even while a
just-unplugged full cell still reads like a charger, and the listening mode
is set by the profile, whatever is saved:

| Profile | Listening | Scenario |
|---|---|---|
| `rest` (default) | auto | nothing: the doze floor |
| `daily` | auto (dozes after the saved doze time) | by day (7-22), a BOOT click every hour (wakes Wi-Fi and the wake word); every third hour a spoken exchange ("Ciao! Come stai oggi?", as the dev `say`) instead |
| `listen` | wake word always on, never dozes | nothing: the worst case, a few hours |
| `talk` | wake word always on, never dozes | a story asked ("Raccontami una storia") whenever idle, checked every 10 s: the talking current, ~1.5 hours |

The test ends when USB comes back (`collect`, or seen at the next record: a
computer, or the voltage jumping up: a charger), at the cutoff (`--cutoff`,
default 3500 mV, the cell curve's 0%: minutes left at most, 3 records in a row below it), or on
`battest stop`. Away from USB the board then turns Wi-Fi on and sends the log
twice (for `--watch`), and at the cutoff powers off (as holding PWR).
Unplugged before the battery was full: the run still happens, but the report
says it is not comparable (`started_full=0`).

Each record: time since unplugging, battery mV, wake word / Wi-Fi / USB /
night flags, scenario events, and the share of the period the device was
busy (talking, connecting), listening for the wake word, or resting.

## Reading the results

`results.csv`, one line per run:

- `mv_per_h`: the drain rate, as a voltage slope over the first 4 hours
  (from 10 minutes after unplugging, with the cell's settling fitted out, see
  below). `quick_min` says how many minutes it had (less than 240: too short
  to compare).
- `hours`: time on battery until the end. With `end=cutoff`, the battery
  life: hours from full to 3.5 V for that profile.
- `mv_6h`, `mv_12h`, `mv_24h`: the voltage after that long, for longer runs.
- `slope_se`: its uncertainty (one standard error, widened when the
  samples are correlated).
- `vs_prev`: against the previous run of the same profile:
  `-18% ±7 (less drain)`, or `no clear change` when the difference is within
  twice the combined uncertainty. `different start voltage` means the two
  runs did not start from the same charge: compare with care.
- `window_mv`: the fitted voltage 45 minutes after unplugging, the point
  runs are compared at.
- `projected_h`: for a run that did not reach the cutoff, a rough projection
  from the firmware's own battery % curve (not calibrated: compare with runs
  that reached the cutoff).
- `busy_pct`, `listen_pct`, `rest_pct`, `wifi_pct`: where the time went. A
  change in hours with the same shares is the firmware drawing less; a
  change in shares is a behaviour change (doze time, a conversation that
  lasted longer).
- `reboots`: crashes during the run (the run is still usable, but say so).
- `commit` ends with `+` when the firmware was built with uncommitted
  changes: put what they were in `--note`.

`chart_<profile>.svg` draws every run's voltage over time, the latest in bold.

### How precise the drain rate is

A cell just off the charger loses tens of mV in its first hour whatever the
load, and by a different amount after each charge. Skipping that hour isn't
enough (its tail still reads as drain), so the report fits the voltage
as a straight line plus a decaying settling curve, and keeps the line's
slope. On simulated runs (ADC noise, a sag every few minutes, settling from
40 to 80 mV with a 12-30 min time constant), the drain rate of one run was
within:

| Window (`report --minutes`) | one run | smallest difference two runs reliably show |
|---|---|---|
| 240 (default) | ±8% | ~23% |
| 300 | ±5% | ~15% |
| 360 | ±4% | ~11% |

The real figures depend on the board: run the same firmware twice first.
The two results should agree within their `slope_se`; if they don't, leave
the board unplugged longer and redo the reports with a longer window
(`report <run> --minutes 360`, the same for every run compared). The drain
rate says which build drains less, not how many hours the battery lasts (mV
per hour depends on the charge level): that is what a run to the cutoff is for.

For a fair comparison: same profile, same doze time (`doze_min`), a full
charge (the default), and a similar Wi-Fi spot (`rssi` is in each run's CSV;
a weak signal costs more on every wake). The cell ages: rerun the reference
firmware now and then.

## Console commands (USB, or UDP once `netlog` is set)

`battest status` · `battest dump` · `battest end` (ends; what `collect`
sends) · `battest stop` (ends, uploads, no power off) · `battest clear` (forget the test; back to the saved settings) ·
`battest arm <profile> <cutoff_mv> <max_minutes> <period_s> <run_id> <ip> <port>`
(the script sends it).

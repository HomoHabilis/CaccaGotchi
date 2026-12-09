# Battery test

How long the board lasts on its own battery, measured the same way every
time, so each power optimisation can be compared with the runs before it.

```bash
. tools/dev/env.sh
tools/battery/battery_test.py run --note "what this firmware changes"
```

What happens, and what you do:

1. **Plug the board into the Mac** (it has to charge anyway). The script
   builds the battery-test firmware (`tools/dev/build.sh --battery`) and
   flashes it with `tools/dev/flash_app.py --no-assets` (Wi-Fi and the pet are kept).
2. It arms the test and waits for the battery to be full (≥ 4150 mV and flat
   for 10 minutes), printing the voltage every minute.
3. **Unplug the board** when it says so (notification + voice). The test
   starts the moment the Mac stops seeing the board.
4. Leave the script running (it keeps the Mac awake). The board sends its
   records over Wi-Fi whenever its Wi-Fi is on anyway, and the whole log at
   the end. At the cutoff voltage the board powers itself off.
5. The script writes the report. **Commit** `tools/battery/runs/*.csv`,
   `results.csv` and `chart_<profile>.svg`.

If the Mac slept or the script was stopped: `battery_test.py watch` follows
the run again. If the final Wi-Fi upload was missed: plug the board in (it
starts charging for the next run) and `battery_test.py collect` reads the
whole log over USB. `battery_test.py list` prints every run by profile.

## What the board does

The battery-test build is the **release configuration** plus the dev
console and the recorder (`tools/dev/sdkconfig.battery`): light sleep, CPU
clocks, Wi-Fi power save, watchdogs and logging are as released. The
recorder (`firmware/main/dev/battery_test.cc`) wakes once per period, reads
the battery (mean of the last 5 one-minute samples the power policy already
takes), and appends a 16-byte record to flash: the last 64 KB of the OTA
slot that is not running, unused space that `flash_app.py` never touches.
The test state is in NVS, so a crash reboot resumes the run (counted as
`reboots`).

While running, the board counts as on battery (`usbpower off`) even while a
just-unplugged full cell still reads like a charger, and the listening mode
is set by the profile, whatever is saved:

| Profile | Listening | Scenario |
|---|---|---|
| `daily` (default) | auto (dozes after the saved doze time) | by day (7-22), a BOOT click every hour (wakes Wi-Fi and the wake word); every third hour a spoken exchange ("Ciao! Come stai oggi?", as the dev `say`) instead |
| `rest` | auto | nothing: the doze floor |
| `listen` | wake word always on, never dozes | nothing: the worst case, a few hours |

The test ends at the cutoff (`--cutoff`, default 3500 mV, about 10% left),
after `--hours` if given, when USB comes back (a computer, or the voltage
jumping up: a charger), or on `battest stop`. Then the board turns Wi-Fi on,
sends the log twice, and at the cutoff powers off (as holding PWR).

Each record: time since unplugging, battery mV, wake word / Wi-Fi / USB /
night flags, scenario events, and the share of the period the device was
busy (talking, connecting), listening for the wake word, or resting.

## Reading the results

`results.csv`, one line per run:

- `hours`: time on battery until the end. With `end=cutoff`, this is the
  figure to compare: hours from full to 3.5 V for that profile.
- `mv_6h`, `mv_12h`, `mv_24h`: the voltage after that long. Runs cut short
  (`--hours`, `stopped`) are still comparable at the same point.
- `mv_per_h`: mean voltage slope after the first hour.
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

For a fair comparison: same profile, same doze time (`doze_min`), a full
charge (the default), and a similar Wi-Fi spot (`rssi` is in each run's CSV;
a weak signal costs more on every wake). The cell ages: rerun the reference
firmware now and then.

## Console commands (USB, or UDP once `netlog` is set)

`battest status` · `battest dump` · `battest stop` (ends, uploads, no power
off) · `battest clear` (forget the test; back to the saved settings) ·
`battest arm <profile> <cutoff_mv> <max_hours> <period_s> <run_id> <ip> <port>`
(the script sends it).

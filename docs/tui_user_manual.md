# hostctl User Manual

`hostctl` is the terminal UI for the resonant converter controller. It talks to the
controller over a serial link (the control UART or the USB CDC port) using the frame
protocol described in [host_protocol.md](host_protocol.md), and can optionally receive
oscilloscope data on a second serial port (the aux data link).

## Contents

1. [Building](#building)
2. [Command-line options](#command-line-options)
3. [Screen layout](#screen-layout)
4. [Keys](#keys)
5. [Commands](#commands)
6. [Oscilloscope workflow](#oscilloscope-workflow)
7. [Aux data link](#aux-data-link)
8. [Configuration limits](#configuration-limits)
9. [Hardware emulator](#hardware-emulator)
10. [Tests](#tests)
11. [Troubleshooting](#troubleshooting)

## Building

The host tools are built as part of the top-level build (`build/host`):

```bash
cd build/host
make hostctl test_commands test_frame test_scope_core test_usb_pd_policy
```

`USE_EMULATOR=1` (the default) compiles the in-process hardware emulator into `hostctl`.

## Command-line options

| Option | Description | Default |
|---|---|---|
| `-p, --port <dev>` | Control serial port (`/dev/ttyACM0` for USB CDC, `/dev/ttyUSB0` for the control UART) | — |
| `-b, --baud <rate>` | Control port baud rate (ignored by USB CDC) | 115200 |
| `-d, --databits`, `-s, --stopbits`, `--parity` | Serial framing | 8, 1, none |
| `--aux-port <dev>` | Aux data link port; scope reads then default to `link=aux` | — |
| `--aux-baud <rate>` | Initial aux port baud rate (must match the device) | 115200 |
| `--poll <s>` | Request system status every *s* seconds; feeds the panels and trend charts. `0` disables | 1 |
| `--device-log <level>` | Firmware log messages to show: trace, debug, info, warn, error, off. Subscribing replays the last 16 messages, including boot errors | info |
| `-k, --keepalive <s>` | Send a ping every *s* seconds | off |
| `-e, --emulator` | Use the built-in hardware emulator instead of a serial port | off |
| `-l, --log-level` | trace, debug, info, warning, error, fatal | info |

Examples:

```bash
./hostctl -p /dev/ttyACM0                                         # USB, status every second
./hostctl -p /dev/ttyUSB0 --aux-port /dev/ttyUSB1 --aux-baud 921600
./hostctl -e --device-log debug                                   # emulator, all firmware messages
```

## Screen layout

While a ship-mode power off runs, a yellow `POWER OFF:` bar appears under the tab bar on
every view. It shows the step, the inputs that are still plugged in, and the count-down.

```
╭──────────────────────────────────────────────────────────────────────────────╮
│ F1 Overview │ F2 Power │ F3 Scope │ F4 Log │ F5 Device │   read ████  42% status 0s ● │
╰──────────────────────────────────────────────────────────────────────────────╯
  … active view …
╭ Messages (128) ─────────────── ↑ 12 older · Ctrl-↓/wheel newer · Esc newest ╮
│ Scope: transfer 3 started, 40 frames on aux link                            ▆│ ← message pane
│ dev WARN: Output regulator: fault OCP                                       █│   (10 lines,
╰──────────────────────────────────────────────────────────────────────────────╯    scrollable)
 > scope read fi▏                                          ← command line
 file=  ch=  start=  count=  link=                          ← completion hint
```

The message pane shows command output, controller errors and device WARN/ERROR messages.
It keeps 2000 lines.

- Ctrl-↑/Ctrl-↓ scroll 5 lines; the mouse wheel over the pane scrolls 3.
- `Esc` on an empty command line returns to the newest line.
- While you are scrolled up, new messages don't move the view; the title shows how many
  lines you are above the newest one.
- `F6` toggles a half-screen pane; `msgs <lines>` sets the height (3–200), `msgs clear`
  empties it.

The tab bar shows a read progress bar while a scope transfer runs, and the age of the
last system status. The age turns red when it is older than 5 s, which means the link is
down or polling is off.

### F1 Overview
Three panels, three one-minute trend charts (VBUS/VAC1/VAC2, VBAT, IBUS/IBAT), and the
tail of the device log.

- **Charger** (BQ25792): enable and fault flags, a `Battery` gauge (estimated level, see
  `docs/lcd_ui.md` "Battery level"; green while charging, red below 15 %, with `▲ CC`/`▲ CV`
  and the charge current, `▼` and the discharge current, `full` or `idle`), charge state, selected input, VBUS
  adapter type, ADC measurements (VBUS, IBUS, VBAT, IBAT, VSYS and both input voltages:
  VAC1 = USB-C, VAC2 = dock DC), the limits in use. The `Input:` line shows the active
  input and the input selection in brackets, e.g. `VAC1 (USB-C) (auto)`; one `USB-C:` line (role, contract)
  and one `Dock:` line (present, dock current limit). Conditional lines decode the
  raw charger flags:
  - `Fault:` (red): VAC1/VAC2/VBUS/VBAT/VSYS OVP, CONV/IBUS/IBAT OCP, TSHUT, VSYS short,
    OTG faults;
  - `Limit:` (yellow): the regulation loop limiting the charge, one of IINDPM (input
    current), VINDPM (input voltage), TREG (thermal), VSYSMIN or IBAT REG;
  - `Warn:` (yellow): watchdog expired, poor source, safety timers expired, TS hot, warm,
    cool or cold.
- **Output Regulator** (TPS55289): enable, latched SCP/OCP/OVP faults, operating and
  feedback mode, and the programmed voltage, current limit and sense resistor. The
  TPS55289 has no ADC, so these are setpoints, not measurements.
- **Scope / Link**: capture state from the last `scope status`, aux link state, and
  frame counters of the control link.

### F2 Power
Six trend charts in braille: VBUS with VAC1 and VAC2, IBUS, VBAT, IBAT, VSYS, and the
output regulator panel. Each chart title shows the latest value; the axis shows the
visible minimum and maximum. `PgUp`/`PgDn` (or `←`/`→`) select the time window: 10 s,
1 min, 5 min, 30 min or 60 min. History is kept for 60 min at the polling rate.

The right column shows the **USB-C / Inputs** panel above the output regulator: Type-C
state and PD revision, power/data role and CC line, partner Rp current, the contract,
the USB-C input current limit and VBUS, the source state, the external dead-battery Rd and
the hard reset count, the partner's source capabilities (`▶` = requested), and below the
line the dock (present, limit), the active input, the input selection (`Mode`: auto, ac1
or ac2), the limits in use and the host cap / floor. See [usb_pd.md](usb_pd.md) for the policy.

### F3 Scope
The left panel shows the device state, the configuration last sent, the channel legend
(colour, ADC and input) and read progress. The plot shows the last capture: read from the
device, or loaded with `scope load <csv>`.

- **Zoomed out:** each column draws the min/max envelope of its samples, so glitches
  shorter than a column stay visible.
- **Zoomed in** to fewer samples than columns: the samples are joined by lines.
- A red dashed line marks the trigger (sample 0). The grid has 8 horizontal divisions;
  the footer shows the time per division and the visible sample range.
- The Y axis shows raw ADC codes, auto-ranged to the visible data (`scope view y=full`
  fixes it to 0..4095).

Keys: `PgUp` zoom in ×2, `PgDn` zoom out, `←`/`→` pan by 1/8 of the view, `Home` whole
capture, `End` centre on the trigger.

### F4 Log
The firmware log with level colours (ERROR red, WARN yellow, DEBUG grey) and device
time stamps; up to 2000 lines are kept.

- `log filter <level> [text]` shows only lines at or above `level` that contain `text`;
  `log filter off` clears the filter.
- `PgUp`/`PgDn` scroll, `End` jumps back to the newest line.


### F5 Device
Device info, refreshed every 5 s while the view is open:

- board, firmware, uptime;
- reset cause, red for watchdog or brown-out resets;
- FreeRTOS heap free and minimum (red below 1 KB);
- dropped log messages;
- PSRAM state and configuration;
- a thread table with the stack high-water mark per thread (green, yellow below 256 B,
  red below 128 B);
- control and aux link statistics.

### Forms
`edit charger`, `edit out`, `edit usb` and `edit scope` (also `charger edit`, `out edit`,
`usb edit`, `scope edit`) open a form prefilled with the current values and showing the valid ranges.

- `Tab`/`↑`/`↓` move between fields, `Del` clears a field, `Enter` applies, `Esc` cancels.
- Empty fields are left unchanged.
- If a value is rejected, the form stays open and the message strip says why.
- `Charging` / `Output` / `Source role` = `on`/`off` is sent after the settings.

## Keys

| Key | Action |
|---|---|
| any character | Typed into the command line (no single-key shortcuts) |
| `Enter` | Run the command |
| `Esc` | Clear the command line (cancel a form) |
| `Tab` | Complete the command, sub-command, `key=` or value (`src=`, `link=`, `trig=`, applet names); the hint line lists the candidates |
| `↑` / `↓` | Command history (saved in `~/.hostctl_history`, 500 entries) |
| `F1` … `F5` | Switch view (also `tab overview\|power\|scope\|log\|device`) |
| `PgUp` / `PgDn` / `←` / `→` / `Home` / `End` | Act on the view: trend window (F2), zoom/pan (F3), scroll (F1, F4) |
| `Ctrl-↑` / `Ctrl-↓` | Scroll the message pane |
| `F6` | Message pane: normal / half screen |
| mouse wheel | Over the message pane: scroll it; over the view: scroll the log (F1, F4), zoom (F3), trend window (F2) |
| `Ctrl-C` | Exit (also `quit`) |

## Commands

Values use `key=value`; numbers may be hex (`0x3`) where integers are expected.

| Command | Description |
|---|---|
| `help [scope\|power\|usb\|log\|keys]` | Command overview / topic help |
| `ping` | Ping the controller |
| `status` | Request system status (charger, regulator, configs) |
| `poll <s>` / `poll off` | Periodic status requests (default 1 s) |
| `info` | Device info, opens F5 |
| `log [trace\|debug\|info\|warn\|error]` / `log off` | Subscribe to firmware log messages at that level |
| `log filter <level> [text]` / `log filter off` / `log clear` | Filter or clear the F4 view |
| `charger on` / `charger off` | Charging enable |
| `charger set [vchg=V] [ichg=A] [vin=V] [iin=A] [idock=A] [src=auto\|ac1\|ac2]` | Charge voltage and current limits; VINDPM floor (`vin`), input current cap (`iin`), dock input current (`idock`); input source (`auto` = dock first) |
| `usb` (alias `pd`) | USB-C summary and the partner's capabilities in the message pane |
| `usb source on\|off` | Allow the USB-C source role (5 V 3 A from the battery, never with the dock present) |
| `usb set [vmax=V] [imax=A] [vbatmin=V]` | Highest PDO voltage and current requested as a sink, battery voltage needed to source |
| `usb renegotiate [hard]` | Request the source capabilities again (or send a Hard Reset) |
| `out on` / `out off` | Output regulator enable |
| `out set [v=V] [ilim=A] [rsense=Ω]` | Output voltage, current limit and sense resistor; omitted fields keep their value |
| `edit charger\|out\|usb\|scope` | Settings form. The charger form fills `src` with the current input selection |
| `battery test [settle=<s>]` / `battery cancel` | Measure the pack resistance (alias `bat`). The board must be in fast charge (CC) with IBAT ≥ 0.1 A; it takes a 5 s baseline, then turns charging off for `settle` seconds (default 30), then turns it back on. The Charger panel shows progress and then `R pack … mOhm settled, … fast (used)`; the result is also written to the messages. The level gauge then uses the settled value until the next reset |
| `shutdown soft` | Stop all applets and turn VOUT off. Same as a click on the front panel SHUTDOWN key |
| `shutdown ship` | Soft stop, then a ship-mode power off. It is the same as holding the front panel SHUTDOWN key; details follow the table |
| `shutdown cancel` | Abandon a ship-mode power off. During the count-down this also cancels the charger's ship mode |
| `emu dock on\|off` / `emu usb on\|off` | Emulator only: plug or unplug the dock or the USB-C charger |
| `scope config ...` / `scope edit` | Configure a capture, see below |
| `scope arm` / `trigger` / `stop` / `status` | Arm, force a trigger, stop, query state |
| `scope read [file=] [ch=] [start=] [count=] [link=origin\|aux]` | Download a capture to CSV and show it in F3 |
| `scope cancel` | Abort a running read |
| `scope load <csv>` | Show a saved capture in F3 |
| `scope view [y=auto\|full] [reset]` | Plot options |
| `link baud <rate>` | Set the aux data link baud rate (device and host port) |
| `link status` | Frame statistics of the control and aux links |
| `tab <view>` | Switch view |
| `msgs <lines>` / `msgs large\|small` / `msgs clear` | Message pane height / half screen / clear |
| `list` | List applets. hostctl also asks for the list at start-up, so `Tab` offers the names |
| `start <applet> [args]` / `stop <applet>` | Start or stop an applet. Only one applet runs at a time. With arguments, the applet is first configured with them (`start aux-pwm 2 2000 25`: channel 2, 2 kHz, 25 %) |
| `<applet> params` | The applet's parameters: range, unit, `live` (can change while running), or the choices |
| `<applet> get [key]` | Current values, one `key=value` per line |
| `<applet> set <key> <value>` | Set one parameter. It is range checked and rounded to the parameter's step. The front panel shows the same parameters |
| `<applet> <command> [args]` | The applet's own commands, e.g. `aux-pwm set_freq 500` |
| `quit` | Exit |

**Ship-mode power off** (`shutdown ship`) waits until USB-C and the dock are both unplugged.
While it runs, the USB-C source is off.

Steps:
1. Once nothing is plugged in, the firmware drains the charger input.
2. It puts the BQ25792 into ship mode with its built-in 10 s delay.
3. The ship FET then disconnects the battery.

To turn the board on again, press /QON (SW1 on the controller board or SW2 on the IO
board), or plug in power. Plugging power in during the count-down also stops the power
off; the firmware then waits again.

The message pane logs each step. The full sequence is in
[lcd_ui.md](lcd_ui.md#37-power-off).

Every set command answers with the full system status, so the panels update at once.
Failures are shown in red in the message strip with the controller error, e.g.
`Controller: invalid parameters - BQ25792 invalid parameter (15)`.

## Oscilloscope workflow

The oscilloscope samples up to eight ADC inputs on up to four ADCs (one regular scan per
ADC and sample), streams them into
PSRAM and keeps a pre-trigger history. A capture is read back afterwards.

```
scope config ch=1:1 ch=2:3:4 rate=500000 pre=1000 post=9000 trig=sw
scope arm
scope trigger            # or wait for the AWD / comparator / external trigger
scope status             # State: Done, samples -1000..9000
scope read file=run1.csv
```

`scope config` options:

| Option | Meaning |
|---|---|
| `ch=<adc>:<input>[:<smp>]` | One channel per option, in order (channel 0, 1, …), at most 8 on at most 4 ADCs (ADC1 input 13 = OPAMP1 output, AUX_ADC). `adc` is 1..5, `input` the ADC input number, `smp` the sampling time index 0..7 = 2.5, 6.5, 12.5, 24.5, 47.5, 92.5, 247.5, 640.5 ADC cycles |
| `rate=<Hz>` | Sample rate per channel |
| `pre=<n>` / `post=<n>` | Samples kept before and recorded after the trigger |
| `trig=sw,awd,comp<N>,ext` | Accepted trigger sources (any combination); without `trig` only software triggers are accepted |
| `awd=<ch>:<low>:<high>` | Analog watchdog trigger on channel index `ch` outside [low, high] (ADC codes) |
| `fullpre=0\|1` | Ignore triggers until the pre-trigger history is full (default 1) |

`scope read` defaults to the whole capture of the last `scope status` (all channels,
`start` = first sample, `count` = pre + post) and to a file named
`scope_<unix time>.csv`. The CSV has the columns `sample` (index relative to the
trigger), `time_s` and `ch<N>` (raw 12-bit ADC codes).

The download is resent by range. DATA frames are placed by channel and sample offset.
When the transfer completes (or stalls for 3 s), every missing range is requested again,
for up to 3 rounds. The status panel shows the progress and the resend round. If samples
are still missing after that, they are left empty in the CSV and the log says how many.

## Aux data link

The control link carries commands and, by default, the scope data too. For long
captures, the aux UART can carry the DATA frames while commands stay on the control
link, like FTP's separate control and data connections.

1. Start with `--aux-port /dev/ttyUSB1 --aux-baud <rate>`, where the rate is the one the device uses (the CubeMX USART setting after reset).
2. Optionally raise the rate: `link baud 2000000`. The device switches its aux UART and
   reports the rate it actually achieved (`Data link: device aux UART at 2000000 Bd`), and
   hostctl then switches the host port to the requested rate.
3. `scope read` now uses `link=aux` automatically; `link=origin` forces the control link.

`link status` shows frame, CRC and header-error counters for both links. They are useful
for finding the highest reliable aux baud rate.

## Configuration limits

Requests outside these limits are rejected before anything is written to the hardware.

| Setting | Range |
|---|---|
| Charge voltage limit (`vchg`) | 3.0 – 18.8 V |
| Charge current limit (`ichg`) | 0.05 – 5.0 A |
| VINDPM floor (`vin`) | 3.6 – 22.0 V |
| Input current cap (`iin`), dock input current (`idock`) | 0.1 – 3.3 A |
| USB-C sink voltage (`vmax`) | 5 – 20 V |
| USB-C sink current (`imax`) | 0.5 – 3.0 A |
| Battery voltage to source (`vbatmin`) | 9 – 17 V |
| Output voltage (`v`) | TPS55289 range set by its feedback divider |
| Output current limit (`ilim`) | `ilim × rsense` ≤ 63.5 mV |
| Scope channels | 1 – 8 (at most 4 ADCs) |
| Aux baud rate | up to f<sub>USART</sub>/8 |

## Hardware emulator

`hostctl -e` runs an in-process emulator in place of the serial port. It uses the same
frame encoding and parser as a real link. It emulates:

- charger and output regulator status, measurements with noise, and config/enable
  requests (partial updates, as on the device);
- applets: an `aux-pwm` mock with the firmware's parameter declarations.
  - `params`, `get` and `set` use the firmware parser and reply text (`AppletParamCommand`,
    `AppletParamText`).
  - `start` with arguments configures first.
  - Only one applet runs at a time.
- the input selection (`ChargerConfig.input_source_mode`);
- power off:
  - `shutdown soft`;
  - `shutdown ship`, with the same steps as the device (a 300 ms VBUS drain, then 10 s).
    `emu usb off` / `emu dock off` unplug the inputs. At the end of the count-down the
    emulator only logs that the battery would be disconnected;
- the oscilloscope: `scope config/arm/trigger/stop/status/read`. A capture contains
  phase-shifted sines (period 200 samples). Reads produce real DATA frames and a
  ScopeReadComplete event. Tests can drop chosen DATA frames to exercise resend by range;
- `link baud` (DataLinkStatus);
- `log` (a short emulated boot log) and `info`;
- the IINDPM charger flag while charging;
- the USB-C port: an attached PD 3.0 source with 5/9/15/20 V 3 A, contract selection by
  the firmware's policy, `usb set` / `usb renegotiate` (hard resets are counted) and the
  dock current limit.

DAC requests are answered with `unsupported command`, as on the device.

## Tests

| Test | Covers |
|---|---|
| `test_frame` | Frame encoding, CRC, resynchronisation, truncated frames |
| `test_scope_core` | Oscilloscope ring/PSRAM bookkeeping |
| `test_commands` | hostctl Connector + emulator end to end: ping, status, config, enable, partial config, DAC unsupported, scope capture, read with dropped frames and resend, CSV, out-of-range read, log subscription with level filter, device info, USB-PD status / sink voltage limit / validation / hard reset, dock limit, applet list / start with arguments / params / get / set / out of range / own command, input selection, power off (soft, waiting for unplug, count-down, re-plug, cancel) |
| `test_usb_pd_policy` | USB-PD PDO decoding and selection, RDO and PDO encodings, source request evaluation |

## Troubleshooting

| Symptom | Check |
|---|---|
| Something fails on the device but nothing is logged | `log debug`; the last 16 messages since boot are replayed on subscribe |
| Random resets | `info` shows the reset cause (IWDG = watchdog not kicked, BOR = supply dip) |
| `status Ns` red in the tab bar | Port and baud; the control UART and USB CDC both accept commands |
| `Controller: failure - HAL busy` | The controller already has two requests queued; retry |
| `scope read: no finished capture known` | Run `scope status` after the capture is done, or give `ch=`, `start=`, `count=` |
| Read stalls on `link=aux` | `--aux-baud` must match the device rate; check `link status` CRC/header errors |
| `Link err crc …` grows | Electrical noise or a baud mismatch on the control link |

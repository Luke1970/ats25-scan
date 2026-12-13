# ats25-scan

A small, remote-controllable **scan firmware for the ATS25 max-Decoder II**
radio (ESP32 + Si4732 + ILI9341). It is installed **next to** the normal
H-RADIO firmware, not instead of it, and you switch between the two.

With it, a PC can tune the radio, measure signal strength (RSSI/SNR), read RDS,
run band scans and **listen to the radio** over **USB or Wi-Fi**. It can also be
controlled from a **web page or plain URLs** (frequency, AM/FM/LSB/USB,
bandwidth, gain/AGC, LNA, volume, BFO), use **H-RADIO's preset list**, show the
**battery voltage**, and go to **standby** or **sleep** remotely. `tools/scanall.py` uses this to scan
FM (64–108 MHz), LW, MW and the shortwave broadcast bands, and writes a station
list with name, band, frequency and channel number. FM names come from RDS.
AM names come from the [EiBi](http://www.eibispace.de/) schedule.

`tools/ats25gui.py` is a small desktop program to tune the radio remotely,
keep presets, browse all EiBi broadcasts (search and filter, for example what
is on air now for Europe) and listen over Wi-Fi.

H-RADIO has no remote control (its web server only serves files), and that is
why this project exists.

> **Status:** hobby project, tested on one radio (a Jstvro ATS25 max-Decoder II
> running H-RADIO 4.21 beta). Tested on that radio: scanning, RDS, FM/AM antenna
> switching, Wi-Fi control, the audio stream, the encoder button (0.7), the
> URL control with SSB (0.8), presets, battery, standby and sleep with the
> backlight off and waking with the knob (0.9). Use at your own risk, and **make a full flash
> backup first** (step 2).

## How it works

H-RADIO 4.21 uses an ESP32 partition table with two firmware slots:

| Partition | Offset   | Size     | Contents                                       |
|-----------|----------|----------|------------------------------------------------|
| nvs       | 0x9000   | 0x5000   | H-RADIO settings, **licence/activation**, Wi-Fi |
| otadata   | 0xe000   | 0x2000   | which slot boots                               |
| app0      | 0x10000  | 0x1e0000 | **H-RADIO**                                    |
| app1      | 0x1f0000 | 0x1e0000 | free, and this is where **ats25-scan** goes    |
| spiffs    | 0x3d0000 | 0x30000  | H-RADIO files (settings, presets, languages)   |

ats25-scan is written to `app1`. `otadata` decides which slot boots, and
`tools/ats25.py boot scan|hradio` switches between them. H-RADIO itself is never
overwritten.

**H-RADIO's licence and settings are left alone.** ats25-scan is plain ESP-IDF
(no Arduino) and never opens NVS:

- Bluetooth is disabled.
- Wi-Fi runs with NVS storage disabled (`nvs_enable = 0`, RAM storage).
- PHY calibration data is not stored.

The Wi-Fi name and password for ats25-scan are kept in a 4 KB block at the end
of the `app1` slot (flash address `0x3cf000`). `ats25.py nvs save|check` lets
you verify that NVS is byte-for-byte unchanged.

### Hardware notes (max-Decoder II)

These are the H-RADIO default pins (from its `setting.ini` and boot log), with
measured findings:

| Function | Pin / setting |
|---|---|
| I²C | SDA 21, SCL 22; Si4732 at address 0x63, reset on GPIO12 |
| Display (ILI9341, SPI) | MISO 19, MOSI 23, SCLK 18, CS 15, DC 2, RST 4, backlight 14 (**active low**: LOW = on); touch CS 5 |
| Encoder | A 17, B 16, switch 33 (active low) |
| Antenna switching | **FM:** GPIO25 HIGH and Si4732 GPO1 HIGH (RSSI ~15 → ~45). **AM (LW/MW/SW):** GPIO25 LOW and GPO1 LOW; otherwise RSSI is 0 on every AM frequency. The firmware sets this per mode. |
| LNA | GPIO26: HIGH on AM (about +8–10 dB), LOW on FM |
| Battery | GPIO35, divider 1:2 (4.1 V on USB power measured as 2048 mV at the pin); GPIO36 = charger input (about 1.95 V on USB, meaning unclear) |
| Audio to the ESP32 | **GPIO32** (ADC1) carries the receiver audio; GPIO39 does not. Volume 40 gives the best level without clipping |
| AM antenna capacitor | fixed at 1 (automatic antcap goes to the rail at 6143 and gives nothing) |
| SSB | Si4732 with the SSB patch: after the patch, POWER_UP sets the ERR bit but the receiver runs. `SSB_BFO` +200 lowers the received frequency by 200 Hz (measured with a 846 kHz carrier) |

## Requirements

- An ATS25 max-Decoder II with **H-RADIO 4.21** installed, with the model set to
  "max-Decoder II". `ats25.py` reads the partition table before every write
  and refuses to write if the layout is different.
- A Linux PC (macOS should work too; Windows is untested) with Python 3.9 or
  newer.
- A USB data cable. The radio uses a CH340 USB-serial chip and shows up as
  `/dev/ttyUSB0`.
- To build the firmware: [PlatformIO](https://platformio.org/) Core. It
  downloads ESP-IDF itself; tested with platform `espressif32` and ESP-IDF 6.1.

## Installation

### 1. Install the tools

```sh
git clone https://github.com/Luke1970/ats25-scan.git
cd ats25-scan
python3 -m venv ~/ats25-venv
~/ats25-venv/bin/pip install esptool pyserial platformio
```

`ats25.py` calls the `esptool` that sits next to the Python interpreter running
it. So always run it as `~/ats25-venv/bin/python tools/ats25.py ...`, or set
`ESPTOOL=/path/to/esptool`.

On Linux, your user needs access to the serial port. Add yourself to the
`dialout` group (Fedora/Debian/Ubuntu), then log out and back in:

```sh
sudo usermod -aG dialout $USER
```

Connect the radio by USB and switch it on. `ls /dev/ttyUSB*` should show the
port. If it is not `/dev/ttyUSB0`, set `ATS25_PORT=/dev/ttyUSBx`.

### 2. Make a full backup (do not skip this)

The whole 4 MB flash, including your H-RADIO licence/activation and saved Wi-Fi
passwords. **Keep this file private.**

```sh
mkdir -p ~/ats25-backup
~/ats25-venv/bin/esptool --chip esp32 --port /dev/ttyUSB0 --baud 460800 \
    read-flash 0 0x400000 ~/ats25-backup/ats25-flash-full.bin
sha256sum ~/ats25-backup/ats25-flash-full.bin > ~/ats25-backup/ats25-flash-full.bin.sha256
```

To restore everything exactly as it was:
`esptool --chip esp32 --port /dev/ttyUSB0 write-flash 0 ~/ats25-backup/ats25-flash-full.bin`

Then also save NVS separately. Later this lets you check that the scan firmware
did not change it:

```sh
~/ats25-venv/bin/python tools/ats25.py nvs save      # -> ~/ats25-backup/nvs-DATE-TIME.bin
```

(`ATS25_BACKUP=/other/dir` changes the backup directory.)

### 3. Check the partition layout

```sh
~/ats25-venv/bin/python tools/ats25.py check
```

This must end with `partition table OK (H-RADIO 4.21 layout)`. If it does not,
install H-RADIO 4.21 first. Older versions (for example 4.17) have smaller
firmware slots, and ats25-scan does not fit there.

### 4. Build the firmware

```sh
tools/get-ssb-patch.sh      # optional: LSB/USB support, see below
~/ats25-venv/bin/pio run
```

SSB on the Si4732 needs a firmware patch that is loaded into the chip at
power-up. That patch is **not part of this project** and is not covered by its
licence: it was published by Vadim Afonkin and converted to C by PU2CLR in his
[SI4735 library](https://github.com/pu2clr/SI4735), who asks that it is not
used commercially. `tools/get-ssb-patch.sh` downloads it into `src/ssb_patch.h`
(ignored by git). Without it the firmware builds without LSB/USB.

The first build downloads ESP-IDF and the toolchain (about 1–2 GB, several
minutes). The result is `.pio/build/ats25/firmware.bin`.

### 5. Write it to the app1 slot

```sh
~/ats25-venv/bin/python tools/ats25.py flash .pio/build/ats25/firmware.bin
```

This only writes from `0x1f0000` onwards. H-RADIO in `app0`, NVS and SPIFFS are
not touched.

### 6. Wi-Fi settings (optional)

Without Wi-Fi settings ats25-scan works over USB only. There are two ways to
set them:

```sh
# take the network H-RADIO is connected to, from the NVS save of step 2
~/ats25-venv/bin/python tools/ats25.py wifi from-nvs

# or enter them yourself (the password is asked for, not shown)
~/ats25-venv/bin/python tools/ats25.py wifi MyNetwork
```

The radio gets its address by DHCP, with hostname `ats25-scan` and the same MAC
address as under H-RADIO. A fixed address in your DHCP server is convenient.

### 7. Boot the scan firmware

```sh
~/ats25-venv/bin/python tools/ats25.py boot scan
```

Then switch the radio off and on, or press reset. The screen shows
**SCAN-FIRMWARE** with its Wi-Fi address and status.

Check that it answers:

```sh
~/ats25-venv/bin/python tools/ats25.py cmd info              # over USB
ATS25_HOST=192.168.1.30 ~/ats25-venv/bin/python tools/ats25.py cmd info   # over Wi-Fi
```

### 8. Back to H-RADIO

You can do this in any of three ways:

- **On the radio:** hold the encoder knob pressed for **2 seconds**.
- **Over USB or Wi-Fi:** `tools/ats25.py cmd hradio`.
- **With esptool:** `tools/ats25.py boot hradio` (USB only, also works when the
  scan firmware does not run).

To start the scan firmware again later, run `tools/ats25.py boot scan` over
USB.

Optionally, check that NVS is unchanged. Do this while you are still in the
scan firmware, because H-RADIO writes to NVS itself:

```sh
~/ats25-venv/bin/python tools/ats25.py nvs check
```

### Uninstall

`tools/ats25.py boot hradio` is enough. To also clear the slot:
`esptool --chip esp32 --port /dev/ttyUSB0 erase-region 0x1f0000 0x1e0000`.

## Usage

### Remote control and listening (desktop program)

```sh
ATS25_HOST=192.168.1.30 python3 tools/ats25gui.py
```

This needs Python 3 with tkinter (Fedora: `python3-tkinter`), and mpv or ffplay
to listen. It has the following parts:

- **At the top:** type a frequency (`102.1` = FM in MHz, `6070` = AM in kHz,
  `7074.5` = kHz with 500 Hz for SSB), step with `<<` and `>>` (step size
  10 Hz – 100 kHz, or "auto"), and see RSSI, SNR, stereo and the RDS name live.
- **Power:** On / Standby / Sleep buttons, and the battery voltage.
- **Reception:** modulation FM/AM/LSB/USB, bandwidth, attenuation ("auto" =
  AGC, 0 = maximum gain) and LNA (auto/on/off). LSB/USB need the SSB patch
  (step 4); without it those buttons are greyed out.
- **Listen:** plays the Wi-Fi audio stream in mpv. Tick "20 kHz" for better FM
  quality.
- **Presets** (`~/.config/ats25/presets.json`): on first start, these are filled
  from the newest `~/ats25-scan-*.csv`. You can add, rename and delete them;
  double-click to tune.
- **All stations (EiBi):** every entry of the EiBi schedule (needs `data/`,
  see below). You can search and sort, and filter on "on air now", "aimed at
  Europe", "broadcast only" and "in my scan". Double-click to tune.

### Web page and URL control

The scan firmware has a control page on port 80: `http://192.168.1.30/`. It
has frequency entry and step buttons (10 Hz – 100 kHz), FM/AM/LSB/USB,
bandwidth, gain (AGC or fixed attenuation), LNA, volume, BFO and an audio
player.

Every setting can also be given in a URL, so links and scripts work too
(`curl`, Home Assistant, a bookmark):

```
http://192.168.1.30/set?f=6070                 AM, 6070 kHz (mode follows the frequency)
http://192.168.1.30/set?f=102.1                FM, 102.1 MHz (below 200 = MHz)
http://192.168.1.30/set?mode=usb&f=14205.5     USB, 14205.5 kHz (sub-kHz part via the BFO)
http://192.168.1.30/set?f=846&bw=2.5&att=auto&lna=1&vol=40
http://192.168.1.30/set?p=CRI-RU-6040          H-RADIO preset by name (or number: p=12)
http://192.168.1.30/presets                    the preset list (JSON)
http://192.168.1.30/status                     JSON: mode, khz, rssi, snr, stereo, bw, att, lna, vol, bfo,
                                               preset, standby, bat (V), bat_pct, charger
http://192.168.1.30/standby                    receiver, display and LNA off; Wi-Fi stays on
http://192.168.1.30/wake                       back on (any /set does this too)
http://192.168.1.30/sleep                      deep sleep; only the encoder knob wakes it
http://192.168.1.30/cmd?c=rds+3000             any command below, plain-text answer
```

| Parameter | Values |
|---|---|
| `f` | frequency in kHz (`846`, `6070`, `7074.5`), or MHz below 200 (`102.1`); switches between FM and AM as needed |
| `mode` | `fm`, `am`, `lsb`, `usb` (applied before `f`) |
| `bw` | bandwidth in kHz, nearest filter: AM 1, 1.8, 2, 2.5, 3, 4, 6 · SSB 0.5, 1, 1.2, 2.2, 3, 4 · FM `auto`, 40, 60, 84, 110 |
| `att` | `auto` (AGC) or a fixed attenuation, 0 = maximum gain … 37 (FM 26) |
| `lna` | `1`/`0` antenna amplifier (GPIO26), `auto` = on for AM/SSB, off for FM |
| `vol` | 0–63 (40 is best for the stream) |
| `mute` | `1`/`0` |
| `bfo` | SSB fine tuning in Hz (−16000 … 16000) |
| `p` | H-RADIO preset, by name (case-insensitive) or number |

`/set` answers with the same JSON as `/status`, plus `"err"` if something was
refused. Switching to LSB/USB loads the SSB patch (about 1 s).

**Presets** come from H-RADIO's own list (`/preset.csv` in its SPIFFS
partition, edited in H-RADIO's MEMORY menu). The scan firmware mounts that
partition read-only at start-up, reads the list and unmounts it; a flash
read-back before and after showed SPIFFS and NVS byte-for-byte unchanged.

**Power.** The ATS25 has no power latch: the slide switch is the only real
"off". Instead there are two low-power states:

- **Standby**: Si4732 powered down and held in reset, LNA, display and backlight
  off, Wi-Fi in power-save. Wake it with `/wake`, any tuning command, or a
  short press on the knob.
- **Sleep**: as standby, then ESP32 deep sleep with Wi-Fi off. Only the
  encoder knob wakes it. The ESP32 restarts into the scan firmware and returns
  to the last station and settings (kept in RTC memory).

**Battery**: GPIO35 through a 1:2 divider (H-RADIO's `batteryInfoPin`). The
percentage is a rough Li-ion estimate from the voltage, and it reads high while
charging. `charger` is GPIO36 (`batteryChargePin`), reported raw.

### Listening without the program

The scan firmware serves the receiver audio as a WAV stream (16-bit mono) on
port 8000:

- `http://192.168.1.30:8000/` is a page with a player.
- `mpv http://192.168.1.30:8000/audio.wav` plays the stream directly.
- Options: `?rate=20000` (default 10000), `?gain=1-64` (default 8), `?pin=39`.

The ESP32 ADC is noisy, so expect "good AM / phone" quality. Only one listener
is served at a time; a new one takes over.

### Scanning all bands

Download the EiBi schedule for the current season into `data/`. For example,
for winter 2026/27:

```sh
mkdir -p data
curl -o data/sked-b26.csv http://www.eibispace.de/dx/sked-b26.csv
curl -o data/README.TXT http://www.eibispace.de/dx/README.TXT     # language names
```

Then run the scan:

```sh
ATS25_HOST=192.168.1.30 ~/ats25-venv/bin/python tools/scanall.py ~/scan.md
```

Add `--am` to scan LW/MW/SW only, or `--fm` to scan FM only.

This writes `~/scan.md` (a Markdown table), `~/scan.csv` and the raw AM
measurements in `~/scan-raw.txt`. Scanning all bands
takes about 15 minutes. For AM and shortwave, put the radio near a window or
outside, preferably in the evening, and away from PCs and switch-mode power
supplies.

The scan works like this:

- **FM** 64–108 MHz in 50 kHz steps (40 ms per step). For every peak it reads
  RDS for 6 s. Signals below 87.5 MHz are marked as unknown or possible
  interference.
- **LW/MW** in 9 kHz steps, and **shortwave** 120 m–11 m in 5 kHz steps (250 ms
  per step).
- A signal counts as a station when it is 6 dB above the band's median noise
  level with SNR ≥ 3. Its name comes from EiBi entries within ±2.5 kHz that are
  on air at the current UTC time. Broadcasts aimed at Europe are preferred, and
  for LW/MW only European stations are used. The language is written out in
  full (in Dutch).

### Commands

Commands are text lines, over USB at 115200 baud or over TCP port 2525 (for
example `nc 192.168.1.30 2525`). `ats25.py term` gives an interactive prompt.

| Command | Reply / effect |
|---|---|
| `fm` / `am` / `lsb` / `usb` | switch mode (powers up the Si4732; SSB loads the patch) |
| `t <f>` | tune; FM in 10 kHz units (`10210` = 102.1 MHz), AM in kHz |
| `f <kHz\|MHz>` | tune like the URL `f=`, switching FM/AM as needed |
| `bw <kHz\|auto>`, `att <0-37\|auto>`, `lna <0\|1\|auto>`, `bfo <Hz>` | as the URL parameters |
| `presets`, `p <n\|name>` | list the H-RADIO presets (`PRESET n mode kHz name`), tune one |
| `bat` | `OK bat <V> <pct>% charger <V> (pin <mV>)` |
| `standby`, `wake`, `sleep` | power states, see above |
| `q` | `Q freq rssi snr [mult stereo offset]` |
| `scan <from> <to> <step> [dwell_ms]` | one `S freq rssi snr ...` line per step, then `END n`; any input aborts |
| `rds [ms]` | `RDS freq PI PTY complete "PS"` |
| `vol <0-63>`, `mute <0\|1>` | audio |
| `pin <n> <0\|1\|z>` | set a GPIO (only 13, 14, 25, 26, 27) |
| `i2cscan`, `info` | diagnostics |
| `raw <nresp> <hex...>` | raw Si4732 command (AN332) |
| `wifi off\|on\|ps0-2` | Wi-Fi off/on, power-save mode |
| `audio [32\|39] [ms]` | `AUDIO pin n rate min max mean p-p`: measure the audio input |
| `hradio` | select H-RADIO and reboot |
| `help` | this list |

Only one TCP client is served at a time. A new connection takes over from an
old one. Dead connections are dropped by TCP keepalive (about 35 s), and idle
ones after 10 minutes.

## Files

| Path | What |
|---|---|
| `src/main.c` | firmware: Si4732 driver (FM/AM/SSB), commands, Wi-Fi, TCP and HTTP control, encoder button |
| `src/display.c`, `display.h` | minimal ILI9341 driver for the status screen |
| `src/audio.c`, `audio.h` | ADC sampling (DMA, 20 kHz) and the HTTP WAV stream |
| `src/font.h` | 8×16 bitmap font, generated by `tools/mkfont.py` |
| `tools/ats25.py` | flash/boot/NVS/Wi-Fi helper and command client |
| `tools/scanall.py` | full band scan → station list |
| `tools/ats25gui.py` | desktop program: remote control, presets, EiBi list, listening |
| `tools/mkfont.py` | regenerates `src/font.h` (needs Pillow) |
| `tools/get-ssb-patch.sh` | downloads the SSB patch into `src/ssb_patch.h` (not included, see step 4) |
| `sdkconfig.defaults` | ESP-IDF settings (no Bluetooth, no NVS use by Wi-Fi) |

## Not included

This project contains no H-RADIO code and does not touch its activation in any
way. It also does not contain the Si473x SSB patch (see step 4). H-RADIO is made by its own authors (harduino.ru) and must be obtained and
activated through them.

## Licence

MIT, see [LICENSE](LICENSE). The bitmap font in `src/font.h` is rendered from
Liberation Mono Bold (SIL Open Font License 1.1).

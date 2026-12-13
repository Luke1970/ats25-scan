# ats25-scan

A small, remote-controllable **scan firmware for the ATS25 max-Decoder II**
radio (ESP32 + Si4732 + ILI9341). It is installed **next to** the normal
H-RADIO firmware, not instead of it, and you switch between the two.

With it, a PC can tune the radio, measure signal strength (RSSI/SNR), read RDS,
run band scans and **listen to the radio** over **USB or Wi-Fi**. `tools/scanall.py` uses this to scan
FM (64–108 MHz), LW, MW and the shortwave broadcast bands, and writes a station
list with name, band, frequency and channel number. FM names come from RDS.
AM names come from the [EiBi](http://www.eibispace.de/) schedule.

`tools/ats25gui.py` is a small desktop program to tune the radio remotely,
keep presets, browse all EiBi broadcasts (search and filter, for example what
is on air now for Europe) and listen over Wi-Fi.

H-RADIO has no remote control (its web server only serves files), and that is
why this project exists.

> **Status:** hobby project, tested on one radio (a Jstvro ATS25 max-Decoder II
> running H-RADIO 4.21 beta). Version 0.7 has been tested on that radio: scanning,
> RDS, FM/AM antenna switching, Wi-Fi control and the audio stream. The status
> screen and the encoder button have **not been checked on the radio yet**. Use
> at your own risk, and **make a full flash backup first** (step 2).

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
| Display (ILI9341, SPI) | MISO 19, MOSI 23, SCLK 18, CS 15, DC 2, RST 4, backlight 14; touch CS 5 |
| Encoder | A 17, B 16, switch 33 (active low) |
| Antenna switching | **FM:** GPIO25 HIGH and Si4732 GPO1 HIGH (RSSI ~15 → ~45). **AM (LW/MW/SW):** GPIO25 LOW and GPO1 LOW; otherwise RSSI is 0 on every AM frequency. The firmware sets this per mode. |
| LNA | GPIO26: HIGH on AM (about +8–10 dB), LOW on FM |
| Audio to the ESP32 | **GPIO32** (ADC1) carries the receiver audio; GPIO39 does not. Volume 40 gives the best level without clipping |
| AM antenna capacitor | fixed at 1 (automatic antcap goes to the rail at 6143 and gives nothing) |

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
~/ats25-venv/bin/pio run
```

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

- **At the top:** type a frequency (`102.1` = FM in MHz, `6070` = AM in kHz),
  step with `<<` and `>>`, and see RSSI, SNR, stereo and the RDS name live.
- **Listen:** plays the Wi-Fi audio stream in mpv. Tick "20 kHz" for better FM
  quality.
- **Presets** (`~/.config/ats25/presets.json`): on first start, these are filled
  from the newest `~/ats25-scan-*.csv`. You can add, rename and delete them;
  double-click to tune.
- **All stations (EiBi):** every entry of the EiBi schedule (needs `data/`,
  see below). You can search and sort, and filter on "on air now", "aimed at
  Europe", "broadcast only" and "in my scan". Double-click to tune.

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
| `fm` / `am` | power up the Si4732 in FM or AM mode |
| `t <f>` | tune; FM in 10 kHz units (`10210` = 102.1 MHz), AM in kHz |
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
| `src/main.c` | firmware: Si4732 driver, commands, Wi-Fi, TCP server, encoder button |
| `src/display.c`, `display.h` | minimal ILI9341 driver for the status screen |
| `src/audio.c`, `audio.h` | ADC sampling (DMA, 20 kHz) and the HTTP WAV stream |
| `src/font.h` | 8×16 bitmap font, generated by `tools/mkfont.py` |
| `tools/ats25.py` | flash/boot/NVS/Wi-Fi helper and command client |
| `tools/scanall.py` | full band scan → station list |
| `tools/ats25gui.py` | desktop program: remote control, presets, EiBi list, listening |
| `tools/mkfont.py` | regenerates `src/font.h` (needs Pillow) |
| `sdkconfig.defaults` | ESP-IDF settings (no Bluetooth, no NVS use by Wi-Fi) |

## Not included

This project contains no H-RADIO code and does not touch its activation in any
way. H-RADIO is made by its own authors (harduino.ru) and must be obtained and
activated through them.

## Licence

MIT, see [LICENSE](LICENSE). The bitmap font in `src/font.h` is rendered from
Liberation Mono Bold (SIL Open Font License 1.1).

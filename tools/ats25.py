#!/usr/bin/env python3
"""ats25.py - helper for the ATS25 max-Decoder II scan firmware.

  ats25.py check                read the partition table and check it is the H-RADIO 4.21 layout
  ats25.py flash FIRMWARE.bin   write the scan firmware into the app1 slot (0x1f0000)
  ats25.py boot scan|hradio     select which firmware boots (writes otadata at 0xe000)
  ats25.py nvs save|check       save H-RADIO's NVS (licence, Wi-Fi) / compare with the last save
  ats25.py wifi from-nvs [FILE] Wi-Fi settings for the scan firmware, taken from an NVS save
  ats25.py wifi SSID            same, password asked on the terminal
  ats25.py cmd LINE [LINE...]   send commands to the scan firmware and print the replies
  ats25.py term                 simple terminal (Ctrl-C to quit)

cmd and term use Wi-Fi when ATS25_HOST is set (e.g. ATS25_HOST=192.168.1.30),
otherwise USB (ATS25_PORT, default /dev/ttyUSB0).  flash, boot, nvs and wifi
always use USB, and refuse to write unless the partition table is the
H-RADIO 4.21 layout (otadata 0xe000, app0 0x10000, app1 0x1f0000, 0x1e0000 each).  Needs esptool and pyserial; run it with the Python that has
esptool installed, or set ESPTOOL to the esptool command.
"""
import getpass
import glob
import os
import socket
import struct
import subprocess
import sys
import tempfile
import time
import zlib

PORT = os.environ.get("ATS25_PORT", "/dev/ttyUSB0")
HOST = os.environ.get("ATS25_HOST", "")
TCP_PORT = 2525
ESPTOOL = os.environ.get("ESPTOOL", os.path.join(os.path.dirname(sys.executable), "esptool"))
BACKUP = os.environ.get("ATS25_BACKUP", os.path.expanduser("~/ats25-backup"))

OTADATA = 0xE000
APP1 = 0x1F0000
APP1_SIZE = 0x1E0000
WCFG = 0x1DF000                     # Wi-Fi block: last 4 KB of app1 (offset in the slot)
NVS, NVS_SIZE = 0x9000, 0x5000
FINAL = ("OK", "ERR", "END", "Q ", "RDS ", "I2C", "ABORT", "INFO mode=", "RAW", "AUDIO")


def esptool(*args):
    cmd = [ESPTOOL, "--chip", "esp32", "--port", PORT, "--baud", "460800", *args]
    print("+", " ".join(cmd), file=sys.stderr)
    subprocess.run(cmd, check=True)


EXPECTED = {  # label: (type, subtype, offset, size)
    "otadata": (1, 0x00, OTADATA, 0x2000),
    "app0": (0, 0x10, 0x10000, APP1_SIZE),
    "app1": (0, 0x11, APP1, APP1_SIZE),
}


def check_layout(verbose=False):
    """Read the partition table at 0x8000 and verify the H-RADIO 4.21 layout."""
    fd, name = tempfile.mkstemp(prefix="ats25-pt-", suffix=".bin")
    os.close(fd)
    esptool("read-flash", "0x8000", "0xc00", name)
    data = open(name, "rb").read()
    os.unlink(name)
    found = {}
    for i in range(0, len(data), 32):
        e = data[i:i + 32]
        if e[:2] != b"\xaa\x50":
            break
        ptype, sub, off, size = e[2], e[3], *struct.unpack("<II", e[4:12])
        label = e[12:28].split(b"\0")[0].decode(errors="replace")
        found[label] = (ptype, sub, off, size)
        if verbose:
            print(f"  {label:10} type {ptype} subtype 0x{sub:02x} offset 0x{off:06x} size 0x{size:06x}")
    bad = [k for k, v in EXPECTED.items() if found.get(k) != v]
    if bad:
        sys.exit("partition table is not the H-RADIO 4.21 layout (" + ", ".join(bad) +
                 " differ); nothing written.  Install H-RADIO 4.21 first.")
    print("partition table OK (H-RADIO 4.21 layout)")


def otadata(seq):
    """otadata with one entry: seq 1 boots app0 (H-RADIO), seq 2 boots app1."""
    entry = struct.pack("<I", seq) + b"\xff" * 20 + b"\xff\xff\xff\xff"
    entry += struct.pack("<I", zlib.crc32(struct.pack("<I", seq), 0xFFFFFFFF))
    # second sector: an invalid entry, exactly as in H-RADIO's own boot.bin
    second = b"\x00\x00\x00\x00" + b"\xff" * (0x1000 - 4)
    return entry + b"\xff" * (0x1000 - len(entry)) + second


def write_tmp(data):
    f = tempfile.NamedTemporaryFile(prefix="ats25-", suffix=".bin", delete=False)
    f.write(data)
    f.close()
    return f.name


# ------------------------------------------------------------------ NVS

def nvs_save():
    os.makedirs(BACKUP, exist_ok=True)
    name = os.path.join(BACKUP, time.strftime("nvs-%Y%m%d-%H%M%S.bin"))
    esptool("read-flash", hex(NVS), hex(NVS_SIZE), name)
    print("saved", name)
    return name


def nvs_check():
    saves = sorted(glob.glob(os.path.join(BACKUP, "nvs-*.bin")))
    if not saves:
        sys.exit("no NVS save yet; run: ats25.py nvs save")
    now = write_tmp(b"")
    esptool("read-flash", hex(NVS), hex(NVS_SIZE), now)
    same = open(now, "rb").read() == open(saves[-1], "rb").read()
    os.unlink(now)
    if same:
        print("NVS unchanged since", os.path.basename(saves[-1]))
    else:
        print("NVS CHANGED since", os.path.basename(saves[-1]))
    return same


def nvs_values(path, keys):
    """Return {key: bytes} for blob/string entries with these keys (latest page wins)."""
    d = open(path, "rb").read()
    pages = []
    for p in range(0, len(d), 4096):
        state, seq = struct.unpack("<II", d[p:p + 8])
        if state not in (0xFFFFFFFF, 0):
            pages.append((seq, p))
    found = {}
    for _, p in sorted(pages):
        pg = d[p:p + 4096]
        i = 0
        while i < 126:
            st = (pg[32 + i // 4] >> ((i % 4) * 2)) & 3
            e = pg[64 + i * 32:96 + i * 32]
            span = max(e[2], 1)
            if st == 2:                                   # written
                key = e[8:24].split(b"\0")[0].decode("latin1")
                if key in keys and e[1] in (0x21, 0x41, 0x42):
                    size = struct.unpack("<H", e[24:26])[0]
                    found[key] = pg[96 + i * 32:96 + i * 32 + size]
            i += span
    return found


# ------------------------------------------------------------------ Wi-Fi

def wifi_block(ssid, pw):
    if not 0 < len(ssid) <= 32 or len(pw) > 64:
        sys.exit("SSID 1-32 bytes, password at most 64 bytes")
    blk = b"A25W" + ssid.ljust(33, b"\0") + pw.ljust(65, b"\0")
    return blk + b"\xff" * (0x1000 - len(blk))


def wifi_from_nvs(path):
    v = nvs_values(path, ("sta.ssid", "sta.pswd"))
    if "sta.ssid" not in v or "sta.pswd" not in v:
        sys.exit("no Wi-Fi settings found in " + path)
    n = struct.unpack("<I", v["sta.ssid"][:4])[0]
    return v["sta.ssid"][4:4 + n], v["sta.pswd"].split(b"\0")[0]


# ------------------------------------------------------------------ talking to the firmware

class Link:
    """Line-based connection over USB serial or TCP."""

    def __init__(self):
        if HOST:
            self.sock = socket.create_connection((HOST, TCP_PORT), timeout=10)
            self.sock.settimeout(0.2)
            self.buf = b""
            self.readline()                     # READY banner
        else:
            import serial
            s = serial.Serial()
            s.port, s.baudrate, s.timeout = PORT, 115200, 0.2
            s.dtr = s.rts = False               # do not reset the ESP32 when opening
            s.open()
            self.ser = s

    def write(self, line):
        data = (line + "\n").encode()
        if HOST:
            self.sock.sendall(data)
        else:
            self.ser.reset_input_buffer()
            self.ser.write(data)

    def readline(self):
        if not HOST:
            return self.ser.readline().decode(errors="replace").strip()
        while b"\n" not in self.buf:
            try:
                chunk = self.sock.recv(4096)
            except socket.timeout:
                return ""
            if not chunk:
                return ""
            self.buf += chunk
        line, self.buf = self.buf.split(b"\n", 1)
        return line.decode(errors="replace").strip()

    def cmd(self, line, timeout=10.0, show=True):
        """Send one command; return its reply lines (up to the final one)."""
        self.write(line)
        lines, end = [], time.time() + timeout
        while time.time() < end:
            r = self.readline()
            if not r:
                continue
            if show:
                print(r)
            lines.append(r)
            end = time.time() + timeout
            if r.startswith(FINAL):
                break
        return lines


def main():
    a = sys.argv[1:]
    if not a:
        sys.exit(__doc__)
    if a[0] == "check":
        check_layout(verbose=True)
    elif a[0] == "flash" and len(a) == 2:
        data = open(a[1], "rb").read()
        if data[:1] != b"\xe9" or len(data) > WCFG:
            sys.exit("not an ESP32 app image, or too big for app1")
        check_layout()
        esptool("write-flash", hex(APP1), a[1])
    elif a[0] == "boot" and len(a) == 2 and a[1] in ("scan", "hradio"):
        check_layout()
        name = write_tmp(otadata(2 if a[1] == "scan" else 1))
        esptool("write-flash", hex(OTADATA), name)
        os.unlink(name)
    elif a[0] == "nvs" and len(a) == 2 and a[1] in ("save", "check"):
        nvs_save() if a[1] == "save" else sys.exit(0 if nvs_check() else 1)
    elif a[0] == "wifi" and len(a) >= 2:
        if a[1] == "from-nvs":
            path = a[2] if len(a) > 2 else sorted(glob.glob(os.path.join(BACKUP, "nvs-*.bin")))[-1]
            ssid, pw = wifi_from_nvs(path)
            print("Wi-Fi network from", os.path.basename(path) + ":", ssid.decode(errors="replace"))
        else:
            ssid, pw = a[1].encode(), getpass.getpass("Wi-Fi password: ").encode()
        check_layout()
        name = write_tmp(wifi_block(ssid, pw))
        esptool("write-flash", hex(APP1 + WCFG), name)
        os.unlink(name)
    elif a[0] == "cmd" and len(a) >= 2:
        link = Link()
        for line in a[1:]:
            link.cmd(line, timeout=600 if line.startswith("scan") else 10)
    elif a[0] == "term":
        link = Link()
        try:
            while True:
                link.cmd(input("> "))
        except (KeyboardInterrupt, EOFError):
            print()
    else:
        sys.exit(__doc__)


if __name__ == "__main__":
    main()

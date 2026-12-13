#!/usr/bin/env python3
"""ats25gui.py - remote control and listening for the ATS25 scan firmware (Wi-Fi).

  ATS25_HOST=192.168.1.30 ats25gui.py

Tune by frequency, step up/down, choose FM/AM/LSB/USB, bandwidth, gain (AGC or
fixed attenuation) and LNA, see RSSI/SNR/RDS live, keep a preset list,
browse the broadcasts that are on air now for Europe (EiBi schedule), and
listen to the radio over Wi-Fi (audio stream played with mpv, or ffplay).

Presets: ~/.config/ats25/presets.json; on first start it is filled from the
newest station list made by scanall.py (~/ats25-scan-*.csv).
Needs Python 3 with tkinter, and mpv or ffplay for listening.
"""
import csv
import datetime
import glob
import json
import os
import queue
import shutil
import socket
import subprocess
import sys
import threading
import tkinter as tk
from tkinter import messagebox, simpledialog, ttk

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import scanall  # noqa: E402  (EiBi loading and language names)

HOST = os.environ.get("ATS25_HOST", "192.168.1.30")
CTRL_PORT, AUDIO_PORT = 2525, 8000
FINAL = ("OK", "ERR", "END", "Q ", "RDS ", "I2C", "ABORT", "INFO mode=", "RAW", "AUDIO")
CONF = os.path.expanduser("~/.config/ats25")
PRESETS = os.path.join(CONF, "presets.json")
EU_TARGETS = {"Eu", "WEu", "NEu", "SEu", "CEu", "EEu"} | scanall.EUROPE


# ------------------------------------------------------------------ radio link

class Radio:
    """Line protocol on TCP 2525, run from one worker thread."""

    def __init__(self):
        self.sock = None
        self.buf = b""
        self.jobs = queue.Queue()
        self.results = queue.Queue()
        threading.Thread(target=self._worker, daemon=True).start()

    def _connect(self):
        self.sock = socket.create_connection((HOST, CTRL_PORT), timeout=10)
        self.buf = b""
        self._readline(5)                       # READY line

    def _readline(self, timeout):
        self.sock.settimeout(timeout)
        while b"\n" not in self.buf:
            d = self.sock.recv(4096)
            if not d:
                raise ConnectionError("connection closed")
            self.buf += d
        line, self.buf = self.buf.split(b"\n", 1)
        return line.decode(errors="replace").strip()

    def _cmd(self, line, timeout):
        if self.sock is None:
            self._connect()
        self.sock.sendall(line.encode() + b"\n")
        lines = []
        while True:
            r = self._readline(timeout)
            if not r:
                continue
            lines.append(r)
            if r.startswith(FINAL):
                return lines

    def _worker(self):
        while True:
            line, timeout, tag = self.jobs.get()
            try:
                self.results.put((tag, self._cmd(line, timeout)))
            except (OSError, ConnectionError) as e:
                if self.sock:
                    self.sock.close()
                self.sock = None
                self.results.put(("error", [str(e)]))

    def send(self, line, tag=None, timeout=10):
        self.jobs.put((line, timeout, tag or line.split()[0]))

    def busy(self):
        return not self.jobs.empty()


# ------------------------------------------------------------------ helpers

MODES = ("FM", "AM", "LSB", "USB")
BW = {"FM": ["auto", "40", "60", "84", "110"], "AM": ["1", "1.8", "2", "2.5", "3", "4", "6"],
      "LSB": ["0.5", "1", "1.2", "2.2", "3", "4"], "USB": ["0.5", "1", "1.2", "2.2", "3", "4"]}
STEPS = {"auto": None, "10 Hz": 0.01, "100 Hz": 0.1, "500 Hz": 0.5, "1 kHz": 1, "5 kHz": 5, "9 kHz": 9,
         "10 kHz": 10, "50 kHz": 50, "100 kHz": 100}


def parse_khz(text):
    """'102.1' / '102,1 MHz' -> 102100.0 (FM); '6070' -> 6070.0; '7074.5' -> 7074.5 (kHz)."""
    t = text.strip().lower().replace(",", ".")
    mhz = "mhz" in t
    t = t.replace("mhz", "").replace("khz", "").strip()
    v = float(t)
    if mhz or v < 200:
        v *= 1000
    if 64000 <= v <= 108000 or 149 <= v <= 30000:
        return v
    raise ValueError("149-30000 kHz of 64-108 MHz")


def is_fm(khz):
    return 64000 <= khz <= 108000


def fmt_khz(mode, khz):
    if mode == "FM":
        return f"{khz / 1000:.2f} MHz"
    if mode in ("LSB", "USB"):
        return f"{khz:.2f} kHz {mode}"
    return f"{khz:g} kHz"


def preset_tuning(p):
    """(mode, kHz) of a preset; old presets have band FM (10 kHz units) or AM (kHz)."""
    if "khz" in p:
        return p["band"], p["khz"]
    return p["band"], p["freq"] * 10 if p["band"] == "FM" else p["freq"]


def parse_freq(text):
    """'102.1' or '102,1 MHz' -> ('FM', 10210); '6070' or '6070 kHz' -> ('AM', 6070)."""
    t = text.strip().lower().replace(",", ".").replace("mhz", "").replace("khz", "").strip()
    v = float(t)
    if "." in t and v < 200 or 64 <= v <= 108:
        f = int(round(v * 100))
        if not 6400 <= f <= 10800:
            raise ValueError("FM 64-108 MHz")
        return "FM", f
    f = int(round(v))
    if not 149 <= f <= 30000:
        raise ValueError("AM 149-30000 kHz")
    return "AM", f


def in_bc_band(khz):
    """Shortwave broadcast bands (scanall.AM_BANDS); utility stations are left out."""
    return any(f0 - 5 <= khz <= f1 + 5 for name, f0, f1, _st in scanall.AM_BANDS if f0 >= 2300)


def fmt_freq(band, f):
    return f"{f / 100:.2f} MHz" if band == "FM" else f"{f} kHz"


def load_presets():
    if os.path.exists(PRESETS):
        return json.load(open(PRESETS))
    presets = []
    scans = sorted(glob.glob(os.path.expanduser("~/ats25-scan-*.csv")))
    if scans:
        for r in csv.DictReader(open(scans[-1])):
            try:
                band, f = parse_freq(r["frequentie"])
            except (ValueError, KeyError):
                continue
            name = r["naam"] if r["naam"] != "onbekend" else ""
            presets.append({"name": name or fmt_freq(band, f), "band": band, "freq": f,
                            "group": r["band"], "note": r.get("opmerking", "")})
    save_presets(presets)
    return presets


def save_presets(presets):
    os.makedirs(CONF, exist_ok=True)
    json.dump(presets, open(PRESETS, "w"), indent=1, ensure_ascii=False)


# ------------------------------------------------------------------ GUI

class App:
    def __init__(self, root):
        self.root = root
        self.radio = Radio()
        self.mode, self.khz = "FM", 100000.0
        self.has_ssb = True
        self.player = None
        self.presets = load_presets()
        self.sched = scanall.load_eibi()
        scanall.LANG.update(scanall.load_languages())
        self.found = {preset_tuning(p)[1] for p in self.presets if preset_tuning(p)[0] != "FM"}

        root.title(f"ATS25 - {HOST}")
        root.geometry("1000x660")
        top = ttk.Frame(root, padding=8)
        top.pack(fill="x")

        self.freq_var = tk.StringVar(value="100.00")
        ttk.Label(top, text="Frequentie:").pack(side="left")
        e = ttk.Entry(top, textvariable=self.freq_var, width=10, font=("TkDefaultFont", 14))
        e.pack(side="left", padx=4)
        e.bind("<Return>", lambda _e: self.tune_text())
        ttk.Button(top, text="Afstemmen", command=self.tune_text).pack(side="left")
        ttk.Button(top, text="<<", width=3, command=lambda: self.step(-1)).pack(side="left", padx=(12, 0))
        ttk.Button(top, text=">>", width=3, command=lambda: self.step(1)).pack(side="left")
        self.listen_btn = ttk.Button(top, text="Luisteren", command=self.toggle_listen)
        self.listen_btn.pack(side="right")
        self.hifi = tk.BooleanVar(value=False)
        ttk.Checkbutton(top, text="20 kHz", variable=self.hifi).pack(side="right", padx=6)

        mid = ttk.Frame(root, padding=(8, 0))
        mid.pack(fill="x")
        self.now_lbl = ttk.Label(mid, text="-", font=("TkDefaultFont", 18, "bold"))
        self.now_lbl.pack(side="left")
        self.rds_lbl = ttk.Label(mid, text="", font=("TkDefaultFont", 18))
        self.rds_lbl.pack(side="left", padx=16)
        self.sig_lbl = ttk.Label(mid, text="", font=("TkFixedFont", 12))
        self.sig_lbl.pack(side="right")

        vol = ttk.Frame(root, padding=(8, 4))
        vol.pack(fill="x")
        ttk.Label(vol, text="Volume (40 = goed niveau voor de stream):").pack(side="left")
        self.vol = tk.IntVar(value=40)
        s = ttk.Scale(vol, from_=0, to=63, variable=self.vol, length=250,
                      command=lambda _v: self.vol_lbl.config(text=str(self.vol.get())))
        s.pack(side="left", padx=6)
        s.bind("<ButtonRelease-1>", lambda _e: self.radio.send(f"vol {self.vol.get()}"))
        self.vol_lbl = ttk.Label(vol, text="40", width=3)
        self.vol_lbl.pack(side="left")
        ttk.Label(vol, text="Stap:").pack(side="left", padx=(16, 2))
        self.step_var = tk.StringVar(value="auto")
        ttk.Combobox(vol, textvariable=self.step_var, values=list(STEPS), width=8,
                     state="readonly").pack(side="left")
        self.status = ttk.Label(vol, text="verbinden...", foreground="gray")
        self.status.pack(side="right")
        self.bat_lbl = ttk.Label(vol, text="")
        self.bat_lbl.pack(side="right", padx=8)

        pw = ttk.Frame(root, padding=(8, 2))
        pw.pack(fill="x")
        ttk.Button(pw, text="Aan", command=lambda: self.power("wake")).pack(side="left")
        ttk.Button(pw, text="Stand-by", command=lambda: self.power("standby")).pack(side="left", padx=4)
        ttk.Button(pw, text="Slapen", command=lambda: self.power("sleep")).pack(side="left")
        ttk.Label(pw, text="stand-by: wifi blijft aan, 'Aan' of afstemmen maakt wakker · "
                  "slapen: zuiniger, alleen de draaiknop maakt wakker", foreground="gray").pack(side="left", padx=8)

        rx = ttk.Frame(root, padding=(8, 2))
        rx.pack(fill="x")
        ttk.Label(rx, text="Modulatie:").pack(side="left")
        self.mode_var = tk.StringVar(value="FM")
        self.mode_btns = {}
        for m in MODES:
            b = ttk.Radiobutton(rx, text=m, value=m, variable=self.mode_var,
                                command=lambda m=m: self.set_mode(m))
            b.pack(side="left", padx=2)
            self.mode_btns[m] = b
        ttk.Label(rx, text="Bandbreedte (kHz):").pack(side="left", padx=(16, 2))
        self.bw_var = tk.StringVar()
        self.bw_box = ttk.Combobox(rx, textvariable=self.bw_var, values=BW["FM"], width=5, state="readonly")
        self.bw_box.pack(side="left")
        self.bw_box.bind("<<ComboboxSelected>>", lambda _e: self.radio.send(f"bw {self.bw_var.get()}", "bw"))
        ttk.Label(rx, text="Verzwakking:").pack(side="left", padx=(16, 2))
        self.att_var = tk.StringVar(value="auto")
        a = ttk.Combobox(rx, textvariable=self.att_var, values=["auto"] + [str(i) for i in range(38)],
                         width=5, state="readonly")
        a.pack(side="left")
        a.bind("<<ComboboxSelected>>", lambda _e: self.radio.send(f"att {self.att_var.get()}", "att"))
        ttk.Label(rx, text="(auto = AGC, 0 = max. versterking)", foreground="gray").pack(side="left", padx=2)
        ttk.Label(rx, text="LNA:").pack(side="left", padx=(16, 2))
        self.lna_var = tk.StringVar(value="auto")
        n = ttk.Combobox(rx, textvariable=self.lna_var, values=["auto", "aan", "uit"], width=5, state="readonly")
        n.pack(side="left")
        n.bind("<<ComboboxSelected>>", lambda _e: self.radio.send(
            "lna " + {"aan": "1", "uit": "0"}.get(self.lna_var.get(), "auto"), "lna"))

        nb = ttk.Notebook(root)
        nb.pack(fill="both", expand=True, padx=8, pady=8)
        nb.add(self._presets_tab(nb), text="Zenderlijst")
        nb.add(self._eibi_tab(nb), text="Alle zenders (EiBi)")

        self.radio.send("info", "info")
        self.radio.send(f"vol {self.vol.get()}")
        self.radio.send("bat", "bat")
        root.after(100, self.poll_results)
        root.after(1500, self.poll_signal)
        root.after(60000, self.refresh_eibi_timer)
        root.protocol("WM_DELETE_WINDOW", self.quit)

    # ---- tabs
    def _tree(self, parent, cols, widths):
        f = ttk.Frame(parent)
        t = ttk.Treeview(f, columns=cols, show="headings", selectmode="browse")
        for c, w in zip(cols, widths):
            t.heading(c, text=c)
            t.column(c, width=w, anchor="w")
        sb = ttk.Scrollbar(f, orient="vertical", command=t.yview)
        t.configure(yscrollcommand=sb.set)
        t.pack(side="left", fill="both", expand=True)
        sb.pack(side="right", fill="y")
        return f, t

    def _presets_tab(self, nb):
        tab = ttk.Frame(nb, padding=4)
        f, self.ptree = self._tree(tab, ("Naam", "Band", "Frequentie", "Opmerking"), (260, 60, 110, 380))
        f.pack(fill="both", expand=True)
        self.ptree.bind("<Double-1>", lambda _e: self.tune_preset())
        b = ttk.Frame(tab)
        b.pack(fill="x", pady=4)
        ttk.Button(b, text="Afstemmen", command=self.tune_preset).pack(side="left")
        ttk.Button(b, text="Huidige zender toevoegen", command=self.add_preset).pack(side="left", padx=6)
        ttk.Button(b, text="Hernoemen", command=self.rename_preset).pack(side="left")
        ttk.Button(b, text="Verwijderen", command=self.delete_preset).pack(side="left", padx=6)
        self.fill_presets()
        return tab

    def _eibi_tab(self, nb):
        tab = ttk.Frame(nb, padding=4)
        opt = ttk.Frame(tab)
        opt.pack(fill="x")
        ttk.Label(opt, text="Zoeken:").pack(side="left")
        self.search = tk.StringVar()
        e = ttk.Entry(opt, textvariable=self.search, width=22)
        e.pack(side="left", padx=4)
        e.bind("<KeyRelease>", lambda _e: self.fill_eibi())
        self.only_now = tk.BooleanVar(value=False)
        self.only_eu = tk.BooleanVar(value=False)
        self.only_bc = tk.BooleanVar(value=False)
        self.only_found = tk.BooleanVar(value=False)
        for text, var in (("nu in de lucht", self.only_now), ("gericht op Europa", self.only_eu),
                          ("alleen omroep (geen dienstzenders)", self.only_bc),
                          ("in mijn scan", self.only_found)):
            ttk.Checkbutton(opt, text=text, variable=var, command=self.fill_eibi).pack(side="left", padx=4)
        self.eibi_lbl = ttk.Label(tab, text="")
        self.eibi_lbl.pack(anchor="w")
        cols = ("kHz", "Zender", "Taal", "Land", "Doelgebied", "Tijd (UTC)", "Dagen", "Nu", "Scan")
        f, self.etree = self._tree(tab, cols, (70, 240, 140, 50, 80, 90, 60, 40, 45))
        for c in cols:
            self.etree.heading(c, text=c, command=lambda c=c: self.sort_eibi(c))
        f.pack(fill="both", expand=True)
        self.etree.bind("<Double-1>", lambda _e: self.tune_eibi())
        ttk.Button(tab, text="Afstemmen", command=self.tune_eibi).pack(anchor="w", pady=4)
        self.eibi_sort = ("kHz", False)
        self.fill_eibi()
        return tab

    def sort_eibi(self, col):
        rev = self.eibi_sort == (col, False)
        self.eibi_sort = (col, rev)
        self.fill_eibi()

    def fill_eibi(self):
        now = datetime.datetime.now(datetime.timezone.utc)
        t = now.hour * 100 + now.minute
        q = self.search.get().strip().lower()
        rows, seen = [], set()
        for khz, t0, t1, days, itu, station, lang, target in self.sched:
            on = scanall.on_air(t0, t1, t)
            if self.only_now.get() and not on:
                continue
            if self.only_eu.get() and target not in EU_TARGETS:
                continue
            if self.only_bc.get() and (lang.startswith("-") or not (in_bc_band(khz) or 148 <= khz <= 1710)):
                continue
            found = any(abs(khz - f) <= 2.5 for f in self.found)
            if self.only_found.get() and not found:
                continue
            ltxt = scanall.lang_text(lang)
            if q and q not in f"{khz:g} {station} {ltxt} {itu} {target}".lower():
                continue
            row = (khz, station, ltxt, itu, target, f"{t0:04d}-{t1:04d}", days, "ja" if on else "",
                   "ja" if found else "")
            if row not in seen:
                seen.add(row)
                rows.append(row)
        col, rev = self.eibi_sort
        i = self.etree["columns"].index(col)
        rows.sort(key=lambda r: (r[i], r[0]), reverse=rev)
        self.etree.delete(*self.etree.get_children())
        for r in rows:
            self.etree.insert("", "end", values=(f"{r[0]:g}",) + r[1:])
        src = "geen EiBi-bestand in data/ (zie README)" if not self.sched else \
            f"{len(rows)} van {len(self.sched)} regels uit EiBi, {now:%H:%M} UTC"
        self.eibi_lbl.config(text=src)

    def refresh_eibi_timer(self):
        self.fill_eibi()
        self.root.after(60000, self.refresh_eibi_timer)

    # ---- tuning
    def tune(self, mode, khz):
        """Tune; the firmware switches FM/AM itself when the frequency needs it."""
        if is_fm(khz):
            mode = "FM"
        elif mode == "FM":
            mode = "AM"
        self.standby = False                    # tuning wakes the radio
        changed = mode != self.mode
        if changed:
            self.radio.send(mode.lower(), "mode", timeout=15)
        self.mode, self.khz = mode, round(khz, 3)
        self.mode_var.set(mode)
        self.show_freq()
        self.rds_lbl.config(text="")
        self.radio.send(f"f {self.khz:g}", "q")
        if changed:
            self.radio.send("info", "info")     # after tuning, so it reports the new frequency
        if mode == "FM":
            self.radio.send("rds 4000", "rds", timeout=10)
        if self.player and self.hifi.get() != self.player_hifi:
            self.start_player()

    def show_freq(self):
        self.now_lbl.config(text="stand-by" if getattr(self, "standby", False) else fmt_khz(self.mode, self.khz))
        if self.mode == "FM":
            self.freq_var.set(f"{self.khz / 1000:.2f}")
        else:
            self.freq_var.set(f"{self.khz:g}")
        self.bw_box.config(values=BW[self.mode])

    def set_mode(self, mode):
        if mode == self.mode:
            return
        if mode == "FM":
            khz = 100000.0
        elif self.mode == "FM":
            khz = 7100.0 if mode in ("LSB", "USB") else 999.0
        else:
            khz = self.khz
        self.radio.send(mode.lower(), "mode", timeout=15)
        self.mode = mode
        self.tune(mode, khz)
        self.radio.send("info", "info")

    def tune_text(self):
        try:
            self.tune(self.mode, parse_khz(self.freq_var.get()))
        except ValueError as e:
            messagebox.showerror("Frequentie", f"Ongeldige frequentie: {e}")

    def step(self, d):
        st = STEPS.get(self.step_var.get())
        if st is None:                  # auto
            st = 50 if self.mode == "FM" else 1 if self.mode in ("LSB", "USB") else \
                9 if 522 <= self.khz <= 1710 else 5
        lo, hi = (64000, 108000) if self.mode == "FM" else (149, 30000)
        self.tune(self.mode, min(hi, max(lo, self.khz + st * d)))

    def tune_preset(self):
        sel = self.ptree.selection()
        if sel:
            self.tune(*preset_tuning(self.presets[int(sel[0])]))

    def tune_eibi(self):
        sel = self.etree.selection()
        if sel:
            v = self.etree.item(sel[0], "values")
            khz = float(v[0])
            if khz < 149:
                messagebox.showinfo("Afstemmen", "Onder 149 kHz kan de Si4732 niet ontvangen.")
                return
            self.tune(self.mode if self.mode in ("LSB", "USB") else "AM", khz)
            self.rds_lbl.config(text=f"{v[1]} ({v[2]})")

    # ---- presets
    def fill_presets(self):
        self.ptree.delete(*self.ptree.get_children())
        for i, p in enumerate(self.presets):
            mode, khz = preset_tuning(p)
            self.ptree.insert("", "end", iid=str(i),
                              values=(p["name"], p.get("group", mode), fmt_khz(mode, khz), p.get("note", "")))

    def add_preset(self):
        name = simpledialog.askstring("Toevoegen", "Naam:", initialvalue=self.rds_lbl.cget("text").strip()
                                      or fmt_khz(self.mode, self.khz), parent=self.root)
        if name:
            freq = int(round(self.khz / 10)) if self.mode == "FM" else int(round(self.khz))
            self.presets.append({"name": name, "band": self.mode, "freq": freq, "khz": self.khz,
                                 "group": self.mode, "note": ""})
            save_presets(self.presets)
            self.fill_presets()

    def rename_preset(self):
        sel = self.ptree.selection()
        if sel:
            p = self.presets[int(sel[0])]
            name = simpledialog.askstring("Hernoemen", "Naam:", initialvalue=p["name"], parent=self.root)
            if name:
                p["name"] = name
                save_presets(self.presets)
                self.fill_presets()

    def delete_preset(self):
        sel = self.ptree.selection()
        if sel:
            del self.presets[int(sel[0])]
            save_presets(self.presets)
            self.fill_presets()

    # ---- power
    def power(self, what):
        if what == "sleep" and not messagebox.askokcancel(
                "Slapen", "Alleen de draaiknop op de radio maakt hem weer wakker. Doorgaan?"):
            return
        self.stop_player()
        self.radio.send(what, what, timeout=15)
        if what == "wake":
            self.radio.send("info", "info")
        self.standby = what != "wake"
        self.now_lbl.config(text={"standby": "stand-by", "sleep": "slaapt"}.get(what, self.now_lbl.cget("text")))

    # ---- radio replies
    def poll_signal(self):
        self.poll_n = getattr(self, "poll_n", 0) + 1
        if not self.radio.busy() and not getattr(self, "standby", False):
            self.radio.send("q", "q")
        if not self.radio.busy() and self.poll_n % 20 == 1:
            self.radio.send("bat", "bat")       # every 30 s
        self.root.after(1500, self.poll_signal)

    def poll_results(self):
        try:
            while True:
                tag, lines = self.radio.results.get_nowait()
                self.handle(tag, lines)
        except queue.Empty:
            pass
        self.root.after(100, self.poll_results)

    def handle(self, tag, lines):
        last = lines[-1]
        if tag == "error":
            self.status.config(text="geen verbinding: " + last, foreground="red")
            return
        self.status.config(text="verbonden", foreground="dark green")
        for ln in lines:
            if ln.startswith("INFO bat="):
                info = dict(kv.partition("=")[::2] for kv in ln.split()[1:])
                self.standby = info.get("standby") == "1"
                if self.standby:
                    self.now_lbl.config(text="stand-by")
            if ln.startswith("OK bat "):
                p = ln.split()
                self.bat_lbl.config(text=f"accu {p[2]} V (ca. {p[4]})")
        if last.startswith("Q "):
            p = last.split()
            txt = f"RSSI {p[2]:>3} dBuV  SNR {p[3]:>2} dB"
            if len(p) > 5:
                txt += "  stereo" if p[5] == "1" else "  mono"
            self.sig_lbl.config(text=txt)
        elif last.startswith("RDS "):
            ps = last.split('"')[1].strip() if '"' in last else ""
            if ps and set(ps) != {"?"}:
                self.rds_lbl.config(text=ps)
        elif last.startswith("INFO mode="):
            info = dict(kv.partition("=")[::2] for kv in last.split()[1:])
            mode = info.get("mode", "").upper()
            if mode in MODES:
                self.mode = mode
                self.mode_var.set(mode)
            freq = int(info.get("freq", 0))
            bfo = int(info.get("bfo", 0))
            if freq:
                self.khz = freq * 10.0 if self.mode == "FM" else \
                    freq + (bfo / 1000 if self.mode in ("LSB", "USB") else 0)
            if "vol" in info:
                self.vol.set(int(info["vol"]))
                self.vol_lbl.config(text=info["vol"])
            if "bw" in info:
                bw = int(info["bw"])
                self.bw_var.set(f"{bw / 10:g}" if bw else ("auto" if self.mode == "FM" else ""))
            if "att" in info:
                self.att_var.set("auto" if int(info["att"]) < 0 else info["att"])
            if "lna" in info:
                self.lna_var.set({"-1": "auto", "1": "aan", "0": "uit"}.get(info["lna"], "auto"))
            if "ssb" in info:
                self.has_ssb = info["ssb"] == "yes"
                for m in ("LSB", "USB"):
                    self.mode_btns[m].state(["!disabled"] if self.has_ssb else ["disabled"])
            self.show_freq()
        elif last.startswith("ERR"):
            self.status.config(text=last, foreground="red")

    # ---- audio
    def start_player(self):
        self.stop_player()
        rate = 20000 if self.hifi.get() else 10000
        url = f"http://{HOST}:{AUDIO_PORT}/audio.wav?rate={rate}"
        if shutil.which("mpv"):
            cmd = ["mpv", "--no-video", "--really-quiet", "--profile=low-latency", "--cache=no", url]
        elif shutil.which("ffplay"):
            cmd = ["ffplay", "-nodisp", "-loglevel", "quiet", "-fflags", "nobuffer", url]
        else:
            messagebox.showerror("Luisteren", "mpv of ffplay is nodig om te luisteren.")
            return
        self.player = subprocess.Popen(cmd)
        self.player_hifi = self.hifi.get()
        self.listen_btn.config(text="Stoppen")

    def stop_player(self):
        if self.player:
            self.player.terminate()
            self.player = None
        self.listen_btn.config(text="Luisteren")

    def toggle_listen(self):
        self.stop_player() if self.player else self.start_player()

    def quit(self):
        self.stop_player()
        self.root.destroy()


def main():
    root = tk.Tk()
    App(root)
    root.mainloop()


if __name__ == "__main__":
    main()

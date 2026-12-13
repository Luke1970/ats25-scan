#!/usr/bin/env python3
"""ats25gui.py - remote control and listening for the ATS25 scan firmware (Wi-Fi).

  ATS25_HOST=192.168.1.30 ats25gui.py

Tune by frequency, step up/down, see RSSI/SNR/RDS live, keep a preset list,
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
        self.band, self.freq = "FM", 10000
        self.player = None
        self.presets = load_presets()
        self.sched = scanall.load_eibi()
        scanall.LANG.update(scanall.load_languages())
        self.found = {p["freq"] for p in self.presets if p["band"] == "AM"}

        root.title(f"ATS25 - {HOST}")
        root.geometry("900x620")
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
        self.status = ttk.Label(vol, text="verbinden...", foreground="gray")
        self.status.pack(side="right")

        nb = ttk.Notebook(root)
        nb.pack(fill="both", expand=True, padx=8, pady=8)
        nb.add(self._presets_tab(nb), text="Zenderlijst")
        nb.add(self._eibi_tab(nb), text="Alle zenders (EiBi)")

        self.radio.send("info", "info")
        self.radio.send(f"vol {self.vol.get()}")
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
    def tune(self, band, f):
        if band != self.band:
            self.radio.send(band.lower(), "mode")
            self.radio.send(f"vol {self.vol.get()}")
        self.band, self.freq = band, f
        self.now_lbl.config(text=fmt_freq(band, f))
        self.rds_lbl.config(text="")
        self.freq_var.set(f"{f / 100:.2f}" if band == "FM" else str(f))
        self.radio.send(f"t {f}", "q")
        if band == "FM":
            self.radio.send("rds 4000", "rds", timeout=10)
        if self.player and self.hifi.get() != self.player_hifi:
            self.start_player()

    def tune_text(self):
        try:
            self.tune(*parse_freq(self.freq_var.get()))
        except ValueError as e:
            messagebox.showerror("Frequentie", f"Ongeldige frequentie: {e}")

    def step(self, d):
        if self.band == "FM":
            self.tune("FM", min(10800, max(6400, self.freq + 5 * d)))
        else:
            st = 9 if 522 <= self.freq <= 1710 else 5
            self.tune("AM", min(30000, max(149, self.freq + st * d)))

    def tune_preset(self):
        sel = self.ptree.selection()
        if sel:
            p = self.presets[int(sel[0])]
            self.tune(p["band"], p["freq"])

    def tune_eibi(self):
        sel = self.etree.selection()
        if sel:
            v = self.etree.item(sel[0], "values")
            khz = float(v[0])
            if khz < 149:
                messagebox.showinfo("Afstemmen", "Onder 149 kHz kan de Si4732 niet ontvangen.")
                return
            self.tune("AM", int(round(khz)))
            self.rds_lbl.config(text=f"{v[1]} ({v[2]})")

    # ---- presets
    def add_preset(self):
        name = simpledialog.askstring("Toevoegen", "Naam:", initialvalue=self.rds_lbl.cget("text").strip()
                                      or fmt_freq(self.band, self.freq), parent=self.root)
        if name:
            self.presets.append({"name": name, "band": self.band, "freq": self.freq,
                                 "group": self.band, "note": ""})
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

    # ---- radio replies
    def poll_signal(self):
        if not self.radio.busy():
            self.radio.send("q", "q")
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
            for kv in last.split()[1:]:
                k, _, v = kv.partition("=")
                if k == "mode" and v in ("FM", "AM"):
                    self.band = v
                elif k == "freq":
                    self.freq = int(v)
                elif k == "vol":
                    self.vol.set(int(v))
                    self.vol_lbl.config(text=v)
            self.now_lbl.config(text=fmt_freq(self.band, self.freq))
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

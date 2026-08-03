"""X-USB Simulator control app.

Transport + session manager for the X-USB Simulator virtual ASIO driver.
Talks to the driver (which lives inside the DAW process) over the shared
memory block defined in driver/shm_protocol.h -- offsets here must match.

Run:  python control/xusb_sim_control.py
"""
import json
import math
import mmap
import os
import re
import struct
import sys
import time
import tkinter as tk
from tkinter import filedialog, messagebox, ttk

SHM_NAME = "Local\\XUSBSimShm"
SHM_SIZE = 3560
MAGIC = 0x58555342
# command ids
CMD_LOAD, CMD_PLAY, CMD_STOP, CMD_PAUSE, CMD_SEEK, CMD_UNLOAD = 1, 2, 3, 4, 5, 6
# offsets (see shm_protocol.h)
OFF_MAGIC, OFF_VERSION = 0, 4
OFF_CMDSEQ, OFF_CMDACK, OFF_COMMAND = 8, 12, 16
OFF_MANIFEST = 24
OFF_SEEK = 1048
OFF_LOOP_EN, OFF_AUTOPLAY, OFF_LOOP_A, OFF_LOOP_B = 1056, 1060, 1064, 1072
OFF_HEARTBEAT, OFF_ENGINE, OFF_LOADED, OFF_PLAYSTATE = 1080, 1084, 1088, 1092
OFF_NCHANS, OFF_WARN = 1096, 1100
OFF_RATE, OFF_LEN, OFF_POS = 1104, 1112, 1120
OFF_PEAKS = 1128
OFF_NAMES = 1256
OFF_LOADERR = 3304

AUDIO_EXT = (".wav", ".flac", ".mp3", ".w64", ".rf64")
APPDATA_DIR = os.path.join(os.environ.get("APPDATA", "."), "XUSBSim")
RECENTS_PATH = os.path.join(APPDATA_DIR, "recent.json")
SESSION_JSON = "_xusbsim_session.json"
MANIFEST_NAME = "_xusbsim_manifest.txt"


def natural_key(name):
    return [int(t) if t.isdigit() else t.lower()
            for t in re.split(r"(\d+)", name)]


class Shm:
    def __init__(self):
        self.mm = mmap.mmap(-1, SHM_SIZE, tagname=SHM_NAME)

    def u32(self, off):
        return struct.unpack_from("<I", self.mm, off)[0]

    def put_u32(self, off, v):
        struct.pack_into("<I", self.mm, off, v)

    def f64(self, off):
        return struct.unpack_from("<d", self.mm, off)[0]

    def put_f64(self, off, v):
        struct.pack_into("<d", self.mm, off, v)

    def peaks(self):
        return struct.unpack_from("<32f", self.mm, OFF_PEAKS)

    def names(self):
        out = []
        for i in range(32):
            raw = self.mm[OFF_NAMES + i * 64: OFF_NAMES + i * 64 + 64]
            out.append(raw.split(b"\0", 1)[0].decode("utf-8", "replace"))
        return out

    def load_error(self):
        raw = self.mm[OFF_LOADERR: OFF_LOADERR + 256]
        return raw.split(b"\0", 1)[0].decode("utf-8", "replace")

    def send(self, cmd, path=None, seek=0.0):
        if path is not None:
            data = path.encode("utf-8")[:1023] + b"\0"
            self.mm[OFF_MANIFEST: OFF_MANIFEST + len(data)] = data
        self.put_f64(OFF_SEEK, float(seek))
        self.put_u32(OFF_COMMAND, cmd)
        self.put_u32(OFF_CMDSEQ, (self.u32(OFF_CMDSEQ) + 1) & 0xFFFFFFFF)


class App:
    METER_W, METER_H = 14, 110

    def __init__(self, root: tk.Tk):
        self.root = root
        root.title("X-USB Simulator — Session Control")
        root.minsize(760, 480)
        self.shm = Shm()
        self.files = []          # ordered file list for folder sessions
        self.session_dir = None  # folder session directory
        self.single_path = None  # single-file / manifest session
        self.last_hb = 0
        self.hb_time = 0.0
        self.driver_alive = False
        self.seek_dragging = False
        self.load_sent_at = 0.0
        self._build_ui()
        self._load_recents()
        self.root.after(33, self._poll)

    # ---------- UI ----------
    def _build_ui(self):
        top = ttk.Frame(self.root, padding=6)
        top.pack(fill="x")
        ttk.Button(top, text="Open Folder…", command=self.browse_folder).pack(side="left")
        ttk.Button(top, text="Open File…", command=self.browse_file).pack(side="left", padx=4)
        self.recent_var = tk.StringVar(value="Recent sessions")
        self.recent_menu = ttk.Combobox(top, textvariable=self.recent_var,
                                        state="readonly", width=48)
        self.recent_menu.pack(side="left", padx=8, fill="x", expand=True)
        self.recent_menu.bind("<<ComboboxSelected>>", self._recent_chosen)
        ttk.Button(top, text="Load", command=self.load_session).pack(side="left", padx=4)
        ttk.Button(top, text="Unload", command=lambda: self.shm.send(CMD_UNLOAD)).pack(side="left")

        self.status_var = tk.StringVar(value="")
        ttk.Label(self.root, textvariable=self.status_var, padding=(8, 2)).pack(fill="x")

        mid = ttk.Frame(self.root, padding=6)
        mid.pack(fill="both", expand=True)

        # channel/file list with mapping editor
        left = ttk.LabelFrame(mid, text="Channels (reorder before Load)", padding=4)
        left.pack(side="left", fill="both", expand=True)
        self.listbox = tk.Listbox(left, height=16, activestyle="none",
                                  font=("Consolas", 9))
        self.listbox.pack(side="left", fill="both", expand=True)
        sb = ttk.Scrollbar(left, command=self.listbox.yview)
        sb.pack(side="left", fill="y")
        self.listbox.config(yscrollcommand=sb.set)
        btns = ttk.Frame(left)
        btns.pack(side="left", fill="y", padx=4)
        ttk.Button(btns, text="▲", width=3, command=lambda: self._move(-1)).pack(pady=2)
        ttk.Button(btns, text="▼", width=3, command=lambda: self._move(1)).pack(pady=2)
        ttk.Button(btns, text="✕", width=3, command=self._remove).pack(pady=2)

        # transport + loop
        right = ttk.Frame(mid, padding=(8, 0))
        right.pack(side="left", fill="y")
        tr = ttk.LabelFrame(right, text="Transport", padding=6)
        tr.pack(fill="x")
        row = ttk.Frame(tr)
        row.pack()
        self.play_btn = ttk.Button(row, text="▶ Play", width=9, command=self.toggle_play)
        self.play_btn.pack(side="left", padx=2)
        ttk.Button(row, text="⏸ Pause", width=9,
                   command=lambda: self.shm.send(CMD_PAUSE)).pack(side="left", padx=2)
        ttk.Button(row, text="⏹ Stop", width=9,
                   command=lambda: self.shm.send(CMD_STOP)).pack(side="left", padx=2)
        self.time_var = tk.StringVar(value="0:00.0 / 0:00.0")
        ttk.Label(tr, textvariable=self.time_var, font=("Consolas", 12)).pack(pady=3)
        self.seek = ttk.Scale(tr, from_=0, to=1000, orient="horizontal", length=260)
        self.seek.pack(fill="x", pady=2)
        self.seek.bind("<ButtonPress-1>", lambda e: setattr(self, "seek_dragging", True))
        self.seek.bind("<ButtonRelease-1>", self._seek_release)

        lp = ttk.LabelFrame(right, text="Loop", padding=6)
        lp.pack(fill="x", pady=6)
        self.loop_var = tk.IntVar(value=0)
        self.autoplay_var = tk.IntVar(value=0)
        ttk.Checkbutton(lp, text="Loop", variable=self.loop_var,
                        command=self._push_loop).pack(anchor="w")
        rowl = ttk.Frame(lp)
        rowl.pack(fill="x")
        ttk.Button(rowl, text="Set A", width=6, command=lambda: self._set_ab("a")).pack(side="left")
        ttk.Button(rowl, text="Set B", width=6, command=lambda: self._set_ab("b")).pack(side="left", padx=3)
        ttk.Button(rowl, text="Clear", width=6, command=self._clear_ab).pack(side="left")
        self.ab_var = tk.StringVar(value="A: — B: —")
        ttk.Label(lp, textvariable=self.ab_var).pack(anchor="w")
        ttk.Checkbutton(lp, text="Auto-play when DAW engine starts",
                        variable=self.autoplay_var, command=self._push_loop).pack(anchor="w", pady=(4, 0))

        # meters
        meters = ttk.LabelFrame(self.root, text="Input peaks", padding=4)
        meters.pack(fill="x", padx=6, pady=(0, 6))
        w = 32 * (self.METER_W + 2) + 2
        self.canvas = tk.Canvas(meters, width=w, height=self.METER_H + 16,
                                bg="#181818", highlightthickness=0)
        self.canvas.pack()
        self.bars = []
        for c in range(32):
            x = 2 + c * (self.METER_W + 2)
            bar = self.canvas.create_rectangle(
                x, self.METER_H, x + self.METER_W, self.METER_H,
                fill="#30d060", width=0)
            self.canvas.create_text(x + self.METER_W / 2, self.METER_H + 8,
                                    text=str(c + 1), fill="#888",
                                    font=("Consolas", 7))
            self.bars.append(bar)

        self.root.bind("<space>", lambda e: self.toggle_play())
        self.loop_a = 0.0
        self.loop_b = 0.0

    # ---------- session handling ----------
    @staticmethod
    def _sane_sec(v):
        try:
            v = float(v)
        except (TypeError, ValueError):
            return 0.0
        return v if math.isfinite(v) and 0.0 <= v <= 3.6e6 else 0.0

    def browse_folder(self):
        d = filedialog.askdirectory(title="Select multitrack session folder")
        if not d:
            return
        self.session_dir = os.path.normpath(d)
        self.single_path = None
        cfg = self._read_session_json(self.session_dir)
        files = [f for f in os.listdir(d) if f.lower().endswith(AUDIO_EXT)
                 and not f.startswith("_xusbsim")]
        files.sort(key=natural_key)
        if cfg:
            # the json lives inside the (untrusted) session folder: parse
            # defensively and only accept files that actually exist there
            try:
                saved = [f for f in cfg.get("files", []) if f in files]
                saved += [f for f in files if f not in saved]
                files = saved
                self.loop_var.set(1 if cfg.get("loopEnabled") else 0)
                self.autoplay_var.set(1 if cfg.get("autoPlay") else 0)
                self.loop_a = self._sane_sec(cfg.get("loopA", 0.0))
                self.loop_b = self._sane_sec(cfg.get("loopB", 0.0))
                self._push_loop()
                self._update_ab_label()
            except (TypeError, ValueError):
                pass
        self.files = files
        self._refresh_list()

    def browse_file(self):
        p = filedialog.askopenfilename(
            title="Select multichannel file or manifest",
            filetypes=[("Audio / manifest",
                        "*.wav *.flac *.mp3 *.w64 *.rf64 *.txt"),
                       ("All files", "*.*")])
        if not p:
            return
        self.single_path = os.path.normpath(p)
        self.session_dir = None
        self.files = []
        self.listbox.delete(0, "end")
        self.listbox.insert("end", f"  *  {os.path.basename(p)} (all channels)")

    def _refresh_list(self):
        self.listbox.delete(0, "end")
        ch = 1
        for f in self.files:
            stereoish = ""  # channel span resolved by the driver at load
            self.listbox.insert("end", f" {ch:2d}  {f}{stereoish}")
            ch += 1

    def _move(self, d):
        sel = self.listbox.curselection()
        if not sel or not self.files:
            return
        i = sel[0]
        j = i + d
        if 0 <= j < len(self.files):
            self.files[i], self.files[j] = self.files[j], self.files[i]
            self._refresh_list()
            self.listbox.selection_set(j)

    def _remove(self):
        sel = self.listbox.curselection()
        if not sel or not self.files:
            return
        self.files.pop(sel[0])
        self._refresh_list()

    def load_session(self):
        if self.session_dir and self.files:
            manifest = os.path.join(self.session_dir, MANIFEST_NAME)
            with open(manifest, "w", encoding="utf-8") as f:
                f.write("#XUSBSIM-MANIFEST v1\n")
                for name in self.files:
                    # "+" = next free channel; stereo files take two slots
                    f.write(f"+|{os.path.join(self.session_dir, name)}\n")
            self._write_session_json()
            self._add_recent(self.session_dir)
            self.shm.send(CMD_LOAD, manifest)
        elif self.single_path:
            self._add_recent(self.single_path)
            self.shm.send(CMD_LOAD, self.single_path)
        else:
            messagebox.showinfo("X-USB Simulator", "Open a session folder or file first.")
            return
        self.load_sent_at = time.time()

    # ---------- loop / transport ----------
    def toggle_play(self):
        state = self.shm.u32(OFF_PLAYSTATE)
        self.shm.send(CMD_PAUSE if state == 1 else CMD_PLAY)

    def _seek_release(self, _e):
        self.seek_dragging = False
        ln = self.shm.f64(OFF_LEN)
        self.shm.send(CMD_SEEK, seek=self.seek.get() / 1000.0 * ln)

    def _set_ab(self, which):
        pos = self.shm.f64(OFF_POS)
        if which == "a":
            self.loop_a = pos
            if self.loop_b and self.loop_b <= self.loop_a:
                self.loop_b = 0.0
        else:
            self.loop_b = pos
        self._push_loop()
        self._update_ab_label()

    def _clear_ab(self):
        self.loop_a = self.loop_b = 0.0
        self._push_loop()
        self._update_ab_label()

    def _update_ab_label(self):
        fa = self._fmt(self.loop_a) if self.loop_a else "—"
        fb = self._fmt(self.loop_b) if self.loop_b else "—"
        self.ab_var.set(f"A: {fa}   B: {fb}")

    def _push_loop(self):
        self.shm.put_f64(OFF_LOOP_A, self.loop_a)
        self.shm.put_f64(OFF_LOOP_B, self.loop_b)
        self.shm.put_u32(OFF_LOOP_EN, self.loop_var.get())
        self.shm.put_u32(OFF_AUTOPLAY, self.autoplay_var.get())
        if self.session_dir:
            self._write_session_json()

    # ---------- persistence ----------
    def _read_session_json(self, d):
        try:
            with open(os.path.join(d, SESSION_JSON), encoding="utf-8") as f:
                return json.load(f)
        except (OSError, ValueError):
            return None

    def _write_session_json(self):
        if not self.session_dir:
            return
        try:
            with open(os.path.join(self.session_dir, SESSION_JSON), "w",
                      encoding="utf-8") as f:
                json.dump({"files": self.files,
                           "loopEnabled": self.loop_var.get(),
                           "autoPlay": self.autoplay_var.get(),
                           "loopA": self.loop_a,
                           "loopB": self.loop_b}, f, indent=1)
        except OSError:
            pass

    def _load_recents(self):
        try:
            with open(RECENTS_PATH, encoding="utf-8") as f:
                self.recents = json.load(f)
        except (OSError, ValueError):
            self.recents = []
        self.recent_menu["values"] = self.recents

    def _add_recent(self, path):
        self.recents = [path] + [p for p in self.recents if p != path]
        self.recents = self.recents[:10]
        os.makedirs(APPDATA_DIR, exist_ok=True)
        try:
            with open(RECENTS_PATH, "w", encoding="utf-8") as f:
                json.dump(self.recents, f, indent=1)
        except OSError:
            pass
        self.recent_menu["values"] = self.recents

    def _recent_chosen(self, _e):
        p = self.recent_var.get()
        if os.path.isdir(p):
            self.session_dir, self.single_path = p, None
            d = p
            cfg = self._read_session_json(d)
            files = [f for f in os.listdir(d) if f.lower().endswith(AUDIO_EXT)
                     and not f.startswith("_xusbsim")]
            files.sort(key=natural_key)
            try:
                if cfg and cfg.get("files"):
                    saved = [f for f in cfg["files"] if f in files]
                    files = saved + [f for f in files if f not in saved]
            except (TypeError, ValueError):
                pass
            self.files = files
            self._refresh_list()
        elif os.path.exists(p):
            self.single_path, self.session_dir = p, None
            self.files = []
            self.listbox.delete(0, "end")
            self.listbox.insert("end", f"  *  {os.path.basename(p)}")

    # ---------- polling ----------
    @staticmethod
    def _fmt(sec):
        m = int(sec // 60)
        return f"{m}:{sec - 60 * m:04.1f}"

    def _poll(self):
        s = self.shm
        now = time.time()
        hb = s.u32(OFF_HEARTBEAT)
        if hb != self.last_hb:
            self.last_hb = hb
            self.hb_time = now
        self.driver_alive = (now - self.hb_time) < 1.0

        loaded = s.u32(OFF_LOADED)
        state = s.u32(OFF_PLAYSTATE)
        warn = s.u32(OFF_WARN)
        pos, ln = s.f64(OFF_POS), s.f64(OFF_LEN)

        if not self.driver_alive:
            status = ("Driver not active — select 'X-USB Simulator' as the ASIO "
                      "device in your DAW (REAPER: Preferences → Audio → Device).")
        else:
            bits = [f"Driver active @ {s.f64(OFF_RATE):.0f} Hz"]
            bits.append("engine running" if s.u32(OFF_ENGINE) else "engine stopped")
            if loaded:
                bits.append(f"session: {s.u32(OFF_NCHANS)} ch, {self._fmt(ln)}")
            else:
                bits.append("no session loaded")
            if warn & 1:
                bits.append("⚠ resampling (session rate ≠ driver rate)")
            if warn & 2:
                err = s.load_error()
                bits.append(f"⚠ load error: {err}" if err else "⚠ load error")
            elif s.load_error():
                bits.append(f"⚠ {s.load_error()}")
            status = "   |   ".join(bits)
        self.status_var.set(status)

        self.time_var.set(f"{self._fmt(pos)} / {self._fmt(ln)}")
        if not self.seek_dragging and ln > 0:
            self.seek.set(pos / ln * 1000.0)
        self.play_btn.config(text="⏸ Pause" if state == 1 else "▶ Play")

        # after a successful load, mirror driver channel names into the list
        if loaded and self.load_sent_at and now - self.load_sent_at > 0.5:
            self.load_sent_at = 0.0
            names = s.names()
            n = s.u32(OFF_NCHANS)
            self.listbox.delete(0, "end")
            for c in range(n):
                self.listbox.insert("end", f" {c + 1:2d}  {names[c]}")

        peaks = s.peaks()
        for c, bar in enumerate(self.bars):
            p = peaks[c]
            if p > 1e-4:
                db = max(-60.0, 20.0 * math.log10(p))
                h = (db + 60.0) / 60.0 * self.METER_H
            else:
                h = 0
            x = 2 + c * (self.METER_W + 2)
            color = "#e04040" if p > 0.98 else ("#e0c040" if p > 0.7 else "#30d060")
            self.canvas.coords(bar, x, self.METER_H - h, x + self.METER_W, self.METER_H)
            self.canvas.itemconfig(bar, fill=color)

        self.root.after(33, self._poll)


def main():
    root = tk.Tk()
    try:
        ttk.Style().theme_use("vista")
    except tk.TclError:
        pass
    App(root)
    if "--smoke" in sys.argv:  # packaging self-test: open, poll once, exit
        root.after(1500, root.destroy)
    root.mainloop()


if __name__ == "__main__":
    main()

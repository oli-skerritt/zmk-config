"""
Sofle status window: shows whether each half is connected, asleep or has
dropped out, what woke it, battery, signal and a battery history chart.

Reads the status lines the dongle sends over its USB serial port
(src/status_serial.c). Windows only, standard Python only: double-click to run.

History is kept in %LOCALAPPDATA%\\sofle_status: history.csv (battery and
connection) and wakes.csv (every start or wake-up and its cause).
"""

import csv
import ctypes
import json
import msvcrt
import os
import queue
import threading
import time
import tkinter as tk
import winreg
from datetime import datetime

USB_ID = "VID_1D50&PID_615E"  # ZMK's USB vendor/product ID
SLEEP_AFTER_S = 600           # until a half reports its own sleep time
HISTORY_HOURS = 24
LOG_EVERY_S = 60

DATA_DIR = os.path.join(os.environ.get("LOCALAPPDATA", "."), "sofle_status")
HISTORY_FILE = os.path.join(DATA_DIR, "history.csv")
WAKES_FILE = os.path.join(DATA_DIR, "wakes.csv")
SIDES_FILE = os.path.join(DATA_DIR, "sides.json")

GREEN, GREY, RED, AMBER = "#2f9e44", "#868e96", "#e03131", "#f08c00"
SIDE_COLOURS = {"L": "#4c6ef5", "R": "#e8590c"}
SIDE_NAMES = {"L": "Left", "R": "Right"}

ROW_NAMES = ["number row", "Q row", "A row", "Z row", "thumb keys / knob press"]

# nRF52840 RESETREAS bits
RESET_PIN, WATCHDOG, SOFT_RESET, LOCKUP = 1 << 0, 1 << 1, 1 << 2, 1 << 3
WOKE_FROM_SLEEP, WOKE_BY_USB = 1 << 16, 1 << 20


# ---------------------------------------------------------------- serial port

def find_dongle_ports():
    """COM ports that belong to a ZMK device and are currently present."""
    present = set()
    try:
        with winreg.OpenKey(winreg.HKEY_LOCAL_MACHINE, r"HARDWARE\DEVICEMAP\SERIALCOMM") as k:
            i = 0
            while True:
                try:
                    present.add(winreg.EnumValue(k, i)[1])
                except OSError:
                    break
                i += 1
    except OSError:
        return []

    ports = []
    try:
        usb = winreg.OpenKey(winreg.HKEY_LOCAL_MACHINE, r"SYSTEM\CurrentControlSet\Enum\USB")
    except OSError:
        return []
    with usb:
        i = 0
        while True:
            try:
                dev = winreg.EnumKey(usb, i)
            except OSError:
                break
            i += 1
            if not dev.upper().startswith(USB_ID):
                continue
            with winreg.OpenKey(usb, dev) as dk:
                j = 0
                while True:
                    try:
                        inst = winreg.EnumKey(dk, j)
                    except OSError:
                        break
                    j += 1
                    try:
                        with winreg.OpenKey(dk, inst + r"\Device Parameters") as pk:
                            port = winreg.QueryValueEx(pk, "PortName")[0]
                    except OSError:
                        continue
                    if port in present:
                        ports.append(port)
    return ports


def reader_thread(out):
    """Puts ('port', name|None) and ('line', text) messages on the queue."""
    while True:
        ports = find_dongle_ports()
        if not ports:
            out.put(("port", None))
            time.sleep(2)
            continue
        port = ports[0]
        try:
            with open(r"\\.\%s" % port, "rb", buffering=0) as f:
                # Raise DTR, as terminal programs do, so the port reads normally
                handle = msvcrt.get_osfhandle(f.fileno())
                ctypes.windll.kernel32.EscapeCommFunction(handle, 5)  # SETDTR
                out.put(("port", port))
                opened = time.monotonic()
                buf = b""
                while True:
                    chunk = f.read(1)
                    if not chunk:
                        raise OSError("closed")
                    buf += chunk
                    if chunk == b"\n":
                        # Lines waiting from before the port was opened are stale
                        if time.monotonic() - opened > 1.0:
                            out.put(("line", buf.decode("ascii", "replace").strip()))
                        buf = b""
        except OSError:
            out.put(("port", None))
            time.sleep(2)


# -------------------------------------------------------------------- state

class Half:
    def __init__(self):
        self.connected = None   # None = no report yet
        self.rssi = 0
        self.battery = -1
        self.drops = 0
        self.idle = -1
        self.since = time.time()
        self.asleep = False
        self.sleep_after = SLEEP_AFTER_S
        self.boot_time = None   # when it last started, once reported
        self.cause = ""


def wake_cause(reset, rows, port0, port1):
    """Plain-words reason a half started, from its wake record."""
    # Several bits can be set the first time, left over from older firmware
    if reset & (SOFT_RESET | RESET_PIN):
        return "restarted (flashing or reset button)"
    if reset & (LOCKUP | WATCHDOG):
        return "restarted after a CRASH"
    if reset & WOKE_BY_USB:
        return "woken by plugging in USB"
    if reset & WOKE_FROM_SLEEP:
        names = [ROW_NAMES[i] if i < len(ROW_NAMES) else "row %d" % (i + 1)
                 for i in range(8) if rows >> i & 1]
        if names:
            return "woken by " + " + ".join(names)
        pins = ["P%d.%02d" % (port, i) for port, latch in ((0, port0), (1, port1))
                for i in range(32) if latch >> i & 1]
        return "woken by " + ("pin " + ", ".join(pins) if pins else "something other than a key")
    if reset == 0:
        return "started after LOSING POWER"
    return "restarted (unknown reason 0x%x)" % reset


def load_json(path, default):
    try:
        with open(path, encoding="utf8") as f:
            return json.load(f)
    except (OSError, ValueError):
        return default


def volts(pct):
    """Battery voltage behind a percentage.

    The halves only send a percentage, but ZMK works it out from the voltage
    as mV * 2 / 15 - 459 (rounded down), so each 1% is a 7.5 mV step. Below
    3.45 V it always sends 0, and from about 4.19 V always 100.
    """
    if pct <= 0:
        return "3.45 V or less"
    if pct >= 100:
        return "4.19 V or more"
    return "%.2f V" % (((pct + 459) * 7.5 + 3.75) / 1000)


def ago(seconds):
    seconds = int(seconds)
    if seconds < 60:
        return "%d s" % seconds
    if seconds < 3600:
        return "%d min" % (seconds // 60)
    return "%d h %02d min" % (seconds // 3600, seconds % 3600 // 60)


# ----------------------------------------------------------------------- GUI

class App:
    def __init__(self, root):
        os.makedirs(DATA_DIR, exist_ok=True)
        self.root = root
        self.queue = queue.Queue()
        self.halves = {"L": Half(), "R": Half()}
        self.slot_sides = load_json(SIDES_FILE, {})   # "0" -> "L"
        self.history = self.load_history()
        self.last_logged = {"L": 0, "R": 0}
        self.port = None

        root.title("Sofle status")
        root.configure(bg="white")
        root.minsize(620, 560)

        top = tk.Frame(root, bg="white")
        top.pack(fill="x", padx=16, pady=(14, 6))
        self.cards = {s: self.make_card(top, s) for s in ("L", "R")}
        self.cards["L"]["frame"].pack(side="left", expand=True, fill="both", padx=(0, 8))
        self.cards["R"]["frame"].pack(side="left", expand=True, fill="both", padx=(8, 0))

        tk.Label(root, text="Battery, last %d hours" % HISTORY_HOURS, bg="white",
                 font=("Segoe UI", 10, "bold"), anchor="w").pack(fill="x", padx=16, pady=(10, 0))
        self.chart = tk.Canvas(root, height=170, bg="white", highlightthickness=0)
        self.chart.pack(fill="x", padx=16)
        self.chart.bind("<Configure>", lambda e: self.draw_chart())

        tk.Label(root, text="Events", bg="white", font=("Segoe UI", 10, "bold"),
                 anchor="w").pack(fill="x", padx=16, pady=(10, 0))
        self.events = tk.Listbox(root, height=8, font=("Segoe UI", 10), borderwidth=0,
                                 highlightthickness=1, highlightcolor="#dee2e6",
                                 highlightbackground="#dee2e6", activestyle="none")
        self.events.pack(fill="both", expand=True, padx=16)

        self.status = tk.Label(root, text="Looking for the dongle...", bg="#f1f3f5",
                               fg="#495057", anchor="w", font=("Segoe UI", 9), padx=10, pady=4)
        self.status.pack(fill="x", side="bottom", pady=(10, 0))

        threading.Thread(target=reader_thread, args=(self.queue,), daemon=True).start()
        self.load_wakes()
        self.poll()
        self.refresh()

    def make_card(self, parent, side):
        f = tk.Frame(parent, bg="#f8f9fa", padx=14, pady=10)
        tk.Label(f, text=SIDE_NAMES[side] + " half", bg="#f8f9fa", fg=SIDE_COLOURS[side],
                 font=("Segoe UI", 13, "bold"), anchor="w").pack(fill="x")
        state = tk.Label(f, text="Waiting...", bg="#f8f9fa", fg=GREY,
                         font=("Segoe UI", 20, "bold"), anchor="w")
        state.pack(fill="x")
        detail = tk.Label(f, text="", bg="#f8f9fa", fg="#495057", font=("Segoe UI", 10),
                          anchor="w", justify="left")
        detail.pack(fill="x")
        stats = tk.Label(f, text="", bg="#f8f9fa", fg="#212529", font=("Segoe UI", 10),
                         anchor="w", justify="left", wraplength=270)
        stats.pack(fill="x", pady=(6, 0))
        return {"frame": f, "state": state, "detail": detail, "stats": stats}

    # ------------------------------------------------------------ messages

    def poll(self):
        try:
            while True:
                kind, value = self.queue.get_nowait()
                if kind == "port":
                    self.set_port(value)
                else:
                    self.handle_line(value)
        except queue.Empty:
            pass
        self.root.after(200, self.poll)

    def set_port(self, port):
        if port == self.port:
            return
        self.port = port
        if port:
            self.status.config(text="Dongle connected on %s" % port)
            self.event("Dongle connected")
        else:
            self.status.config(text="Looking for the dongle... (plugged in, with the new firmware?)")
            for h in self.halves.values():
                h.connected = None

    def handle_line(self, line):
        parts = line.split()
        if len(parts) == 10 and parts[0] == "W":
            self.handle_wake(parts)
            return
        if len(parts) != 9 or parts[0] != "S":
            return
        try:
            _, _, slot, side, conn, rssi, bat, drops, idle = parts
            conn, rssi, bat, drops, idle = map(int, (conn, rssi, bat, drops, idle))
        except ValueError:
            return

        # The dongle only learns which half is which from key presses, so
        # remember it between runs
        if side in ("L", "R"):
            if self.slot_sides.get(slot) != side:
                self.slot_sides[slot] = side
                self.slot_sides[str(1 - int(slot))] = "R" if side == "L" else "L"
                with open(SIDES_FILE, "w", encoding="utf8") as f:
                    json.dump(self.slot_sides, f)
        side = self.slot_sides.get(slot)
        if side not in ("L", "R"):
            return

        h = self.halves[side]
        name = SIDE_NAMES[side]
        now = time.time()
        connected = bool(conn)

        if h.connected is not None and connected != h.connected:
            if connected:
                was = "sleeping" if h.asleep else "disconnected"
                self.event("%s reconnected (was %s for %s)" % (name, was, ago(now - h.since)))
            else:
                h.asleep = idle >= h.sleep_after - 10
                if h.asleep:
                    self.event("%s went to sleep (no key for %s)" % (name, ago(idle)))
                else:
                    extra = (", last key %s ago" % ago(idle)) if idle >= 0 else ""
                    bat_txt = (", battery %d%% (%s)" % (h.battery, volts(h.battery))) if h.battery >= 0 else ""
                    self.event("%s LOST CONNECTION%s%s" % (name, extra, bat_txt))
            h.since = now
        elif h.connected is None:
            h.since = now
            h.asleep = not connected and idle >= h.sleep_after - 10

        h.connected = connected
        h.rssi = rssi
        if bat >= 0:
            h.battery = bat
        h.drops = drops
        h.idle = idle

        if connected != (self.history_last_connected(side)) or now - self.last_logged[side] >= LOG_EVERY_S:
            self.log(side, h)

    def handle_wake(self, parts):
        try:
            reset, rows, port0, port1 = (int(p, 16) for p in parts[4:8])
            sleep_after, uptime = int(parts[8]), int(parts[9])
        except ValueError:
            return
        side = self.slot_sides.get(parts[2])
        if side not in ("L", "R"):
            return

        h = self.halves[side]
        h.sleep_after = sleep_after or float("inf")
        boot = time.time() - uptime
        # The same start is reported every few seconds. Two real starts are
        # always further apart than this.
        if h.boot_time is not None and abs(boot - h.boot_time) < 5:
            h.boot_time = boot      # follow any clock drift
            return

        h.boot_time = boot
        h.cause = wake_cause(reset, rows, port0, port1)
        self.wake_event(side, boot, h.cause)
        new = not os.path.exists(WAKES_FILE)
        with open(WAKES_FILE, "a", encoding="utf8", newline="") as f:
            w = csv.writer(f)
            if new:
                w.writerow(["time", "date", "side", "cause", "reset_reason", "rows",
                            "port0_pins", "port1_pins"])
            w.writerow([round(boot), datetime.fromtimestamp(boot).strftime("%Y-%m-%d %H:%M:%S"),
                        side, h.cause, "0x" + parts[4], "0x" + parts[5], "0x" + parts[6],
                        "0x" + parts[7]])

    def wake_event(self, side, when, cause):
        self.event("%s %s" % (SIDE_NAMES[side], cause), when)

    def load_wakes(self):
        """Show the latest recorded starts again after reopening the window."""
        try:
            with open(WAKES_FILE, encoding="utf8", newline="") as f:
                rows = list(csv.DictReader(f))
        except OSError:
            return
        for r in rows[-50:]:
            try:
                when, side, cause = float(r["time"]), r["side"], r["cause"]
                h = self.halves[side]
            except (KeyError, TypeError, ValueError):
                continue
            h.boot_time, h.cause = when, cause
            self.wake_event(side, when, cause)

    # ------------------------------------------------------------- history

    def load_history(self):
        rows = []
        cutoff = time.time() - HISTORY_HOURS * 3600
        try:
            with open(HISTORY_FILE, encoding="utf8", newline="") as f:
                for r in csv.DictReader(f):
                    try:
                        t = float(r["time"])
                    except (KeyError, ValueError):
                        continue
                    if t >= cutoff:
                        rows.append((t, r["side"], r["connected"] == "1", int(r["battery"])))
        except OSError:
            pass
        return rows

    def history_last_connected(self, side):
        for t, s, c, b in reversed(self.history):
            if s == side:
                return c
        return None

    def log(self, side, h):
        now = time.time()
        self.last_logged[side] = now
        battery = h.battery if h.connected else -1
        self.history.append((now, side, h.connected, battery))
        new = not os.path.exists(HISTORY_FILE)
        with open(HISTORY_FILE, "a", encoding="utf8", newline="") as f:
            w = csv.writer(f)
            if new:
                w.writerow(["time", "date", "side", "connected", "battery", "signal_dbm",
                            "drops", "idle_s"])
            w.writerow([round(now), datetime.now().strftime("%Y-%m-%d %H:%M:%S"), side,
                        int(h.connected), battery, h.rssi, h.drops, h.idle])

    # ------------------------------------------------------------- display

    def event(self, text, when=None):
        t = datetime.fromtimestamp(when) if when else datetime.now()
        day = "" if t.date() == datetime.now().date() else t.strftime("%d %b ")
        self.events.insert(0, day + t.strftime("%H:%M:%S  ") + text)
        if any(w in text for w in ("LOST", "LOSING", "CRASH")):
            self.events.itemconfig(0, fg=RED)

    def refresh(self):
        now = time.time()
        for side, h in self.halves.items():
            c = self.cards[side]
            if h.connected is None:
                c["state"].config(text="Waiting...", fg=GREY)
                c["detail"].config(text="No report yet" if self.port else "Dongle not found")
                c["stats"].config(text="")
                continue
            if h.connected:
                c["state"].config(text="Connected", fg=GREEN)
                c["detail"].config(text="for %s" % ago(now - h.since))
            elif h.asleep:
                c["state"].config(text="Asleep", fg=GREY)
                c["detail"].config(text="for %s, press a key to wake it" % ago(now - h.since))
            elif h.idle < 0:
                c["state"].config(text="Disconnected", fg=GREY)
                c["detail"].config(text="for %s (asleep or off: no key seen since\n"
                                        "the dongle started)" % ago(now - h.since))
            else:
                c["state"].config(text="Disconnected", fg=RED)
                c["detail"].config(text="for %s, while not idle long enough to sleep:\n"
                                        "flat battery, loose wire or out of range?"
                                        % ago(now - h.since))
            lines = []
            if h.battery >= 0:
                low = "  (low)" if h.battery < 20 else ""
                known = "" if h.connected else "  (last known)"
                lines.append("Battery  %d%%, %s%s%s" % (h.battery, volts(h.battery), low, known))
            if h.connected and h.rssi:
                quality = "good" if h.rssi > -70 else "ok" if h.rssi > -85 else "weak"
                lines.append("Signal  %d dBm (%s)" % (h.rssi, quality))
            if h.idle >= 0:
                lines.append("Last key  %s ago" % ago(h.idle))
            if h.boot_time is not None:
                lines.append("Last start  %s, %s" % (
                    datetime.fromtimestamp(h.boot_time).strftime("%H:%M"), h.cause))
            lines.append("Drops since dongle start  %d" % h.drops)
            c["stats"].config(text="\n".join(lines))
        self.draw_chart()
        self.root.after(1000, self.refresh)

    def draw_chart(self):
        cv = self.chart
        cv.delete("all")
        w, hgt = cv.winfo_width(), cv.winfo_height()
        if w < 50:
            return
        left, right, top, bottom = 38, w - 8, 8, hgt - 20
        now = time.time()
        start = now - HISTORY_HOURS * 3600
        x = lambda t: left + (t - start) / (now - start) * (right - left)
        y = lambda b: bottom - b / 100 * (bottom - top)

        for b in (0, 20, 50, 100):
            cv.create_line(left, y(b), right, y(b), fill="#f1f3f5" if b != 20 else "#ffe3e3")
            cv.create_text(left - 6, y(b), text="%d%%" % b, anchor="e", fill="#868e96",
                           font=("Segoe UI", 8))
        for hours in range(0, HISTORY_HOURS + 1, 6):
            t = now - hours * 3600
            label = "now" if hours == 0 else "-%dh" % hours
            cv.create_text(x(t), bottom + 10, text=label, fill="#868e96", font=("Segoe UI", 8),
                           anchor="e" if hours == 0 else "center")

        for side in ("L", "R"):
            pts = [(t, b) for t, s, c, b in self.history if s == side and t >= start]
            segment = []
            for t, b in pts + [(None, -1)]:
                if b >= 0:
                    segment += [x(t), y(b)]
                    continue
                # Gaps (asleep/disconnected) break the line
                if len(segment) >= 4:
                    cv.create_line(*segment, fill=SIDE_COLOURS[side], width=2)
                elif len(segment) == 2:
                    cv.create_oval(segment[0] - 2, segment[1] - 2, segment[0] + 2,
                                   segment[1] + 2, fill=SIDE_COLOURS[side], outline="")
                segment = []
        cv.create_text(right, top, anchor="ne", text="Left", fill=SIDE_COLOURS["L"],
                       font=("Segoe UI", 9, "bold"))
        cv.create_text(right - 34, top, anchor="ne", text="Right", fill=SIDE_COLOURS["R"],
                       font=("Segoe UI", 9, "bold"))


if __name__ == "__main__":
    root = tk.Tk()
    App(root)
    root.mainloop()

#!/usr/bin/env python3
"""Real GNOME on Wayland, headless, in a disposable machine: open an animated
window, answer the sharing dialog with real input, move the pointer, record."""
import json, os, subprocess, sys, time
import gi
gi.require_version("Gio", "2.0")
from gi.repository import Gio, GLib

OUT = os.path.abspath(sys.argv[1]); os.makedirs(OUT, exist_ok=True)
CLOT = os.environ.get("CLOT", "dist/clot")
os.environ.update(XDG_CURRENT_DESKTOP="GNOME", XDG_SESSION_TYPE="wayland", XDG_SESSION_DESKTOP="gnome", WAYLAND_DISPLAY="clot-0", GDK_BACKEND="wayland")
bus = Gio.bus_get_sync(Gio.BusType.SESSION)
started = []
FPS = 15  # CI has no GPU: 1080p is drawn and encoded on four CPU cores

def run(*a, log):
    p = subprocess.Popen(a, stdout=open(f"{OUT}/{log}.log", "w"), stderr=subprocess.STDOUT); started.append(p); return p
def call(name, path, iface, method, args=None):
    return bus.call_sync(name, path, iface, method, args, None, 0, 15000).unpack()
def wait(what, test, seconds=40):
    end = time.time() + seconds
    while time.time() < end:
        try:
            if test(): return
        except GLib.Error: pass
        time.sleep(.3)
    sys.exit(f"timed out: {what}")
def shot(name):
    print("shot", name, call("org.gnome.Shell", "/org/gnome/Shell/Screenshot", "org.gnome.Shell.Screenshot", "Screenshot",
                             GLib.Variant("(bbs)", (True, False, f"{OUT}/{name}.png"))), flush=True)
def js(code):
    ok, text = call("org.gnome.Shell", "/org/gnome/Shell", "org.gnome.Shell", "Eval", GLib.Variant("(s)", (code,)))
    return json.loads(text) if ok and text else (ok, text)

class Input:
    N, I = "org.gnome.Mutter.RemoteDesktop", "org.gnome.Mutter.RemoteDesktop.Session"
    def __init__(self):
        self.path, = call(self.N, "/org/gnome/Mutter/RemoteDesktop", self.N, "CreateSession")
        call(self.N, self.path, self.I, "Start"); self.x = self.y = 0; self.rel(-5000, -5000); self.rel(960, 1000); self.x, self.y = 960, 1000
    def rel(self, dx, dy): call(self.N, self.path, self.I, "NotifyPointerMotionRelative", GLib.Variant("(dd)", (dx, dy)))
    def to(self, x, y, seconds=.4):
        n, x0, y0 = max(1, int(seconds * 60)), self.x, self.y
        for i in range(1, n + 1):
            t = i / n; e = t * t * (3 - 2 * t); nx, ny = x0 + (x - x0) * e, y0 + (y - y0) * e
            self.rel(nx - self.x, ny - self.y); self.x, self.y = nx, ny; time.sleep(seconds / n)
    def click(self):
        for down in (True, False): call(self.N, self.path, self.I, "NotifyPointerButton", GLib.Variant("(ib)", (0x110, down))); time.sleep(.06)
    def key(self, code):
        for down in (True, False): call(self.N, self.path, self.I, "NotifyKeyboardKeycode", GLib.Variant("(ub)", (code, down))); time.sleep(.06)

try:
    subprocess.run(["gsettings", "set", "org.gnome.desktop.interface", "enable-hot-corners", "false"], check=True)
    run("pipewire", log="pipewire"); run("wireplumber", log="wireplumber")
    run("gnome-shell", "--headless", "--wayland", "--no-x11", "--unsafe-mode", "--wayland-display", "clot-0", "--virtual-monitor", "1920x1080", log="gnome-shell")
    wait("gnome-shell", lambda: call("org.gnome.Shell", "/org/gnome/Shell", "org.freedesktop.DBus.Properties", "Get", GLib.Variant("(ss)", ("org.gnome.Shell", "ShellVersion"))))
    print("GNOME Shell", call("org.gnome.Shell", "/org/gnome/Shell", "org.freedesktop.DBus.Properties", "Get", GLib.Variant("(ss)", ("org.gnome.Shell", "ShellVersion")))[0], flush=True)
    time.sleep(3); js("Main.overview.hide()")
    run(sys.executable, os.path.join(os.path.dirname(os.path.abspath(__file__)), "gnome_window.py"), log="window")
    wait("test window", lambda: js("global.get_window_actors().some(a => a.meta_window.title == 'clot test window')") is True)
    print(subprocess.run([CLOT, "doctor"], capture_output=True, text=True).stdout, flush=True)
    hand = Input(); js("Main.overview.hide()"); time.sleep(1.5); shot("1-desktop")
    take = subprocess.Popen([CLOT, "record", "--fps", str(FPS), "--duration", "6", "--json", "--out", f"{OUT}/gnome.mp4"], stdout=subprocess.PIPE, stderr=open(f"{OUT}/clot.log", "w"), text=True, env={**os.environ, "CLOT_DEBUG": "1"})
    dialog = "global.get_window_actors().map(a => a.meta_window).filter(w => w.title != 'clot test window').map(w => { let r = w.get_frame_rect(); return [r.x, r.y, r.width, r.height, w.title]; })"
    wait("sharing dialog", lambda: js(dialog)); time.sleep(2); print("dialog", js(dialog), flush=True); shot("2-dialog")
    x, y, w, h, _ = js(dialog)[0]
    for fx, fy in json.loads(os.environ.get("CLOT_CLICKS", "[[0.5,0.38],[0.93,0.045]]")):
        hand.to(x + w * fx, y + h * fy); time.sleep(.3); hand.click(); time.sleep(.8)
    shot("3-answered")
    r = js("(() => { let r = global.get_window_actors().map(a => a.meta_window).find(w => w.title == 'clot test window').get_frame_rect(); return [r.x, r.y, r.width, r.height]; })()")
    end = time.time() + 45
    while take.poll() is None:
        if time.time() > end: take.terminate(); sys.exit("the take never finished")
        for fx, fy in ((.25, .3), (.75, .7), (.5, .5)):
            hand.to(r[0] + r[2] * fx, r[1] + r[3] * fy, .5); time.sleep(.6)
            if take.poll() is not None: break
    result = json.loads(take.stdout.read()); print(json.dumps(result, indent=1), flush=True)
    assert "error" not in result, result["error"]
    assert result["frames"] == 6 * FPS and result["pointer_frames"] > 3 * FPS and result["zooms"] >= 1, "pointer or zoom missing"
    assert result["source_width"] == r[2], f"shadow margin kept: {result['source_width']} for a window of {r[2]}"
    again = json.loads(subprocess.run([CLOT, "record", "--again", "--fps", str(FPS), "--duration", "2", "--json", "--out", f"{OUT}/again.mp4"], capture_output=True, text=True, timeout=60).stdout)
    print("again", again.get("error") or again["frames"], flush=True); assert again.get("frames") == 2 * FPS
finally:
    for p in reversed(started): p.terminate()

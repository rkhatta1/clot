"""An animated window with visible coordinates, for tests/gnome.py."""
import gi, math, time
gi.require_version("Gtk", "4.0")
from gi.repository import Gtk
def draw(area, c, w, h):
    t = time.monotonic(); c.set_source_rgb(.95, .95, .97); c.paint()
    for i in range(12):
        c.set_source_rgb(.2 + i / 20, .35, .9 - i / 20)
        c.rectangle(40 + i * (w - 80) / 12, h * .55 + math.sin(t * 2 + i / 2) * h * .25, (w - 80) / 14, 60); c.fill()
    c.set_source_rgb(.1, .1, .1); c.set_font_size(44); c.move_to(40, 80); c.show_text("clot on Ubuntu 24.04, GNOME Wayland")
def go(app):
    w = Gtk.ApplicationWindow(application=app, title="clot test window", default_width=1100, default_height=700)
    a = Gtk.DrawingArea(); a.set_draw_func(draw); w.set_child(a)
    a.add_tick_callback(lambda *_: a.queue_draw() or True); w.present()
app = Gtk.Application(application_id="dev.clot.TestWindow"); app.connect("activate", go); app.run()

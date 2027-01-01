#!/usr/bin/env python3
"""Dictation check in the throwaway GNOME session of gnome_e2e.py.

  cmake --install build --prefix /tmp/kb
  tests/dictate_e2e.py /tmp/kb speech.wav "Expected text."

Needs the models in ~/.local/share/keyboop/dictate, ffmpeg and chromium. The
shortcut, the recognition and the commit are real; only parec is a stand-in
that plays speech.wav, so the microphone stays off.
"""
import json, os, signal, subprocess, sys, time
import gnome_e2e

KEYS = "org.gnome.settings-daemon.plugins.media-keys"
SLOT = "/org/gnome/settings-daemon/plugins/media-keys/custom-keybindings/kb/"
PAGE = """<meta charset=utf-8><title>-</title><input id=t autofocus>
<input id=p type=password><script>setInterval(() => document.title =
JSON.stringify([t.value, p.value, document.activeElement.id]), 50)</script>"""


def app(out):
    import gi
    gi.require_version("Gtk", "4.0")
    from gi.repository import GLib, Gtk

    def activate(a):
        win = Gtk.ApplicationWindow(application=a, default_width=500)
        box = Gtk.Box(orientation=Gtk.Orientation.VERTICAL)
        text, secret = Gtk.Entry(), Gtk.PasswordEntry()
        box.append(text)
        box.append(secret)
        win.set_child(box)

        def dump():
            in_secret = secret.get_state_flags() & Gtk.StateFlags.FOCUS_WITHIN
            win.set_title(json.dumps([text.get_text(), secret.get_text(),
                                      "p" if in_secret else "t"]))
            return True
        GLib.timeout_add(50, dump)
        win.present()
    a = Gtk.Application(application_id="keyboop.e2e")
    a.connect("activate", activate)
    a.run([])


def inner():
    from gi.repository import Gio, GLib
    root, prefix = os.environ["KB_ROOT"], os.environ["KB_PREFIX"]
    want = os.environ["KB_WANT"]
    data = os.environ["XDG_DATA_HOME"] + "/keyboop"
    os.makedirs(data, exist_ok=True)
    os.symlink(os.environ["KB_MODELS"], data + "/dictate")
    # The stand-in for the microphone.
    os.makedirs(root + "/bin")
    subprocess.run(["ffmpeg", "-v", "error", "-i", os.environ["KB_WAV"], "-ac",
                    "1", "-ar", "16000", "-f", "f32le", root + "/pcm"],
                   check=True)
    with open(root + "/bin/parec", "w") as f:
        f.write(f"#!/bin/sh\necho x >> {root}/recorded\ncat {root}/pcm\n"
                "exec sleep 60\n")
    os.chmod(root + "/bin/parec", 0o755)
    os.environ["PATH"] = f"{root}/bin:{os.environ['PATH']}"

    us, ru = gnome_e2e.US, gnome_e2e.RU
    for schema, key, val in (
            ("org.gnome.desktop.input-sources", "sources",
             f"[('ibus','{us}'),('ibus','{ru}')]"),
            ("org.gnome.shell", "enabled-extensions", f"['{gnome_e2e.UUID}']"),
            ("org.gnome.shell", "welcome-dialog-last-shown-version", "999"),
            (KEYS, "custom-keybindings", f"['{SLOT}']"),
            (f"{KEYS}.custom-keybinding:{SLOT}", "name", "Dictate"),
            (f"{KEYS}.custom-keybinding:{SLOT}", "binding",
             "<Control><Alt>space"),
            (f"{KEYS}.custom-keybinding:{SLOT}", "command",
             f"{prefix}/bin/keyboop-dictate")):
        subprocess.run(["gsettings", "set", schema, key, val], check=True)
    shell = subprocess.Popen(
        ["gnome-shell", "--headless", "--virtual-monitor", "1280x800",
         "--wayland-display", "kb-e2e", "--unsafe-mode"],
        stdout=subprocess.DEVNULL)
    env = dict(os.environ, WAYLAND_DISPLAY="kb-e2e")
    bus = Gio.bus_get_sync(Gio.BusType.SESSION, None)

    def call(name, path, iface, method, args=None):
        return bus.call_sync(name, path, iface, method, args, None, 0, 5000,
                             None).unpack()

    def js(code):
        try:
            return json.loads(call("org.gnome.Shell", "/org/gnome/Shell",
                                   "org.gnome.Shell", "Eval",
                                   GLib.Variant("(s)", (code,)))[1] or "null")
        except GLib.Error:
            return None

    def wait(cond, what, secs=20):
        end = time.time() + secs
        while time.time() < end:
            if cond():
                return
            time.sleep(.1)
        print("FAIL timeout:", what, state(), flush=True)
        sys.exit(1)

    def has_name(name):
        return call("org.freedesktop.DBus", "/", "org.freedesktop.DBus",
                    "NameHasOwner", GLib.Variant("(s)", (name,)))[0]

    wait(lambda: js("Main.layoutManager._startingUp") is False, "shell")
    wait(lambda: js("Main.overview.hide(); Main.overview.visible") is False,
         "overview")
    wait(lambda: has_name("io.github.grmllnn.Keyboop"), "engine on the bus")
    gsd = next(p for p in ("/usr/lib/gsd-media-keys",
                           "/usr/libexec/gsd-media-keys") if os.path.exists(p))
    procs = [subprocess.Popen([gsd], env=env)]
    rd = "org.gnome.Mutter.RemoteDesktop"
    sess, = call(rd, "/org/gnome/Mutter/RemoteDesktop", rd, "CreateSession")
    call(rd, sess, rd + ".Session", "Start")

    def tap(*codes):
        for down, seq in ((True, codes), (False, codes[::-1])):
            for c in seq:
                call(rd, sess, rd + ".Session", "NotifyKeyboardKeycode",
                     GLib.Variant("(ub)", (c, down)))

    def state():
        """[text, password, focused field], or None without a test window."""
        title = js("global.display.focus_window?.title ?? ''") or ""
        try:
            return json.loads(title[:title.rindex("]") + 1])
        except ValueError:
            return None

    def recordings():
        try:
            return len(open(root + "/recorded").readlines())
        except FileNotFoundError:
            return 0

    def running():
        return has_name("io.github.grmllnn.Keyboop.Dictate")

    def toggle():
        tap(29, 56, 57)  # Ctrl+Alt+Space

    def dictate(between=lambda: None):
        n = recordings()
        toggle()
        wait(lambda: recordings() > n, "recording")
        time.sleep(.3)
        between()
        toggle()
        wait(lambda: not running(), "recognition")
        time.sleep(.4)

    fails = 0

    def check(what, got, expected):
        nonlocal fails
        ok = got == expected
        fails += not ok
        print("ok  " if ok else "FAIL", what, got,
              "" if ok else f"want {expected}", flush=True)

    def refused(what, expected):
        n = recordings()
        toggle()
        time.sleep(1.2)
        check(what, (state(), recordings() - n, running()),
              (expected, 0, False))

    def fields(name):
        wait(lambda: (state() or [0, 0, 0])[2] == "t", name + " window")
        time.sleep(1)
        dictate()
        check(name + " text", state(), [want, "", "t"])
        dictate()
        twice = f"{want} {want}"
        check(name + " twice", state(), [twice, "", "t"])

        def to_password():
            tap(15)
            wait(lambda: state()[2] == "p", "Tab to password")
            time.sleep(.3)
        dictate(to_password)
        check(name + " moved to password", state(), [twice, "", "p"])
        refused(name + " password", [twice, "", "p"])

    time.sleep(1)
    refused("no window", None)
    procs.append(subprocess.Popen([sys.executable, __file__, "--app", "-"],
                                  env=env))
    fields("GTK4")
    procs.pop().terminate()
    wait(lambda: state() is None, "GTK window closed")
    open(root + "/page.html", "w").write(PAGE)
    procs.append(subprocess.Popen(
        ["chromium", "--ozone-platform=wayland", "--no-first-run",
         "--password-store=basic", f"--user-data-dir={root}/chromium",
         f"--app=file://{root}/page.html"], env=env,
        stdout=subprocess.DEVNULL))
    fields("Chromium")
    for p in procs:
        p.terminate()
    shell.send_signal(signal.SIGTERM)
    return 1 if fails else 0


if __name__ == "__main__":
    if sys.argv[1] == "--inner":
        sys.exit(inner())
    if sys.argv[1] == "--app":
        sys.exit(app(sys.argv[2]))
    gnome_e2e.__file__ = os.path.abspath(__file__)  # outer() re-runs this file
    os.environ.update(
        KB_PREFIX=os.path.abspath(sys.argv[1]),
        KB_WAV=os.path.abspath(sys.argv[2]), KB_WANT=sys.argv[3],
        KB_MODELS=os.path.expanduser("~/.local/share/keyboop/dictate"))
    sys.exit(gnome_e2e.outer(os.environ["KB_PREFIX"]))

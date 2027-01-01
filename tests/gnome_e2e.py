#!/usr/bin/env python3
"""End-to-end check in a throwaway headless GNOME session (GTK4 text view).

  cmake --install build --prefix /tmp/kb && tests/gnome_e2e.py /tmp/kb

Needs gnome-shell, ibus, python-gobject, GTK4. Own HOME, buses and Wayland
socket, so the running session is not touched. Covers what unit tests cannot:
do Backspaces reach a Wayland client, does the commit land after them, does
the layout really switch, does fast typing into a sluggish app stay in order.
"""
import glob, json, os, shutil, signal, subprocess, sys, tempfile, time

UUID = "keyboop-switch@keyboop"
US, RU = "keyboop:us", "keyboop:ru"


def outer(prefix):
    root = tempfile.mkdtemp(prefix="kb-e2e-")
    env = {k: v for k, v in os.environ.items() if k not in (
        "DISPLAY", "WAYLAND_DISPLAY", "DBUS_SESSION_BUS_ADDRESS", "XAUTHORITY",
        "IBUS_ADDRESS", "NOTIFY_SOCKET", "XDG_SESSION_ID")}
    home, run, comp = (f"{root}/{d}" for d in ("home", "run", "component"))
    ext = f"{home}/.local/share/gnome-shell/extensions"
    for d in (run, comp, ext, f"{home}/.config/keyboop"):
        os.makedirs(d, 0o700)
    # Relocate the component: <exec> has the configured prefix baked in.
    xml = open(f"{prefix}/share/ibus/component/keyboop.xml").read()
    a, b = xml.index("<exec>") + 6, xml.index("</exec>")
    engine = glob.glob(f"{prefix}/lib*/ibus-engine-keyboop")[0]
    open(f"{comp}/keyboop.xml", "w").write(
        xml[:a] + engine + " --ibus" + xml[b:])
    for f in ("dconf", "simple"):  # ibus-daemon exits without a config backend
        shutil.copy(f"/usr/share/ibus/component/{f}.xml", comp)
    shutil.copytree(f"{prefix}/share/keyboop/gnome-extension/{UUID}",
                    f"{ext}/{UUID}")
    env.update(
        HOME=home, XDG_RUNTIME_DIR=run, XDG_CONFIG_HOME=f"{home}/.config",
        XDG_CACHE_HOME=f"{home}/.cache", XDG_DATA_HOME=f"{home}/.local/share",
        IBUS_COMPONENT_PATH=comp, KEYBOOP_DATA_DIR=f"{prefix}/share/keyboop",
        XDG_CURRENT_DESKTOP="GNOME", XDG_SESSION_TYPE="wayland",
        LC_ALL="C.UTF-8", KB_ROOT=root)
    # Nested: the outer bus plays the system bus, hiding the real logind/GDM.
    inner = ('export DBUS_SYSTEM_BUS_ADDRESS="$DBUS_SESSION_BUS_ADDRESS"; '
             'exec dbus-run-session -- "$@"')
    try:
        return subprocess.run(
            ["timeout", "-k", "5", "90", "dbus-run-session", "--", "sh", "-c",
             inner, "sh", sys.executable, __file__, "--inner"],
            env=env, stderr=open(f"{root}/err.log", "w")).returncode
    finally:
        for _ in range(20):  # portal/gvfs FUSE mounts go away a bit later
            shutil.rmtree(root, ignore_errors=True)
            if not os.path.exists(root):
                break
            time.sleep(.2)


def app(out):
    import gi
    gi.require_version("Gtk", "4.0")
    from gi.repository import GLib, Gtk

    def activate(a):
        win = Gtk.ApplicationWindow(application=a, default_width=500)
        view = Gtk.TextView()
        win.set_child(view)
        buf = view.get_buffer()

        def dump(*_):
            s = buf.get_text(buf.get_start_iter(), buf.get_end_iter(), True)
            open(out + "~", "w").write(json.dumps(s))
            os.replace(out + "~", out)
            return True
        GLib.timeout_add(50, dump)

        def lag(*_):
            if os.path.exists(out + ".slow"):
                time.sleep(.03)
            return False
        keys = Gtk.EventControllerKey()
        keys.set_propagation_phase(Gtk.PropagationPhase.CAPTURE)
        keys.connect("key-pressed", lag)
        view.add_controller(keys)
        win.present()
    a = Gtk.Application(application_id="keyboop.e2e")
    a.connect("activate", activate)
    a.run([])


def inner():
    from gi.repository import Gio, GLib
    root = os.environ["KB_ROOT"]
    out = f"{root}/text.json"
    src = f"[('ibus','{US}'),('ibus','{RU}')]"
    for schema, key, val in (
            ("org.gnome.desktop.input-sources", "sources", src),
            ("org.gnome.shell", "enabled-extensions", f"['{UUID}']"),
            ("org.gnome.shell", "welcome-dialog-last-shown-version", "999")):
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
            return call("org.gnome.Shell", "/org/gnome/Shell",
                        "org.gnome.Shell", "Eval",
                        GLib.Variant("(s)", (code,)))[1]
        except GLib.Error:
            return None

    def engine():
        return subprocess.run(["ibus", "engine"], env=env, text=True,
                              stdout=subprocess.PIPE).stdout.strip()

    def wait(cond, what):
        for _ in range(150):
            if cond():
                return
            time.sleep(.2)
        sys.exit(f"timeout: {what}")

    wait(lambda: js("Main.layoutManager._startingUp") == "false", "shell")
    wait(lambda: js("Main.overview.hide(); Main.overview.visible") == "false",
         "overview")
    wait(lambda: engine().startswith("keyboop"), "ibus engine")
    rd = "org.gnome.Mutter.RemoteDesktop"
    sess, = call(rd, "/org/gnome/Mutter/RemoteDesktop", rd, "CreateSession")
    call(rd, sess, rd + ".Session", "Start")
    client = subprocess.Popen([sys.executable, __file__, "--app", out], env=env)
    wait(lambda: os.path.exists(out), "GTK window")
    time.sleep(1)

    def key(code, down):
        call(rd, sess, rd + ".Session", "NotifyKeyboardKeycode",
             GLib.Variant("(ub)", (code, down)))

    def tap(code, *mods, gap=.02):
        for m in mods:
            key(m, True)
        key(code, True)
        key(code, False)
        for m in reversed(mods):
            key(m, False)
        time.sleep(gap)

    codes = {" ": 57, "\n": 28}
    for base, row in ((16, "qwertyuiop[]"), (30, "asdfghjkl;'"),
                      (44, "zxcvbnm,./"), (2, "1234567890")):
        codes.update((c, base + i) for i, c in enumerate(row))
    CTRL, ALT, SHIFT = 29, 56, 42

    def typ(s, gap=.02):
        for c in s:
            tap(codes[c], gap=gap)

    def burst(s):
        typ(s, .001)
        time.sleep(1)

    def hotkey():
        tap(codes["k"], CTRL, ALT)
        time.sleep(.5)

    def auto(v):
        open(os.environ["HOME"] + "/.config/keyboop/config", "w").write(
            f"auto={v}\nhotkey=Control+Alt+k\n")
        time.sleep(1.1)  # the engine compares mtime in whole seconds

    fails = 0

    def case(start, steps, want, end):
        nonlocal fails
        call("org.gnome.Shell", "/org/gnome/Shell/Extensions/KeyboopSwitch",
             "org.gnome.Shell.Extensions.KeyboopSwitch", "Activate",
             GLib.Variant("(s)", (start,)))
        time.sleep(.4)
        tap(codes["a"], CTRL)
        tap(14)
        time.sleep(.3)
        for s in steps:
            s() if callable(s) else typ(s)
        time.sleep(.7)
        got = json.load(open(out)), engine()
        ok = got == (want, end)
        fails += not ok
        print("ok  " if ok else "FAIL", got, "" if ok else f"want {want, end}",
              flush=True)

    auto("on")
    case(US, ["hello "], "hello ", US)
    case(US, ["ghbdtn "], "привет ", RU)
    case(RU, ["hello "], "hello ", US)
    case(US, ["ghbdtn rfr ltkf "], "привет как дела ", RU)
    case(US, ["ghbdtn\nrfr "], "привет\nкак ", RU)
    case(US, ["hello", hotkey, " "], "руддщ ", RU)
    open(out + ".slow", "w").close()
    case(US, [lambda: burst("ghbdtn rfr ltkf ")], "привет как дела ", RU)
    case(US, [lambda: burst("ghbdtn\nrfr ltkf ")], "привет\nкак дела ", RU)
    os.unlink(out + ".slow")
    auto("off")
    case(US, ["ghbdtn "], "ghbdtn ", US)
    case(US, ["ghbdtn", hotkey], "привет", RU)
    case(RU, ["hello", hotkey], "hello", US)
    case(US, ["ghbdtn", hotkey, hotkey], "ghbdtn", US)
    case(US, ["123 ghbdtn", lambda: [tap(105, SHIFT) for _ in range(6)],
              hotkey], "123 привет", RU)
    client.terminate()
    shell.send_signal(signal.SIGTERM)
    return 1 if fails else 0


if __name__ == "__main__":
    if sys.argv[1] == "--inner":
        sys.exit(inner())
    if sys.argv[1] == "--app":
        sys.exit(app(sys.argv[2]))
    sys.exit(outer(os.path.abspath(sys.argv[1])))

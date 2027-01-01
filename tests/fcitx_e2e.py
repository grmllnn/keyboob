#!/usr/bin/env python3
"""End-to-end check of the Fcitx5 addon against a real, throwaway fcitx5.

  make FCITX=ON IBUS=OFF
  DESTDIR=/tmp/kb cmake --install build && tests/fcitx_e2e.py /tmp/kb/usr

(DESTDIR, not --prefix: Fcitx5 dictates an absolute path for addons.)

Needs fcitx5 and python-gobject. Own HOME and bus, so a running fcitx5 is not
touched. The "apps" are D-Bus input contexts, the protocol fcitx5-gtk and
fcitx5-qt speak: like toolkits, they queue key events but insert commits at
once, and differ in how well they report their text.
"""
import glob, os, shutil, subprocess, sys, tempfile, time
from concurrent.futures import ThreadPoolExecutor

US, RU = "keyboard-us", "keyboard-ru"
SHIFT, CTRL, ALT = 42, 29, 56  # evdev codes
MODS = {SHIFT: (0xffe1, 1), CTRL: (0xffe3, 4), ALT: (0xffe9, 8)}
BACKSPACE = 14
KEYS = {" ": (57, 0x20), "\n": (28, 0xff0d), "\t": (15, 0xff09),
        "\b": (BACKSPACE, 0xff08)}
for base, row in ((16, "qwertyuiop[]"), (30, "asdfghjkl;'"),
                  (44, "zxcvbnm,./"), (2, "1234567890")):
    KEYS.update((c, (base + i, ord(c))) for i, c in enumerate(row))
SURROUNDING, TERMINAL, PASSWORD = 1 << 6, 1 << 32, 1 << 3
ORDER_FIX = 1 << 37  # set by fcitx5-qt and the GTK3 module, not by GTK4
APPS = {  # App() arguments
    "reports text": dict(report="always"),
    "silent": dict(),
    "slow silent": dict(key_delay=.03),
    "lagging": dict(report="always", lag=.04),
    "stale": dict(report="once"),
    "quiet about commits": dict(report="always", quiet=True),
}
GROUPS = [*APPS, "special fields", "options"]  # each in its own fcitx5, in parallel


def addon_dirs(prefix):  # lib, lib64 or Debian's lib/<triplet>
    return glob.glob(f"{prefix}/lib*/fcitx5") + \
        glob.glob(f"{prefix}/lib/*/fcitx5")


def outer(prefix, group):
    root = tempfile.mkdtemp(prefix="kb-e2e-")
    env = {k: v for k, v in os.environ.items() if k not in (
        "DISPLAY", "WAYLAND_DISPLAY", "DBUS_SESSION_BUS_ADDRESS")}
    conf = f"{root}/.config"
    os.makedirs(f"{conf}/fcitx5")
    os.makedirs(f"{conf}/keyboop")
    os.makedirs(f"{root}/run", 0o700)
    open(f"{conf}/fcitx5/profile", "w").write(
        "[Groups/0]\nName=Default\nDefault Layout=us\nDefaultIM=keyboard-ru\n"
        f"[Groups/0/Items/0]\nName={US}\nLayout=\n"
        f"[Groups/0/Items/1]\nName={RU}\nLayout=\n[GroupOrder]\n0=Default\n")
    if group == "options":
        # The shipped example with two options changed.
        os.makedirs(f"{conf}/fcitx5/conf")
        example = open(f"{os.path.dirname(os.path.abspath(__file__))}"
                       "/../src/fcitx5/keyboop.conf.example").read()
        open(f"{conf}/fcitx5/conf/keyboop.conf", "w").write(
            example.replace("LiveFix=False", "LiveFix=True")
            .replace("HotkeyMode=combo", "HotkeyMode=doubletap"))
    lib = addon_dirs(prefix) + addon_dirs("/usr")
    env.update(HOME=root, XDG_CONFIG_HOME=conf, XDG_RUNTIME_DIR=f"{root}/run",
               XDG_DATA_HOME=f"{root}/.local/share",
               XDG_DATA_DIRS=f"{prefix}/share:/usr/share",
               FCITX_ADDON_DIRS=":".join(lib),
               KEYBOOP_DATA_DIR=f"{prefix}/share/keyboop")
    try:
        return subprocess.run(
            ["timeout", "-k", "5", "60", "dbus-run-session", "--",
             sys.executable, __file__, "--inner", group], env=env, text=True,
            stdout=subprocess.PIPE)
    finally:
        shutil.rmtree(root, ignore_errors=True)


def inner(group):
    from gi.repository import Gio, GLib
    log = open(os.environ["HOME"] + "/fcitx.log", "w+")
    daemon = subprocess.Popen(
        ["fcitx5", "--disable=all",
         "--enable=dbus,dbusfrontend,keyboard,keyboop"], stderr=log)
    bus = Gio.bus_get_sync(Gio.BusType.SESSION, None)
    # Calls pass flag 1, NO_AUTO_START: D-Bus must not spawn a second fcitx5.
    name, iface = "org.fcitx.Fcitx5", "org.fcitx.Fcitx.InputContext1"
    loop = GLib.MainContext.default()

    def run(seconds):
        end = time.monotonic() + seconds
        while time.monotonic() < end:
            while loop.iteration(False):
                pass
            time.sleep(.001)

    def call(path, iface, method, args=None):
        return bus.call_sync(name, path, iface, method, args, None, 1, 3000,
                             None).unpack()

    def control(method, args=None):
        return call("/controller", "org.fcitx.Fcitx.Controller1", method, args)

    for _ in range(100):
        try:
            control("CurrentInputMethod")
            break
        except GLib.Error:
            time.sleep(.1)

    class App:
        """One text field. `report`: "always", "never" or "once" (on focus).

        `quiet`, as Firefox: after a commit it keeps repeating the old text
        until a key changes something.
        """

        def __init__(self, caps=0, program="e2e", report="never", lag=0, key_delay=.015,
                     quiet=False, gtk4=False):
            self.report, self.lag, self.key_delay = report, lag, key_delay
            self.before = self.after = ""
            self.selected = 0  # chars before the caret
            self.held = 0
            self.quiet, self.told = quiet, None
            self.gtk4 = gtk4
            if report != "never":
                caps |= SURROUNDING
            if not gtk4:
                caps |= ORDER_FIX
            self.path, _ = call(
                "/org/freedesktop/portal/inputmethod",
                "org.fcitx.Fcitx.InputMethod1", "CreateInputContext",
                GLib.Variant("(a(ss))", ([("program", program)],)))
            bus.signal_subscribe(name, iface, None, self.path, None, 0,
                                 self.on_signal)
            self.send("SetCapability", "(t)", caps)
            self.send("FocusIn")
            self.tell()

        def send(self, method, sig=None, *args, done=None):
            bus.call(name, self.path, iface, method,
                     GLib.Variant(sig, args) if sig else None, None, 1, 3000,
                     None, done)

        def tell(self):
            pos = len(self.before)
            self.told = self.before + self.after, pos, pos - self.selected
            self.send("SetSurroundingText", "(suu)", *self.told)

        def changed(self, commit=False):
            if self.quiet and commit:
                return self.send("SetSurroundingText", "(suu)", *self.told)
            if self.report == "always":
                text = (self.before, self.after, self.selected)
                if not self.lag:
                    return self.tell()
                def late():
                    now = self.before, self.after, self.selected
                    self.before, self.after, self.selected = text
                    self.tell()
                    self.before, self.after, self.selected = now
                GLib.timeout_add(int(self.lag * 1000), late)

        def insert(self, s, commit=False):
            if self.selected:
                self.before = self.before[:-self.selected]
                self.selected = 0
            self.before += s
            self.changed(commit)

        def on_signal(self, _c, _s, _p, _i, signal, args):
            args = args.unpack()
            if signal == "CommitString":
                self.insert(args[0], True)
            elif signal == "DeleteSurroundingText":
                off, n = args
                pos = len(self.before) + off
                text = self.before + self.after
                self.before, self.after = text[:pos], text[pos + n:]
                self.changed(True)
            elif signal == "ForwardKey" and not args[2] and not self.gtk4:
                self.queue(args[0], args[1])

        def queue(self, sym, state):
            GLib.timeout_add(int(self.key_delay * 1000), self.press, sym,
                             state)

        def press(self, sym, state):
            if sym == 0xff08:
                if self.selected:
                    return self.insert("")
                words = self.before.rstrip().rpartition(" ")
                self.before = (words[0] if state & 12 else self.before[:-1])
                self.changed()
                if self.report == "always":
                    self.send("Reset")  # as GTK does
            elif not state & 12:
                self.insert({0xff0d: "\n", 0xff09: "\t"}.get(sym) or chr(sym))

        def key(self, code, sym, down):
            state = self.held
            if self.quiet:
                self.send("SetSurroundingText", "(suu)", *self.told)

            def done(b, res):
                if not b.call_finish(res).unpack()[0] and down \
                        and sym < 0xffe0:
                    self.queue(sym, state)
            self.send("ProcessKeyEvent", "(uuubu)", sym, code + 8, state,
                      not down, 0, done=done)

        def tap(self, code, sym, *mods):
            for m in mods:
                self.key(m, MODS[m][0], True)
                self.held |= MODS[m][1]
            self.key(code, sym, True)
            self.key(code, sym, False)
            for m in reversed(mods):
                self.key(m, MODS[m][0], False)
                self.held &= ~MODS[m][1]
            run(.045)  # slower than any key_delay

        def type(self, s):
            for c in s:
                self.tap(*KEYS[c])

        def hotkey(self):
            self.tap(*KEYS["k"], CTRL, ALT)
            run(.25)

    def auto(v):
        open(os.environ["HOME"] + "/.config/keyboop/config", "w").write(
            f"auto={v}\nhotkey=Control+Alt+k\n")

    fails = 0

    def case(title, app_args, start, steps, want, end):
        nonlocal fails
        app = App(**app_args)
        run(.03)
        control("SetCurrentIM", GLib.Variant("(s)", (start,)))
        run(.03)
        for s in steps:
            s(app) if callable(s) else app.type(s)
        run(.5)
        got = app.before + "|" + app.after, control("CurrentInputMethod")[0]
        ok = got == (want if "|" in want else want + "|", end)
        fails += not ok
        print("ok  " if ok else "FAIL", f"{title}:", got,
              "" if ok else f"want {want, end}", flush=True)
        app.send("DestroyIC")

    hotkey = App.hotkey
    pause = lambda a: run(.2)
    ctrl_s = lambda a: a.tap(*KEYS["s"], CTRL)

    def click(before, after="", selected=0):  # the caret moves, no Reset
        def step(a):
            run(.1)
            a.before, a.after, a.selected = before, after, selected
            a.changed()
            run(.05)
        return step

    if group in APPS:
        def t(*args):
            case(group, APPS[group], *args)
        auto("on")
        t(US, ["hello "], "hello ", US)
        t(US, ["ghbdtn "], "привет ", RU)
        t(RU, ["hello "], "hello ", US)
        t(US, ["ghbdtn rfr ltkf "], "привет как дела ", RU)
        t(US, ["ghbdtn\nrfr "], "привет\nкак ", RU)
        auto("off")
        t(US, ["ghbdtn "], "ghbdtn ", US)
        t(US, ["ghbdtn", hotkey], "привет", RU)
        t(RU, ["ghbdtn", hotkey], "ghbdtn", US)
        t(US, ["ghbdtn", hotkey, pause, hotkey], "ghbdtn", US)
        t(US, ["ghbdtn ", hotkey], "привет ", RU)
        t(US, ["ghbdttn\b\bn", hotkey], "привет", RU)
        t(US, ["ghbdtn", ctrl_s, hotkey], "ghbdtn", US)
    elif group == "options":
        tap = lambda a: a.tap(*KEYS["k"], CTRL, ALT)
        for a in (APPS["reports text"], APPS["silent"]):
            auto("on")
            case("live fix", a, US, ["ghbdtn"], "привет", RU)
            auto("off")
            case("single tap", a, US, ["ghbdtn", tap], "ghbdtn", US)
            case("double tap", a, US, ["ghbdtn", tap, tap], "привет", RU)
    else:
        good = APPS["reports text"]
        auto("on")
        case("terminal", dict(caps=TERMINAL), US, ["ghbdtn "], "ghbdtn ", US)
        case("terminal", dict(caps=TERMINAL), US, ["ghbdtn", hotkey],
             "привет", RU)
        case("terminal by name", dict(program="gnome-terminal-server"), US,
             ["ghbdtn "], "ghbdtn ", US)
        case("silent gtk4", dict(gtk4=True), US, ["ghbdtn ", hotkey],
             "ghbdtn ", US)
        case("password", dict(caps=PASSWORD), US, ["ghbdtn", hotkey, " "],
             "ghbdtn ", US)
        case("caret moved", good, US,
             ["ghb", click("мама мыла ", " раму"), "dtn "],
             "мама мыла dtn | раму", US)
        case("caret moved", good, US,
             ["ghbdtn", click("мама мыла", " раму"), hotkey],
             "мама мыла| раму", US)
        case("selection", good, US,
             ["ghbdtn", click("мама мыла", " раму", 4), hotkey],
             "мама vskf| раму", US)
        # Nobody confirms that nothing is selected beyond the reported text.
        case("selection at the edge", good, US,
             [click("мама мыла", "", 4), hotkey], "мама мыла", US)
        case("selection in a terminal", dict(good, caps=TERMINAL), US,
             [click("мама мыла", " раму", 4), hotkey],
             "мама мыла| раму", US)

    dead = daemon.poll() is not None
    daemon.terminate()
    daemon.wait()
    if fails or dead:
        log.seek(0)
        print(log.read()[-3000:])
    if dead:
        print("fcitx5 died")
    return 1 if fails or dead else 0


if __name__ == "__main__":
    if sys.argv[1] == "--inner":
        sys.exit(inner(sys.argv[2]))
    prefix = os.path.abspath(sys.argv[1])
    if not any(os.path.exists(f"{d}/keyboop.so") for d in addon_dirs(prefix)):
        sys.exit(f"no Keyboop addon under {prefix}/lib")
    with ThreadPoolExecutor() as pool:
        results = list(pool.map(lambda g: outer(prefix, g), GROUPS))
    print("".join(r.stdout for r in results), end="")
    sys.exit(any(r.returncode for r in results))

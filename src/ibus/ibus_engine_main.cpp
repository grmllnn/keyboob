/*
 * Keyboop IBus engine — one engine per layout (keyboop:us, keyboop:ru, …).
 * Keys pass through to the app (no preedit); the engine only tracks them.
 *
 * Replacing text = Backspace × N, wait until the app has applied them, then
 * commit. Two rules learned the hard way:
 *  - forwarded keys need a real evdev keycode: Wayland clients never see the
 *    keysym, so keycode 0 is a silent no-op (ghbdtn → ghbdtnпривет);
 *  - no ibus_engine_delete_surrounding_text: mutter dereferences a NULL
 *    surrounding buffer and takes the whole session down.
 *
 * Modes: --xml | --ibus
 */
#include "active_keymap.hpp"
#include "engine.hpp"
#include "gnome_sources.hpp"
#include "keymap.hpp"
#include "layout_data.hpp"
#include "user_settings.hpp"
#include "utf8.hpp"
#include "xkb_pair.hpp"

#include <gio/gio.h>
#include <ibus.h>

#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <cctype>
#include <deque>
#include <string>
#include <utility>
#include <vector>

#ifndef KEYBOOP_LIBEXECDIR
#error "KEYBOOP_LIBEXECDIR must be set by CMake"
#endif

namespace {

IBusBus *g_bus = nullptr;
GDBusConnection *g_session = nullptr; // org.gnome.Shell lives here
std::string g_sources_fp;

void refresh_user_settings(keyboop::Engine &eng) {
  const auto &us = keyboop::cached_user_settings();
  eng.settings().auto_enabled = us.auto_enabled;
  eng.settings().manual_hotkeys = {us.hotkey};
}

void ensure_data_loaded() {
  static bool once = false;
  if (once)
    return;
  once = true;
  keyboop::LayoutData::shared().load_from_search_path();
}

std::string sources_fingerprint(
    const std::vector<keyboop::InputSource> &sources) {
  std::string fp;
  fp.reserve(sources.size() * 12);
  for (const auto &s : sources) {
    fp.push_back(static_cast<char>('0' + static_cast<int>(s.kind)));
    fp += s.id;
    fp.push_back(';');
  }
  return fp;
}

// In-process GSettings: this runs on every focus change, and forking
// `gsettings` there stalled the first key in each popup.
std::vector<keyboop::InputSource> read_sources() {
  static GSettings *settings = []() -> GSettings * {
    const char *id = "org.gnome.desktop.input-sources";
    auto *src = g_settings_schema_source_get_default();
    auto *schema =
        src ? g_settings_schema_source_lookup(src, id, TRUE) : nullptr;
    if (!schema)
      return nullptr; // g_settings_new() would abort
    g_settings_schema_unref(schema);
    return g_settings_new(id);
  }();
  if (!settings)
    return {};
  GVariant *v = g_settings_get_value(settings, "sources");
  gchar *raw = g_variant_print(v, FALSE);
  auto out = keyboop::parse_gnome_sources_value(raw);
  g_free(raw);
  g_variant_unref(v);
  return out;
}

void refresh_active_keymap(const keyboop::XkbLayoutId *active) {
  auto sources = read_sources();
  auto fp = sources_fingerprint(sources);
  if (fp == g_sources_fp && keyboop::ActiveKeymap::shared().ready())
    return;
  g_sources_fp = std::move(fp);

  auto layouts = keyboop::layout_ids_from_sources(sources);
  if (layouts.empty()) {
    layouts.push_back(keyboop::XkbLayoutId::parse("us"));
    layouts.push_back(keyboop::XkbLayoutId::parse("ru"));
  }
  auto pair = keyboop::pick_latin_cyrillic_pair(layouts, active);
  if (pair.ok)
    keyboop::ActiveKeymap::shared().use_pair(std::move(pair));
  else
    keyboop::ActiveKeymap::shared().use_builtin_us_ru();
}

typedef struct _KeyboopEngine {
  IBusEngine parent;
  keyboop::Engine *core; // shared, see shared_core()
  keyboop::XkbLayoutId *layout;
  gchar *engine_name;
  guint purpose;
} KeyboopEngine;

typedef struct _KeyboopEngineClass {
  IBusEngineClass parent;
} KeyboopEngineClass;

void commit_utf8(IBusEngine *engine, const std::string &ch) {
  if (ch.empty())
    return;
  IBusText *t = ibus_text_new_from_string(ch.c_str());
  ibus_engine_commit_text(engine, t);
}

std::string utf8_slice_chars(const gchar *txt, guint from, guint to) {
  if (!txt || to <= from)
    return {};
  if (!g_utf8_validate(txt, -1, nullptr))
    return {};
  const guint len = static_cast<guint>(g_utf8_strlen(txt, -1));
  if (from >= len || to > len)
    return {};
  const gchar *a = g_utf8_offset_to_pointer(txt, static_cast<glong>(from));
  const gchar *b = g_utf8_offset_to_pointer(txt, static_cast<glong>(to));
  if (b < a)
    return {};
  return std::string(a, b);
}

std::string run_selection_cmd(const char *cmd) {
  gchar *out = nullptr;
  gint status = 0;
  GError *err = nullptr;
  if (!g_spawn_command_line_sync(cmd, &out, nullptr, &status, &err) ||
      status != 0) {
    g_clear_error(&err);
    g_free(out);
    return {};
  }
  std::string s = out ? out : "";
  g_free(out);
  while (!s.empty() && (s.back() == '\n' || s.back() == '\r'))
    s.pop_back();
  return s;
}

std::string read_primary_selection() {
  // Mutter has no data-control protocol, so wl-paste maps a window and takes
  // the focus — that closes popups and resets the input context mid-convert.
  // xclip (XWayland mirrors PRIMARY) does not.
  const gchar *desktop = g_getenv("XDG_CURRENT_DESKTOP");
  const bool gnome = desktop && std::strstr(desktop, "GNOME");
  if (!gnome && g_getenv("WAYLAND_DISPLAY")) {
    std::string s = run_selection_cmd("wl-paste -n -p");
    if (!s.empty())
      return s;
  }
  if (g_getenv("DISPLAY"))
    return run_selection_cmd("xclip -o -selection primary");
  return {};
}

// One keyboard, one caret: layouts are separate IBusEngine objects, but the
// typed-text buffer must survive our own us → ru switch.
keyboop::Engine *shared_core() {
  static keyboop::Engine core;
  return &core;
}

// Linux evdev codes; IBus adds the XKB offset (+8) itself.
constexpr guint kEvBackspace = 14;
constexpr guint kEvDelete = 111;

void tap_key(KeyboopEngine *self, guint keyval, guint keycode, guint state) {
  auto *engine = reinterpret_cast<IBusEngine *>(self);
  ibus_engine_forward_key_event(engine, keyval, keycode, state);
  ibus_engine_forward_key_event(engine, keyval, keycode,
                                state | IBUS_RELEASE_MASK);
}

// Layout the user should be typing in after a conversion. GNOME needs a few
// dozen ms to switch (or never does, if the Shell extension is missing), so
// until then the engine translates keys itself.
struct LayoutFlip {
  bool active = false;
  bool to_cyrillic = false;
  gint64 until = 0; // µs; 0 = until the switch lands or focus changes
} g_flip;

// Resets and focus changes before this moment are echoes of our own edit.
gint64 g_quiet_until = 0;
void quiet_for_ms(int ms) {
  g_quiet_until = g_get_monotonic_time() + ms * 1000;
}
bool is_quiet() { return g_get_monotonic_time() < g_quiet_until; }

bool is_layout(const KeyboopEngine *self, bool cyrillic) {
  auto &km = keyboop::ActiveKeymap::shared();
  const auto &id = cyrillic ? km.cyrillic_layout() : km.latin_layout();
  return self->layout->id() == id.id();
}

std::string translate_typed(const KeyboopEngine *self, const std::string &ch) {
  if (g_flip.active && g_flip.until &&
      g_get_monotonic_time() > g_flip.until)
    g_flip = {};
  if (!g_flip.active)
    return ch;
  // Once the target engine is in charge, only letters pressed before the
  // switch are wrong; punctuation is already from the new layout.
  if (is_layout(self, g_flip.to_cyrillic)) {
    const bool wrong = g_flip.to_cyrillic ? keyboop::has_latin_letter(ch)
                                          : keyboop::has_cyrillic(ch);
    if (!wrong)
      return ch;
  }
  return keyboop::Keymap::convert(ch, g_flip.to_cyrillic);
}

// What we are typing into the app. Each step waits until the app shows the
// previous one, because nothing else keeps them in order:
// - toolkits queue key events but apply commits at once, so a commit sent right
//   behind a Backspace overtakes it and gets erased instead of the old word;
// - mutter packs quick commits into one zwp_text_input_v3.done, where the last
//   commit_string wins and the others are lost.
struct Edit {
  struct Item { // one of:
    std::string text;                         // commit
    guint keyval = 0, keycode = 0, state = 0; // press a key
    std::string erase;                        // Backspace this away...
    size_t erase_after = 0;                   // ...and Delete past the caret
  };
  enum class Wait { kShown, kErased, kChanged };
  KeyboopEngine *engine = nullptr; // owned ref; null = idle
  std::deque<Item> queue;
  Wait wait = Wait::kShown; // what has to happen to `tail`:
  std::string tail;         // text before the caret
  bool seen = false;        // the app has shown `tail`, so its absence counts
  bool switch_after = false, to_cyrillic = false;
  bool switching = false; // waiting for the engine of the other layout
  guint timer = 0;
} g_edit;

void run_edit(bool force);

void on_layout_activated(GObject *source, GAsyncResult *res, gpointer data) {
  auto *name = static_cast<gchar *>(data);
  GError *err = nullptr;
  GVariant *ret = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), res,
                                                &err);
  gboolean ok = FALSE;
  const gchar *detail = err ? err->message : "";
  if (ret)
    g_variant_get(ret, "(b&s)", &ok, &detail);
  const bool no_shell =
      err && (g_error_matches(err, G_DBUS_ERROR, G_DBUS_ERROR_SERVICE_UNKNOWN) ||
              g_error_matches(err, G_DBUS_ERROR, G_DBUS_ERROR_NAME_HAS_NO_OWNER));
  if (no_shell && g_bus && ibus_bus_is_connected(g_bus)) {
    // Not GNOME: the IBus daemon owns the layout.
    ibus_bus_set_global_engine_async(g_bus, name, -1, nullptr, nullptr,
                                     nullptr);
    ok = TRUE;
  }
  if (ok) {
    g_flip.until = g_get_monotonic_time() + 300 * 1000;
    quiet_for_ms(300);
  } else {
    // ibus set-engine would not move the Shell's XKB group, leaving the two
    // out of step. Keep translating keys here instead.
    g_warning("layout switch to %s failed: %s", name, detail);
    if (g_edit.switching)
      run_edit(false);
  }
  if (ret)
    g_variant_unref(ret);
  g_clear_error(&err);
  g_free(name);
}

void set_flip(const KeyboopEngine *self, bool to_cyrillic) {
  g_flip = {};
  if (!is_layout(self, to_cyrillic))
    g_flip = {true, to_cyrillic, 0};
}

/// False if there is nothing to wait for.
bool switch_layout(KeyboopEngine *self, bool to_cyrillic) {
  set_flip(self, to_cyrillic);
  if (!g_flip.active || !g_session)
    return false;
  auto &km = keyboop::ActiveKeymap::shared();
  const auto &id = to_cyrillic ? km.cyrillic_layout() : km.latin_layout();
  const std::string name = keyboop::keyboop_engine_name(id);
  quiet_for_ms(500);
  g_dbus_connection_call(g_session, "org.gnome.Shell",
                         "/org/gnome/Shell/Extensions/KeyboopSwitch",
                         "org.gnome.Shell.Extensions.KeyboopSwitch", "Activate",
                         g_variant_new("(s)", name.c_str()),
                         G_VARIANT_TYPE("(bs)"), G_DBUS_CALL_FLAGS_NO_AUTO_START,
                         2000, nullptr, on_layout_activated,
                         g_strdup(name.c_str()));
  return true;
}

struct Surrounding {
  std::string text;
  guint cursor = 0;
  guint anchor = 0;
  std::string before() const { return utf8_slice_chars(text.c_str(), 0, cursor); }
};

Surrounding get_surrounding(KeyboopEngine *self) {
  Surrounding out;
  IBusText *st = nullptr;
  ibus_engine_get_surrounding_text(reinterpret_cast<IBusEngine *>(self), &st,
                                   &out.cursor, &out.anchor);
  if (!st)
    return out;
  const gchar *txt = ibus_text_get_text(st);
  if (txt && g_utf8_validate(txt, -1, nullptr))
    out.text = txt;
  g_object_unref(st);
  return out;
}

// The focused app has reported its surrounding text, be it empty.
bool g_app_reports = false;

void resume_edit_in(guint ms) {
  if (g_edit.timer)
    g_source_remove(g_edit.timer);
  quiet_for_ms(static_cast<int>(ms) + 300);
  g_edit.timer = g_timeout_add(
      ms,
      [](gpointer) -> gboolean {
        g_edit.timer = 0;
        g_app_reports = false; // until it does again
        run_edit(false);
        return G_SOURCE_REMOVE;
      },
      nullptr);
}

void wait_for_app(size_t keys_sent) {
  // For apps that report text this is a safety net, restarted by every report.
  // ponytail: a fixed guess for the silent ones (XWayland Chromium); raise it
  // if a slow one still shows leftovers of the old word.
  resume_edit_in(!g_app_reports || g_edit.tail.empty()
                     ? 40 + 2 * static_cast<guint>(keys_sent)
                 : g_edit.wait == Edit::Wait::kErased ? 1000
                                                      : 300);
}

/// contenteditable shows a trailing space as U+00A0.
std::string plain_spaces(std::string s) {
  for (size_t i; (i = s.find("\u00a0")) != std::string::npos;)
    s.replace(i, 2, " ");
  return s;
}

/// Send queued items up to the next point where the app has to catch up.
void run_edit(bool force) {
  if (!g_edit.engine)
    return;
  if (g_edit.timer)
    g_source_remove(g_edit.timer);
  g_edit.timer = 0;
  g_edit.switching = false;
  while (!g_edit.queue.empty()) {
    const Edit::Item it = std::move(g_edit.queue.front());
    g_edit.queue.pop_front();
    if (!it.text.empty()) {
      commit_utf8(reinterpret_cast<IBusEngine *>(g_edit.engine), it.text);
      g_edit.wait = Edit::Wait::kShown;
      g_edit.tail = plain_spaces(it.text);
      if (force)
        continue;
      wait_for_app(0);
      return;
    }
    size_t keys = 1;
    if (it.keyval) {
      tap_key(g_edit.engine, it.keyval, it.keycode, it.state);
      g_edit.wait = Edit::Wait::kChanged;
      g_edit.tail = plain_spaces(get_surrounding(g_edit.engine).before());
      g_edit.seen = true;
    } else {
      const size_t n_before = keyboop::utf8_length(it.erase);
      for (size_t i = 0; i < n_before; ++i)
        tap_key(g_edit.engine, IBUS_KEY_BackSpace, kEvBackspace, 0);
      for (size_t i = 0; i < it.erase_after; ++i)
        tap_key(g_edit.engine, IBUS_KEY_Delete, kEvDelete, 0);
      keys = n_before + it.erase_after;
      g_edit.wait = Edit::Wait::kErased;
      g_edit.tail = plain_spaces(it.erase);
      g_edit.seen = plain_spaces(get_surrounding(g_edit.engine).before())
                        .ends_with(g_edit.tail);
    }
    if (!force) {
      wait_for_app(keys);
      return;
    }
  }
  quiet_for_ms(300);
  if (std::exchange(g_edit.switch_after, false) &&
      switch_layout(g_edit.engine, g_edit.to_cyrillic) && !force) {
    // ibus-daemon drops whatever this engine sends once the next one is in
    // charge, so that one types the rest of the queue (see keyboop_enable).
    g_edit.switching = true;
    resume_edit_in(500);
    return;
  }
  g_object_unref(g_edit.engine);
  g_edit = {};
}

void flush_pending() { run_edit(true); }

/// Keys and commits must not race: true while we are the ones typing.
bool must_keep_order() {
  return g_edit.engine ||
         (g_flip.active &&
          !(g_flip.until && g_get_monotonic_time() > g_flip.until));
}

void enqueue(KeyboopEngine *self, Edit::Item item) {
  const bool idle = !g_edit.engine;
  if (idle)
    g_edit.engine = reinterpret_cast<KeyboopEngine *>(g_object_ref(self));
  auto &q = g_edit.queue;
  // Two spaces in one commit would collapse in a contenteditable.
  if (!q.empty() && !q.back().text.empty() && !item.text.empty() &&
      !(q.back().text.back() == ' ' && item.text[0] == ' '))
    q.back().text += item.text;
  else
    q.push_back(std::move(item));
  if (idle)
    run_edit(false);
}

void send_text(KeyboopEngine *self, const std::string &text) {
  Edit::Item item;
  item.text = text;
  enqueue(self, std::move(item));
}

void send_key(KeyboopEngine *self, guint keyval, guint keycode, guint state) {
  auto &q = g_edit.queue;
  if (keyval == IBUS_KEY_BackSpace && !q.empty() && !q.back().text.empty()) {
    keyboop::utf8_pop_back(q.back().text); // not on screen yet
    if (q.back().text.empty())
      q.pop_back();
    return;
  }
  Edit::Item item;
  item.keyval = keyval;
  item.keycode = keycode;
  item.state = state;
  enqueue(self, std::move(item));
}

void switch_after_edit(KeyboopEngine *self, bool to_cyrillic) {
  g_edit.switch_after = true;
  g_edit.to_cyrillic = to_cyrillic;
  set_flip(self, to_cyrillic);
}

// Cap synthetic key bursts; longer spans need a selection (plain commit).
constexpr size_t kMaxErase = 256;

/// Erase `before` (ends at the caret) plus `n_after` chars past the caret,
/// then insert `text`.
bool start_replace(KeyboopEngine *self, const std::string &before,
                   size_t n_after, const std::string &text, bool to_cyrillic) {
  const size_t n = keyboop::utf8_length(before) + n_after;
  if (n == 0 || n > kMaxErase || text.empty())
    return false;
  auto &q = g_edit.queue;
  if (!n_after && !q.empty() && q.back().text.ends_with(before)) {
    // Not on screen yet: fix it right in the queue.
    auto &queued = q.back().text;
    queued.replace(queued.size() - before.size(), before.size(), text);
  } else {
    Edit::Item item;
    item.erase = before;
    item.erase_after = n_after;
    enqueue(self, std::move(item));
    send_text(self, text);
  }
  switch_after_edit(self, to_cyrillic);
  return true;
}

// Manual hotkey pressed, waiting for its modifiers to be released: the app
// would read our Backspace as Ctrl+Alt+Backspace.
bool g_hotkey_armed = false;

// The engine whose field has the caret (see insert_dictated).
KeyboopEngine *g_focused = nullptr;

G_DEFINE_TYPE(KeyboopEngine, keyboop_engine, IBUS_TYPE_ENGINE)

enum {
  PROP_0,
  PROP_ENGINE_NAME,
};

static void keyboop_engine_set_property(GObject *object, guint prop_id,
                                        const GValue *value, GParamSpec *pspec) {
  auto *self = reinterpret_cast<KeyboopEngine *>(object);
  switch (prop_id) {
  case PROP_ENGINE_NAME:
    g_free(self->engine_name);
    self->engine_name = g_value_dup_string(value);
    break;
  default:
    G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
    break;
  }
}

static void keyboop_engine_get_property(GObject *object, guint prop_id,
                                        GValue *value, GParamSpec *pspec) {
  auto *self = reinterpret_cast<KeyboopEngine *>(object);
  switch (prop_id) {
  case PROP_ENGINE_NAME:
    g_value_set_string(value, self->engine_name);
    break;
  default:
    G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
    break;
  }
}

static GObject *keyboop_engine_constructor(GType type, guint n_params,
                                           GObjectConstructParam *params) {
  for (guint i = 0; i < n_params; ++i) {
    const gchar *name = params[i].pspec->name;
    if (g_strcmp0(name, "active-surrounding-text") == 0 ||
        g_strcmp0(name, "has-focus-id") == 0)
      g_value_set_boolean(params[i].value, TRUE);
  }
  return G_OBJECT_CLASS(keyboop_engine_parent_class)
      ->constructor(type, n_params, params);
}

static void keyboop_engine_init(KeyboopEngine *self) {
  self->core = shared_core();
  self->layout = new keyboop::XkbLayoutId();
  self->engine_name = nullptr;
  self->purpose = IBUS_INPUT_PURPOSE_FREE_FORM;
  refresh_user_settings(*self->core);
}

static void keyboop_engine_constructed(GObject *object) {
  if (G_OBJECT_CLASS(keyboop_engine_parent_class)->constructed)
    G_OBJECT_CLASS(keyboop_engine_parent_class)->constructed(object);
  auto *self = reinterpret_cast<KeyboopEngine *>(object);
  if (self->engine_name)
    *self->layout = keyboop::layout_from_keyboop_engine(self->engine_name);
  if (self->layout->empty())
    *self->layout = keyboop::XkbLayoutId::parse("us");
  refresh_active_keymap(self->layout);
}

static void keyboop_engine_dispose(GObject *object) {
  auto *self = reinterpret_cast<KeyboopEngine *>(object);
  if (g_focused == self)
    g_focused = nullptr;
  g_clear_pointer(&self->engine_name, g_free);
  G_OBJECT_CLASS(keyboop_engine_parent_class)->dispose(object);
}

static void keyboop_engine_finalize(GObject *object) {
  auto *self = reinterpret_cast<KeyboopEngine *>(object);
  self->core = nullptr;
  delete self->layout;
  self->layout = nullptr;
  G_OBJECT_CLASS(keyboop_engine_parent_class)->finalize(object);
}

static bool is_password(const KeyboopEngine *self) {
  return self->purpose == IBUS_INPUT_PURPOSE_PASSWORD ||
         self->purpose == IBUS_INPUT_PURPOSE_PIN;
}

static bool is_terminal(const KeyboopEngine *self) {
  return self->purpose == IBUS_INPUT_PURPOSE_TERMINAL;
}

static bool is_manual_hotkey(guint keyval, guint keycode, guint modifiers) {
  (void)keycode;
  keyboop::HotkeySpec spec;
  if (!keyboop::parse_hotkey(keyboop::cached_user_settings().hotkey, &spec) || !spec.ok())
    keyboop::parse_hotkey("Control+Alt+k", &spec);
  const guint mods =
      modifiers & (IBUS_CONTROL_MASK | IBUS_MOD1_MASK | IBUS_META_MASK |
                   IBUS_SHIFT_MASK | IBUS_SUPER_MASK | IBUS_HYPER_MASK |
                   IBUS_MOD4_MASK);
  const bool ctrl = (mods & IBUS_CONTROL_MASK) != 0;
  const bool alt =
      (mods & IBUS_MOD1_MASK) != 0 || (mods & IBUS_META_MASK) != 0;
  const bool shift = (mods & IBUS_SHIFT_MASK) != 0;
  const bool super =
      (mods & IBUS_SUPER_MASK) != 0 || (mods & IBUS_MOD4_MASK) != 0 ||
      (mods & IBUS_HYPER_MASK) != 0;
  if (ctrl != spec.ctrl || alt != spec.alt || shift != spec.shift ||
      super != spec.super)
    return false;

  guint want = ibus_keyval_from_name(spec.key.c_str());
  if (!want && spec.key.size() > 1) {
    std::string titled = spec.key;
    titled[0] = static_cast<char>(
        std::toupper(static_cast<unsigned char>(titled[0])));
    want = ibus_keyval_from_name(titled.c_str());
  }
  if (want && (keyval == want || keyval == ibus_keyval_to_upper(want) ||
               keyval == ibus_keyval_to_lower(want)))
    return true;

  gunichar uc = ibus_keyval_to_unicode(keyval);
  if (!uc)
    return false;
  char buf[8]{};
  gint n = g_unichar_to_utf8(uc, buf);
  if (n <= 0)
    return false;
  std::string ch(buf, static_cast<size_t>(n));
  auto lat = keyboop::to_lower_utf8(keyboop::Keymap::convert(ch, false));
  return lat == spec.key;
}

static bool is_dead_or_compose(guint keyval) {
  if (keyval == IBUS_KEY_Multi_key)
    return true;
  return keyval >= IBUS_KEY_dead_grave && keyval <= IBUS_KEY_dead_greek;
}

static bool is_modifier_key(guint keyval) {
  switch (keyval) {
  case IBUS_KEY_Shift_L:
  case IBUS_KEY_Shift_R:
  case IBUS_KEY_Control_L:
  case IBUS_KEY_Control_R:
  case IBUS_KEY_Alt_L:
  case IBUS_KEY_Alt_R:
  case IBUS_KEY_Meta_L:
  case IBUS_KEY_Meta_R:
  case IBUS_KEY_Super_L:
  case IBUS_KEY_Super_R:
  case IBUS_KEY_Hyper_L:
  case IBUS_KEY_Hyper_R:
  case IBUS_KEY_Caps_Lock:
  case IBUS_KEY_Num_Lock:
  case IBUS_KEY_Scroll_Lock:
  case IBUS_KEY_ISO_Level3_Shift:
  case IBUS_KEY_ISO_Level5_Shift:
  case IBUS_KEY_Mode_switch:
    return true;
  default:
    return false;
  }
}

static bool is_nav_key(guint keyval) {
  return keyval == IBUS_KEY_Escape || keyval == IBUS_KEY_Left ||
         keyval == IBUS_KEY_Right || keyval == IBUS_KEY_Up ||
         keyval == IBUS_KEY_Down || keyval == IBUS_KEY_Home ||
         keyval == IBUS_KEY_End || keyval == IBUS_KEY_Page_Up ||
         keyval == IBUS_KEY_Page_Down || keyval == IBUS_KEY_Delete;
}

static constexpr guint kShortcutMods =
    IBUS_CONTROL_MASK | IBUS_MOD1_MASK | IBUS_META_MASK | IBUS_SUPER_MASK |
    IBUS_MOD4_MASK | IBUS_HYPER_MASK;

/// Modifiers still down once the key of this release event is up.
static guint mods_after_release(guint keyval, guint modifiers) {
  guint gone = 0;
  switch (keyval) {
  case IBUS_KEY_Shift_L:
  case IBUS_KEY_Shift_R:
    gone = IBUS_SHIFT_MASK;
    break;
  case IBUS_KEY_Control_L:
  case IBUS_KEY_Control_R:
    gone = IBUS_CONTROL_MASK;
    break;
  case IBUS_KEY_Alt_L:
  case IBUS_KEY_Alt_R:
  case IBUS_KEY_Meta_L:
  case IBUS_KEY_Meta_R:
    gone = IBUS_MOD1_MASK | IBUS_META_MASK;
    break;
  case IBUS_KEY_Super_L:
  case IBUS_KEY_Super_R:
  case IBUS_KEY_Hyper_L:
  case IBUS_KEY_Hyper_R:
    gone = IBUS_SUPER_MASK | IBUS_MOD4_MASK | IBUS_HYPER_MASK;
    break;
  default:
    break;
  }
  return modifiers & (kShortcutMods | IBUS_SHIFT_MASK) & ~gone;
}

static void handle_manual(KeyboopEngine *self) {
  if (is_password(self))
    return;
  flush_pending();
  refresh_active_keymap(self->layout);

  Surrounding st = get_surrounding(self);
  const bool ibus_sel = !st.text.empty() && st.cursor != st.anchor;
  const auto &buf = self->core->buffer();
  const std::string tracked = buf.current_word().empty()
                                  ? buf.last_word() + buf.last_tail()
                                  : buf.current_word();
  // What we saw typed must sit right before the caret. If not, this is a
  // snapshot from before the last layout/focus switch: trust the buffer.
  if (!ibus_sel && !tracked.empty() && !st.before().ends_with(tracked))
    st = {};

  std::string selected;
  if (ibus_sel)
    selected = utf8_slice_chars(st.text.c_str(), MIN(st.cursor, st.anchor),
                                MAX(st.cursor, st.anchor));
  const std::string primary =
      st.text.empty() ? std::string() : read_primary_selection();
  keyboop::SurroundingSpan span;
  if (!primary.empty() && keyboop::utf8_valid(primary)) {
    // Select-all in a long text: surrounding is only a prefix of PRIMARY.
    if (keyboop::primary_extends_truncated_selection(
            selected.empty() ? st.text : selected, st.cursor, primary) ||
        (ibus_sel && selected.empty()))
      selected = primary;
    else if (!ibus_sel)
      span = keyboop::match_primary_snapshot(st.text, st.cursor, primary);
  }

  if (!selected.empty()) {
    // The highlight is live in the app: committing replaces it. Backspace
    // would delete it in one stroke and the rest would eat its neighbours.
    const std::string converted = keyboop::Keymap::flip(selected);
    if (converted.empty())
      return;
    send_text(self, converted);
    switch_after_edit(self, keyboop::has_cyrillic(converted));
    self->core->clear_context();
    return;
  }

  if (!st.text.empty()) {
    if (!span.ok) {
      auto run = keyboop::layout_flip_at(st.text, st.cursor);
      span = {run.start_cp, run.end_cp, !run.text.empty()};
    }
    if (span.ok && span.start_cp <= st.cursor && st.cursor <= span.end_cp) {
      const std::string text =
          keyboop::utf8_slice_cp(st.text, span.start_cp, span.end_cp);
      const std::string converted = keyboop::Keymap::flip(text);
      if (!converted.empty() &&
          start_replace(self,
                        keyboop::utf8_slice_cp(st.text, span.start_cp, st.cursor),
                        span.end_cp - st.cursor, converted,
                        !keyboop::has_cyrillic(text))) {
        self->core->clear_context();
        if (span.end_cp == st.cursor) {
          // Keep tracking the last word, and do not auto-convert it back.
          const auto sp = converted.find_last_of(" \t\n");
          const std::string word =
              sp == std::string::npos ? converted : converted.substr(sp + 1);
          self->core->on_text(word);
          self->core->undo_learner().protect(word);
        }
        return;
      }
    }
  }

  // No usable surrounding text: convert what we saw being typed.
  if (auto act = self->core->manual_convert())
    start_replace(self, act->expected, 0, act->replacement,
                  act->switch_to_cyrillic);
}

static gboolean handle_boundary(KeyboopEngine *self, guint keyval,
                                guint keycode, guint modifiers,
                                const std::string &ws) {
  auto &buffer = self->core->buffer();
  const bool space = ws == " ";
  if (is_terminal(self)) {
    // Track only: Tab completes and Enter runs, so the line is unknown after.
    if (space)
      buffer.boundary(ws);
    else
      self->core->clear_context();
  } else if (buffer.current_word().empty()) {
    buffer.boundary(ws); // another space after the word
  } else if (auto act = self->core->on_boundary(ws)) {
    start_replace(self, act->expected, 0, act->replacement,
                  act->switch_to_cyrillic);
  }
  if (!space)
    buffer.soft_context_reset(); // new line or field: nothing to go back to
  if (!must_keep_order())
    return FALSE;
  if (space)
    send_text(self, ws);
  else
    send_key(self, keyval, keycode, modifiers);
  return TRUE;
}

static gboolean keyboop_process_key_event(IBusEngine *engine, guint keyval,
                                          guint keycode, guint modifiers) {
  if (keyval == IBUS_KEY_VoidSymbol)
    return FALSE;

  auto *self = reinterpret_cast<KeyboopEngine *>(engine);

  ensure_data_loaded();
  refresh_user_settings(*self->core);
  if (modifiers & IBUS_RELEASE_MASK) {
    if (g_hotkey_armed && !mods_after_release(keyval, modifiers)) {
      g_hotkey_armed = false;
      handle_manual(self);
    }
    return FALSE;
  }

  // Before anything that forgets the word: Ctrl, then Alt (with Ctrl down) on
  // the way to Ctrl+Alt+K used to wipe the buffer the hotkey needs.
  if (is_modifier_key(keyval))
    return FALSE;

  if (is_manual_hotkey(keyval, keycode, modifiers)) {
    if (modifiers & (kShortcutMods | IBUS_SHIFT_MASK))
      g_hotkey_armed = true;
    else
      handle_manual(self);
    return TRUE;
  }
  g_hotkey_armed = false;

  gunichar uc = ibus_keyval_to_unicode(keyval);
  const bool nav = is_nav_key(keyval);
  const char *ws = keyval == IBUS_KEY_space ? " "
                   : keyval == IBUS_KEY_Return || keyval == IBUS_KEY_KP_Enter
                       ? "\n"
                   : keyval == IBUS_KEY_Tab ? "\t"
                                            : nullptr;
  const bool printable = uc != 0 && !g_unichar_iscntrl(uc);
  if ((modifiers & kShortcutMods) || is_password(self) ||
      !self->core->settings().enabled || is_dead_or_compose(keyval) ||
      (!nav && !ws && !printable && keyval != IBUS_KEY_BackSpace)) {
    flush_pending();
    self->core->clear_context();
    return FALSE;
  }

  if (nav || keyval == IBUS_KEY_BackSpace) {
    if (nav)
      self->core->clear_context();
    else
      self->core->on_backspace();
    if (!must_keep_order())
      return FALSE;
    send_key(self, keyval, keycode, modifiers);
    return TRUE;
  }

  if (ws)
    return handle_boundary(self, keyval, keycode, modifiers, ws);

  char buf[8]{};
  gint len = g_unichar_to_utf8(uc, buf);
  if (len <= 0)
    return FALSE;
  const std::string typed(buf, static_cast<size_t>(len));
  const std::string ch = translate_typed(self, typed);
  self->core->on_text(ch);
  if (!must_keep_order())
    return FALSE;
  send_text(self, ch);
  return TRUE;
}

static void keyboop_set_surrounding_text(IBusEngine *engine, IBusText *text,
                                         guint cursor, guint anchor) {
  IBUS_ENGINE_CLASS(keyboop_engine_parent_class)
      ->set_surrounding_text(engine, text, cursor, anchor);
  g_app_reports = true;
  if (g_edit.engine != reinterpret_cast<KeyboopEngine *>(engine) ||
      !g_edit.timer || g_edit.switching)
    return;
  const gchar *txt = text ? ibus_text_get_text(text) : nullptr;
  if (!txt)
    return;
  const std::string before = plain_spaces(utf8_slice_chars(txt, 0, cursor));
  const bool at_tail = before.ends_with(g_edit.tail);
  if (g_edit.wait == Edit::Wait::kShown) {
    if (at_tail)
      run_edit(false);
    else // the app edits what we insert
      resume_edit_in(40);
    return;
  }
  g_edit.seen |= at_tail;
  if (g_edit.wait == Edit::Wait::kErased
          ? !keyboop::erase_finished(before, g_edit.tail)
          : at_tail)
    wait_for_app(0);
  else if (g_edit.seen)
    run_edit(false);
  else // `tail` may be yet to come, or this app never shows its text
    resume_edit_in(300);
}

static void keyboop_focus_in(IBusEngine *engine) {
  auto *self = reinterpret_cast<KeyboopEngine *>(engine);
  g_focused = self;
  if (!is_quiet())
    g_app_reports = false; // another field
  refresh_active_keymap(self->layout);
  ibus_engine_get_surrounding_text(engine, nullptr, nullptr, nullptr);
}

static void keyboop_enable(IBusEngine *engine) {
  if (!is_quiet())
    g_flip = {}; // the user picked a layout or moved on
  auto *self = reinterpret_cast<KeyboopEngine *>(engine);
  if (g_edit.switching && is_layout(self, g_edit.to_cyrillic)) {
    g_object_ref(self);
    g_object_unref(g_edit.engine);
    g_edit.engine = self;
    run_edit(false);
  }
  ibus_engine_get_surrounding_text(engine, nullptr, nullptr, nullptr);
  if (IBUS_ENGINE_CLASS(keyboop_engine_parent_class)->enable)
    IBUS_ENGINE_CLASS(keyboop_engine_parent_class)->enable(engine);
}

static void keyboop_reset(IBusEngine *engine) {
  if (!is_quiet())
    reinterpret_cast<KeyboopEngine *>(engine)->core->clear_context();
}

static void keyboop_focus_out(IBusEngine *engine) {
  g_hotkey_armed = false;
  if (!g_edit.switching)
    flush_pending(); // the old word is already erased, do not lose the new one
  keyboop_reset(engine);
  if (g_focused == reinterpret_cast<KeyboopEngine *>(engine))
    g_focused = nullptr;
}

#if IBUS_CHECK_VERSION(1, 5, 27)
static void keyboop_focus_in_id(IBusEngine *engine, const gchar * /*path*/,
                                const gchar *client) {
  keyboop_focus_in(engine);
  // With no text field around, ibus-daemon parks the engine in a context of
  // its own; text committed there vanishes.
  if (g_strcmp0(client, "fake") == 0)
    g_focused = nullptr;
}

static void keyboop_focus_out_id(IBusEngine *engine, const gchar * /*path*/) {
  keyboop_focus_out(engine);
}
#endif

static void keyboop_set_content_type(IBusEngine *engine, guint purpose,
                                     guint /*hints*/) {
  auto *self = reinterpret_cast<KeyboopEngine *>(engine);
  if (purpose != self->purpose &&
      (purpose == IBUS_INPUT_PURPOSE_PASSWORD ||
       purpose == IBUS_INPUT_PURPOSE_PIN))
    self->core->clear_context();
  self->purpose = purpose;
}

static void keyboop_engine_class_init(KeyboopEngineClass *klass) {
  auto *object_class = G_OBJECT_CLASS(klass);
  auto *engine_class = IBUS_ENGINE_CLASS(klass);
  object_class->constructor = keyboop_engine_constructor;
  object_class->constructed = keyboop_engine_constructed;
  object_class->dispose = keyboop_engine_dispose;
  object_class->finalize = keyboop_engine_finalize;
  object_class->set_property = keyboop_engine_set_property;
  object_class->get_property = keyboop_engine_get_property;
  engine_class->process_key_event = keyboop_process_key_event;
  engine_class->enable = keyboop_enable;
  engine_class->focus_in = keyboop_focus_in;
  engine_class->focus_out = keyboop_focus_out;
#if IBUS_CHECK_VERSION(1, 5, 27)
  engine_class->focus_in_id = keyboop_focus_in_id;
  engine_class->focus_out_id = keyboop_focus_out_id;
#endif
  engine_class->reset = keyboop_reset;
  engine_class->set_content_type = keyboop_set_content_type;
  engine_class->set_surrounding_text = keyboop_set_surrounding_text;

  g_object_class_install_property(
      object_class, PROP_ENGINE_NAME,
      g_param_spec_string("engine-name", "Engine Name", "The engine name",
                          nullptr,
                          static_cast<GParamFlags>(G_PARAM_READWRITE |
                                                   G_PARAM_CONSTRUCT_ONLY)));
}

/// Insert text from keyboop-dictate at the caret. Empty text only asks whether
/// the focused field would take any: false for passwords and with no field.
bool insert_dictated(const std::string &text) {
  KeyboopEngine *self = g_focused;
  if (!self || is_password(self))
    return false;
  // Anyone on the session bus can call this: text only, no Enter or escapes.
  for (const gchar *p = text.c_str(); *p; p = g_utf8_next_char(p))
    if (g_unichar_iscntrl(g_utf8_get_char(p)))
      return false;
  if (text.empty())
    return true;
  const Surrounding st = get_surrounding(self);
  const std::string before =
      utf8_slice_chars(st.text.c_str(), 0, MIN(st.cursor, st.anchor));
  const bool glued =
      !before.empty() &&
      !g_unichar_isspace(g_utf8_get_char(
          g_utf8_prev_char(before.c_str() + before.size())));
  send_text(self, glued ? " " + text : text);
  self->core->clear_context();
  return true;
}

void export_dictation() {
  static const char xml[] =
      "<node><interface name='io.github.grmllnn.Keyboop.Dictation'>"
      "<method name='CommitText'><arg type='s' name='text' direction='in'/>"
      "<arg type='b' name='ok' direction='out'/></method></interface></node>";
  static const GDBusInterfaceVTable vtable = {
      [](GDBusConnection *, const gchar *, const gchar *, const gchar *,
         const gchar *, GVariant *args, GDBusMethodInvocation *call, gpointer) {
        const gchar *text = nullptr;
        g_variant_get(args, "(&s)", &text);
        g_dbus_method_invocation_return_value(
            call, g_variant_new("(b)", insert_dictated(text)));
      },
      nullptr, nullptr, {}};
  auto *node = g_dbus_node_info_new_for_xml(xml, nullptr);
  GError *err = nullptr;
  if (!g_dbus_connection_register_object(
          g_session, "/io/github/grmllnn/Keyboop", node->interfaces[0], &vtable,
          nullptr, nullptr, &err)) {
    g_warning("dictation: %s", err->message);
    g_clear_error(&err);
  }
  g_dbus_node_info_unref(node);
  g_bus_own_name_on_connection(
      g_session, "io.github.grmllnn.Keyboop",
      static_cast<GBusNameOwnerFlags>(G_BUS_NAME_OWNER_FLAGS_ALLOW_REPLACEMENT |
                                      G_BUS_NAME_OWNER_FLAGS_REPLACE),
      nullptr, nullptr, nullptr, nullptr);
}

std::string engine_language_code(const keyboop::XkbLayoutId &id) {
  if (id.layout == "ru")
    return "rus";
  if (id.layout == "ua")
    return "ukr";
  if (id.layout == "by")
    return "bel";
  if (id.layout == "us" || id.layout == "gb")
    return "eng";
  if (id.layout == "de")
    return "deu";
  if (id.layout == "fr")
    return "fra";
  auto script = keyboop::detect_layout_script(id);
  if (script == keyboop::LayoutScript::Cyrillic)
    return "rus";
  if (script == keyboop::LayoutScript::Latin)
    return "eng";
  return id.layout.empty() ? "eng" : id.layout;
}

std::string engine_symbol(const keyboop::XkbLayoutId &id) {
  if (id.layout == "us" || id.layout == "gb")
    return "en";
  if (id.layout == "ua")
    return "uk";
  if (id.layout == "by")
    return "by";
  if (!id.layout.empty())
    return id.layout;
  return "en";
}

std::string engine_longname(const keyboop::XkbLayoutId &id) {
  if (id.layout == "us" && id.variant.empty())
    return "English (US)";
  if (id.layout == "gb" && id.variant.empty())
    return "English (UK)";
  if (id.layout == "ru" && id.variant.empty())
    return "Russian";
  if (id.layout == "ua" && id.variant.empty())
    return "Ukrainian";
  if (id.layout == "de" && id.variant.empty())
    return "German";
  if (id.variant.empty())
    return id.layout;
  return id.layout + " (" + id.variant + ")";
}

IBusEngineDesc *make_desc(const keyboop::XkbLayoutId &id) {
  auto name = keyboop::keyboop_engine_name(id);
  std::string longname = engine_longname(id);
  std::string lang = engine_language_code(id);
  std::string symbol = engine_symbol(id);
  if (id.variant.empty()) {
    return ibus_engine_desc_new_varargs(
        "name", name.c_str(), "longname", longname.c_str(), "description",
        "Layout auto-switch (Keyboop)", "language", lang.c_str(), "license",
        "MIT", "author", "Keyboop", "icon", "ibus-keyboard", "layout",
        id.layout.c_str(), "symbol", symbol.c_str(), "rank", 99, nullptr);
  }
  return ibus_engine_desc_new_varargs(
      "name", name.c_str(), "longname", longname.c_str(), "description",
      "Layout auto-switch (Keyboop)", "language", lang.c_str(), "license",
      "MIT", "author", "Keyboop", "icon", "ibus-keyboard", "layout",
      id.layout.c_str(), "layout-variant", id.variant.c_str(), "symbol",
      symbol.c_str(), "rank", 99, nullptr);
}

std::vector<keyboop::XkbLayoutId> engines_to_advertise() {
  auto layouts =
      keyboop::layout_ids_from_sources(read_sources());
  if (layouts.empty()) {
    layouts.push_back(keyboop::XkbLayoutId::parse("us"));
    layouts.push_back(keyboop::XkbLayoutId::parse("ru"));
  }
  return layouts;
}

void print_engines_xml() {
  g_print("<engines>\n");
  for (const auto &id : engines_to_advertise()) {
    auto *desc = make_desc(id);
    GString *out = g_string_new(nullptr);
    ibus_engine_desc_output(desc, out, 1);
    g_print("%s", out->str);
    g_string_free(out, TRUE);
    g_object_unref(desc);
  }
  g_print("</engines>\n");
}

void run_ibus() {
  ibus_init();
  g_bus = ibus_bus_new();
  if (!ibus_bus_is_connected(g_bus)) {
    g_warning("not connected to ibus-daemon");
    return;
  }

  g_session = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, nullptr);
  if (g_session)
    export_dictation();
  ensure_data_loaded();
  refresh_active_keymap(nullptr);

  std::string exec_path =
      std::string(KEYBOOP_LIBEXECDIR) + "/ibus-engine-keyboop --ibus";
  auto *component = ibus_component_new(
      "org.freedesktop.IBus.Keyboop", "Keyboop layout auto-switch", "0.1.0",
      "MIT", "Keyboop", "https://github.com/grmllnn/keyboob", exec_path.c_str(),
      "keyboop");

  auto layouts = engines_to_advertise();
  for (const auto &id : layouts)
    ibus_component_add_engine(component, make_desc(id));

  auto *factory = ibus_factory_new(ibus_bus_get_connection(g_bus));
  g_object_ref_sink(factory);
  for (const auto &id : layouts) {
    auto name = keyboop::keyboop_engine_name(id);
    ibus_factory_add_engine(factory, name.c_str(), keyboop_engine_get_type());
  }

  ibus_bus_register_component(g_bus, component);
  {
    guint32 name_flags = static_cast<guint32>(
        IBUS_BUS_NAME_FLAG_REPLACE_EXISTING | IBUS_BUS_NAME_FLAG_DO_NOT_QUEUE);
    ibus_bus_request_name(g_bus, "org.freedesktop.IBus.Keyboop", name_flags);
  }

  auto *loop = g_main_loop_new(nullptr, FALSE);
  g_main_loop_run(loop);
}

} // namespace

int main(int argc, char **argv) {
  bool xml = false;
  bool ibus_mode = false;
  for (int i = 1; i < argc; ++i) {
    if (std::strcmp(argv[i], "--xml") == 0)
      xml = true;
    if (std::strcmp(argv[i], "--ibus") == 0)
      ibus_mode = true;
  }
  if (xml) {
    ibus_init();
    print_engines_xml();
    return 0;
  }
  if (ibus_mode || argc == 1) {
    run_ibus();
    return 0;
  }
  g_printerr("usage: ibus-engine-keyboop [--xml|--ibus]\n");
  return 1;
}

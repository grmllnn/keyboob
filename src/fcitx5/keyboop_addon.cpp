/*
 * Keyboop Fcitx5 addon — Wayland-safe layout auto-switch.
 * Requires Fcitx5 headers at build time (fcitx5-devel).
 *
 * Keys pass through to the app; the engine only tracks them. Two ways to
 * replace a word:
 *  - the app reports the word before the caret: deleteSurroundingText + commit;
 *  - it reports nothing, or lags: Backspace × N, wait until the app has applied
 *    them, then commit (commits overtake queued key events).
 * A selection needs neither: a commit replaces it.
 */
#include "active_keymap.hpp"
#include "engine.hpp"
#include "keymap.hpp"
#include "layout_data.hpp"
#include "user_settings.hpp"
#include "utf8.hpp"
#include "xkb_pair.hpp"

#include <algorithm>
#include <ctime>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <clipboard_public.h>
#include <fcitx-config/configuration.h>
#include <fcitx-config/enum.h>
#include <fcitx-config/iniparser.h>
#include <fcitx-config/option.h>
#include <fcitx-utils/event.h>
#include <fcitx-utils/i18n.h>
#include <fcitx-utils/key.h>
#include <fcitx-utils/keysym.h>
#include <fcitx/addonfactory.h>
#include <fcitx/addoninstance.h>
#include <fcitx/addonmanager.h>
#include <fcitx/event.h>
#include <fcitx/inputcontext.h>
#include <fcitx/inputcontextproperty.h>
#include <fcitx/inputmethodmanager.h>
#include <fcitx/instance.h>
#include <fcitx/surroundingtext.h>

namespace fcitx {

namespace {

FCITX_CONFIGURATION(
    KeyboopConfig,
    Option<bool> enabled{this, "Enabled", _("Enable Keyboop"), true};
    Option<bool> autoEnabled{this, "AutoEnabled", _("Auto convert on word boundary"),
                             true};
    Option<bool> onSpace{this, "OnSpace", _("Trigger on Space"), true};
    Option<bool> onEnter{this, "OnEnter", _("Trigger on Enter"), true};
    Option<bool> onTab{this, "OnTab", _("Trigger on Tab"), true};
    // Off for the same reason as keyboop::Settings::live_fix.
    Option<bool> liveFix{this, "LiveFix", _("Live fix mid-word"), false};
    Option<bool> switchLayout{this, "SwitchLayout",
                              _("Switch IM layout after convert"), true};
    KeyListOption manualHotkey{
        this, "ManualHotkey", _("Manual convert hotkey"),
        {Key("Control+Alt+k")}, KeyListConstrain()};
    Option<std::string> hotkeyMode{this, "HotkeyMode",
                                   _("Hotkey mode: combo|modkey|key|doubletap"),
                                   "combo"};
    Option<int, IntConstrain> doubleTapTimeoutMs{
        this, "DoubleTapTimeoutMs", _("Double-tap timeout (ms)"), 250,
        IntConstrain(50, 2000)};);

/// Backspaces are on their way to the app; `text` follows once it applied them.
struct PendingCommit {
  std::string erased; // text the Backspaces remove
  std::string text;
  Key replay;       // Enter/Tab to send afterwards
  std::string rest; // typed after that key
};

class KeyboopState : public InputContextProperty {
public:
  keyboop::Engine engine;
  std::optional<PendingCommit> pending;
  std::unique_ptr<EventSourceTime> commit_timer;
  // Hotkey pressed, waiting for its modifiers to be released: the app would
  // read our Backspace as Ctrl+Alt+Backspace.
  bool hotkey_armed = false;
  std::unique_ptr<EventSourceTime> hotkey_timer;
  uint64_t last_hotkey_us = 0;
  // Resets before this moment are echoes of an edit, not caret moves.
  uint64_t quiet_until = 0;
  // The app has reported new text since the current word was started and since
  // our last edit. Firefox keeps quiet about a commit until the next key, and
  // the Wayland frontend repeats the old report meanwhile.
  bool surrounding_fresh = false;
  std::string last_report;
  bool reported_selection = false;
  // PRIMARY as of the last key. Most apps leave it alone when they drop a
  // selection, so only a change since then means that something is selected.
  std::string old_primary;
  bool selecting = false; // the last key extended a selection
};

constexpr KeyStates kShortcutMods{KeyState::Ctrl, KeyState::Alt,
                                  KeyState::Super, KeyState::Super2};
constexpr int kBackspaceCode = 14 + 8; // evdev + XKB offset; 0 is a no-op
constexpr size_t kMaxErase = 256;      // cap synthetic key bursts
// Fcitx drops a PRIMARY over 4000 bytes and keeps the previous one. While a
// selection grows that is a part of it, so stay well below.
constexpr size_t kMaxPrimary = 2000;
// For an app that does not tell us when it has applied a forwarded key.
// ponytail: fixed guess, raise it if a slow app shows leftovers of the old word.
constexpr int kKeyWaitMs = 40;

bool isModifierKey(const Key &key) {
  const auto sym = key.sym();
  return key.isModifier() || sym == FcitxKey_Num_Lock ||
         sym == FcitxKey_Scroll_Lock || sym == FcitxKey_Mode_switch ||
         // ISO_Level3_Shift, ISO_Next_Group (xkb layout toggles), …
         (sym >= FcitxKey_ISO_Lock && sym <= FcitxKey_ISO_Level5_Lock);
}

/// Auto-convert must stay out of command lines. Wayland terminals say what they
/// are, but the hint does not always make it through fcitx5-gtk or XIM.
// ponytail: name list, extend it when a terminal slips through.
bool isTerminal(InputContext *ic) {
  if (ic->capabilityFlags().test(CapabilityFlag::Terminal))
    return true;
  const auto name = keyboop::to_lower_utf8(ic->program());
  return std::ranges::any_of(
      std::initializer_list<std::string_view>{
          "term", "konsole", "yakuake", "kitty", "ghostty", "ptyxis", "kgx",
          "alacritty", "tilix", "guake", "rxvt"},
      [&](auto t) { return name.find(t) != std::string::npos; });
}

/// fcitx5-gtk under GTK4 silently drops forwarded keys. Its GTK3 and Qt
/// siblings do not, and declare KeyEventOrderFix.
bool dropsForwardedKeys(InputContext *ic) {
  return std::string_view(ic->frontend()) == "dbus" &&
         !ic->capabilityFlags().test(CapabilityFlag::KeyEventOrderFix);
}

class KeyboopModule final : public AddonInstance {
  static constexpr char configFile[] = "conf/keyboop.conf";

public:
  explicit KeyboopModule(Instance *instance)
      : instance_(instance),
        factory_([](InputContext &) { return new KeyboopState(); }) {
    keyboop::LayoutData::shared().load_from_search_path();

    instance_->inputContextManager().registerProperty("keyboopState",
                                                      &factory_);

    eventHandlers_.emplace_back(instance_->watchEvent(
        EventType::InputContextKeyEvent, EventWatcherPhase::PreInputMethod,
        [this](Event &event) { handleKey(static_cast<KeyEvent &>(event)); }));

    watchContext(EventType::InputContextFocusIn,
                 [this](InputContext *ic, KeyboopState *st) {
                   forgetPrimary(ic, st); // selected in another window
                 });
    watchContext(EventType::InputContextFocusOut,
                 [this](InputContext *ic, KeyboopState *st) {
                   st->hotkey_armed = false;
                   st->hotkey_timer.reset();
                   // The old word is already erased, do not lose the new one.
                   flushPending(ic, st);
                   st->engine.clear_context();
                 });
    watchContext(EventType::InputContextReset,
                 [](InputContext *, KeyboopState *st) {
                   if (now(CLOCK_MONOTONIC) >= st->quiet_until)
                     st->engine.clear_context();
                 });
    watchContext(EventType::InputContextSurroundingTextUpdated,
                 [this](InputContext *ic, KeyboopState *st) {
                   const auto &sur = ic->surroundingText();
                   auto report = std::to_string(sur.cursor()) + ' ' +
                                 std::to_string(sur.anchor()) + ' ' +
                                 sur.text();
                   if (report == st->last_report)
                     return;
                   st->last_report = std::move(report);
                   st->surrounding_fresh = true;
                   noteSelection(ic, st);
                   if (st->pending && !st->pending->erased.empty() &&
                       keyboop::erase_finished(textBeforeCaret(ic),
                                               st->pending->erased))
                     flushPending(ic, st);
                 });

    reloadConfig();
  }

  void reloadConfig() override { readAsIni(config_, configFile); }

  const Configuration *getConfig() const override { return &config_; }

  void setConfig(const RawConfig &config) override {
    config_.load(config, true);
    safeSaveAsIni(config_, configFile);
  }

private:
  template <typename F> void watchContext(EventType type, F handler) {
    eventHandlers_.emplace_back(instance_->watchEvent(
        type, EventWatcherPhase::Default, [this, handler](Event &event) {
          auto *ic = static_cast<InputContextEvent &>(event).inputContext();
          if (auto *st = ic->propertyFor(&factory_))
            handler(ic, st);
        }));
  }

  void applySettings(keyboop::Engine &eng) {
    const auto &us = keyboop::cached_user_settings();
    auto &s = eng.settings();
    s.enabled = *config_.enabled;
    s.auto_enabled = us.from_file ? us.auto_enabled : *config_.autoEnabled;
    s.on_space = *config_.onSpace;
    s.on_enter = *config_.onEnter;
    s.on_tab = *config_.onTab;
    s.live_fix = *config_.liveFix;
  }

  void refreshKeymap(const std::string &active_im) {
    const auto &items =
        instance_->inputMethodManager().currentGroup().inputMethodList();
    std::string fp = active_im;
    for (const auto &item : items)
      fp += ';' + item.name();
    if (fp == keymap_fp_)
      return;
    keymap_fp_ = std::move(fp);

    std::vector<keyboop::XkbLayoutId> layouts;
    for (const auto &item : items) {
      auto id = keyboop::parse_fcitx_im_name(item.name());
      if (!id.empty())
        layouts.push_back(std::move(id));
    }
    const auto active = keyboop::parse_fcitx_im_name(active_im);
    auto pair = keyboop::pick_latin_cyrillic_pair(layouts, &active);
    if (pair.ok)
      keyboop::ActiveKeymap::shared().use_pair(std::move(pair));
    else
      keyboop::ActiveKeymap::shared().use_builtin_us_ru();
  }

  void switchLayout(InputContext *ic, bool to_cyrillic) {
    if (!*config_.switchLayout)
      return;
    auto &km = keyboop::ActiveKeymap::shared();
    const auto &id =
        to_cyrillic ? km.cyrillic_layout() : km.latin_layout();
    std::vector<std::string> names;
    for (const auto &item :
         instance_->inputMethodManager().currentGroup().inputMethodList())
      names.push_back(item.name());
    auto best = keyboop::fcitx_im_for_layout(names, id);
    if (!best.empty())
      instance_->setCurrentInputMethod(ic, best, false);
  }

  static std::string textBeforeCaret(InputContext *ic) {
    const auto &sur = ic->surroundingText();
    return sur.isValid()
               ? keyboop::utf8_slice_cp(sur.text(), 0, sur.cursor())
               : std::string();
  }

  std::string primary(InputContext *ic) {
    auto *clipboard = instance_->addonManager().addon("clipboard");
    auto text = clipboard ? clipboard->call<IClipboard::primary>(ic)
                          : std::string();
    return keyboop::utf8_valid(text) ? text : std::string();
  }

  void forgetPrimary(InputContext *ic, KeyboopState *st) {
    st->old_primary = primary(ic);
    st->selecting = false;
  }

  /// The app reported a new caret or selection: is PRIMARY history now?
  void noteSelection(InputContext *ic, KeyboopState *st) {
    const auto &sur = ic->surroundingText();
    const bool dropped = std::exchange(st->reported_selection,
                                       sur.cursor() != sur.anchor());
    if (!sur.isValid() || st->reported_selection)
      return;
    const auto text = primary(ic);
    // Several paragraphs: Qt and GTK3 report no selection while there is one.
    if (text.find('\n') == std::string::npos &&
        (dropped ||
         (!st->selecting &&
          !keyboop::primary_at_caret(sur.text(), sur.cursor(), text))))
      forgetPrimary(ic, st);
  }

  /// The selected text, or nothing unless it is surely all of it: a commit
  /// replaces the whole selection, so the rest would be lost.
  std::string selectedText(InputContext *ic, KeyboopState *st) {
    if (isTerminal(ic)) // not editable there, and a line break runs a command
      return {};
    const auto &sur = ic->surroundingText();
    const bool reported =
        ic->capabilityFlags().test(CapabilityFlag::SurroundingText) &&
        sur.isValid() && st->surrounding_fresh;
    const auto part = reported ? sur.selectedText() : std::string();
    const auto whole = primary(ic);
    const bool changed = whole != st->old_primary;
    // Reports are cut to a paragraph or to 4000 bytes. Inside the cut text the
    // selection is complete, at its edge PRIMARY has to confirm it. An old one
    // will do if the caret is at the end: Qt puts a cut anchor there.
    if (!part.empty() &&
        ((std::min(sur.cursor(), sur.anchor()) > 0 &&
          std::max(sur.cursor(), sur.anchor()) <
              keyboop::utf8_length(sur.text())) ||
         (part == whole && (changed || sur.cursor() > sur.anchor()))))
      return part;
    if (!changed || whole.size() > kMaxPrimary)
      return {};
    if (reported &&
        keyboop::primary_at_caret(sur.text(), sur.cursor(), whole))
      return whole;
    // GTK on Wayland says nothing about a mouse selection, Firefox about caret
    // moves after a commit. Line breaks could run commands in a terminal we
    // failed to recognize.
    // ponytail: a click that drops it goes unnoticed too, and the hotkey then
    // inserts the converted text; nothing tells the two apart.
    if (part.empty() &&
        (st->selecting || whole.find('\n') == std::string::npos))
      return whole;
    return {};
  }

  static void quietFor(KeyboopState *st, int ms) {
    st->quiet_until = std::max<uint64_t>(st->quiet_until,
                                         now(CLOCK_MONOTONIC) + ms * 1000ull);
  }

  std::unique_ptr<EventSourceTime> afterMs(int ms, std::function<void()> fn) {
    // Accuracy 1 µs: 0 would mean sd-event's default, up to 250 ms late.
    return instance_->eventLoop().addTimeEvent(
        CLOCK_MONOTONIC, now(CLOCK_MONOTONIC) + ms * 1000ull, 1,
        [fn = std::move(fn)](EventSourceTime *, uint64_t) {
          fn();
          return true;
        });
  }

  static void tapKey(InputContext *ic, const Key &key) {
    ic->forwardKey(key, false);
    ic->forwardKey(key, true);
  }

  void flushPending(InputContext *ic, KeyboopState *st) {
    if (!st->pending)
      return;
    const PendingCommit p = std::move(*st->pending);
    st->pending.reset();
    st->commit_timer.reset();
    quietFor(st, 300);
    if (!p.text.empty()) {
      ic->commitString(p.text);
      st->surrounding_fresh = false;
    }
    if (!p.replay.isValid())
      return;
    tapKey(ic, p.replay);
    // Letters typed since must not overtake that key either.
    st->pending = PendingCommit{{}, p.rest, Key(), {}};
    commitAfter(ic, st, kKeyWaitMs);
  }

  void commitAfter(InputContext *ic, KeyboopState *st, int ms) {
    st->commit_timer = afterMs(ms, [this, ic, st] { flushPending(ic, st); });
  }

  enum class Replaced { No, Now, Later };

  /// Replace `erase`, which ends at the caret, with `text`. The engine already
  /// assumes the new word, so a refusal must also forget the buffer.
  Replaced replace(InputContext *ic, KeyboopState *st, const std::string &erase,
                   const std::string &text, bool to_cyrillic) {
    const size_t n = keyboop::utf8_length(erase);
    const auto &sur = ic->surroundingText();
    const bool reported =
        ic->capabilityFlags().test(CapabilityFlag::SurroundingText) &&
        sur.isValid() && st->surrounding_fresh;
    const std::string before = reported ? textBeforeCaret(ic) : std::string();
    const bool exact = reported && sur.cursor() == sur.anchor() &&
                       before.ends_with(erase);
    // A selection, or text with no trace of the word: the caret was moved and
    // Backspaces would eat something else.
    const bool moved = reported && (sur.cursor() != sur.anchor() ||
                                    keyboop::erase_finished(before, erase));
    if (moved || n > kMaxErase || (!exact && dropsForwardedKeys(ic))) {
      st->engine.clear_context();
      return Replaced::No;
    }

    if (exact) {
      quietFor(st, 300);
      ic->deleteSurroundingText(-static_cast<int>(n), n);
      ic->commitString(text);
      st->surrounding_fresh = false;
      switchLayout(ic, to_cyrillic);
      return Replaced::Now;
    }

    for (size_t i = 0; i < n; ++i)
      tapKey(ic, Key(FcitxKey_BackSpace, KeyStates(), kBackspaceCode));
    st->pending = PendingCommit{erase, text, Key(), {}};
    // Apps that report their text tell us when they are done; the timer is
    // only their safety net.
    const int wait = reported ? 300 : kKeyWaitMs + 2 * static_cast<int>(n);
    quietFor(st, wait + 300);
    commitAfter(ic, st, wait);
    switchLayout(ic, to_cyrillic); // keys pressed meanwhile are already right
    return Replaced::Later;
  }

  void handleManual(InputContext *ic, KeyboopState *st) {
    flushPending(ic, st);
    if (const auto selected = selectedText(ic, st); !selected.empty()) {
      const auto text = keyboop::Keymap::flip(selected);
      if (text.empty())
        return;
      quietFor(st, 300);
      ic->commitString(text);
      st->surrounding_fresh = false;
      st->engine.clear_context();
      forgetPrimary(ic, st);
      switchLayout(ic, keyboop::has_cyrillic(text));
      return;
    }
    if (auto act = st->engine.manual_convert())
      replace(ic, st, act->expected, act->replacement,
              act->switch_to_cyrillic);
  }

  /// From a Cyrillic layout Ctrl+Alt+K arrives as Ctrl+Alt+Л.
  static Key latinKey(const Key &raw) {
    const auto lat =
        keyboop::Keymap::convert(Key::keySymToUTF8(raw.sym()), false);
    return Key(Key::keySymFromUnicode(keyboop::utf8_front(lat)), raw.states())
        .normalize();
  }

  static bool isShortcut(const Key &raw, const char *shortcut) {
    return latinKey(raw).check(Key(shortcut).normalize());
  }

  /// Shift+arrows, Shift+End, …, Ctrl+A
  static bool selectsText(const Key &raw) {
    return (raw.normalize().isCursorMove() &&
            raw.states().test(KeyState::Shift)) ||
           isShortcut(raw, "Control+a");
  }

  bool isHotkey(const Key &raw) {
    const Key latin = latinKey(raw);
    const Key typed = raw.normalize();
    auto hit = [&](const Key &hotkey) {
      const Key want = hotkey.normalize(); // Control+Alt+k → Control+Alt+K
      return want.isValid() && (typed.check(want) || latin.check(want));
    };
    return hit(Key(keyboop::cached_user_settings().hotkey.c_str())) ||
           std::ranges::any_of(config_.manualHotkey.value(), hit);
  }

  /// Second press of a double-tap hotkey?
  bool isSecondTap(KeyboopState *st) {
    const uint64_t t = now(CLOCK_MONOTONIC);
    const bool hit = st->last_hotkey_us != 0 &&
                     t - st->last_hotkey_us <=
                         *config_.doubleTapTimeoutMs * 1000ull;
    st->last_hotkey_us = hit ? 0 : t;
    return hit;
  }

  void handleBoundary(KeyEvent &event, InputContext *ic, KeyboopState *st,
                      const std::string &ws, bool enabled) {
    flushPending(ic, st);
    auto &buffer = st->engine.buffer();
    std::optional<keyboop::ReplaceAction> act;
    if (enabled && !isTerminal(ic) && !buffer.current_word().empty())
      act = st->engine.on_boundary(ws);
    else
      buffer.boundary(ws);
    if (ws != " ")
      buffer.soft_context_reset(); // new line or field: nothing to go back to
    if (!act || replace(ic, st, act->expected, act->replacement,
                        act->switch_to_cyrillic) != Replaced::Later)
      return;
    // The key goes out after the new word, not before it.
    event.filterAndAccept();
    if (ws == " ")
      st->pending->text += ws;
    else
      st->pending->replay = event.rawKey();
  }

  void handleKey(KeyEvent &event) {
    auto *ic = event.inputContext();
    auto *st = ic ? ic->propertyFor(&factory_) : nullptr;
    if (!st)
      return;
    const Key raw = event.rawKey();

    if (event.isRelease()) {
      const auto held = raw.states() & ~Key::keySymToStates(raw.sym());
      if (st->hotkey_armed && !held.testAny(kShortcutMods | KeyState::Shift)) {
        st->hotkey_armed = false;
        // Wayland sends the new modifier state right after this event, and our
        // Backspaces must come after it.
        st->hotkey_timer = afterMs(20, [this, ic, st] {
          const auto self = std::move(st->hotkey_timer); // outlives this call
          handleManual(ic, st);
        });
      }
      return;
    }
    if (st->hotkey_timer) { // typing on before the timer fired
      st->hotkey_timer.reset();
      handleManual(ic, st);
    }

    applySettings(st->engine);
    const auto &cfg = st->engine.settings();
    const auto im = instance_->inputMethod(ic);
    if (!cfg.enabled || keyboop::parse_fcitx_im_name(im).empty() ||
        ic->capabilityFlags().testAny(CapabilityFlags{
            CapabilityFlag::Password, CapabilityFlag::Sensitive})) {
      flushPending(ic, st);
      st->engine.clear_context();
      return;
    }
    refreshKeymap(im);

    if (isHotkey(raw)) {
      if (*config_.hotkeyMode == "doubletap" && !isSecondTap(st))
        return;
      if (!raw.isModifier())
        event.filterAndAccept();
      if (raw.isModifier() ||
          raw.states().testAny(kShortcutMods | KeyState::Shift))
        st->hotkey_armed = true;
      else
        handleManual(ic, st);
      return;
    }
    // Before anything that forgets the word: Ctrl, then Alt on the way to
    // Ctrl+Alt+K must not wipe the buffer the hotkey needs.
    if (isModifierKey(raw))
      return;
    st->hotkey_armed = false;
    if (!isShortcut(raw, "Control+c")) { // that one keeps the selection
      // Something was selected with the mouse: the caret left the last word.
      if (!st->selecting && primary(ic) != st->old_primary)
        st->engine.clear_context();
      forgetPrimary(ic, st);
      st->selecting = selectsText(raw);
    }

    const auto sym = raw.sym();
    const std::string ch = Key::keySymToUTF8(sym);
    if (raw.states().testAny(kShortcutMods)) {
      flushPending(ic, st);
      st->engine.clear_context();
    } else if (sym == FcitxKey_BackSpace) {
      flushPending(ic, st);
      st->engine.on_backspace();
      quietFor(st, 150); // GTK answers every Backspace with a Reset
    } else if (sym == FcitxKey_space) {
      handleBoundary(event, ic, st, " ", cfg.on_space);
    } else if (sym == FcitxKey_Return || sym == FcitxKey_KP_Enter) {
      handleBoundary(event, ic, st, "\n", cfg.on_enter);
    } else if (sym == FcitxKey_Tab) {
      handleBoundary(event, ic, st, "\t", cfg.on_tab);
    } else if (ch.empty() || static_cast<unsigned char>(ch[0]) < 0x20 ||
               ch[0] == 0x7f) { // arrows, Escape, Delete, F-keys, …
      flushPending(ic, st);
      st->engine.clear_context();
    } else {
      handleText(event, ic, st, ch);
    }
  }

  void handleText(KeyEvent &event, InputContext *ic, KeyboopState *st,
                  const std::string &ch) {
    if (st->engine.buffer().current_word().empty())
      st->surrounding_fresh = false;
    st->engine.on_text(ch);
    if (st->pending) {
      auto &p = *st->pending;
      (p.replay.isValid() ? p.rest : p.text) += ch;
      event.filterAndAccept();
      return;
    }
    if (!st->engine.settings().live_fix || isTerminal(ic))
      return;
    auto act = st->engine.maybe_live_fix();
    if (!act)
      return;
    // `ch` has not reached the app yet, so it is not there to erase.
    const std::string shown =
        act->expected.substr(0, act->expected.size() - ch.size());
    if (replace(ic, st, shown, act->replacement, act->switch_to_cyrillic) !=
        Replaced::No)
      event.filterAndAccept();
  }

  Instance *instance_;
  KeyboopConfig config_;
  FactoryFor<KeyboopState> factory_;
  std::string keymap_fp_;
  std::vector<std::unique_ptr<HandlerTableEntry<EventHandler>>> eventHandlers_;
};

class KeyboopModuleFactory : public AddonFactory {
public:
  AddonInstance *create(AddonManager *manager) override {
    return new KeyboopModule(manager->instance());
  }
};

} // namespace

} // namespace fcitx

FCITX_ADDON_FACTORY_V2(keyboop, fcitx::KeyboopModuleFactory);

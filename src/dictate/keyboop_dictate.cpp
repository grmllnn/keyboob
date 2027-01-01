/*
 * keyboop-dictate [LANG] — push-to-toggle dictation. Bind it to a shortcut: the
 * first run records the microphone, the second one stops it, and the text goes
 * to the focused field through the Keyboop IBus engine.
 *
 * Lives only while dictating: loading the model takes 0.4 s, less than saying
 * anything, so there is no reason to keep its 100 MB around.
 */
#include <gio/gio.h>
#include <nlohmann/json.hpp>
#include <tinyasr.h>

#include <algorithm>
#include <csignal>
#include <cstring>
#include <fstream>
#include <future>
#include <iterator>
#include <string>
#include <thread>
#include <vector>

namespace {

constexpr int kRate = 16000;
// Forgotten microphone: stop by itself and insert what there is.
constexpr size_t kMaxBytes = size_t{5} * 60 * kRate * sizeof(float);
// Per-token bonus for the words file; tinyasr's default is too shy to turn
// "доки" back into "Docker".
constexpr float kWordsScore = 3.0f;

struct Models {
  tinyasr_models *m = nullptr;
  std::string error;
};

GApplication *g_app = nullptr;
std::string g_lang = "ru";
GSubprocess *g_recorder = nullptr; // set while recording
bool g_stopping = false;
std::string g_pcm; // raw float32
std::future<Models> g_models;

void notify(const std::string &body) {
  g_printerr("keyboop-dictate: %s\n", body.c_str());
  auto *ret = g_dbus_connection_call_sync(
      g_application_get_dbus_connection(g_app), "org.freedesktop.Notifications",
      "/org/freedesktop/Notifications", "org.freedesktop.Notifications",
      "Notify",
      g_variant_new("(susssasa{sv}i)", "Keyboop", 0u,
                    "audio-input-microphone-symbolic", "Диктовка", body.c_str(),
                    nullptr, nullptr, -1),
      nullptr, G_DBUS_CALL_FLAGS_NONE, 2000, nullptr, nullptr);
  if (ret)
    g_variant_unref(ret);
}

/// Empty text asks whether the focused field accepts dictation at all.
bool commit(const std::string &text) {
  GError *err = nullptr;
  auto *ret = g_dbus_connection_call_sync(
      g_application_get_dbus_connection(g_app), "io.github.grmllnn.Keyboop",
      "/io/github/grmllnn/Keyboop", "io.github.grmllnn.Keyboop.Dictation",
      "CommitText", g_variant_new("(s)", text.c_str()), G_VARIANT_TYPE("(b)"),
      G_DBUS_CALL_FLAGS_NO_AUTO_START, 2000, nullptr, &err);
  if (!ret) {
    g_printerr("keyboop-dictate: %s\n", err->message);
    g_clear_error(&err);
    return false;
  }
  gboolean ok = FALSE;
  g_variant_get(ret, "(b)", &ok);
  g_variant_unref(ret);
  return ok;
}

std::string model_path(const char *file) {
  return std::string(g_get_user_data_dir()) + "/keyboop/dictate/" + file;
}

Models load_models() {
  char err[512] = "";
  Models out;
  out.m = tinyasr_load_file(model_path("en-ru-uk.tzf").c_str(),
                            model_path("silero_vad.onnx").c_str(), err,
                            sizeof err);
  out.error = err;
  return out;
}

void append_words(std::string &out, const char *json) {
  for (const auto &w : nlohmann::json::parse(json)) {
    if (!out.empty() && !w.value("join", false))
      out += ' ';
    out += w.at("text").get<std::string>();
  }
}

std::string recognize(tinyasr_models *m, std::string &error) {
  std::vector<float> pcm(g_pcm.size() / sizeof(float));
  std::memcpy(pcm.data(), g_pcm.data(), pcm.size() * sizeof(float));
  tinyasr_set_threads(
      m, std::clamp(std::thread::hardware_concurrency() / 2, 1u, 4u));
  char err[512] = "";
  auto *f = tinyasr_file_new(m, g_lang.c_str(), 0, err, sizeof err);
  if (!f) {
    error = err;
    return {};
  }
  std::ifstream in(std::string(g_get_user_config_dir()) +
                   "/keyboop/dictate-words.txt");
  const std::string words{std::istreambuf_iterator<char>(in), {}};
  if (!words.empty())
    tinyasr_file_set_context(f, words.c_str(), nullptr, nullptr, kWordsScore);
  tinyasr_file_push(f, pcm.data(), pcm.size());
  tinyasr_file_finish(f);
  std::string text;
  while (const char *json = tinyasr_file_next(f))
    append_words(text, json);
  tinyasr_file_free(f);
  // The engine refuses control characters.
  std::replace_if(
      text.begin(), text.end(),
      [](unsigned char c) { return c < 0x20 || c == 0x7f; }, ' ');
  return text;
}

void finish() {
  Models models = g_models.get();
  std::string error = models.error, text;
  if (models.m)
    text = recognize(models.m, error);
  tinyasr_free(models.m);
  if (!error.empty())
    notify("Модель не работает: " + error);
  else if (text.empty())
    notify("Речь не распознана");
  else if (!commit(text))
    notify("Сюда вставить нельзя: " + text);
}

void stop() {
  g_stopping = true;
  g_subprocess_send_signal(g_recorder, SIGTERM);
}

void on_audio(GObject *stream, GAsyncResult *res, gpointer) {
  GBytes *chunk =
      g_input_stream_read_bytes_finish(G_INPUT_STREAM(stream), res, nullptr);
  gsize n = 0;
  if (chunk) {
    auto *data = static_cast<const char *>(g_bytes_get_data(chunk, &n));
    g_pcm.append(data ? data : "", n);
    g_bytes_unref(chunk);
  }
  if (n) {
    if (g_pcm.size() >= kMaxBytes && !g_stopping)
      stop();
    g_input_stream_read_bytes_async(G_INPUT_STREAM(stream), 1 << 16,
                                    G_PRIORITY_DEFAULT, nullptr, on_audio,
                                    nullptr);
    return;
  }
  if (g_stopping)
    finish();
  else
    notify("Запись с микрофона оборвалась");
  g_application_quit(g_app);
}

// Runs again in this process when the shortcut starts a second one.
void on_activate(GApplication *app, gpointer) {
  if (g_recorder) {
    if (!g_stopping)
      stop();
    return;
  }
  for (const char *file : {"en-ru-uk.tzf", "silero_vad.onnx"})
    if (!g_file_test(model_path(file).c_str(), G_FILE_TEST_IS_REGULAR))
      return notify("Нет модели " + model_path(file));
  if (!commit(""))
    return notify("Поставьте курсор в поле ввода (кроме паролей)");
  GError *err = nullptr;
  g_recorder = g_subprocess_new(
      G_SUBPROCESS_FLAGS_STDOUT_PIPE, &err, "parec", "--client-name=Keyboop",
      "--format=float32le", "--rate=16000", "--channels=1", "--latency-msec=50",
      nullptr);
  if (!g_recorder) {
    notify(std::string("Не удалось начать запись: ") + err->message);
    g_clear_error(&err);
    return;
  }
  g_application_hold(app);
  g_models = std::async(std::launch::async, load_models);
  g_input_stream_read_bytes_async(g_subprocess_get_stdout_pipe(g_recorder),
                                  1 << 16, G_PRIORITY_DEFAULT, nullptr,
                                  on_audio, nullptr);
}

} // namespace

int main(int argc, char **argv) {
  if (argc > 2 || (argc == 2 && argv[1][0] == '-')) {
    g_printerr("usage: keyboop-dictate [ru|en|uk]\n");
    return 1;
  }
  if (argc == 2)
    g_lang = argv[1];
  g_app = g_application_new("io.github.grmllnn.Keyboop.Dictate",
                            G_APPLICATION_DEFAULT_FLAGS);
  g_signal_connect(g_app, "activate", G_CALLBACK(on_activate), nullptr);
  return g_application_run(g_app, 1, argv);
}

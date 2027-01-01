# Keyboop (Linux / Wayland & X11)

Автоматический переключатель раскладки клавиатуры (RU/EN) для Linux — нативный порт [Keyboop](https://keyboop.com).

Работает без прав суперпользователя (`root`), без прямого перехвата устройств ввода (`evdev grab`) и без постоянного чтения буфера обмена.

## Поддерживаемые окружения и архитектура

| Окружение | Бэкенд ввода | Как работает |
|---|---|---|
| **GNOME (Wayland / X11)** | **IBus engine** (по умолчанию) | Интегрируется как IBus-движок. Сохраняет системное переключение по `Super+Space`. Расширение GNOME Shell синхронизирует индикатор раскладки. |
| **KDE / Hyprland / Sway / wlroots** | **Fcitx5 addon** (опционально) | Модуль для Fcitx5. Работает и в приложениях, которые не сообщают текст поля. |

> **Терминалы:** Автоматическая конвертация в эмуляторах терминала отключена во избежание конфликтов. Ручная конвертация последнего набранного слова доступна по горячей клавише (**Ctrl+Alt+K** по умолчанию).

---

## Зависимости для сборки

Для сборки требуется компилятор с поддержкой **C++20**, **CMake** (>= 3.20), **Ninja** (или Make), **pkg-config**, **libxkbcommon**, **glib2** и заголовочные файлы выбранного метода ввода (**IBus** или **Fcitx5**).

### Debian / Ubuntu / Linux Mint / Pop!_OS (APT / deb)

```bash
sudo apt update
sudo apt install -y \
  build-essential \
  cmake \
  ninja-build \
  pkg-config \
  libxkbcommon-dev \
  libglib2.0-dev \
  libibus-1.0-dev \
  nlohmann-json3-dev

# Опционально: для Fcitx5 бэкенда
# sudo apt install -y libfcitx5core-dev fcitx5-modules-dev extra-cmake-modules

# Опционально, для длинных выделений (PRIMARY selection fallback).
# GNOME: только xclip, wl-clipboard там крадёт фокус и не используется.
# sudo apt install -y xclip
```

### Fedora / RHEL / AlmaLinux / Rocky Linux (RPM / DNF)

```bash
sudo dnf install -y \
  gcc-c++ \
  cmake \
  ninja-build \
  pkgconf-pkg-config \
  libxkbcommon-devel \
  glib2-devel \
  ibus-devel \
  json-devel

# Опционально: для Fcitx5 бэкенда
# sudo dnf install -y fcitx5-devel

# Опционально, для длинных выделений (на GNOME нужен именно xclip):
# sudo dnf install -y xclip
```

### openSUSE (RPM / Zypper)

```bash
sudo zypper install -y \
  gcc-c++ \
  cmake \
  ninja \
  pkg-config \
  libxkbcommon-devel \
  glib2-devel \
  ibus-devel \
  nlohmann_json-devel

# Опционально: для Fcitx5 бэкенда
# sudo zypper install -y fcitx5-devel

# Опциональные утилиты:
# sudo zypper install -y wl-clipboard xclip
```

### Arch Linux / Manjaro / EndeavourOS (Pacman)

Установка зависимостей через pacman:

```bash
sudo pacman -S --needed \
  base-devel \
  cmake \
  ninja \
  pkgconf \
  libxkbcommon \
  glib2 \
  ibus \
  nlohmann-json

# Опционально: для Fcitx5 бэкенда
# sudo pacman -S --needed fcitx5

# Опциональные утилиты:
# sudo pacman -S --needed wl-clipboard xclip
```

Либо сборка и установка пакета целиком через `PKGBUILD`:

```bash
makepkg -si
```

### Nix / NixOS

#### Временное окружение разработки (Nix Shell)

```bash
nix-shell -p cmake ninja pkg-config gcc libxkbcommon glib ibus nlohmann_json
```

#### Декларативный `shell.nix`

```nix
{ pkgs ? import <nixpkgs> {} }:

pkgs.mkShell {
  nativeBuildInputs = with pkgs; [
    cmake
    ninja
    pkg-config
  ];
  buildInputs = with pkgs; [
    libxkbcommon
    glib
    ibus
    nlohmann_json
    # fcitx5 # раскомментируйте при сборке с Fcitx5
    # wl-clipboard # опционально
    # xclip        # опционально
  ];
}
```

Запуск: `nix-shell` -> `make`.

---

## Сборка и установка

### Вариант 1. Сборка для GNOME (IBus, по умолчанию)

```bash
# Запускайте от обычного пользователя: права администратора будут запрошены
# только для копирования файлов в /usr.
make setup
```

`make setup` собирает и тестирует проект, устанавливает его в систему,
включает источники Keyboop в GNOME и автоконвертацию, настраивает IBus для
GTK/Qt и Flatpak, а Electron запускает через стабильный X11/XWayland IM-путь.
После первой установки выйдите из сеанса GNOME и войдите снова, чтобы новое
окружение и расширение Shell применились ко всем приложениям.

Для одной только системной установки без изменения пользовательских настроек
по-прежнему доступна команда `sudo make install`.

### Вариант 2. Сборка для KDE / Hyprland / Sway (Fcitx5)

```bash
# Сборка без IBus с включенным Fcitx5-модулем
make FCITX=ON IBUS=OFF

# Установка
sudo make install

# Перезапуск Fcitx5
fcitx5 -r -d

# Включите аддон Keyboop в fcitx5-configtool (если не активировался автоматически)
```

---

## Управление и настройка (`keyboopctl`)

Утилита командной строки `keyboopctl` управляет настройками и диагностирует состояние:

```bash
# Полная диагностика окружения, IBus/Fcitx, путей к данным и расширения GNOME
keyboopctl doctor

# Показать текущие источники ввода и обнаруженную пару раскладок (Latin ↔ Cyrillic)
keyboopctl layouts

# Включить / выключить автоконвертацию по нажатию пробела:
keyboopctl auto on
keyboopctl auto off

# Назначить комбинацию клавиш для ручной конвертации (по умолчанию Control+Alt+k):
keyboopctl hotkey Control+Alt+k

# Ручная конвертация слова через активную раскладку
keyboopctl convert ghbdtn    # Выведет: привет

# Проверка решения языкового детектора
keyboopctl decide ghbdtn     # Выведет: to-ru

# Откат системных источников ввода GNOME к стандартным xkb:
keyboopctl gnome-disable
```

Конфигурация пользователя сохраняется в файле `~/.config/keyboop/config` и применяется мгновенно при следующем нажатии клавиши.

---

## Диктовка (эксперимент, только GNOME)

`keyboop-dictate` — отдельная программа: первый запуск включает запись, повторный выключает её и вставляет распознанный текст в активное поле. Распознавание локальное ([tinyasr](https://github.com/dkaraush/tinyasr)), в сеть ничего не уходит. В полях паролей диктовка не работает.

Нужны Rust 1.85+, `parec` (пакет `libpulse` или `pulseaudio-utils`) и модели (около 35 МБ).

```bash
# 1. Библиотека tinyasr. Каталог models/ пропускаем: там 1,4 ГБ
git clone --depth 1 --filter=blob:none --no-checkout https://github.com/dkaraush/tinyasr ~/tinyasr
cd ~/tinyasr
git sparse-checkout set --no-cone '/*' '!/models/'
git checkout
cargo build --release --features c-api

# 2. Модели
mkdir -p ~/.local/share/keyboop/dictate
cd ~/.local/share/keyboop/dictate
for f in en-ru-uk.tzf silero_vad.onnx; do
  curl -fL "https://huggingface.co/TelegramMessenger/TinyASR/resolve/main/models/$f.gz" | gunzip > "$f"
done

# 3. Keyboop с диктовкой (из каталога репозитория)
cmake -B build -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX=/usr \
  -DKEYBOOP_TINYASR_DIR="$HOME/tinyasr"
cmake --build build
sudo cmake --install build
ibus restart
```

Затем назначьте клавишу: Настройки → Клавиатура → Комбинации клавиш → Дополнительные комбинации, команда `keyboop-dictate`. Пока идёт запись, GNOME показывает значок микрофона в верхней панели. Забытая запись остановится сама через 5 минут.

- **Язык:** по умолчанию русский, английские слова внутри фразы он понимает. Для английской речи назначьте вторую клавишу на `keyboop-dictate en`.
- **Термины:** имена и технические слова перечислите через запятую в `~/.config/keyboop/dictate-words.txt` (учитывается до 32): `Docker, Wayland, backend, pull request`. Без этого «Docker» легко превращается в «доки». Лишних слов не добавляйте: похожие по звучанию модель начнёт подставлять.

---

## Принцип работы

1. **Определение пары раскладок:** Keyboop считывает системные источники ввода (в GNOME через GSettings `org.gnome.desktop.input-sources`, в Fcitx5 через текущую группу) и строит таблицу соответствия символов Latin ↔ Cyrillic с помощью `libxkbcommon`.
2. **Анализ текста:** При вводе слова формируется буфер. При нажатии разделителя (Space, Enter, Tab) движок анализирует n-граммы и словари.
3. **Замена текста:**
   - В IBus: отправляется серия Backspace, движок дожидается, пока приложение их обработает, и только потом вставляет новый текст. Набранное за это время ждёт своей очереди. Выделенный текст заменяется вставкой поверх. Горячая клавиша срабатывает в момент отпускания модификаторов.
   - В Fcitx5: если приложение сообщило текст перед кареткой, вызывается `deleteSurroundingText`; если молчит или отстаёт — серия Backspace, пауза и вставка. Горячая клавиша тоже ждёт отпускания модификаторов и конвертирует выделенный текст, а без выделения — последнее набранное слово.
4. **Переключение раскладки GNOME:** Расширение Shell (`keyboop-switch@keyboop`) переключает активный источник ввода. Пока переключение не завершилось, движок сам переводит набираемые символы в новую раскладку. Если расширение не работает, перевод продолжается до смены фокуса, но индикатор остаётся прежним.

---

## Если что-то не работает (GNOME)

- GTK-приложения и Firefox не конвертируют или оставляют старое слово, а Qt (Telegram) работает: в сеансе задана `GTK_IM_MODULE=ibus`. В GNOME на Wayland она не нужна. Найдите её (`grep -rs GTK_IM_MODULE ~/.config/environment.d ~/.profile ~/.bash_profile ~/.zprofile /etc/environment /etc/environment.d /etc/profile.d`), уберите и перезайдите в сеанс. Для Flatpak: `flatpak override --user --unset-env=GTK_IM_MODULE`.
- `keyboopctl doctor` → строка `extension`. `OUT OF DATE` значит, что версии GNOME нет в `metadata.json` расширения: обновите Keyboop, выполните `keyboopctl gnome-enable` и перезайдите в сеанс.
- После каждого обновления Keyboop повторяйте `keyboopctl gnome-enable`: расширение копируется в домашний каталог.
- Ошибки переключения раскладки пишутся в журнал: `journalctl --user -b | grep "layout switch"`.
- Chromium под XWayland не сообщает движку текст поля: там конвертируется только последнее набранное слово, но не выделение.

## Если что-то не работает (Fcitx5)

- В группе Fcitx5 должны быть обе раскладки (`keyboard-us` и `keyboard-ru`), переключать их нужно средствами Fcitx5, а не композитора.
- GTK4-приложения без сведений о тексте (например, Ghostty) с `GTK_IM_MODULE=fcitx` не конвертируются: модуль `fcitx5-gtk` для GTK4 отбрасывает Backspace. Уберите переменную, чтобы GTK4 работал через Wayland.
- Выделение не конвертируется в терминалах и если оно длинное: предел от 2000 до 4000 байт, смотря что сообщает приложение (русская буква занимает 2 байта). Если нет уверенности, что известен весь выделенный текст, он остаётся как есть.
- Выделение читается через встроенный аддон Fcitx5 «Буфер обмена» (`clipboard`): не отключайте его.
- В GTK4 и в части Qt-приложений снятие выделения щелчком мыши не видно: горячая клавиша сразу после него вставит сконвертированный текст в место щелчка.
- Настройки аддона лежат в `~/.config/fcitx5/conf/keyboop.conf`, без заголовка секции (пример: `src/fcitx5/keyboop.conf.example`).

---

## Тесты

```bash
make test   # модульные

# Сквозной: отдельный headless-сеанс GNOME, текущий сеанс не затрагивается
cmake --install build --prefix /tmp/kb && tests/gnome_e2e.py /tmp/kb

# Fcitx5-аддон: отдельный fcitx5 со своим HOME и D-Bus (нужна сборка с FCITX=ON)
DESTDIR=/tmp/kb cmake --install build && tests/fcitx_e2e.py /tmp/kb/usr

# Диктовка: то же самое, вместо микрофона WAV-файл и ожидаемый текст
tests/dictate_e2e.py /tmp/kb speech.wav "Ожидаемый текст."
```

---

## Чек-лист проверки после установки (GNOME)

- [ ] Поле ввода GTK3/GTK4: наберите `ghbdtn` + Space → текст заменится на `привет `, индикатор раскладки переключится.
- [ ] Браузеры (Firefox, Chromium): автоконвертация работает, горячая клавиша `Ctrl+Alt+K` конвертирует выделенное или текущее слово (после отпускания клавиш).
- [ ] Qt-приложения (Kate, Telegram Desktop): корректная автоконвертация с первого нажатия пробела.
- [ ] Эмуляторы терминала (Ptyxis, GNOME Terminal): автоконвертация не мешает работе команд; по `Ctrl+Alt+K` конвертирует набранное слово.
- [ ] Поля паролей: конвертация отключена, символы не перехватываются.
- [ ] `keyboopctl doctor`: все проверки зелёные (`ok`).

---

## Лицензия

Проект распространяется под лицензией [MIT](LICENSE). Информация о сторонних компонентах доступна в [THIRD_PARTY.md](THIRD_PARTY.md).

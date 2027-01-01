# Keyboop — thin Make front-end over CMake.
# Usage: make | make setup | sudo make install | make FCITX=ON | make IBUS=OFF
# A requested IBus/Fcitx backend fails configure if headers are missing.

BUILD ?= build
PREFIX ?= /usr
IBUS ?= ON
FCITX ?= OFF
CMAKE_BUILD_TYPE ?= Release
GENERATOR ?= $(shell command -v ninja >/dev/null 2>&1 && echo Ninja || echo "Unix Makefiles")

.PHONY: all configure build test install setup clean distclean deps

all: test

deps:
	@if command -v pacman >/dev/null 2>&1; then \
		sudo pacman -S --needed base-devel cmake ninja nlohmann-json libxkbcommon ibus pkgconf; \
	elif command -v dnf >/dev/null 2>&1; then \
		sudo dnf install -y cmake ninja-build gcc-c++ json-devel libxkbcommon-devel ibus-devel glib2-devel; \
	elif command -v apt-get >/dev/null 2>&1; then \
		sudo apt-get install -y cmake ninja-build build-essential nlohmann-json3-dev libxkbcommon-dev libibus-1.0-dev pkg-config; \
	else \
		echo "Unsupported package manager. Install dependencies manually." && exit 1; \
	fi

configure: $(BUILD)/CMakeCache.txt

# Backends named on the command line must reach an already configured tree.
# Without them (`sudo make install`) the configured choice stays.
ifneq ($(filter command environment,$(origin FCITX) $(origin IBUS)),)
.PHONY: $(BUILD)/CMakeCache.txt
endif

$(BUILD)/CMakeCache.txt: CMakeLists.txt
	@command -v cmake >/dev/null 2>&1 || $(MAKE) deps
	@if [ -f "$(BUILD)/CMakeCache.txt" ]; then \
	  cached=$$(grep -E '^CMAKE_HOME_DIRECTORY:' "$(BUILD)/CMakeCache.txt" | cut -d= -f2-); \
	  if [ -n "$$cached" ] && [ "$$cached" != "$(CURDIR)" ]; then \
	    echo "stale CMake cache ($$cached ≠ $(CURDIR)) — wiping $(BUILD)"; \
	    rm -rf "$(BUILD)"; \
	  fi; \
	fi
	cmake -B "$(BUILD)" -G "$(GENERATOR)" \
	  -DCMAKE_BUILD_TYPE="$(CMAKE_BUILD_TYPE)" \
	  -DCMAKE_INSTALL_PREFIX="$(PREFIX)" \
	  -DKEYBOOP_BUILD_IBUS="$(IBUS)" \
	  -DKEYBOOP_BUILD_FCITX="$(FCITX)"

build: configure
	cmake --build "$(BUILD)"

test: build
	ctest --test-dir "$(BUILD)" --output-on-failure

install: build
	@cached=$$(grep -E '^CMAKE_INSTALL_PREFIX:PATH=' "$(BUILD)/CMakeCache.txt" | cut -d= -f2-); \
	if [ "$$cached" != "$(PREFIX)" ]; then \
	  echo "reconfigure install prefix: $$cached → $(PREFIX)"; \
	  cmake -B "$(BUILD)" -DCMAKE_INSTALL_PREFIX="$(PREFIX)"; \
	fi
	@cmake --install "$(BUILD)" || { \
	  echo ""; \
	  echo "install needs write access to $(PREFIX). Try:"; \
	  echo "  sudo make install"; \
	  exit 1; \
	}
	@echo "installed. Next:"
	@echo "  ibus write-cache && keyboopctl gnome-enable && ibus restart"

# Complete GNOME setup must run as the desktop user: only the system copy is
# elevated, while GSettings, environment.d and Flatpak remain user-owned.
setup: test
	@if [ "$$(id -u)" -eq 0 ]; then \
		echo "Run 'make setup' as your desktop user, not root."; exit 1; \
	fi
	@cached=$$(grep -E '^CMAKE_INSTALL_PREFIX:PATH=' "$(BUILD)/CMakeCache.txt" | cut -d= -f2-); \
	if [ "$$cached" != "$(PREFIX)" ]; then \
		echo "reconfigure install prefix: $$cached → $(PREFIX)"; \
		cmake -B "$(BUILD)" -DCMAKE_INSTALL_PREFIX="$(PREFIX)"; \
		cmake --build "$(BUILD)"; \
	fi
	@if [ -t 0 ]; then \
		sudo cmake --install "$(BUILD)"; \
	elif command -v pkexec >/dev/null 2>&1; then \
		pkexec cmake --install "$(abspath $(BUILD))"; \
	else \
		echo "Need sudo or pkexec to install into $(PREFIX)."; exit 1; \
	fi
	@# No GTK_IM_MODULE: on GNOME Wayland it makes GTK apps and Firefox bypass
	@# the Shell, and conversions break. Also undo it after older setups.
	@install -Dm644 config/keyboop-im.conf \
		"$$HOME/.config/environment.d/90-keyboop.conf"
	@if command -v systemctl >/dev/null 2>&1; then \
		systemctl --user unset-environment GTK_IM_MODULE; \
		systemctl --user set-environment \
			QT_IM_MODULE=ibus XMODIFIERS=@im=ibus \
			ELECTRON_OZONE_PLATFORM_HINT=x11; \
	fi
	@if command -v flatpak >/dev/null 2>&1; then \
		flatpak override --user --unset-env=GTK_IM_MODULE \
			--env=QT_IM_MODULE=ibus --env=XMODIFIERS=@im=ibus; \
	fi
	@"$(PREFIX)/bin/keyboopctl" auto on
	@ibus write-cache
	@"$(PREFIX)/bin/keyboopctl" gnome-enable
	@if systemctl --user cat org.freedesktop.IBus.session.GNOME.service \
		>/dev/null 2>&1; then \
		systemctl --user restart org.freedesktop.IBus.session.GNOME.service; \
	else \
		ibus restart; \
	fi
	@"$(PREFIX)/bin/keyboopctl" doctor
	@echo "Setup complete. Log out and back in once to apply it to every app."

clean:
	@cmake --build "$(BUILD)" --target clean 2>/dev/null || true

distclean:
	rm -rf "$(BUILD)"

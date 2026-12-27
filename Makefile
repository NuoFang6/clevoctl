PREFIX ?= $(HOME)/.local
BIN := target/release
.PHONY: all cli check install
all: cli $(BIN)/clevo-panel $(BIN)/clevo-offset

$(BIN)/clevo-offset: desktop/offset.cpp
	mkdir -p $(BIN)
	$(CXX) -std=c++20 -O2 -Wall -Wextra -I/opt/cuda/include $< -o $@ -lnvidia-ml

cli:
	cargo build --locked --release

$(BIN)/clevo-panel: desktop/main.cpp desktop/native.cpp desktop/theme.hpp desktop/editor.hpp desktop/review.hpp desktop/hotkeys.hpp desktop/keyboard.hpp desktop/cycle.hpp desktop/curves.hpp desktop/tray.hpp desktop/battery.hpp desktop/power.hpp desktop/dashboard.hpp desktop/guide.hpp desktop/offsets.hpp
	mkdir -p $(BIN)
	$(CXX) -std=c++20 -fPIC -O2 -Wall -Wextra $(filter %.cpp,$^) -o $@ $$(pkg-config --cflags --libs Qt6Widgets Qt6DBus Qt6Concurrent) -I/usr/include/KF6/KStatusNotifierItem -I/usr/include/KF6/KDBusAddons -I/usr/include/KF6/KGlobalAccel -I/usr/include/KF6/KGuiAddons -lKF6GuiAddons -lKF6GlobalAccel -lKF6StatusNotifierItem -lKF6DBusAddons

$(BIN)/test-gauge: battery/test-gauge.c battery/cv15s-gauge.h
	mkdir -p $(BIN)
	$(CC) -std=c11 -O2 -Wall -Wextra -Werror $< -lm -o $@

.PHONY: check-gauge check-upower
check-gauge: $(BIN)/test-gauge
	python3 -I battery/replay-gauge.py $<
	bash -n battery/upower.sh

check-upower: check-gauge
	@test -f "$(UPOWER_ARCHIVE)" || { printf '指定 UPOWER_ARCHIVE=/path/to/upower_1.91.6.orig.tar.bz2\n'; exit 1; }
	python3 -I battery/build-upower.py "$(UPOWER_ARCHIVE)" $(BIN)/clevo-upowerd
	timeout 90 dbus-run-session -- python3 -I battery/test-upower.py $(BIN)/clevo-upowerd

check: all check-gauge
	cargo fmt --check
	cargo clippy --locked --all-targets -- -D warnings
	cargo test --locked --release
	python3 -IB -m unittest discover -s battery
	python3 -IB desktop/test_launcher.py
	QT_QPA_PLATFORM=offscreen timeout 10 ./$(BIN)/clevo-panel --smoke-test
	QT_QPA_PLATFORM=offscreen timeout 10 ./$(BIN)/clevo-panel --smoke-test --dark
	timeout 14 dbus-run-session -- python3 -IB desktop/test_tray.py
	bash -n backend.sh

install: all
	install -Dm755 $(BIN)/clevoctl $(PREFIX)/bin/clevoctl
	install -Dm755 $(BIN)/clevo-panel $(PREFIX)/bin/clevo-panel
	install -Dm755 desktop/clevo-run $(PREFIX)/bin/clevo-run
	install -Dm644 desktop/clevo-panel.svg $(PREFIX)/share/icons/hicolor/scalable/apps/clevo-panel.svg
	install -d $(PREFIX)/share/applications
	sed 's|@PREFIX@|$(PREFIX)|g' desktop/clevo-panel.desktop.in > $(PREFIX)/share/applications/clevo-panel.desktop

.PHONY: ec-module
ec-module:
	mkdir -p target/ec-module
	cp kernel/Makefile kernel/cv15s_ec.c target/ec-module/
	$(MAKE) $(shell grep -qs ^CONFIG_CC_IS_CLANG=y /lib/modules/$(shell uname -r)/build/.config && printf LLVM=1) -C /lib/modules/$(shell uname -r)/build M=$(CURDIR)/target/ec-module modules

.PHONY: install-battery
install-battery:
	@test "$$(id -u)" != 0
	/usr/bin/python3 -I -c 'import gi; gi.require_version("GUdev", "1.0"); gi.require_version("GLibUnix", "2.0"); from gi.repository import Gio, GLibUnix, GUdev'
	python3 -IB -m unittest discover -s battery
	rm -f "$(HOME)/.local/libexec/clevoctl/clevo-battery-alert"
	install -Dm644 battery/monitor.py "$(HOME)/.local/libexec/clevoctl/battery-monitor.py"
	install -Dm644 battery/cv15s-battery.service "$(HOME)/.config/systemd/user/cv15s-battery.service"
	systemctl --user daemon-reload
	systemctl --user enable cv15s-battery.service
	systemctl --user restart cv15s-battery.service

.PHONY: install-guard
install-guard:
	python3 -IB -m unittest discover -s battery
	sudo install -Dm644 battery/guard.py /usr/local/libexec/clevo-battery-guard.py
	sudo install -Dm644 battery/clevo-battery-guard.service /etc/systemd/system/clevo-battery-guard.service
	sudo systemctl daemon-reload
	sudo systemctl enable clevo-battery-guard.service
	sudo systemctl restart clevo-battery-guard.service

.PHONY: install-hibernate
install-hibernate:
	@test "$$(cat /sys/class/dmi/id/product_name)" = CV15S
	sudo install -Dm644 systemd/clevo-hibernate.conf /etc/tmpfiles.d/clevo-hibernate.conf
	sudo systemd-tmpfiles --create /etc/tmpfiles.d/clevo-hibernate.conf

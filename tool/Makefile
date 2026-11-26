# Makefile for Trace Collector & Lines v2 Synthesizer (Rust Core + Server + Flutter App)
# Run `make help` in `tool/` (or `make tool-help` in the repository root) for usage.

REPO_ROOT      := $(abspath $(CURDIR)/..)
RUST_DIR       := $(CURDIR)/rust_core
FLUTTER_DIR    := $(CURDIR)/flutter_app
CARGO_MANIFEST := $(RUST_DIR)/Cargo.toml
TARGET_DIR     := $(RUST_DIR)/target/release

# Server / Client runtime configurable parameters
LISTEN         ?= 0.0.0.0:9527
SERVER         ?= 127.0.0.1:9527
PASSWORD       ?= copa-trace-secret
DATASETS_DIR   ?= $(REPO_ROOT)/datasets
DATASET        ?= field_wired
SCENARIO       ?= live_capture
DURATION_MS    ?= 10000
MAX_RATE_MBPS  ?= 100
BIND_IP        ?=
NOTE           ?= cli_capture

# Optional Android NDK cross-compile settings
ANDROID_TARGET ?= aarch64-linux-android
JNI_ARM64_DIR  := $(FLUTTER_DIR)/android/app/src/main/jniLibs/arm64-v8a

BIND_FLAG      := $(if $(BIND_IP),--bind-ip "$(BIND_IP)",)

.PHONY: help all build build-rust build-server build-client test \
        run-server run-client \
        build-android-rust build-android-apk build-windows build-macos run-macos build-linux \
        clean

all: build

help:
	@echo "=== Trace Collector & Lines v2 Tool Build Targets ==="
	@echo "  make build              Build Rust release binaries (trace-server, trace-client) & FFI shared library"
	@echo "  make test               Run Rust core unit tests & Lines v2 Python/ns-3 tests"
	@echo "  make run-server         Start authenticated trace-server (auto-saves to LINES_V2_DIR)"
	@echo "  make run-client         Run CLI trace-client against SERVER and save Lines v2 CSV"
	@echo ""
	@echo "=== Cross-Platform Flutter GUI Targets (Android & Windows & macOS & Linux) ==="
	@echo "  make build-android-rust Cross-compile Rust libtrace_core.so for Android arm64-v8a into jniLibs"
	@echo "  make build-android-apk  Build Android release APK (Flutter UI + Rust FFI)"
	@echo "  make build-windows      Build Windows desktop executable + bundle trace_core.dll"
	@echo "  make build-macos        Build macOS desktop .app + bundle & codesign libtrace_core.dylib"
	@echo "  make run-macos          Build Rust core and launch Flutter macOS desktop GUI directly"
	@echo "  make build-linux        Build Linux desktop app + bundle libtrace_core.so"
	@echo "  make clean              Clean Rust and Flutter build artifacts"
	@echo ""
	@echo "=== Configurable Variables ==="
	@echo "  LISTEN=$(LISTEN)  SERVER=$(SERVER)  PASSWORD=$(PASSWORD)"
	@echo "  LINES_V2_DIR=$(LINES_V2_DIR)"
	@echo "  DATASET=$(DATASET)  SCENARIO=$(SCENARIO)  DURATION_MS=$(DURATION_MS)  MAX_RATE_MBPS=$(MAX_RATE_MBPS)"
	@echo "  BIND_IP=$(BIND_IP)  NOTE=$(NOTE)"

# ---------------------------------------------------------------------------
# 1. Rust Core (trace-server, trace-client, and libtrace_core FFI dynamic lib)
# ---------------------------------------------------------------------------

build: build-rust

build-rust:
	cargo build --release --manifest-path "$(CARGO_MANIFEST)"
	@echo "[OK] Built binaries & FFI library in $(TARGET_DIR):"
	@ls -lh "$(TARGET_DIR)/trace-server"* "$(TARGET_DIR)/trace-client"* "$(TARGET_DIR)/"*trace_core* 2>/dev/null || true

build-server:
	cargo build --release --manifest-path "$(CARGO_MANIFEST)" --bin trace-server

build-client:
	cargo build --release --manifest-path "$(CARGO_MANIFEST)" --bin trace-client

test:
	cargo test --manifest-path "$(CARGO_MANIFEST)"
	python3 -m unittest discover -s "$(REPO_ROOT)/scripts/bench/tests" -p 'test_lines_v2*.py' -v

# ---------------------------------------------------------------------------
# 2. Run Authenticated Trace Server & CLI Client
# ---------------------------------------------------------------------------

run-server: build-server
	"$(TARGET_DIR)/trace-server" \
		--listen "$(LISTEN)" \
		--password "$(PASSWORD)" \
		--datasets-dir "$(DATASETS_DIR)"

run-client: build-client
	"$(TARGET_DIR)/trace-client" \
		--server "$(SERVER)" \
		--password "$(PASSWORD)" \
		--dataset "$(DATASET)" \
		--scenario "$(SCENARIO)" \
		--duration-ms "$(DURATION_MS)" \
		--max-rate-mbps "$(MAX_RATE_MBPS)" \
		--note "$(NOTE)" \
		$(BIND_FLAG)

# ---------------------------------------------------------------------------
# 3. Flutter App Targets (Android / Windows / macOS / Linux)
# ---------------------------------------------------------------------------

# Ensure platform runner directories (Android v2 embedding / Windows / macOS / Linux) exist
$(FLUTTER_DIR)/android/app/src/main/AndroidManifest.xml:
	cd "$(FLUTTER_DIR)" && flutter create --platforms=android,windows,macos,linux --org com.copadelta.trace --project-name trace_collector_app .

build-android-rust: $(FLUTTER_DIR)/android/app/src/main/AndroidManifest.xml
	rustup target add $(ANDROID_TARGET)
	mkdir -p "$(JNI_ARM64_DIR)"
	@if command -v cargo-ndk >/dev/null 2>&1; then \
		cd "$(RUST_DIR)" && cargo ndk -t arm64-v8a -o "$(FLUTTER_DIR)/android/app/src/main/jniLibs" build --release; \
	else \
		cd "$(RUST_DIR)" && cargo build --release --target $(ANDROID_TARGET); \
		cp "$(RUST_DIR)/target/$(ANDROID_TARGET)/release/libtrace_core.so" "$(JNI_ARM64_DIR)/libtrace_core.so"; \
	fi
	@echo "[OK] Android arm64 libtrace_core.so copied to $(JNI_ARM64_DIR)/libtrace_core.so"

build-android-apk: $(FLUTTER_DIR)/android/app/src/main/AndroidManifest.xml build-android-rust
	cd "$(FLUTTER_DIR)" && flutter build apk --release

build-windows: $(FLUTTER_DIR)/android/app/src/main/AndroidManifest.xml build-rust
	cd "$(FLUTTER_DIR)" && flutter build windows --release
	@if [ -f "$(TARGET_DIR)/trace_core.dll" ]; then \
		cp "$(TARGET_DIR)/trace_core.dll" "$(FLUTTER_DIR)/build/windows/x64/runner/Release/trace_core.dll" 2>/dev/null || true; \
	fi

build-macos: $(FLUTTER_DIR)/android/app/src/main/AndroidManifest.xml build-rust
	cd "$(FLUTTER_DIR)" && flutter build macos --release
	@for app_dir in "$(FLUTTER_DIR)/build/macos/Build/Products/Release/"*.app "$(FLUTTER_DIR)/build/macos/Build/Products/Debug/"*.app; do \
		if [ -d "$$app_dir/Contents/MacOS" ]; then \
			mkdir -p "$$app_dir/Contents/Frameworks"; \
			cp -f "$(TARGET_DIR)/libtrace_core.dylib" "$$app_dir/Contents/Frameworks/libtrace_core.dylib"; \
			cp -f "$(TARGET_DIR)/libtrace_core.dylib" "$$app_dir/Contents/MacOS/libtrace_core.dylib"; \
			install_name_tool -id "@rpath/libtrace_core.dylib" "$$app_dir/Contents/Frameworks/libtrace_core.dylib" 2>/dev/null || true; \
			install_name_tool -change "$(TARGET_DIR)/deps/libtrace_core.dylib" "@rpath/libtrace_core.dylib" "$$app_dir/Contents/MacOS/trace_collector_app" 2>/dev/null || true; \
			codesign --force --sign - "$$app_dir/Contents/Frameworks/libtrace_core.dylib" 2>/dev/null || true; \
			codesign --force --sign - "$$app_dir/Contents/MacOS/libtrace_core.dylib" 2>/dev/null || true; \
			codesign --force --deep --sign - "$$app_dir" 2>/dev/null || true; \
			echo "[OK] Bundled libtrace_core.dylib into $$app_dir"; \
		fi; \
	done

run-macos: build-rust
	cd "$(FLUTTER_DIR)" && flutter run -d macos

run-android: build-android-rust
	@DEVICE=$$(adb devices | awk 'NR>1 && $$2=="device" {print $$1; exit}'); \
	if [ -z "$$DEVICE" ]; then echo "No Android device found"; exit 1; fi; \
	cd "$(FLUTTER_DIR)" && flutter run -d "$$DEVICE"

build-linux: $(FLUTTER_DIR)/android/app/src/main/AndroidManifest.xml build-rust
	cd "$(FLUTTER_DIR)" && flutter build linux --release
	@if [ -d "$(FLUTTER_DIR)/build/linux/x64/release/bundle/lib" ]; then \
		cp -f "$(TARGET_DIR)/libtrace_core.so" "$(FLUTTER_DIR)/build/linux/x64/release/bundle/lib/libtrace_core.so" 2>/dev/null || true; \
	fi

clean:
	cargo clean --manifest-path "$(CARGO_MANIFEST)"
	@if [ -d "$(FLUTTER_DIR)/build" ]; then rm -rf "$(FLUTTER_DIR)/build"; fi

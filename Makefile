SHELL := /bin/bash

UNAME_S := $(shell uname -s)
UNAME_M := $(shell uname -m)

ifeq ($(UNAME_S),Darwin)
  HOST_OS := macos
else ifeq ($(UNAME_S),Linux)
  HOST_OS := linux
else
  HOST_OS := windows
endif

ifeq ($(filter arm64 aarch64,$(UNAME_M)),)
  HOST_ARCH := x86_64
else
  HOST_ARCH := aarch64
endif

ifeq ($(HOST_OS),macos)
  ifeq ($(HOST_ARCH),aarch64)
    CEF_ARCH := macosarm64
    PROJ_ARCH := arm64
  else
    CEF_ARCH := macosx64
    PROJ_ARCH := x86_64
  endif
else ifeq ($(HOST_OS),linux)
  ifeq ($(HOST_ARCH),aarch64)
    CEF_ARCH := linuxarm64
  else
    CEF_ARCH := linux64
  endif
  PROJ_ARCH := $(HOST_ARCH)
else ifeq ($(HOST_OS),windows)
  ifeq ($(HOST_ARCH),aarch64)
    CEF_ARCH := windowsarm64
  else
    CEF_ARCH := windows64
  endif
  PROJ_ARCH := $(HOST_ARCH)
endif

ifeq ($(HOST_OS),windows)
  LIB_EXT := .lib
else
  LIB_EXT := .a
endif

CEF_VERSION := 158.0.7
CEF_FULL_VERSION := 158.0.7+g8900448+chromium-158.0.8127.108
CEF_URL_VERSION := $(subst +,%2B,$(CEF_FULL_VERSION))
CEF_DOWNLOAD_URL := https://cef-builds.spotifycdn.com/cef_binary_$(CEF_URL_VERSION)_$(CEF_ARCH)_minimal.tar.bz2
# SHA-256 of each platform's minimal distribution (cef/flake.nix pins the macOS
# ones too). Update them with CEF_FULL_VERSION.
CEF_SHA256_macosarm64 := 45a375d112040bd5b1aa38df1dedb6152b5bc44fd5cf5ee5fca85a3050aa7647
CEF_SHA256_macosx64 := 6f1e4bd48023e639dbdca3fa16beaffcefe2903fdace7cb45a1e5a0a7295acd8
CEF_SHA256_linuxarm64 := db98ffce22dc76d5cadc4a5ca3df0b861a17515d597d05112c7966511352e405
CEF_SHA256_linux64 := c3000d1c405d083ecc8607908a1c211a1ea069c208a129de32d1fdf462381085
CEF_SHA256_windowsarm64 := ef8965a84d83c93cd8199dfab6e74f53e461695b4f5ec255dc02c99846988bbf
CEF_SHA256_windows64 := 023833365c59078555fc083642083dfdd047213bc91f2fbf54074089bfc3e9af
CEF_SHA256 := $(CEF_SHA256_$(CEF_ARCH))
CEF_DIR := $(CURDIR)/vendor/cef/$(CEF_FULL_VERSION)/$(CEF_ARCH)
CEF_TARBALL := $(CEF_DIR)/cef-minimal.tar.bz2
CEF_SRC := $(CEF_DIR)/src
CEF_BUILD := $(CEF_DIR)/build
CEF_ROOT := $(CEF_DIR)/install

ifeq ($(HOST_OS),macos)
  BREW_PREFIX := $(shell brew --prefix 2>/dev/null || echo /opt/homebrew)
  XCODE_DEV := $(shell xcode-select -p 2>/dev/null)
  LIBCLANG_DYLIB := $(firstword $(wildcard \
    $(if $(LIBCLANG_PATH),$(LIBCLANG_PATH)/libclang.dylib) \
    $(BREW_PREFIX)/opt/llvm/lib/libclang.dylib \
    $(XCODE_DEV)/Toolchains/XcodeDefault.xctoolchain/usr/lib/libclang.dylib \
    /Library/Developer/CommandLineTools/usr/lib/libclang.dylib))
  export LIBCLANG_PATH := $(patsubst %/libclang.dylib,%,$(LIBCLANG_DYLIB))
endif

BUILD_DIR := $(CURDIR)/build

.PHONY: all clean check-deps help
.PHONY: runtimes hello-runtime ddcore-runtime
.PHONY: winit webview cef webauthn-linux
.PHONY: cef-deps
.PHONY: fmt fmt-check lint
.PHONY: native-e2e native-e2e-run

help: ## Show this help
	@grep -E '^[a-zA-Z_-]+:.*?## .*$$' $(MAKEFILE_LIST) | sort | \
		awk 'BEGIN {FS = ":.*?## "}; {printf "  \033[36m%-20s\033[0m %s\n", $$1, $$2}'

all: runtimes winit webview cef ## Build all backends

check-deps: ## Check that required build tools are installed
	@echo "Checking build dependencies..."
	@command -v cargo >/dev/null || (echo "ERROR: cargo not found. Install Rust: https://rustup.rs" && exit 1)
	@command -v cmake >/dev/null || (echo "ERROR: cmake not found" && exit 1)
	@command -v ninja >/dev/null || (echo "ERROR: ninja not found" && exit 1)
ifeq ($(HOST_OS),macos)
	@test -f "$(LIBCLANG_PATH)/libclang.dylib" || (echo "ERROR: libclang.dylib not found (install Xcode Command Line Tools or run: brew install llvm)" && exit 1)
endif
	@echo "All base dependencies OK."

runtimes: hello-runtime ddcore-runtime ## Build all example runtimes

hello-runtime: check-deps ## Build hello_runtime
	cargo build --release -p hello_runtime

ddcore-runtime: check-deps ## Build ddcore_runtime
	cargo build --release -p ddcore_runtime

native-e2e: check-deps ## Build the native-chrome e2e runtime (+ Linux D-Bus driver)
	cargo build --release -p native_e2e_runtime
ifeq ($(HOST_OS),linux)
	cargo build --release -p native_e2e_driver
endif

RUNTIME_LIB := $(firstword $(wildcard target/release/libnative_e2e_runtime.dylib target/release/libnative_e2e_runtime.so target/release/native_e2e_runtime.dll))

native-e2e-run: native-e2e winit ## Run the e2e battery under the winit backend
	LAUFEY_RUNTIME_PATH="$(CURDIR)/$(RUNTIME_LIB)" ./target/release/laufey_winit

winit: check-deps ## Build the winit backend
	cd winit && cargo build --release

# Linux: liblaufey_webauthn.so (passkeys with security keys, through
# libwebauthn; webauthn-linux/), copied beside each backend's host, which
# dlopen()s it from there. It needs the libudev and libdbus-1 development
# files; without them it is skipped with a warning, and the backend reports
# no passkey capability (docs/passkeys.md).
WEBAUTHN_LIB := webauthn-linux/target/release/liblaufey_webauthn.so

webauthn-linux: ## Build liblaufey_webauthn.so (Linux; skipped without libudev / libdbus-1)
ifeq ($(HOST_OS),linux)
	@if pkg-config --exists libudev dbus-1; then \
		cargo build --release --locked --manifest-path webauthn-linux/Cargo.toml; \
	else \
		echo "warning: libudev / libdbus-1 development files missing: liblaufey_webauthn.so not built (no passkeys on Linux)" >&2; \
	fi
endif

# $(call install_webauthn,<dir>): the library beside a host, when built.
define install_webauthn
$(if $(filter linux,$(HOST_OS)),@if [ -f $(WEBAUTHN_LIB) ]; then cp $(WEBAUTHN_LIB) $(1)/; fi)
endef

# Linux: the GTK the webview backend is built against. LAUFEY_GTK=4 is GTK 4
# + WebKitGTK 6.0 (webkitgtk-6.0), LAUFEY_GTK=3 is GTK 3 + WebKitGTK 4.1
# (webkit2gtk-4.1: the same engine on the older toolkit, for distributions
# without WebKitGTK 6.0, such as Ubuntu 22.04). Unset, it is 4 wherever the
# GTK 4 development files are installed and 3 where only the GTK 3 ones are
# (CMake's own default is 4). docs/building.md.
ifeq ($(HOST_OS),linux)
  ifeq ($(LAUFEY_GTK),)
    LAUFEY_GTK := $(shell pkg-config --exists webkitgtk-6.0 gtk4 2>/dev/null && echo 4 || \
      (pkg-config --exists webkit2gtk-4.1 gtk+-3.0 2>/dev/null && echo 3 || echo 4))
  endif
endif

webview: check-deps webauthn-linux ## Build the webview backend (Linux: LAUFEY_GTK=4|3)
	cmake -G Ninja -B webview/build -S webview -DCMAKE_BUILD_TYPE=Release \
		$(if $(LAUFEY_GTK),-DLAUFEY_GTK=$(LAUFEY_GTK)) \
		$(if $(WEBVIEW2_ROOT),-DWEBVIEW2_ROOT=$(WEBVIEW2_ROOT))
	ninja -C webview/build
	$(call install_webauthn,webview/build)

$(CEF_TARBALL):
	@echo "Downloading CEF $(CEF_VERSION) for $(CEF_ARCH)..."
	@mkdir -p $(CEF_DIR)
	curl -fL --retry 5 --retry-all-errors --retry-delay 5 -o $(CEF_TARBALL).part "$(CEF_DOWNLOAD_URL)"
	@actual=$$( (command -v sha256sum >/dev/null && sha256sum $(CEF_TARBALL).part || shasum -a 256 $(CEF_TARBALL).part) | cut -d' ' -f1); \
	if [ "$$actual" != "$(CEF_SHA256)" ]; then \
		echo "CEF $(CEF_ARCH): SHA-256 $$actual, expected $(CEF_SHA256)" >&2; \
		rm -f $(CEF_TARBALL).part; exit 1; \
	fi
	mv $(CEF_TARBALL).part $(CEF_TARBALL)

$(CEF_SRC)/CMakeLists.txt: $(CEF_TARBALL)
	@echo "Extracting CEF..."
	@mkdir -p $(CEF_SRC)
	tar xf $(CEF_TARBALL) --strip-components=1 -C $(CEF_SRC)

$(CEF_ROOT)/libcef_dll_wrapper/libcef_dll_wrapper$(LIB_EXT): $(CEF_SRC)/CMakeLists.txt
	@echo "Building CEF dll_wrapper..."
	cmake -G Ninja -B $(CEF_BUILD) -S $(CEF_SRC) \
		-DCMAKE_BUILD_TYPE=Release \
		-DPROJECT_ARCH=$(PROJ_ARCH) \
		-DUSE_SANDBOX=OFF
	ninja -C $(CEF_BUILD) libcef_dll_wrapper
	@echo "Installing CEF..."
	@mkdir -p $(CEF_ROOT)/include $(CEF_ROOT)/cmake $(CEF_ROOT)/Release $(CEF_ROOT)/libcef_dll_wrapper
	cp -r $(CEF_SRC)/include/* $(CEF_ROOT)/include/
	cp -r $(CEF_SRC)/cmake/* $(CEF_ROOT)/cmake/
	cp -r $(CEF_SRC)/Release/* $(CEF_ROOT)/Release/
	@if [ -d "$(CEF_SRC)/Resources" ]; then \
		mkdir -p $(CEF_ROOT)/Resources && \
		cp -r $(CEF_SRC)/Resources/* $(CEF_ROOT)/Resources/; \
	fi
	cp $(CEF_BUILD)/libcef_dll_wrapper/libcef_dll_wrapper$(LIB_EXT) $(CEF_ROOT)/libcef_dll_wrapper/

cef-deps: $(CEF_ROOT)/libcef_dll_wrapper/libcef_dll_wrapper$(LIB_EXT) ## Download and build CEF dependencies

cef: check-deps cef-deps webauthn-linux ## Build the CEF backend
	cmake -G Ninja -B cef/build -S cef \
		-DCMAKE_BUILD_TYPE=Release \
		-DCEF_ROOT=$(CEF_ROOT) \
		-DPROJECT_ARCH=$(PROJ_ARCH)
	ninja -C cef/build
	$(call install_webauthn,cef/build/Release)

CPP_SOURCES := $(shell find capi cef/src webview/src -name '*.cc' -o -name '*.cpp' -o -name '*.c' -o -name '*.h' -o -name '*.mm' 2>/dev/null)

fmt: ## Format all source files
	cargo fmt
	deno fmt
	@if command -v clang-format >/dev/null 2>&1 && [ -n "$(CPP_SOURCES)" ]; then \
		clang-format -i $(CPP_SOURCES); \
	fi

fmt-check: ## Check formatting without modifying files
	cargo fmt --check
	deno fmt --check
	@if command -v clang-format >/dev/null 2>&1 && [ -n "$(CPP_SOURCES)" ]; then \
		clang-format --dry-run --Werror $(CPP_SOURCES); \
	fi

lint: ## Run all linters
	cargo clippy --workspace -- -D warnings
	deno lint

clean: ## Remove all build artifacts
	cargo clean
	rm -rf webview/build cef/build webauthn-linux/target

clean-cef-vendor: ## Remove downloaded CEF files
	rm -rf vendor/cef

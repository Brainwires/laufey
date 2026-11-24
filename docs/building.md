# Building

A `Makefile` drives the build. `make help` lists every target.

## Prerequisites

- Rust 1.99.1 (pinned in `rust-toolchain.toml`; rustup installs it on first use)
- `cmake` and `ninja`
- `libclang`, which the `laufey` crate's build script (bindgen) loads to read
  `capi/include/laufey.h`. Set `LIBCLANG_PATH` to the folder holding it when
  bindgen doesn't find it on its own:
  - macOS: `brew install llvm`
  - Linux: `libclang-dev` (Debian / Ubuntu)
  - Windows: LLVM's installer, or only `libclang.dll` (for example from the
    `libclang` wheel on PyPI, its `clang/native` folder)
- Linux: GTK + X dev packages
  (`libgtk-4-dev libxkbcommon-dev libxrandr-dev
  libxrender-dev libxtst-dev`),
  and per backend:
  - WebView: `libwebkitgtk-6.0-dev libgtk-4-dev libx11-dev` (GTK 4, the
    default), or `libwebkit2gtk-4.1-dev libgtk-3-dev` for a GTK 3 build
    (`make webview LAUFEY_GTK=3`; see
    [backends.md](backends.md#gtk-4-and-gtk-3-builds-linux))
  - CEF: `libgtk-3-dev` (Chromium's toolkit)
  - Winit: `libgtk-4-dev`
- Windows: Visual Studio (MSVC) Build Tools; build from a `vcvars64` shell

`make check-deps` verifies the base tools.

## Backends

```sh
make cef        # CEF backend (downloads + builds the CEF dll wrapper first)
make webview    # system WebView backend (WebKitGTK / WebView2);
                # Linux: LAUFEY_GTK=4 (GTK 4 + WebKitGTK 6.0) or 3
make winit      # windowing-only backend, no web engine
make all        # everything
```

`make cef` runs `make cef-deps`, which downloads the pinned CEF build into
`vendor/cef/<cef-version>/<cef-platform>/` and builds `libcef_dll_wrapper`. The
exact CEF build is pinned at the top of the `Makefile` (`CEF_FULL_VERSION`).
Changing the pin selects a new cache directory; `make clean-cef-vendor` removes
every downloaded CEF build. The pin follows Chrome stable on a fixed cadence,
and CI fails when it falls 3 majors behind: see
[backends.md, "CEF bump cadence"](backends.md#cef-bump-cadence).

Host OS/arch and the matching CEF archive are detected automatically.

## Runtimes

```sh
make runtimes   # builds the hello + ddcore example runtimes
```

A runtime is a shared library linked against the `capi` crate; a backend loads
it at startup (see [architecture.md](architecture.md)).

## Formatting, linting, tests

```sh
make fmt        # cargo fmt + deno fmt + clang-format
make fmt-check
make lint       # cargo clippy + deno lint
cargo test -p laufey --lib
```

## Output

Backends build under each backend dir's `build/` (`cef/build`, `webview/build`).
`make clean` removes build artifacts; `make clean-cef-vendor` drops the
downloaded CEF.

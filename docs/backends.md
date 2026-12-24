# Backends

A backend is the native executable that hosts a browser (or windowing) engine
and implements the [C ABI](c-abi.md). laufey ships three; a fourth is on a
branch. All implement the same `laufey_backend_api_t`, so a runtime is portable
across them — the differences are in engine, process model, size, and a few
features that a given engine can't express on a given OS (see
[the feature pages](window-management.md)).

| Backend                                                           | Engine        | Process model | Bundled | JS bridge |
| ----------------------------------------------------------------- | ------------- | ------------- | ------- | --------- |
| [CEF](https://github.com/littledivy/laufey/tree/main/cef)         | Chromium 158  | multi-process | yes     | yes       |
| [WebView](https://github.com/littledivy/laufey/tree/main/webview) | system native | single        | no      | yes       |
| [Winit](https://github.com/littledivy/laufey/tree/main/winit)     | none          | single        | n/a     | no        |

Platform support is x86_64 + aarch64 on macOS and Linux, x86_64 on Windows.
There is also an **iOS** backend (UIKit + WKWebView, statically linked) — see
[iOS](ios.md). Android is not supported.

## CEF

Embeds Chromium 158 (CEF 158.0.7, Chromium 158.0.8127.108) through the Chromium
Embedded Framework and runs Chromium's real multi-process architecture — a
browser process plus renderer, GPU, and utility subprocesses, with the same
rendering and DevTools you get in Chrome. The engine is bundled into the app, so
binaries are large but rendering is identical everywhere and independent of the
host OS.

Sources live in [`cef/`](https://github.com/littledivy/laufey/tree/main/cef);
shared native features come from `backend-common`. On Windows the backend links
the static CRT (`/MT`), so everything it links — including `backend-common` — is
built `/MT`.

Linux caveat: the application menu doesn't work under CEF (a `GtkMenuBar` must
be packed into a GtkWindow above the browser, and reparenting CEF into a
client-owned GtkWindow via `CefWindowInfo::SetAsChild` breaks on XWayland).
Context menus do work, because `GtkMenu` popups need no GtkWindow container.

Custom schemes: Chromium registers them at process start, before the runtime is
loaded, so besides calling `register_scheme_handler` the embedder declares them
when launching the host — `--laufey-custom-schemes=myapp` or
`LAUFEY_CUSTOM_SCHEMES=myapp` (`cef/src/custom_schemes.h`). See
[Custom URL schemes](custom-schemes.md).

Windows created hidden: a window created with `hidden: true`
(`LAUFEY_WINDOW_FLAG_HIDDEN`) stays off screen until the app calls `show()` (or
`focus()`), on every OS, as on the WebView backends. Its browser and page load
while it is hidden, and the page load is reported (`on_page_load`), so an app
can reveal the window once its page has loaded and its empty first frame is
never seen. The first `show()` of such a window is the reveal a visible creation
does: on macOS it also brings the window in front of the active app's
([The first window at launch](window-management.md#the-first-window-at-launch)),
unless it is a non-activating panel. CEF used to show every window at creation
on macOS and Windows whatever its flags (Linux honoured the flag first). Winit
windows still show at creation.

### No network requests of its own

The CEF host sends no request the app didn't ask for: every request in a laufey
app comes from its pages or its runtime. laufey's browsers are Chrome-style, so
Chrome's profile services run in them, and `--disable-background-networking`
leaves several that contact Google. Found from Chromium net logs of a launch and
an idle period (each request's traffic annotation names the feature), and what
the host does about each in the browser process (`cef/src/app.cc`,
`backend-common/include/laufey_cef_network_quiet.h`):

| Request                                                                  | Cause (traffic annotation)                                                                                           | Default                                                     |
| ------------------------------------------------------------------------ | -------------------------------------------------------------------------------------------------------------------- | ----------------------------------------------------------- |
| `clients2.google.com/time/1/current`                                     | network time tracker (`network_time_component`)                                                                      | `--disable-features=NetworkTimeServiceQuerying`             |
| `www.google.com/async/folae`                                             | AI Mode eligibility (`aim_eligibility_fetch`)                                                                        | `--disable-features=AimEnabled`                             |
| preconnects to `www.google.com`                                          | default search engine preconnector                                                                                   | `--disable-features=PreconnectToSearch`                     |
| `accounts.google.com/ListAccounts`                                       | the Google accounts in the cookie jar (`gaia_auth_list_accounts`), asked by signin metrics                           | `--gaia-url=https://localhost:9` (see below)                |
| `update.googleapis.com`, `edgedl.me.gvt1.com` (60 s after launch)        | component updater (`update_client`)                                                                                  | `--disable-component-update`                                |
| `update.googleapis.com`, `edgedl.me.gvt1.com` (at launch, Chromium 156+) | on-device model manifest broker's manifest component (`update_client`), registered past `--disable-component-update` | `--optimization-guide-manifest-override` with an empty path |
| `redirector.gvt1.com/edgedl/chrome/dict/*.bdic` (Linux)                  | Hunspell dictionary download (`spellcheck_hunspell_dictionary`)                                                      | only dictionaries already on disk are kept (see below)      |
| `dns.google`, `chrome.cloudflare-dns.com` and other DoH servers          | secure DNS's automatic mode upgrading a known provider's resolver to DNS over HTTPS (`DOH_URL_REQUEST` probes)       | secure DNS mode off (see below)                             |

- **Google accounts.** No switch or feature turns the ListAccounts check off:
  Chrome's signin metrics services ask for the accounts in the cookie jar when
  the profile starts. The host points Chrome's Google-accounts origin at port 9
  on localhost, which is on Chromium's restricted-port list, so each check ends
  with `ERR_UNSAFE_PORT` before any DNS lookup or socket. Pages are not
  affected: `accounts.google.com` loads as any other site (Chrome only stops
  treating it as its own sign-in origin, which laufey never used).
- **Secure DNS.** Chrome's secure DNS mode defaults to automatic: when the
  machine's resolver belongs to a provider that also runs a DNS-over-HTTPS
  server (Google's 8.8.8.8, Cloudflare's 1.1.1.1, and so on), Chrome probes that
  server and sends its lookups there instead. No switch or feature turns this
  off, so the host sets Chrome's `dns_over_https.mode` preference (Local State)
  to `off` as soon as the browser context exists, before any browser and before
  the probes start; the system resolver answers every lookup. The
  `--network-quiet` check fails on a DoH request, and on a secure DNS mode other
  than off in the resolver's last configuration, whatever the machine's
  resolver.
- **Spellcheck.** macOS and Windows check spelling with the OS's own
  spellchecker and download nothing. On Linux Chromium uses Hunspell and
  downloads each language's dictionary from Google the first time it is used, so
  at startup the host keeps only the languages whose dictionary is already in
  the profile's `Dictionaries` folder (`<data dir>/CEF/Dictionaries`, a file
  such as `en-US-10-2.bdic`), and spelling is not checked otherwise. Before
  that, it copies the dictionaries of the languages in use into that folder from
  the bundled ones: the folder named by `LAUFEY_SPELLCHECK_DICTIONARIES` (for a
  launcher or a developer) first, then `dictionaries/` beside the host
  executable, where a distribution ships the common languages and an app adds or
  replaces its own `.bdic` files when it packages. Only missing dictionaries are
  copied, and only for the languages in use. The files must carry the version
  Chromium asks for (Chromium's `hunspell_dictionaries` at the commit its DEPS
  pins).

An app's own command line wins: a feature named in `--enable-features` is not
disabled, a `--gaia-url` of its own is kept, and `--component-updater=...`
(configuring the updater) keeps the component updater running, and with it
Chromium's on-device model manifest (as does an
`--optimization-guide-manifest-override` of the app's own). On Windows the net
log also shows DNS lookups of `wpad`: the system's proxy auto-discovery
("Automatically detect settings"), which follows the OS's proxy settings.

The `--network-quiet` e2e mode checks it on every CEF leg in CI
(`scripts/native-e2e-run.sh cef --network-quiet`, see
[End-to-end testing](e2e-testing.md)): the host runs with Chromium's net log
over a launch, the app page and an idle period (75 s in CI, past the component
updater's first check), and the run fails on any host in the log other than
loopback.

### No code-signing clone (macOS)

At every start Chrome clones its app bundle into
`<user temp>/../X/<bundle id>.code_sign_clone/` (APFS `clonefile`, with the main
executable hard-linked to the original), and a `code-sign-clone-cleanup` helper
deletes the clone up to a second after the browser has quit. APFS names a
hard-linked file by whichever link was looked up last, so a launch that starts
while the previous launch's clone is being deleted can get the clone's path for
its own executable: dyld then looks for `liblaufey_keychain_interpose.dylib`
(`@rpath`, `@executable_path`) in the half-deleted clone and the launch dies
before `main()` with `Library not loaded` (exit 134). The host adds
`MacAppCodeSignClone` to `--disable-features` in the browser process
(`CefHostDisabledFeatures` in
`backend-common/include/laufey_cef_network_quiet.h`); an app that names it in
`--enable-features` keeps the clone. The clone only protects a browser that
keeps running after an updater has replaced its bundle in place, and laufey has
no updater of its own ([Distribution](distribution.md#updates)). The macOS
localStorage stress (`scripts/storage-stress-e2e-run.sh cef`) fails if any
launch made a clone.

### The Chromium sandbox

The CEF backend runs Chromium's renderer, GPU and utility processes in
Chromium's sandbox on macOS, Linux and Windows. The WebView backends are not
affected: WKWebView, WebView2 and WebKitGTK sandbox their web content processes
themselves.

`--no-sandbox` on the host's command line still turns it off for a debugging
session; a deep-link launch drops that switch with every other Chromium switch
(see [Deep links](deep-links.md)).

- **macOS.** Every helper app (`laufey Helper*.app`, `cef/src/helper.cc`) enters
  the sandbox before it loads the framework: `CefScopedSandboxContext` loads the
  distribution's `libcef_sandbox.dylib` from the framework's `Libraries`
  directory and applies the Seatbelt profile the browser process passes for the
  helper's role (`main_mac.mm` sets `no_sandbox = false`). Nothing changes in
  packaging or signing: the helpers keep their entitlements
  (`cef/macos/entitlements-helper.plist`, JIT for V8), and the framework ships
  `libcef_sandbox.dylib` signed with it.
- **Linux.** Chromium runs a renderer under seccomp-bpf plus a layer-1 sandbox
  (its own PID, network and user namespaces), which comes from one of two
  places:
  - unprivileged user namespaces, where the kernel allows them. Ubuntu 23.10 and
    later restrict them with AppArmor
    (`kernel.apparmor_restrict_unprivileged_userns=1`) unless an AppArmor
    profile grants `userns` to the executable;
  - the setuid helper `chrome-sandbox` next to the executable, owned by root
    with mode 4755. Chromium uses it only when it can't create user namespaces.
    A system package can install it that way: Deno Desktop's `.deb` and `.rpm`
    do.

  With neither, Chromium refuses to start sandboxed ("No usable sandbox!"), and
  as root it refuses to start at all. So the host (`main_linux.cc`,
  `laufey_cef_sandbox.h`) probes the machine the way Chromium will, before
  `CefInitialize`: a child started in a new user namespace (a raw
  `clone(CLONE_NEWUSER)`, as Chromium does) that maps its ids and creates a
  nested one, and the helper's owner and mode. A helper can't gain root, and
  counts as unusable, when the process runs with `no_new_privs` (a container, a
  systemd unit with `NoNewPrivileges=`) or the executable sits on a `nosuid`
  mount. The host turns the sandbox off only when Chromium would have no usable
  sandbox, or as the root user; when the probe itself can't run (the child can't
  be started, say at `RLIMIT_NPROC`), it leaves the sandbox on and Chromium
  chooses. Every launch logs one line, the mode (`namespace`, `setuid`,
  `chromium` or `off`) and why:

  ```
  laufey: sandbox: off (unprivileged user namespaces are restricted by AppArmor (kernel.apparmor_restrict_unprivileged_userns=1), and there is no chrome-sandbox helper next to the executable; install the app from its .deb or .rpm package to run web content sandboxed)
  ```

  That is the case for a tarball or an AppImage (mounted `nosuid`) on Ubuntu
  23.10 and later. The mode and the reason are also platform facts, `sandbox`
  and `sandboxReason` ([Platform features](platform-features.md)). By default
  the app then runs with web content unsandboxed; an app that would rather not
  start sets `"requireSandbox": true` in its launch file (or the launcher sets
  `LAUFEY_REQUIRE_SANDBOX=1`): where the mode would be `off`, the host prints
  `laufey: this app requires the Chromium sandbox (requireSandbox), which is not
  available here: <reason>`
  and exits with status 78 before CEF or the runtime loads
  ([Launch configuration](launch-config.md)). The decision rests on the machine
  and the installed files only, never on the command line
  (`CHROME_DEVEL_SANDBOX`, Chromium's override of the helper's path, can only
  make Chromium abort on a bad helper, never turn the sandbox off). The GPU
  process's seccomp sandbox is Chromium's own decision: Chromium skips it when
  the GL driver started threads before the sandbox, as Mesa's llvmpipe (software
  GL, e.g. under Xvfb) does.
- **Windows.** CEF's Windows sandbox (149 and later) comes with the bootstrap
  model (`USE_SANDBOX=ON`, CEF's default, defines `CEF_USE_BOOTSTRAP`): the
  sandbox information is created by the distribution's `bootstrap.exe`
  (`cef_sandbox_info_create` is linked into it, not into `libcef.dll`), so the
  bootstrap is the app's executable and laufey's CEF host is a DLL it loads. The
  build ships the two side by side in `cef/build/Release`:
  - `laufey.exe`, CEF's `bootstrap.exe` copied under laufey's name. It loads the
    client DLL named after itself (`<app>.exe` loads `<app>.dll`) and calls its
    `RunWinMain` in every process, with the sandbox information;
  - `laufey.dll`, the host (`main_windows.cc`): `RunWinMain` checks that the
    bootstrap comes from the CEF release the host was built against, then passes
    the sandbox information to `CefExecuteProcess` and `CefInitialize`
    (`no_sandbox = false`). It also runs the headless worker mode.

  So a packaged Windows CEF app is laid out as:

  ```
  <App>/
    <App>.exe          CEF's bootstrap, with the app's icon and version resources
    <App>.dll          laufey's CEF host (laufey.dll, renamed)
    <App>.runtime.dll  the runtime
    libcef.dll, ...
  ```

  The runtime is `<app>.runtime.dll` because `<app>.dll` is the host: the
  Windows CEF host's co-located runtime lookup (`LaufeyFindColocatedRuntime`)
  looks for `<executable name>.runtime.dll`. The WebView backend is not
  affected: its host is the executable itself and keeps loading `<app>.dll`. A
  packager renames `laufey.exe` and `laufey.dll` together and replaces the
  bootstrap's icon and version resources (CEF's own: "CEF bootstrap" in Task
  Manager) with the app's. A signed bootstrap loads only a client DLL signed
  with the same certificate, and it verifies its own signature first
  (WinVerifyTrust): one that doesn't chain to a trusted root, such as a
  self-signed test certificate nobody trusted, stops the app at launch with a
  fatal "certificate checks" error. So the two are signed together, with a
  trusted certificate (a packager that signs every PE file in the app does).

  The bootstrap moves the browser process to the executable's directory before
  the host runs (`SetCwdForBrowserProcess` in CEF's `bootstrap_win.cc`; CEF does
  it so Chromium's child processes don't hold an arbitrary directory open), and
  the directory the app was started in is gone. A launcher that knows it passes
  it in `LAUFEY_CWD`: the host changes back to it and removes the variable (Deno
  Desktop's runtime does this for the workers it forks of its own executable and
  for its updater's detached launches, and `deno desktop`'s dev run for the app,
  so a dev server's workers keep the project directory). Because the host
  changes back before Chromium starts, the renderer, GPU and crashpad processes
  it starts inherit that directory as their working directory and hold it open
  while they run (it can't be removed or renamed until the app exits); that is
  harmless. Any other launch, from a shell or a shortcut, starts in the
  executable's (install) directory. Every laufey host, on every backend and OS,
  removes `LAUFEY_CWD` from its environment at startup, so the variable never
  reaches the programs an app starts. Since that directory can be anywhere, the
  host first takes the working directory out of the DLL search order
  (`SetDllDirectoryW(L"")`, before any library is loaded by name). It does not
  call `SetDefaultDllDirectories`, which would also drop `PATH` and so break a
  Node-API addon whose dependency is found on `PATH`, or a `Deno.dlopen()` of a
  bare name on `PATH`.

  The layout is new: a Windows CEF app packaged before it, as one unsandboxed
  `<App>.exe` with the runtime as `<App>.dll` (Deno Desktop runtime
  2.9.7-denext.9 and earlier), can't update itself into it with Deno Desktop's
  full-app updater. Reinstall the app.

  The renderers run at Untrusted integrity and the GPU process at Low.
  `-DUSE_SANDBOX=OFF` builds the unsandboxed single `laufey.exe` instead
  (`WinMain`, `no_sandbox = true`); it loads `<executable name>.runtime.dll`
  too.

  An app started elevated (an administrator's full token with UAC on: "Run as
  administrator", an elevated shell, a scheduled task with the highest
  privileges) stays elevated, as on every other backend: the browser process's
  command line always carries `--do-not-de-elevate` (`CefWindowsBrowserSwitches`
  in `laufey_launch_args.h`), appended after a deep-link launch's switches are
  dropped. Without it Chromium relaunches an elevated browser process through
  the desktop shell's token and ends the elevated one (feature `AutoDeElevate`),
  so the launch exited 1 at once, its relaunch had the shell's default
  environment instead of the launcher's, and a deep link given on the command
  line never reached the app. A machine with UAC off (a GitHub runner) never
  takes that path. Chromium 149 and 150 check the switch in
  `PreEarlyInitialization`, after the host's command line hook. From Chromium
  156 Chromium checks it in `ChromeMainDelegate::BasicStartupComplete`, which
  CEF runs before the hook, so the host puts it on the command line before CEF
  parses it: a browser process that starts with an elevated token
  (`TokenElevationTypeFull`) and none of the switches that skip de-elevation
  (`--do-not-de-elevate`, `--enable-automation`, `--isolated`, `--test-type`)
  starts itself again first, with `--do-not-de-elevate` after the program name
  and the rest of its command line unchanged, in the same environment and
  working directory with the same standard handles, and still elevated
  (`NeedsDeElevationRelaunch` in `laufey_launch_args.h`,
  `LaufeyRelaunchKeepingElevation` in `cef/src/main_windows.cc`). The first
  process waits for it and exits with its exit code. The relaunch drops the
  switch it was given from the arguments the app sees, the runtime's and a
  forwarded second launch's alike. Only an elevated launch pays for the extra
  process; `scripts/check-cef-de-elevation.sh` fails if a Chromium 156+ pin
  loses the relaunch.

The native e2e battery checks the result from outside the backend
(`examples/native_e2e/src/sandbox_checks.rs`,
`scripts/native-e2e-run.sh
cef --sandbox`): on Linux every renderer has a
seccomp-bpf filter (`/proc/<pid>/status` `Seccomp: 2`), `NoNewPrivs: 1` and a
PID namespace of its own (a nested `NSpid`); on macOS `sandbox_check()` reports
the renderer and GPU helpers sandboxed; on Windows the renderer and GPU
processes (by their `--type=`) run below Medium integrity or in an AppContainer,
while the browser process doesn't. `LAUFEY_E2E_EXPECT_SANDBOX=0` asserts the
opposite, for a Linux run without a usable sandbox or a Windows build with
`-DUSE_SANDBOX=OFF`. On Linux `LAUFEY_E2E_EXPECT_SANDBOX_MODE` names the layer
(`namespace`: the renderer has a user namespace of its own; `setuid`: it
doesn't), checked against the host's `laufey: sandbox:` line too.

### Updating CEF (fork note)

The CEF version is pinned twice, in the `Makefile` (`CEF_FULL_VERSION`, with a
SHA-256 for each platform's minimal distribution, checked after the download)
and in `cef/flake.nix` (the macOS hashes). This fork moved from CEF 150.0.21
(Chromium 150.0.7871.255) to CEF 156.0.14 (Chromium 156.0.8078.48, CEF branch
8078, API version 15600), the newest CEF stable build published for all six
platforms, matching Chrome stable's milestone at the time (CEF published no 153
to 155 builds for every platform), then to CEF 156.0.15 (Chromium 156.0.8078.80,
the same branch and API version) for Chrome's security fixes from 156.0.8078.73
on; that step's CEF commit only moves the Chromium version and patch offsets. It
then moved to CEF 156.0.28 (Chromium 156.0.8078.88, the same branch and API
version) for the Extended Stable security fixes in 156.0.8078.88. CEF 156.0.15
to 156.0.28 changes no public header (`include/` is unchanged); for the host:

- CEF now runs `OnBeforeCommandLineProcessing` before Chromium's
  `BasicStartupComplete` (CEF issue 4326), so the hook's `--do-not-de-elevate`
  is seen by the de-elevation check again. The host's relaunch (above) still
  runs for an elevated launch: now redundant, it is kept as a guard, and the
  tripwire still expects it.
- The first `CefDoMessageLoopWork()` takes an application keep-alive that
  `CefShutdown()` releases (CEF commit a10dae340, issue 4353): closing the last
  window no longer starts Chromium's own shutdown while the host drives the
  loop. Taken after `CefRunMessageLoop()` has returned, when
  `CefQuitMessageLoop()` has let Chromium's shutdown begin, it fails
  `CHECK(!is_shutting_down_)` in `KeepAliveRegistry::Register` (`SIGTRAP`,
  status 133, on Linux; an abort, status 3, on Windows). The Windows and Linux
  hosts pumped CEF there (the renderer wait, the window drain), so every quit
  that reached the end of the loop crashed before `CefShutdown`. They now run
  both inside the loop and quit it afterwards (`LaufeyQuitMainLoop`, the
  pre-quit drain above), and pump nothing after it. macOS can still pump after
  its loop: its external pump took the keep-alive at launch, and the end of
  `[NSApp run]` doesn't release it. That same keep-alive keeps Chromium's
  shutdown from starting before `CefShutdown`, so the spare renderer (which
  never hosts a page) no longer ends during the host's renderer wait; every host
  now waits only for the renderers that reported hosting a page.
- The external message pump runs idle work while a delayed task is pending (CEF
  issue 4332), and macOS no longer creates Chrome's `AppController` after an
  enterprise enrollment (CEF issue 4339). On the first 156.0.28 CI run a macOS
  auth session started right after `auth_session_cancel()` was left unpresented
  (1 of 10). The CEF host started a session from a CEF UI task, which the pump's
  timer can run ahead of the main dispatch queue, where the cancel's dismissal
  waits, so the start could overtake it whatever the pump's timing. It now
  queues the start on that queue, behind the dismissal, as the WebView backend
  always has ([auth-session.md](auth-session.md)).

It then moved to CEF 156.0.30 (Chromium 156.0.8078.96, the same branch and API
version) for the Extended Stable security fixes in 156.0.8078.96, among them the
fix for a bug Google reported as exploited in the wild. CEF 156.0.28 to 156.0.30
is two CEF commits; `include/` differs only in `cef_version.h` and the dates in
`cef_api_versions.h`.

It then moved to CEF 156.0.31 (Chromium 156.0.8078.100, the same branch and API
version), the newest CEF stable build for all six platforms, for Chrome's
security fixes in 156.0.8078.100. CEF 156.0.30 to 156.0.31 is one CEF commit,
the Chromium version update alone (`CHROMIUM_BUILD_COMPATIBILITY.txt` and the
tarball patch); Chromium's `chrome_main_delegate.cc` (de-elevation),
`spellcheck_common.cc` and `hunspell_dictionaries` pin are the same at both
tags. Chrome stable is 159 while CEF has published no stable build past 156 (158
is beta only), so `cef/staleness-waiver` covers this pin until CEF ships one for
every platform.

The hashes were checked against the `.sha1` and `.sha256` files CEF publishes
beside each archive. What CEF 151 to 156 changed for the host:

- Chromium 156 checks `--do-not-de-elevate` before the host's command line hook;
  an elevated launch now starts itself again with the switch (see the
  elevated-launch paragraph above).
- `IDC_CONTENT_CONTEXT_INSPECTELEMENT_WITH_GEMINI` left `cef_command_ids.h`; the
  DevTools command filter (`LaufeyIsDevToolsCommand`) names it only where it
  exists.
- `RunWinMain` takes `LPWSTR` (was `LPTSTR`), and `cef_version_info_t` gained
  the bootstrap installer's fields after `sandbox_compat_hash` (laufey compares
  only the fields before them). The bootstrap's installer, which can download
  CEF from a CDN, runs only with a `CEF_INSTALLER_CONFIG` resource, which
  laufey's host DLL doesn't have, so it is skipped.
- `CefRegisterExtension` is gone (API 15400) and `CefDownloadHandler`'s
  callbacks cancel a download whose `OnBeforeDownload` callback is dropped;
  neither changes the host, which never registered a V8 extension and already
  cancels refused downloads itself.
- Chromium 156's on-device model manifest broker is always built and installs
  its manifest component at launch past `--disable-component-update`; the host's
  network-quiet defaults add an empty `--optimization-guide-manifest-override`
  (see the table above), which the `--network-quiet` e2e leg caught.
- On macOS a `set_window_size()` while a window is still being created could
  read the frame around the page as none, so the page lost the title bar's 28
  px; the host takes the frame from AppKit when Views reports none
  (`MacFrameAroundContent`).
- Chromium 156's English Hunspell dictionaries are `-10-2` (were `-10-1`):
  `hunspell_dictionaries` moved from `cccf64a8` to `cee14e31`, so a
  distribution's bundled `.bdic` files must be refreshed with it.
- New in API 15600 and not used yet: `CefSettings.keychain_service_name` /
  `keychain_account_name` (the host keeps its own keychain item through
  `cef_keychain_interpose_mac.mm`) and `CefPreferenceRegistrar`'s default
  preference accessors.

CEF's own default `--disable-features` list and the features the network-quiet
defaults turn off (`NetworkTimeServiceQuerying`, `AimEnabled`,
`PreconnectToSearch`, all still on by default) are unchanged from 150 to 156
(CEF 158 adds `AperitifHelpers` on macOS, below); CEF 156 and 158 also add
`--disable-signin-promo-on-avatar-pill-for-testing` before the hook, which a
deep-link launch's strip doesn't touch.

It then moved to CEF 158.0.6 (Chromium 158.0.8127.89, CEF branch 8127, API
version 15800), the newest CEF stable build published for all six platforms (CEF
published no 157 build; 158.0.3, its first 158 stable build, came out on
2026-11-20 and 158.0.6 on 2026-11-25). Chrome stable is 159, so the pin is one
major behind and `cef/staleness-waiver` is gone. The six SHA-256s match the
`.sha256` files CEF publishes beside each archive and the `.sha1` values in its
index. It now pins CEF 158.0.7 (Chromium 158.0.8127.108), the next stable patch
build of the same branch for all six platforms; each archive's SHA-256 was taken
from the download itself, which also matched the SHA-1 in CEF's index. What CEF
157 and 158 changed for the host:

- CEF disables Chromium's `AperitifHelpers` feature on macOS before the host's
  command line hook: Chromium 158 turns it on by default, and it launches
  Aperitif helper executables a CEF app bundle doesn't have. A deep-link
  launch's strip drops it with the rest of `--disable-features`, so
  `CefOwnDisabledFeatures()` now re-adds it (on every platform; Chromium ignores
  a feature name it doesn't know).
- Chromium 158 turns on `KeychainKeyProviderUserDataDirProtection` (macOS,
  `chrome/common/chrome_features.cc`). With it, a browser whose user data
  directory isn't Chrome's default one, which is every laufey profile, marks the
  `v10` cookie key unavailable (`UnavailableKeyProvider("v10")` in
  `chrome/browser/browser_process_impl.cc`). It encrypts new cookies under a
  `v11` key derived from the same keychain password with the PBKDF2 salt
  `pepper` instead of `saltysalt`. Two things broke. Cookies an earlier laufey
  wrote no longer opened. And the move from the mock keychain to the app's own
  `"<app id> Safe Storage"` item re-keys only `v10` rows, so it moved none and
  the profile's cookies were lost at the switch (`native-e2e-keychain.sh`: "0
  moved from the mock keychain", then no cookie; `storage-e2e-run.sh`: the
  stored cookie had a `v11` prefix). `CefHostDisabledFeatures()` now disables
  the feature, so the key stays `v10`, as in Chromium 156. An app that enables
  the feature keeps it. The protection keeps a non-default Chrome profile from
  reading the default profile's cookies. A laufey profile is never Chrome's
  default one, and the app's own keychain item already keeps other programs away
  from its key.
- Chromium 158 turns on `MacActivateWidgetOnFocusRequest` (macOS,
  `ui/views/views_features.cc`). Up to Chromium 156 `FocusManager` never
  activated an inactive widget on macOS when one of its views took the focus;
  with the feature it does (`FocusManager::SetFocusedViewWithReason`). A child
  web view is a CEF overlay: a child widget in a child `NSWindow` of the laufey
  window, sharing the window's `FocusManager`. When laufey made the overlay key
  (on a mouse-down, and on `focus()`), the overlay's activation restored the
  stored focus, found the laufey window's widget inactive and activated it, so
  the laufey window took the key window straight back. AppKit then took the
  mouse-down as the click that makes the overlay key
  (`RenderWidgetHostViewCocoa` doesn't accept first mouse), so the view's page
  got no `mousedown` / `mouseup` while moves and wheels still reached it, and
  keys typed into a focused view went to the window's own page. The packaged app
  e2e on both Mac architectures failed four web view input checks.
  `CefHostDisabledFeatures()` now disables the feature, which restores Chromium
  156's behavior; the native e2e's `input_reaches_view` (`webview_checks.rs`)
  clicks into a view and types into it on macOS CEF. Windows and Linux always
  activated the widget this way, and their overlays are Aura children of the
  window rather than windows of their own, so they are unaffected.
- API 15800 is additive for the host: a new `CefInputHandler`
  (`CefClient::GetInputHandler`), `CefBrowserHost::SendKeyboardEvent` /
  `SendMouseEvent` / `SendGestureEvent` / `SendWheelEvent` taking the new
  `CefKeyboardInputEvent` / `CefMouseInputEvent` / `CefGestureInputEvent` /
  `CefWheelInputEvent` structs, `OnKeyboardEvent` on `CefWindowDelegate` and
  `CefTextfieldDelegate`, `TS_EVICTED_FOR_MEMORY` and
  `CEF_COMPONENT_UPDATE_ERROR_UPDATE_DISABLED`. All have defaults, so no
  override changes. The input enums (`cef_event_flags_t`,
  `cef_key_event_type_t`, `cef_mouse_button_type_t`, `cef_pointer_type_t`) moved
  to `include/internal/cef_types_input.h`, which `cef_types.h` includes.
- `cef_command_ids.h` dropped `IDC_UNFOCUS_TAB_GROUP`,
  `IDC_SHOW_READING_MODE_SIDE_PANEL` and `IDC_SKILLS_MENU`, none of which the
  host names.
- On Linux, `cef_variables.cmake` links X11 only when the distribution's
  `cef_config.h` defines `CEF_X11`; the Linux distributions do, so the host
  still links it through `CEF_STANDARD_LIBS`.
- Chromium 158's `hunspell_dictionaries` moved from `cee14e31` to `eb106bd5`,
  and `hy`, `gl` (`-1-1`) and `de-DE`, `fr-FR`, `hu-HU`, `nb-NO`, `nl-NL`,
  `pt-BR`, `ro-RO`, `ta-IN` (`-3-1`) have new dictionary versions (English is
  still `-10-2`), so a distribution's bundled `.bdic` files for those languages
  must be refreshed.
- Chromium's auto de-elevation (`MaybeAutoDeElevate` in
  `chrome/app/chrome_main_delegate.cc`) is unchanged from 156, and
  `NetworkTimeServiceQuerying`, `MacAppCodeSignClone` and Windows'
  `TcpSocketIoCompletionPortWin` keep their 156 defaults.
- The Windows navigation e2e's first check failed once on CEF 158 with the
  window still on `about:blank` after 21 s. That launch's proxy warm-up
  (`laufey_cef_proxy.h`) took 16 s, where every other launch took 1 to 3 s, and
  the navigation committed just after the check gave up. Chromium holds every
  request, loopback ones included, until its resolver has initialized. The run
  gave no sign that CEF's navigation handling had changed, so the e2e now logs
  when `OnBeforeBrowse` sees each top-level navigation (`LAUFEY_TIMING`). When
  the first check fails, it also prints when the loopback server read the
  request and whether the page loads later.

### CEF bump cadence

Chromium ships its security fixes on the current stable milestone (and Chrome's
Extended Stable one) only, so the CEF pin follows Chrome stable:

- **When.** Within two weeks of each Chrome stable milestone (every four weeks),
  as soon as CEF has published that milestone's stable build for all six
  platforms; and on the same milestone, when Chrome stable ships a security fix
  (CI prints a `::notice::` when Chrome stable is a newer build than the pin),
  move to the CEF build that carries it.
- **Who.** The maintainer who cuts the next laufey release owns the bump; a CEF
  staleness warning or failure on `development-denext` makes it the next item in
  the queue, ahead of feature work.
- **How.** The steps below; in short: the new `CEF_VERSION` and
  `CEF_FULL_VERSION` plus the six `CEF_SHA256_*` values in the `Makefile`
  (checked against the `.sha256` files beside each archive in the CEF builds
  index), the same `cefVersion` / `cefFullVersion` and the two macOS `hash`
  values (SRI form, `sha256-<base64>`) in `cef/flake.nix`, a fork note above
  listing what the new CEF changed for the host, and the full CI matrix.

CI enforces it (`scripts/check-cef-staleness.sh`, the "CEF staleness" step of
`ci.yml`), measuring how many majors the pinned Chromium trails the newest
Chrome stable release:

| Majors behind Chrome stable | Result                                                               |
| --------------------------- | -------------------------------------------------------------------- |
| 0 or 1                      | passes (a newer build on the same milestone prints a notice)         |
| 2                           | passes with a warning: the pin is off Chrome's security fixes; bump  |
| 3 or more                   | fails, unless a waiver covers it                                     |
| Chrome stable unknown       | passes with a warning (offline or an unreadable answer: not checked) |

The check also fails when `cef/flake.nix` pins another CEF than the `Makefile`.
When a bump is blocked (no CEF build for every platform yet, a regression the
host must work around first), commit a waiver as `cef/staleness-waiver`:

```text
pin: 158.0.6+g23f1736+chromium-158.0.8127.89
expires: 2026-12-01
reason: CEF 159 has no Windows arm64 build yet (tracking issue link)
```

A waiver turns the failure into a warning only for the exact `CEF_FULL_VERSION`
it names and only until its `expires` date (inclusive, UTC), which may be at
most 30 days ahead; an expired, malformed or longer waiver fails the step, and a
waiver for another pin is ignored, so the bump that clears it should delete it.
Renewing one means a new commit with a new date and reason.
`scripts/test-check-cef-staleness.sh` checks these decisions offline against
saved Chrome stable answers (also a CI step).

At every CEF update:

1. Pick a version published for every platform in the
   [CEF builds index](https://cef-builds.spotifycdn.com/index.html) and update
   both pins and every hash (above), and delete `cef/staleness-waiver` if there
   is one.
2. Re-sync `CefOwnDisabledFeatures()` (`laufey_cef_network_quiet.h`) with
   `ChromeMainDelegateCef::BasicStartupComplete` in CEF's
   `libcef/common/chrome/chrome_main_delegate_cef.cc` at the pinned commit (only
   features enabled by default there are added), and check that the
   network-quiet features still exist and are still on by default; the
   `--network-quiet` e2e leg fails on any new host in the net log.
3. Check where Chromium reads `--do-not-de-elevate` and which switches skip
   de-elevation (`MaybeAutoDeElevate` in `chrome/app/chrome_main_delegate.cc`;
   see the elevated-launch paragraph above). `scripts/check-cef-de-elevation.sh`
   fails on a Chromium 156+ pin without the host's relaunch.
4. Refresh the Hunspell dictionaries a distribution bundles if Chromium's
   `hunspell_dictionaries` commit or a language's version
   (`components/spellcheck/common/spellcheck_common.cc`) changed.
5. Run the full CI matrix (`ci.yml` with `full=true`), native e2e on every OS
   included.

## WebView

Delegates to the platform's native web engine — **WKWebView** on macOS,
**WebView2** on Windows, **WebKitGTK** on Linux. The engine is never bundled, so
apps stay small, at the cost of rendering that varies by OS and engine version.
Single-process.

Sources live in
[`webview/`](https://github.com/littledivy/laufey/tree/main/webview), one file
per platform (`webview_macos.mm`, `webview_windows.cc`, `webview_linux.cc`),
sharing `backend-common` for menus, tray, dialogs, dock, and notifications.

Custom schemes registered through `register_scheme_handler` are installed per
engine — a `WKURLSchemeHandler` per scheme on the `WKWebViewConfiguration`,
`webkit_web_context_register_uri_scheme` plus the security manager's secure/CORS
flags on WebKitGTK, `CoreWebView2CustomSchemeRegistration` (TreatAsSecure,
HasAuthorityComponent) on the WebView2 environment — so each is a real
`<scheme>://<host>` origin. WKWebView and WebView2 read the set when a web view
(WebView2: the first one) is created; register schemes before the first window.
See [Custom URL schemes](custom-schemes.md).

### WebKitGTK on X11: shared-memory frames

On an X11 display the host sets `WEBKIT_DMABUF_RENDERER_FORCE_SHM=1` before the
first web view, unless the user set it, `WEBKIT_DISABLE_DMABUF_RENDERER` or
`WEBKIT_DISABLE_COMPOSITING_MODE` (any value) themselves.

GTK 3 draws with GLX on X11, which WebKit's EGL display can't share, so its UI
process takes each frame as a GBM buffer and maps it to the CPU (`gbm_bo_map`)
to paint it with cairo (`AcceleratedBackingStore::BufferGBM`). With shared
memory the web process reads the frame back itself (`BufferSHM`), so the frame
costs the same one copy to the CPU on every GPU; only the side of the process
boundary changes, and the UI process doesn't use libgbm on X11 at all. On
Wayland GTK 3 shares EGL with WebKit and keeps the zero-copy `BufferEGLImage`
path; nothing is set there. `WEBKIT_DISABLE_DMABUF_RENDERER=1` is not used
instead: with it the web process aborts in `FrameRenderer::graphicsLayerFactory`
on the first `document.startViewTransition()`.

The SIGSEGV in `BufferGBM::didUpdateContents` seen on Mali / Panfrost (Fedora
44, webkit2gtk4.1 2.54.0, XFCE and i3) was not WebKit's: every crash came while
another thread was in `exit()`, after an exit handler registered after the
host's exit guard had destroyed WebKit's GBM device (unloading libgbm's backend,
which the next frame's `gbm_bo_map` called into). The host's `exit()` now parks
the UI thread before any exit handler runs (`InstallUiExitGuard`). Shared memory
stays on X11: it costs nothing there, and it keeps the UI process off libgbm
should an exit ever get past the guard.

### GTK 4 and GTK 3 builds (Linux)

The Linux WebView backend builds against either toolkit from one source:

| `LAUFEY_GTK`  | Toolkit | Engine package                   | For                                                       |
| ------------- | ------- | -------------------------------- | --------------------------------------------------------- |
| `4` (default) | GTK 4   | WebKitGTK 6.0 (`webkitgtk-6.0`)  | Ubuntu 24.04+, Debian 12+, Fedora 39+, any current distro |
| `3`           | GTK 3   | WebKitGTK 4.1 (`webkit2gtk-4.1`) | distributions without WebKitGTK 6.0, such as Ubuntu 22.04 |

WebKitGTK 4.1 and 6.0 are the same engine at the same release, with the same
security fixes; the number is the API version, which follows the toolkit. GTK 3
is in maintenance, and its Rust bindings (gtk3-rs, glib 0.18) are unmaintained,
so GTK 4 is the default. `make webview` picks 4 where the GTK 4 development
files are installed and 3 where only the GTK 3 ones are;
`make webview
LAUFEY_GTK=3` (CMake: `-DLAUFEY_GTK=3`) asks for one. The C ABI is
the same for both, and so is what an app sees, except as listed below. The CEF
backend is always GTK 3 (Chromium links it; the two can't share a process), and
the Winit backend is GTK 4 (it needs no WebKitGTK, and GTK 4 itself is in every
supported distribution).

The shared code is in `#if LAUFEY_GTK4` blocks behind
[`backend-common/include/laufey_gtk.h`](https://github.com/littledivy/laufey/tree/main/backend-common/include/laufey_gtk.h).
Where GTK 4 is built differently it has files of its own: `menu_gtk4_linux.cc`
(a `GMenuModel` in a `GtkPopoverMenuBar` / `GtkPopoverMenu` for GTK 3's
`GtkMenu`) and `window_x11_gtk4_linux.cc` (what GTK 4 no longer wraps of X11).

What differs in a GTK 4 build:

- **Tray.** A tray icon is a `StatusNotifierItem` only. libappindicator is a GTK
  3 library and is never loaded, so there is no AppIndicator fallback for an
  XEmbed-only tray (such a session reports `trayHost: false` with the reason),
  and `LAUFEY_TRAY_BACKEND=appindicator` does nothing. Every desktop that shows
  tray icons today has a StatusNotifier host.
- **Menus.** `menu_capabilities` leaves out `LAUFEY_MENU_CAP_ICONS`,
  `LAUFEY_MENU_CAP_TOOLTIPS` and `LAUFEY_MENU_CAP_DESTRUCTIVE`: a GTK 4 menu is
  a `GMenuModel`, which has no tooltip or destructive style, and GTK 4 draws no
  icon beside a menu item's label. A separator is a section boundary (two in a
  row draw one line). Items at the top level of the menu bar must be submenus,
  as on macOS. Accelerators, checked items, context menus, the close callback
  and `menu_snapshot` are unchanged.
- **Window position, keep-above, sticky, the utility type, a maximum size.** GTK
  4 has no API for these. On X11 laufey asks the X server and the window manager
  itself (`_NET_WM_STATE`, `_NET_WM_WINDOW_TYPE`, `WM_NORMAL_HINTS`), so they
  work as before: a position set before a window is shown goes to the window
  manager as the user's (`USPosition`) when the window is first mapped, and a
  state set before then is asked for right after the map. On Wayland they did
  nothing in GTK 3 either, except the maximum size, which GDK 3 gave the
  compositor: in a GTK 4 build a window resized past its maximum on Wayland is
  put back to it afterwards.
- **A window's work area and primary monitor** are known on X11 only (as GDK 4
  knows them); on Wayland the work area is the whole monitor and the first
  monitor is the primary one, as GDK 3's Wayland backend answered.
- **`LAUFEY_APP_ICON`** is set as each window's `_NET_WM_ICON` on X11 (GTK 4
  names window icons from the icon theme only). Wayland ignores it, as before.
- **Double clicks.** GDK 4 has no double-click event: a press of the same button
  within the desktop's double-click time and distance reports `click_count` 2
  once (GTK 3 reported the second press twice, as 1 and as 2).
- **File dialogs** without a portal use GTK 4's chooser, which has no
  show-hidden or overwrite-confirmation switch: `LAUFEY_FILE_DIALOG_SHOW_HIDDEN`
  and `LAUFEY_FILE_DIALOG_NO_OVERWRITE_CONFIRM` do nothing there (hidden files
  are the user's Ctrl+H, and it always asks before replacing a file). With a
  portal, the desktop's own dialog is used as before.
- **Overlay layer surfaces** (`LAUFEY_WINDOW_FLAG_OVERLAY` on KWin and wlroots
  compositors) use `libgtk4-layer-shell.so.0` instead of
  `libgtk-layer-shell.so.0`. That library only works from ahead of
  libwayland-client in the link order, so in a Wayland session where it is
  installed the host starts itself once more with it in `LD_PRELOAD` (and takes
  it out of the environment again, so nothing the app starts inherits it).
  `LAUFEY_LAYER_SHELL=0` turns that off; without the library overlays are
  ordinary windows, as on GNOME.
- **The web process sandbox.** WebKitGTK 6.0 always runs web content in its
  bubblewrap sandbox (4.1 leaves it off unless asked): `bwrap` and
  `xdg-dbus-proxy` must be installed and unprivileged user namespaces allowed,
  which a container or CI runner may not do (WebKit's own
  `WEBKIT_DISABLE_SANDBOX_THIS_IS_DANGEROUS=1` is for those, never for a shipped
  app).
- **Shared-memory frames on X11** (above) are a GTK 3 measure: GTK 4 shows
  WebKit's GPU buffers on X11 itself, and the host sets nothing.
- **`GTK_MODULES`** is not read by GTK 4 (the `appmenu-gtk-module` filter is a
  GTK 3 measure).

Packaging a GTK 4 build: it needs `libwebkitgtk-6.0-4` and `libgtk-4-1` (Debian
/ Ubuntu; Fedora: `webkitgtk6.0`, `gtk4`) where a GTK 3 build needs
`libwebkit2gtk-4.1-0` and `libgtk-3-0`, plus `bubblewrap` and `xdg-dbus-proxy`
for WebKit's sandbox (WebKitGTK's own packages recommend them).
`libayatana-appindicator3-1` is no longer used; `libgtk4-layer-shell0`
(optional) replaces `libgtk-layer-shell0`. An AppImage built against GTK 4 needs
WebKitGTK 6.0 and GTK 4 on the host. A package for distributions without
WebKitGTK 6.0 is the `LAUFEY_GTK=3` build, with the dependencies it has today.

## Display: Wayland or X11 (Linux)

Each backend goes to the display that is there, never by `XDG_SESSION_TYPE`,
which is only a hint (GDM's autologin into an Xorg session such as XFCE or i3
leaves it `wayland` with only `$DISPLAY` set): Wayland when `$WAYLAND_DISPLAY`
names a socket that exists (absolute, else under `$XDG_RUNTIME_DIR`) or
`$WAYLAND_SOCKET` is set, else X11 when `$DISPLAY` is set. CEF passes it as an
explicit `--ozone-platform=` (an app's own `--ozone-platform` or
`--ozone-platform-hint` wins; with no display at all,
`--ozone-platform-hint=auto`). The clipboard and global shortcut backends,
window placement and `platformFeatures().sessionType` follow the same choice: on
X11 the clipboard is laufey's own XCB client of the `CLIPBOARD` selection (text,
HTML and PNG, `INCR` for large data, the clipboard manager asked to keep it;
[Clipboard](clipboard.md)), on Wayland ext-data-control or, on mutter,
Xwayland's selection. KWin's blur behind translucent windows
(`set_window_backdrop` with `BLUR`, WebKitGTK) is found the same way, by what
the compositor offers (`org_kde_kwin_blur_manager` on Wayland,
`_KDE_NET_WM_BLUR_BEHIND_REGION` in `_NET_SUPPORTED` on X11), never by the
desktop's name; `platformFeatures().windowBlur` reports it
([window management](window-management.md#backdrops-mica-acrylic-vibrancy-blur-api--38)).
Passkeys on Linux are security keys over USB through libwebauthn, in
`liblaufey_webauthn.so` beside the host (built by `make webview` / `make cef`
when libudev and libdbus-1 development files are there;
[Passkeys](passkeys.md#linux)); `platformFeatures().passkeys` says whether they
work here, and why not. WebKitGTK and Winit choose through GTK and winit, which
connect the same way.

## Winit

Engine-free. It creates native windows via
[winit](https://github.com/rust-windowing/winit) for apps that draw their own
content — GPU surfaces, custom renderers — without loading a web engine. There
is no JS bridge; `get_window_handle` / `get_display_handle` expose the raw
handles needed to create a rendering surface. Sources in
[`winit/`](https://github.com/littledivy/laufey/tree/main/winit).

## Servo (experimental)

A [Servo](https://servo.org)-based backend is preserved on the
[`servo`](https://github.com/littledivy/laufey/tree/servo) branch for future
work and is not part of the mainline build.

## backend-common

CEF and WebView share their native-API implementations (menus, tray, dock,
dialogs, notifications, key mapping) in
[`backend-common/`](https://github.com/littledivy/laufey/tree/main/backend-common),
included as a CMake subdirectory by each backend. The winit backend shares its
non-engine pieces through `backend-winit-common` instead.

Page-triggered downloads are one of them (`laufey_downloads.h`, see
[Downloads](downloads.md)): each engine's hook (`CefDownloadHandler`, WebView2's
`DownloadStarting`, WebKitGTK's `decide-destination`, `WKDownloadDelegate`) asks
the same download policy (the app's origins only, a few save dialogs per window)
and the backend's own save dialog. Carried from upstream
[#126](https://github.com/littledivy/laufey/pull/126) and hardened in this fork;
no C ABI change.

## How an app ends

The event loop ends when the last window closes (unless
`set_quit_on_last_window_closed(false)`), on `quit()`, or on `exit_app(code)`
(API 46), which is `quit()` with an exit code. Then the backend tells the
runtime (`laufey_runtime_shutdown`), waits for its thread (only briefly after
`exit_app`, whose caller may block for good, as `Deno.exit()` does), shuts its
engine down (`CefShutdown`, or the web views are released) and ends the process
with `exit_app`'s code, else 0.

A runtime ends the app with `exit_app` rather than its own `exit()`: an `exit()`
from the runtime's thread ends the process under a running engine. CEF never
shuts down, so cookies and web storage written just before can be lost (on
Windows the next launch read neither back, every time), and on Windows the
process can hang (below).

On Windows the backends end the process with `TerminateProcess` once the engine
has shut down, not by returning to the CRT. The CRT's exit is `ExitProcess`,
which ends every other thread and then runs each DLL's `DLL_PROCESS_DETACH`,
static destructors and `atexit` callbacks, and one of them can wait for good:
Chromium loads `Windows.Media.dll` on the browser's main thread in every CEF
app, and on windows-ci a CEF process sometimes never ended, its one thread left
waiting in combase's `MTAThreadWaitForCall` (a COM call into an apartment whose
thread was already gone) under that DLL's exit-time cleanup. Such a process
could not be killed and kept its profile locked, so the app's next launch
failed. Nothing an app relies on runs in that code: the profile is on disk after
`CefShutdown`, and the host's stdout and stderr are flushed first.
`scripts/exit-e2e-run.sh` checks each path (see
[e2e-testing.md](e2e-testing.md)).

On macOS a quit could also crash inside `CefShutdown` (`SIGSEGV`, about 1 quit
in 5,600 on macOS x64, none seen on arm64), after the profile was written.
Chromium deletes a closed window's `Browser` in a task it posts when the
window's close completes; when the loop had stopped before that task ran, the
`Browser` was deleted inside `CefShutdown` instead (`BrowserManagerService`'s
shutdown, under `ProfileManager`'s teardown), and there Chromium 156 reads freed
memory in `~TabDragServiceImpl`. The wait for the renderers above pumps CEF only
while a renderer still runs, so it did not always run that task. Before
`CefShutdown` every CEF host now lets CEF run until the app's windows have been
destroyed (at most 2 s) and a few times more (Windows and Linux run the same
Chromium code, though the crash was only seen on macOS). On Windows and Linux
this happens inside the loop, before the host quits it: once `CefRunMessageLoop`
has returned, Chromium's shutdown has begun, and from CEF 156.0.28 the first
`CefDoMessageLoopWork()` takes a keep-alive, which fails a CHECK then (below).
So when the app quits, or its last window closes, those hosts keep the loop
running, check every 10 ms, and call `CefQuitMessageLoop()` once the windows are
gone (and, on Windows with a persistent profile, the renderers that hosted a
page have ended) or the bounds have passed, at most about 5 s; nothing pumps CEF
after the loop. macOS, whose loop is `[NSApp run]` with CEF's external pump,
still pumps after it. App code still runs on the runtime thread meanwhile (its
calls are answered: the loop is running), so once the loop is ending (or the app
has called `quit()`) a new window is refused (the create call returns window id
0), and a window still open when the drain starts (one whose creation was
already under way) is closed, as `quit()` closes windows; one still there after
the 2 s is asked again. The macOS host also stops its message-pump timer and
drops the pump ticks it queues on the main queue when the loop ends, and once
`CefShutdown` has returned and its helpers have ended it ends the process with
`_exit`, as Windows does, instead of returning from `main` through static
destructors, `atexit` callbacks and the CEF framework's unload.

CEF's `localStorage` lives in a LevelDB database that Chromium's storage service
writes, and `CefShutdown` kills that service without waiting for a write in
flight (Chromium waits only for the network service, which keeps cookies). Two
things keep what the page stored:

- On macOS and Windows the backend lets the closed windows' renderer processes
  end before `CefShutdown` (at most 2 s; on Windows inside the loop, before it
  quits it, on macOS pumping CEF after `[NSApp run]` returns). It waits for the
  renderers that reported hosting a page, not every renderer: Chromium keeps a
  spare renderer, with no page, until its shutdown begins, which is never while
  the host waits (on Windows the loop is still running; on macOS, from CEF
  156.0.28, it begins in `CefShutdown`). The storage service commits a page's
  `localStorage` 5 s after a write, or at once when the page's renderer goes; a
  stopped loop no longer runs the tasks that end the renderers, so without the
  wait they ended inside `CefShutdown` and the commit raced the kill (a renderer
  was still running when `CefShutdown` started in 27 of 50 traced quits on
  macOS, 9 of 20 on Windows). On Linux they have already ended when
  `CefRunMessageLoop` returns (none in 50 traced quits, idle and with the CPU
  busy).
- Before `CefInitialize` every CEF host cuts a write left half done at the end
  of the profile's LevelDB logs (once their `LOCK` files are free, and says so
  on stderr): `localStorage`, `sessionStorage` and every IndexedDB database
  (`IndexedDB/<origin>.indexeddb.leveldb`, and
  `WebStorage/<bucket>/IndexedDB/indexeddb.leveldb` for the other buckets).
  LevelDB reuses its log across launches and appends after a torn record. On the
  next open `localStorage` drops everything after that record in its 32 KiB
  block: one write cut short by the kill cost every later launch's writes until
  the block filled. On CI a quit's value was read back as the one from two
  launches before, twice in a row. IndexedDB opens its databases with LevelDB's
  paranoid checks, so there the same open fails as corrupt and Chromium deletes
  the origin's IndexedDB (the page's next `open` reports `dataLoss: "total"`,
  "checksum mismatch"). Chromium 150 keeps IndexedDB in LevelDB; its SQLite
  backend is off by default.

A launch could also lose what its page stored with nothing wrong at the end: on
CEF a page served over a custom scheme that touched `localStorage` as it loaded
could run before the browser had taken in its commit, and Chromium then left it
without storage for that document (it read nothing, and nothing it stored was
written). The custom scheme handler holds such a document's body until the
commit is in; see
[custom-schemes.md](custom-schemes.md#a-documents-body-waits-for-its-commit-cef).

On macOS `CefShutdown` could also never return when the machine was busy.
Chromium runs its thread pool's best-effort workers at background QoS, and macOS
gives a background thread no CPU at all while threads of a higher QoS keep every
core busy. `CefShutdown` waits, with no timeout, for the pool's
shutdown-blocking tasks (`TaskTracker::CompleteShutdown`); Chromium raises its
workers' priority for shutdown, but each worker does that itself when it next
runs, which a starved one never does. With every core of a CI runner kept busy,
the first quit stayed there, two new workers stuck in the call that set their
own background QoS. Before `CefShutdown` the macOS host now gives every thread
of the process a QoS override to user-initiated and turns any later request for
background QoS into user-initiated (the interposer dylib it already ships for
the keychain; `laufey_cef_keychain_interpose.h`). The exit e2e ends with a quit
while every core is busy.

A quit should also be quick: on macOS CEF the exit e2e quits 30 times with the
window still open, as an app's `desktop.quit()` does, relaunching at once, and
fails a process that took more than 3 s to end after the app asked. The macOS
host times each step of its shutdown from the quit request, and a shutdown of 2
s or more prints one line on stderr naming them (`laufey_shutdown_phases.h`):

```
laufey: the shutdown took 4523 ms (loop 0 ms, renderers 105 ms, drain 394 ms, runtime 3997 ms, CefShutdown 27 ms, helpers 0 ms)
```

`loop` is the quit request to the end of the loop (the windows closing),
`runtime` the runtime's thread returning (up to 10 s after `quit()`, 200 ms
after `exit_app`), and `helpers` the helper wait after `CefShutdown` (up to 5 s,
then up to 3 s for the profile's storage). With `LAUFEY_TIMING=1` each step is
also a `laufey-timing` line.

The WebKit backends (WebKitGTK on Linux, WKWebView on macOS) also flush
`localStorage` before the process ends. WebKit writes it from its network
process, in an SQLite transaction committed 500 ms after the first write
(`SQLiteStorageArea`); a host that ended within that time lost the write now and
then (on CI 1 of 9 ends on macOS, 2 of 5 on Linux; cookies survived). The
network process commits when the host's connection closes, but only after the
host is gone, so a launch right after could still read the previous value. Once
the runtime has shut down, the backend (`FlushWebStorage`, at most 2 s):

- macOS: calls WebKit's `WKWebsiteDataStoreSyncLocalStorage` (C SPI, looked up
  with `dlsym`), which commits every open transaction and answers, and runs the
  main run loop until it does.
- Linux: fetches the `localStorage` records
  (`webkit_website_data_manager_fetch`), which the network process answers from
  its storage queue after the writes queued before; waits 600 ms, past the
  commit those writes armed; and fetches again, which is answered after that
  commit. WebKitGTK's API has no call that commits directly.

## Exit and shutdown (Linux)

On Linux, CEF and WebView install an exit guard: when the process exits from
another thread (the runtime's `Deno.exit()`), the UI thread is parked before the
libraries' destructors run (GTK kept drawing during exit and crashed in
pixman/cairo), and every UI dispatch still waiting is answered as not run. A
watchdog then ends the process if exit itself hangs (a destructor or exit
handler waiting on a lock or a thread that is gone):

- `LAUFEY_EXIT_WATCHDOG_SECS` sets how long exit may take before the watchdog
  ends the process: 5 seconds by default; `0` turns the watchdog off. It is read
  once, when the backend starts.
- On glibc the watchdog exits with the status `exit()` was given. Without glibc
  (musl, say) that status isn't available to the exit handler, so a hung exit
  ends with status 1.

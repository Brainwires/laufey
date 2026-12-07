# Default browser

A browser built on laufey can ask whether it is the user's default web browser
(the app the OS opens `http` and `https` links with) and ask to become it (API ≥
65). Each OS keeps that choice its own way, and none lets an app take it
silently:

| Platform | Status                                                                        | Setting                                                                                      |
| -------- | ----------------------------------------------------------------------------- | -------------------------------------------------------------------------------------------- |
| macOS    | `NSWorkspace URLForApplicationToOpenURL:` for an http and an https URL        | `setDefaultApplicationAtURL:toOpenURLsWithScheme:` (macOS 12+); the system asks the user     |
| Windows  | `IApplicationAssociationRegistration::QueryCurrentDefault` (`AT_URLPROTOCOL`) | not possible on Windows 10 / 11: Settings > Default apps opens at the app, the user picks it |
| Linux    | `xdg-settings get default-url-scheme-handler http` / `https`                  | `xdg-settings set default-web-browser <app id>.desktop` (no confirmation)                    |
| Winit    | not supported                                                                 | not supported                                                                                |

In every case the app has to be **declared** a browser by its package first: the
OS offers only apps that claim the schemes. What each needs is below, and the
status's `reason` says what is missing.

## The C ABI

```c
typedef void (*laufey_default_browser_fn)(void* user_data, int32_t result,
                                          const char* status_json);

int32_t (*default_browser_status)(void* backend_data, char** json_out);
int32_t (*set_default_browser)(void* backend_data,
                               laufey_default_browser_fn done,
                               void* user_data);
```

`default_browser_status` writes a JSON object to `*json_out` (freed with
`string_free`):

```json
{
  "isDefault": false,
  "canSet": true,
  "schemes": { "http": false, "https": false }
}
```

- `isDefault`: the app handles both `http` and `https`.
- `canSet`: `set_default_browser` can make it so (always `false` on Windows,
  where only the user chooses).
- `reason`: present when `canSet` is `false`, or when the status could not be
  read: what is missing, in a sentence.
- `schemes`: each scheme on its own (a desktop can split them).

It returns `LAUFEY_DEFAULT_BROWSER_OK` once read (`FAILED` when the OS could not
answer, the document still written with a `reason`). It may block briefly (it
asks LaunchServices or COM, or runs `xdg-settings`, at most about 5 s), so call
it off the UI thread.

`set_default_browser` returns at once (`LAUFEY_DEFAULT_BROWSER_OK`; `FAILED` for
a `NULL` callback, which starts nothing) and calls `done` **exactly once**, on a
worker thread, with a result and the status afterwards:

| Result            | Meaning                                                                                        |
| ----------------- | ---------------------------------------------------------------------------------------------- |
| `OK`              | the app is now the default (or already was)                                                    |
| `DECLINED`        | the user kept the other browser in the OS's confirmation (macOS), or the default didn't change |
| `SETTINGS_OPENED` | Windows: Settings > Default apps opened at the app; the user picks it there                    |
| `NOT_SUPPORTED`   | the app isn't declared a browser (the status's `reason` says what is missing)                  |
| `FAILED`          | the OS call failed (`reason`)                                                                  |

Both entry points are `NULL` on Winit and iOS. The WebView and CEF backends
implement them on macOS, Windows and Linux.

## Rust

```rust
use laufey::DefaultBrowserResult;

let (_, status_json) = laufey::default_browser_status();
laufey::set_default_browser(|result, status_json| match result {
  DefaultBrowserResult::Ok => {}
  DefaultBrowserResult::SettingsOpened => {
    // Windows: Settings is open; check the status again later.
  }
  DefaultBrowserResult::Declined => {}
  DefaultBrowserResult::NotSupported | DefaultBrowserResult::Failed => {
    eprintln!("{status_json}");
  }
});
```

## What the app receives

Being the default browser only routes links and files to the app; laufey
delivers them as it delivers [deep links and opened files](deep-links.md), with
no scheme filter:

| OS      | App not running                                                                               | App already running                                         |
| ------- | --------------------------------------------------------------------------------------------- | ----------------------------------------------------------- |
| macOS   | `on_open_url("https://…")`, an HTML file as `on_open_url("file://…")` (held until registered) | the same, in the running app                                |
| Windows | `argv`: `-- https://…` or `-- C:\…\page.html`                                                 | with single instance: `on_second_instance` with that `argv` |
| Linux   | `argv`: the link, or the file as a path or `file://` URL (`%u`)                               | with single instance: `on_second_instance` with that `argv` |

Tell a web link from one of the app's own deep-link schemes by its scheme before
acting on it.

## Per platform

**macOS.** The status asks LaunchServices which app opens an `http://` and an
`https://` URL and compares it with the running bundle (by bundle identifier).
`canSet` needs an app bundle whose `Info.plist` declares:

```xml
<key>CFBundleURLTypes</key>
<array>
  <dict>
    <key>CFBundleURLName</key><string>Web site URL</string>
    <key>CFBundleURLSchemes</key>
    <array><string>http</string><string>https</string></array>
  </dict>
</array>
<key>CFBundleDocumentTypes</key>
<array>
  <dict>
    <key>CFBundleTypeName</key><string>HTML document</string>
    <key>CFBundleTypeRole</key><string>Viewer</string>
    <key>LSItemContentTypes</key>
    <array><string>public.html</string><string>public.xhtml</string></array>
  </dict>
</array>
```

Setting calls `setDefaultApplicationAtURL:toOpenURLsWithScheme:` for `http`
(macOS 12+): the system shows its own "Do you want to change your default web
browser?" alert, and the result is `DECLINED` when the user keeps the current
one. `https` usually follows `http`; when it doesn't, it is asked for in turn.
Before macOS 12 `LSSetDefaultHandlerForURLScheme` is used for both schemes. The
bundle must be in a place LaunchServices has registered (`/Applications`, or
anywhere once it has been launched from Finder).

**Windows.** Windows 10 and 11 keep the choice in hashed `UserChoice` keys that
only the Settings app writes, so an app can never set it. `set_default_browser`
opens `ms-settings:defaultapps?registeredAppUser=<app id>` (or
`registeredAppMachine=` for a per-machine install), Settings' page for the app,
and reports `SETTINGS_OPENED`; where that link is unknown (early Windows 10) it
falls back to
`IApplicationAssociationRegistrationUI::LaunchAdvancedAssociationUI`. Read the
status again when the app is activated to see what the user chose.

The app must be registered with Default Programs, which is the installer's job
(it needs no elevation in `HKCU`). The registration is named after the app id
(`LAUFEY_APP_ID` / `"appId"` in [`laufey-launch.json`](launch-config.md));
laufey looks in `HKCU` first, then `HKLM`:

```text
Software\RegisteredApplications
  <app id> = "Software\Clients\StartMenuInternet\<app id>\Capabilities"

Software\Clients\StartMenuInternet\<app id>
  (default)                 = "<App name>"
  DefaultIcon\(default)     = "<exe>",0
  shell\open\command\(default) = "<exe>"
  Capabilities
    ApplicationName         = "<App name>"
    ApplicationDescription  = "<description>"
    ApplicationIcon         = "<exe>",0
    URLAssociations
      http                  = <ProgID>
      https                 = <ProgID>
    FileAssociations
      .htm                  = <ProgID>
      .html                 = <ProgID>
    StartMenu
      StartMenuInternet     = <app id>

Software\Classes\<ProgID>
  (default)                 = "<App name> HTML Document"
  FriendlyTypeName          = "<App name> HTML Document"
  URL Protocol              = ""
  DefaultIcon\(default)     = "<exe>",0
  shell\open\command\(default) = "<exe>" -- "%1"
```

The status compares the ProgID
`QueryCurrentDefault("http" / "https",
AT_URLPROTOCOL, AL_EFFECTIVE)` answers
with the one `URLAssociations` names, so the ProgID's name is the installer's
choice. Keep the `--` before `"%1"`: the URL is spliced in verbatim, and `--`
keeps a URL holding a `"` from adding options to the command line.

**Linux.** The app is its desktop entry, `<app id>.desktop`, installed in an XDG
data directory's `applications/` (`/usr/share/applications`,
`~/.local/share/applications`). Its `MimeType` must list
`x-scheme-handler/http;x-scheme-handler/https;text/html;` and its `Exec` take a
URL (`%u` or `%U`). `xdg-settings` (xdg-utils) does the rest for each desktop
(GNOME, KDE, Xfce, ...); it is spawned directly, without a shell. A tarball or
an AppImage installs no entry, so `canSet` is `false` there until one is
installed.

# Copyright 2025 Divy Srivastava. All rights reserved. MIT license.
#
# backend-common: shared native-API implementations that the CEF and
# webview backends both link against. Each backend pre-parses the
# backend-specific laufey_value_t into the plain structs declared in
# laufey_backend_common.h, then calls into the functions defined here.
#
# Parallels backend-winit-common/, which serves the same role for the
# winit-based backends (winit + servo).

cmake_minimum_required(VERSION 3.19)

# On macOS the parent project may set CMAKE_OSX_DEPLOYMENT_TARGET via CEF's
# cmake config. Honor that target so the static lib matches the executable
# linker target and we don't get "built for newer macOS" warnings.
if(APPLE AND DEFINED CMAKE_OSX_DEPLOYMENT_TARGET)
  set(_inherited_target "${CMAKE_OSX_DEPLOYMENT_TARGET}")
endif()

if(APPLE)
  project(laufey_backend_common VERSION 1.0.0 LANGUAGES C CXX OBJCXX)
else()
  project(laufey_backend_common VERSION 1.0.0 LANGUAGES C CXX)
endif()

if(APPLE AND DEFINED _inherited_target)
  set(CMAKE_OSX_DEPLOYMENT_TARGET "${_inherited_target}" CACHE STRING
      "Minimum OS X deployment version" FORCE)
endif()

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# The GTK major version the Linux code is built against: 4 (GTK 4, and
# WebKitGTK 6.0 in the webview backend) or 3 (GTK 3 and webkit2gtk-4.1, for
# distributions without WebKitGTK 6.0, such as Ubuntu 22.04). The CEF backend
# always sets 3: Chromium links GTK 3 itself, and the two can't share a
# process. One source serves both (include/laufey_gtk.h); the menus and the
# X11 window calls GTK 4 no longer has are separate files.
set(LAUFEY_GTK "4" CACHE STRING "GTK major version for the Linux backends (4 or 3)")
set_property(CACHE LAUFEY_GTK PROPERTY STRINGS 4 3)
if(UNIX AND NOT APPLE AND NOT LAUFEY_GTK MATCHES "^(3|4)$")
  message(FATAL_ERROR "LAUFEY_GTK must be 4 or 3 (got \"${LAUFEY_GTK}\")")
endif()

set(LAUFEY_COMMON_SRCS
  src/parse_options.cc
  src/keymap_vk.cc
  src/title_badge.cc
  src/dock_progress.cc
  src/dock_badge.cc
  src/backdrop_options.cc
  src/laufey_value.cc
  src/test_hooks.cc
  src/scheme_registry.cc
  src/data_dir.cc
  src/launch_config.cc
  src/launch_args.cc
  src/cef_sandbox.cc
  src/cef_network_quiet.cc
  src/single_instance.cc
  src/jump_list.cc
  src/passkey.cc
  src/platform_authenticator.cc
  src/webauthn_bridge.cc
  src/webauthn_provider.cc
  src/webauthn_session.cc
  src/autofill.cc
  src/fedcm.cc
  src/fedcm_handler.cc
  src/window_state.cc
  src/io.cc
  src/shortcuts.cc
  src/login_item.cc
  src/default_browser.cc
  src/menu_common.cc
  src/notifications.cc
  src/share.cc
  src/user_activity.cc
  src/cef_profile_lock.cc
  src/notification_auth.cc
  src/auth_session.cc
  src/platform_features.cc
  src/title_bar.cc
  src/webview.cc
  src/webview_clear.cc
  src/content_rules.cc
  src/overlay.cc
  src/quit_request.cc
  src/message_dialog.cc
  src/accessibility.cc
)

if(WIN32)
  list(APPEND LAUFEY_COMMON_SRCS src/single_instance_win.cc
    src/media_consent_win.cc)
else()
  list(APPEND LAUFEY_COMMON_SRCS src/single_instance_posix.cc)
endif()

if(APPLE)
  list(APPEND LAUFEY_COMMON_SRCS
    src/notifications_mac.mm
    src/dialog_mac.mm
    src/clipboard_mac.mm
    src/keymap_mac.mm
    src/dock_mac.mm
    src/open_url_mac.mm
    src/menu_mac.mm
    src/tray_mac.mm
    src/single_instance_mac.mm
    src/passkey_mac.mm
    src/platform_authenticator_mac.mm
    src/window_mac.mm
    src/io_mac.mm
    src/shortcuts_mac.mm
    src/login_item_mac.mm
    src/default_browser_mac.mm
    src/auth_session_mac.mm
    src/title_bar_mac.mm
    src/secret_store_mac.mm
    src/cef_keychain_mac.mm
    src/share_mac.mm
    src/user_activity_mac.mm
    src/overlay_mac.mm
    src/hidden_window_mac.mm
    src/quit_request_mac.mm
    src/message_dialog_mac.mm
    src/speech_mac.mm
    src/speech_recognition_mac.mm
    src/accessibility_mac.mm
  )
elseif(UNIX)
  list(APPEND LAUFEY_COMMON_SRCS
    src/notifications_linux.cc
    src/launcher_entry_linux.cc
    src/dialog_linux.cc
    src/message_dialog_linux.cc
    src/clipboard_linux.cc
    src/clipboard_data_control_linux.cc
    src/clipboard_x11_linux.cc
    src/session_lock_linux.cc
    src/wayland/ext-data-control-v1-protocol.c
    src/keymap_gdk.cc
    src/tray_linux.cc
    src/tray_sni_linux.cc
    src/io_linux.cc
    src/shortcuts_linux.cc
    src/login_item_linux.cc
    src/default_browser_linux.cc
    src/scheme_body_stream_linux.cc
    src/platform_features_linux.cc
    src/cookie_db_linux.cc
    src/title_bar_linux.cc
    src/window_blur_linux.cc
    src/passkey_linux.cc
    src/platform_authenticator_linux.cc
    src/secret_store_linux.cc
    src/termination_signals_linux.cc
    src/overlay_linux.cc
    src/speech_linux.cc
    src/speech_recognition_linux.cc
    src/window_linux.cc
    src/window_stacking_linux.cc
    src/accessibility_linux.cc
  )
  if(LAUFEY_GTK STREQUAL "4")
    # GTK 4: menus are GMenuModel + GtkPopoverMenu(Bar), and what GTK 4 no
    # longer wraps of X11 (a toplevel's position, EWMH hints) is asked of the
    # X server directly.
    list(APPEND LAUFEY_COMMON_SRCS
      src/menu_gtk4_linux.cc
      src/window_x11_gtk4_linux.cc
    )
  else()
    list(APPEND LAUFEY_COMMON_SRCS
      src/menu_linux.cc
    )
  endif()
elseif(WIN32)
  list(APPEND LAUFEY_COMMON_SRCS
    src/strings_win.cc
    src/notifications_win.cc
    src/share_win.cc
    src/dialog_win.cc
    src/message_dialog_win.cc
    src/clipboard_win.cc
    src/tray_win.cc
    src/passkey_win.cc
    src/platform_authenticator_win.cc
    src/window_win.cc
    src/io_win.cc
    src/shortcuts_win.cc
    src/login_item_win.cc
    src/default_browser_win.cc
    src/jump_list_win.cc
    src/dock_progress_win.cc
    src/dock_badge_win.cc
    src/title_bar_win.cc
    src/overlay_win.cc
    src/quit_request_win.cc
    src/speech_win.cc
    src/speech_recognition_win.cc
    src/secret_store_win.cc
    src/accessibility_win.cc
  )
endif()

add_library(laufey_backend_common STATIC ${LAUFEY_COMMON_SRCS})

target_include_directories(laufey_backend_common PUBLIC
  ${CMAKE_CURRENT_SOURCE_DIR}/include
  ${CMAKE_CURRENT_SOURCE_DIR}/../capi/include
)

if(WIN32)
  # WIC PNG decode + Shell_NotifyIcon
  target_link_libraries(laufey_backend_common PUBLIC
    windowscodecs
    ole32
    shell32
    gdi32
    user32
    advapi32
    dwmapi
    shcore
    uuid
    # Toast notifications (WinRT activation) and the version resource read
    # for the app's display name.
    runtimeobject
    version
    # Notification click keys (BCryptGenRandom).
    bcrypt
    # Text to speech (SAPI's ISpVoice, API 50): COM through ole32 / uuid.
    sapi
    # SetWindowSubclass (the skip-taskbar setter, API 50).
    comctl32
    # The platform authenticator's keys (NCrypt, API 64).
    ncrypt
  )
elseif(APPLE)
  find_library(USERNOTIFICATIONS_FRAMEWORK UserNotifications REQUIRED)
  find_library(FOUNDATION_FRAMEWORK Foundation REQUIRED)
  find_library(COCOA_FRAMEWORK Cocoa REQUIRED)
  # Passkeys (ASAuthorizationController); present since macOS 10.15, the
  # passkey providers are checked for 12+ at runtime.
  find_library(AUTHENTICATIONSERVICES_FRAMEWORK AuthenticationServices REQUIRED)
  # Global shortcuts (RegisterEventHotKey) and launch at login (SMAppService,
  # macOS 13+, checked at runtime).
  find_library(CARBON_FRAMEWORK Carbon REQUIRED)
  find_library(SERVICEMANAGEMENT_FRAMEWORK ServiceManagement REQUIRED)
  # The secure store (SecItem*, SecAccess, SecTask).
  find_library(SECURITY_FRAMEWORK Security REQUIRED)
  # Text to speech (AVSpeechSynthesizer, API 50).
  find_library(AVFOUNDATION_FRAMEWORK AVFoundation REQUIRED)
  # Speech recognition (SFSpeechRecognizer, API 71).
  find_library(SPEECH_FRAMEWORK Speech REQUIRED)
  # The platform authenticator's user verification (LAContext, API 64).
  find_library(LOCALAUTHENTICATION_FRAMEWORK LocalAuthentication REQUIRED)
  target_link_libraries(laufey_backend_common PUBLIC
    ${AVFOUNDATION_FRAMEWORK}
    ${SPEECH_FRAMEWORK}
    ${USERNOTIFICATIONS_FRAMEWORK}
    ${FOUNDATION_FRAMEWORK}
    ${COCOA_FRAMEWORK}
    ${AUTHENTICATIONSERVICES_FRAMEWORK}
    ${CARBON_FRAMEWORK}
    ${SERVICEMANAGEMENT_FRAMEWORK}
    ${SECURITY_FRAMEWORK}
    ${LOCALAUTHENTICATION_FRAMEWORK}
    # The CEF cookie key migration (cef_keychain_mac.mm): the system SQLite.
    sqlite3
  )
  target_compile_options(laufey_backend_common PRIVATE
    $<$<COMPILE_LANGUAGE:OBJC,OBJCXX>:-fobjc-arc>
  )

  # The CEF host's SecItem* interposers (laufey_cef_keychain_interpose.h): a
  # dylib of their own, because dyld applies __interpose tuples only from a
  # dylib loaded at launch, never from the main executable. The host links it
  # and ships it next to its executable (@rpath = @executable_path).
  add_library(laufey_keychain_interpose SHARED
    src/cef_keychain_interpose_mac.mm
  )
  target_include_directories(laufey_keychain_interpose PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
  )
  target_link_libraries(laufey_keychain_interpose PRIVATE
    ${SECURITY_FRAMEWORK}
    ${FOUNDATION_FRAMEWORK}
  )
  target_compile_options(laufey_keychain_interpose PRIVATE -fobjc-arc)
  set_target_properties(laufey_keychain_interpose PROPERTIES
    INSTALL_NAME_DIR "@rpath"
    BUILD_WITH_INSTALL_NAME_DIR TRUE
  )
elseif(UNIX)
  find_package(PkgConfig REQUIRED)
  if(LAUFEY_GTK STREQUAL "4")
    # gtk4-x11: the X11 backend's headers and libX11 for
    # window_x11_gtk4_linux.cc (GDK 4 builds with both backends on every
    # distribution that ships it).
    pkg_check_modules(LAUFEY_COMMON_GTK REQUIRED gtk4 gtk4-x11 x11)
  else()
    pkg_check_modules(LAUFEY_COMMON_GTK REQUIRED gtk+-3.0)
  endif()
  # Global shortcuts on X11 (key grabs) and the clipboard on mutter (the
  # CLIPBOARD selection of Xwayland), each over a private XCB connection
  # (libxcb is already a dependency of GTK's X11 backend).
  pkg_check_modules(LAUFEY_COMMON_XCB REQUIRED xcb)
  # The Wayland clipboard without focus (ext-data-control-v1, the client code
  # generated by wayland-scanner in src/wayland/): libwayland-client is
  # already a dependency of GTK's Wayland backend.
  pkg_check_modules(LAUFEY_COMMON_WAYLAND REQUIRED wayland-client)
  target_include_directories(laufey_backend_common PUBLIC
    ${LAUFEY_COMMON_GTK_INCLUDE_DIRS}
    ${LAUFEY_COMMON_XCB_INCLUDE_DIRS}
    ${LAUFEY_COMMON_WAYLAND_INCLUDE_DIRS}
  )
  # No appindicator build dependency: tray_linux.cc dlopen()s the
  # Ayatana or legacy appindicator library at runtime. CMAKE_DL_LIBS
  # covers dlopen/dlsym on toolchains that still need -ldl.
  target_link_libraries(laufey_backend_common PUBLIC
    ${LAUFEY_COMMON_GTK_LIBRARIES}
    ${LAUFEY_COMMON_XCB_LIBRARIES}
    ${LAUFEY_COMMON_WAYLAND_LIBRARIES}
    ${CMAKE_DL_LIBS}
  )
  target_compile_options(laufey_backend_common PUBLIC
    ${LAUFEY_COMMON_GTK_CFLAGS_OTHER}
  )
  if(LAUFEY_GTK STREQUAL "4")
    # GtkDialog, GtkMessageDialog and GtkFileChooserNative are deprecated
    # since GTK 4.10, and their replacements (GtkAlertDialog, GtkFileDialog)
    # don't exist before it: Debian 12 ships GTK 4.8 with WebKitGTK 6.0.
    target_compile_options(laufey_backend_common PUBLIC
      -Wno-deprecated-declarations
    )
  endif()
  if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    # The UI exit guard's exit() (src/io_linux.cc) is exported from every
    # executable that links this library, so a library the host loads (the
    # runtime, with dlopen) calls it rather than the C library's.
    target_link_options(laufey_backend_common INTERFACE
      "LINKER:--export-dynamic-symbol=exit"
    )
  endif()
endif()

# The single-instance server runs on its own thread.
find_package(Threads REQUIRED)
target_link_libraries(laufey_backend_common PUBLIC Threads::Threads)

set_target_properties(laufey_backend_common PROPERTIES
  POSITION_INDEPENDENT_CODE ON
)

# Unit tests for the platform-independent pieces (plain asserts, no test
# framework). The parent project calls enable_testing() so these show up in
# `ctest --test-dir <build>`; -DLAUFEY_BUILD_TESTS=OFF skips them.
option(LAUFEY_BUILD_TESTS "Build backend-common unit tests" ON)

# A host's headless launch (`<host> run <script>`: a forked worker, the
# full-app updater's helper) runs its runtime to the end, past the bounded
# wait a windowed app's runtime gets (tests/headless_launch_test.cc, with a
# stand-in runtime library). Each host's CMakeLists (webview, cef) calls this
# with its target and the executable a launch starts.
function(laufey_add_headless_launch_test host_target host_executable)
  if(NOT LAUFEY_BUILD_TESTS)
    return()
  endif()
  add_library(laufey_headless_runtime MODULE
              ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/tests/headless_runtime_lib.cc)
  add_executable(laufey_headless_launch_test
                 ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/tests/headless_launch_test.cc)
  target_compile_features(laufey_headless_launch_test PRIVATE cxx_std_17)
  target_compile_definitions(laufey_headless_launch_test PRIVATE
    LAUFEY_HOST="${host_executable}"
    LAUFEY_HEADLESS_RUNTIME="$<TARGET_FILE:laufey_headless_runtime>"
  )
  add_dependencies(laufey_headless_launch_test
                   ${host_target} laufey_headless_runtime)
  # Not beside the host: CEF's build puts targets in its output directory,
  # which is what gets packaged. The test finds both by full path.
  set_target_properties(laufey_headless_launch_test laufey_headless_runtime
    PROPERTIES
      RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/headless_launch_test"
      LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/headless_launch_test"
  )
  add_test(NAME laufey_headless_launch_test
           COMMAND laufey_headless_launch_test)
  set_tests_properties(laufey_headless_launch_test PROPERTIES TIMEOUT 180)
endfunction()
if(LAUFEY_BUILD_TESTS)
  add_executable(laufey_scheme_registry_test tests/scheme_registry_test.cc)
  target_link_libraries(laufey_scheme_registry_test PRIVATE
    laufey_backend_common
  )
  target_link_libraries(laufey_scheme_registry_test PRIVATE Threads::Threads)
  add_test(NAME laufey_scheme_registry_test
           COMMAND laufey_scheme_registry_test)

  # The bridge's call table (laufey_js_calls.h): backend-issued call ids.
  add_executable(laufey_js_calls_test tests/js_calls_test.cc)
  target_link_libraries(laufey_js_calls_test PRIVATE
    laufey_backend_common
    Threads::Threads
  )
  add_test(NAME laufey_js_calls_test COMMAND laufey_js_calls_test)

  # When a failed WebView2 controller creation is retried
  # (laufey_controller_retry.h).
  add_executable(laufey_controller_retry_test tests/controller_retry_test.cc)
  target_link_libraries(laufey_controller_retry_test PRIVATE laufey_backend_common)
  add_test(NAME laufey_controller_retry_test COMMAND laufey_controller_retry_test)

  # Which DevTools window an open brought up (laufey_devtools_windows.h).
  add_executable(laufey_devtools_windows_test tests/devtools_windows_test.cc)
  target_link_libraries(laufey_devtools_windows_test PRIVATE laufey_backend_common)
  add_test(NAME laufey_devtools_windows_test COMMAND laufey_devtools_windows_test)

  # DevTools closed while a WebKitGTK open may still be answered stay closed
  # (laufey_inspector_close_guard.h).
  add_executable(laufey_inspector_close_guard_test tests/inspector_close_guard_test.cc)
  target_link_libraries(laufey_inspector_close_guard_test PRIVATE laufey_backend_common)
  add_test(NAME laufey_inspector_close_guard_test COMMAND laufey_inspector_close_guard_test)

  # The count in a stream ack the page posts (laufey_stream_ack.h).
  add_executable(laufey_stream_ack_test tests/stream_ack_test.cc)
  target_link_libraries(laufey_stream_ack_test PRIVATE laufey_backend_common)
  add_test(NAME laufey_stream_ack_test COMMAND laufey_stream_ack_test)

  # CEF's evaluations waiting for a result (laufey_pending_evals.h): settled
  # only by the browser the script was sent to.
  add_executable(laufey_pending_evals_test tests/pending_evals_test.cc)
  target_link_libraries(laufey_pending_evals_test PRIVATE
    laufey_backend_common
    Threads::Threads
  )
  add_test(NAME laufey_pending_evals_test COMMAND laufey_pending_evals_test)

  # The calling document's origin and the launch file's bridge pin.
  add_executable(laufey_bridge_origin_test tests/bridge_origin_test.cc)
  target_link_libraries(laufey_bridge_origin_test PRIVATE laufey_backend_common)
  add_test(NAME laufey_bridge_origin_test COMMAND laufey_bridge_origin_test)

  # The navigation guard (API 48): what a window's top-level frame may load,
  # the allowed-origin entries and the open-external capture.
  add_executable(laufey_navigation_guard_test tests/navigation_guard_test.cc)
  target_link_libraries(laufey_navigation_guard_test PRIVATE
    laufey_backend_common
  )
  add_test(NAME laufey_navigation_guard_test
           COMMAND laufey_navigation_guard_test)

  # Microphone and camera requests (API 53): the launch file's grant, who
  # may capture, and the requests waiting for the runtime.
  add_executable(laufey_media_capture_test tests/media_capture_test.cc)
  target_link_libraries(laufey_media_capture_test PRIVATE laufey_backend_common)
  add_test(NAME laufey_media_capture_test COMMAND laufey_media_capture_test)

  # Page-triggered downloads: the proposed file name, the origins and prompt
  # budget, the save-dialog request.
  add_executable(laufey_downloads_test tests/downloads_test.cc)
  target_link_libraries(laufey_downloads_test PRIVATE laufey_backend_common)
  add_test(NAME laufey_downloads_test COMMAND laufey_downloads_test)

  # Overlay windows, the activation policy and speech (API 50; no OS).
  add_executable(laufey_overlay_test tests/overlay_test.cc)
  target_link_libraries(laufey_overlay_test PRIVATE laufey_backend_common)
  add_test(NAME laufey_overlay_test COMMAND laufey_overlay_test)

  # Message dialogs (API 54): the options, the ids, exactly-once results.
  add_executable(laufey_message_dialog_test tests/message_dialog_test.cc)
  target_link_libraries(laufey_message_dialog_test PRIVATE laufey_backend_common)
  add_test(NAME laufey_message_dialog_test COMMAND laufey_message_dialog_test)

  # Will-navigate (API 56): reported navigations decided exactly once, and
  # the embedder / re-issue tokens.
  add_executable(laufey_will_navigate_test tests/will_navigate_test.cc)
  target_link_libraries(laufey_will_navigate_test PRIVATE laufey_backend_common)
  add_test(NAME laufey_will_navigate_test COMMAND laufey_will_navigate_test)

  # Title visibility and toolbar style (API 57): the accepted combinations
  # and the NSWindow chrome each gives (no OS API).
  add_executable(laufey_title_options_test tests/title_options_test.cc)
  target_link_libraries(laufey_title_options_test PRIVATE laufey_backend_common)
  add_test(NAME laufey_title_options_test COMMAND laufey_title_options_test)

  # The dock progress bar (API 61): the arguments made safe (no OS API).
  add_executable(laufey_dock_progress_test tests/dock_progress_test.cc)
  target_link_libraries(laufey_dock_progress_test PRIVATE laufey_backend_common)
  add_test(NAME laufey_dock_progress_test COMMAND laufey_dock_progress_test)

  # The default browser (API 65): the status document, the .desktop
  # MimeType check, the Settings URI, the ABI wrappers' argument checks (no
  # OS API).
  add_executable(laufey_default_browser_test tests/default_browser_test.cc)
  target_link_libraries(laufey_default_browser_test PRIVATE
    laufey_backend_common)
  add_test(NAME laufey_default_browser_test
    COMMAND laufey_default_browser_test)

  # The dock badge as Windows' taskbar overlay: what is drawn for a badge,
  # the disc's pixels, the small-buttons rule (no OS API), and on Windows
  # the icon GDI draws.
  add_executable(laufey_dock_badge_test tests/dock_badge_test.cc)
  target_link_libraries(laufey_dock_badge_test PRIVATE laufey_backend_common)
  add_test(NAME laufey_dock_badge_test COMMAND laufey_dock_badge_test)

  # Backdrop options (API 62): the vibrancy state, the corner radius clamped
  # to the window and the Windows corner preference (no OS API).
  add_executable(laufey_backdrop_options_test tests/backdrop_options_test.cc)
  target_link_libraries(laufey_backdrop_options_test PRIVATE laufey_backend_common)
  add_test(NAME laufey_backdrop_options_test COMMAND laufey_backdrop_options_test)

  add_executable(laufey_accessibility_test tests/accessibility_test.cc)
  target_link_libraries(laufey_accessibility_test PRIVATE laufey_backend_common)
  add_test(NAME laufey_accessibility_test COMMAND laufey_accessibility_test)

  # Child web views (API 58): options, URL / partition rules, event JSON,
  # the evaluate envelope and the registry (no OS API).
  add_executable(laufey_webview_test tests/webview_test.cc)
  target_link_libraries(laufey_webview_test PRIVATE laufey_backend_common)
  add_test(NAME laufey_webview_test COMMAND laufey_webview_test)

  # Clearing a partition's browsing data (API 65): the arguments, the
  # exactly-once completion and the Chromium profile entries (no OS API).
  add_executable(laufey_webview_clear_test tests/webview_clear_test.cc)
  target_link_libraries(laufey_webview_clear_test PRIVATE laufey_backend_common)
  add_test(NAME laufey_webview_clear_test COMMAND laufey_webview_clear_test)

  # Content blocking (API 66): Safari content-blocker rule lists parsed and
  # evaluated by laufey's own matcher, the url-filter subset, the registry
  # of installed lists (no OS API).
  add_executable(laufey_content_rules_test tests/content_rules_test.cc)
  target_link_libraries(laufey_content_rules_test PRIVATE laufey_backend_common)
  add_test(NAME laufey_content_rules_test COMMAND laufey_content_rules_test)

  # The autofill hook's engine-independent half (API 67): the script's
  # messages, the event documents, the answers checked against their event,
  # one answer per event, dropping (no OS API).
  add_executable(laufey_autofill_test tests/autofill_test.cc)
  target_link_libraries(laufey_autofill_test PRIVATE
    laufey_backend_common
    Threads::Threads
  )
  add_test(NAME laufey_autofill_test COMMAND laufey_autofill_test)

  # FedCM's browser role without an engine (laufey_fedcm.h): request
  # validation, URLs and eTLD+1, the fetch pipeline over a fake HTTP client
  # (headers, credentials, Origin, redirects, CORS, caps, same-origin
  # endpoints, the well-known file, hints), the host's answers and the
  # random rejection delay.
  add_executable(laufey_fedcm_test tests/fedcm_test.cc)
  target_link_libraries(laufey_fedcm_test PRIVATE
    laufey_backend_common
    Threads::Threads
  )
  add_test(NAME laufey_fedcm_test COMMAND laufey_fedcm_test)

  add_executable(laufey_quit_request_test tests/quit_request_test.cc)
  target_link_libraries(laufey_quit_request_test PRIVATE laufey_backend_common)
  add_test(NAME laufey_quit_request_test COMMAND laufey_quit_request_test)

  # The share sheet's request parsing (API 49; no OS).
  add_executable(laufey_share_test tests/share_test.cc)
  target_link_libraries(laufey_share_test PRIVATE laufey_backend_common)
  add_test(NAME laufey_share_test COMMAND laufey_share_test)

  # User activities (API 49): the activity, its JSON, the held dispatch.
  add_executable(laufey_user_activity_test tests/user_activity_test.cc)
  target_link_libraries(laufey_user_activity_test PRIVATE laufey_backend_common)
  add_test(NAME laufey_user_activity_test COMMAND laufey_user_activity_test)

  # CEF: a custom-scheme document's body held for its commit.
  add_executable(laufey_cef_commit_gate_test tests/cef_commit_gate_test.cc)
  target_link_libraries(laufey_cef_commit_gate_test PRIVATE
    laufey_backend_common
    Threads::Threads
  )
  add_test(NAME laufey_cef_commit_gate_test COMMAND laufey_cef_commit_gate_test)

  # CEF: the live-window table, the drain before CefShutdown and the creation
  # gate the loop's end closes.
  add_executable(laufey_cef_window_drain_test tests/cef_window_drain_test.cc)
  target_link_libraries(laufey_cef_window_drain_test PRIVATE
    laufey_backend_common
  )
  add_test(NAME laufey_cef_window_drain_test COMMAND laufey_cef_window_drain_test)

  # A host's shutdown steps and the line a slow one prints.
  add_executable(laufey_shutdown_phases_test tests/shutdown_phases_test.cc)
  target_link_libraries(laufey_shutdown_phases_test PRIVATE
    laufey_backend_common
  )
  add_test(NAME laufey_shutdown_phases_test COMMAND laufey_shutdown_phases_test)

  # CEF's profile LevelDB LOCK probe and the helper-process wait.
  add_executable(laufey_cef_profile_lock_test tests/cef_profile_lock_test.cc)
  target_link_libraries(laufey_cef_profile_lock_test PRIVATE
    laufey_backend_common
  )
  add_test(NAME laufey_cef_profile_lock_test
           COMMAND laufey_cef_profile_lock_test)

  # Writes (and removes) a laufey-launch.json next to the test binary.
  add_executable(laufey_launch_config_test tests/launch_config_test.cc)
  target_link_libraries(laufey_launch_config_test PRIVATE
    laufey_backend_common
  )
  add_test(NAME laufey_launch_config_test
           COMMAND laufey_launch_config_test)

  # The host's own command line: laufey's options, the "--" terminator and
  # the deep-link switch filter.
  add_executable(laufey_launch_args_test tests/launch_args_test.cc)
  target_link_libraries(laufey_launch_args_test PRIVATE
    laufey_backend_common
  )
  add_test(NAME laufey_launch_args_test
           COMMAND laufey_launch_args_test)

  # The CEF Linux sandbox decision (and, on Linux, the user-namespace probe).
  add_executable(laufey_cef_sandbox_test tests/cef_sandbox_test.cc)
  target_link_libraries(laufey_cef_sandbox_test PRIVATE
    laufey_backend_common
  )
  add_test(NAME laufey_cef_sandbox_test COMMAND laufey_cef_sandbox_test)

  # The CEF host's network-quiet defaults (features, GAIA origin, Hunspell).
  add_executable(laufey_cef_network_quiet_test tests/cef_network_quiet_test.cc)
  target_link_libraries(laufey_cef_network_quiet_test PRIVATE
    laufey_backend_common
  )
  add_test(NAME laufey_cef_network_quiet_test
           COMMAND laufey_cef_network_quiet_test)

  # Takes (and releases) real single-instance locks under per-run app ids.
  add_executable(laufey_single_instance_test tests/single_instance_test.cc)
  target_link_libraries(laufey_single_instance_test PRIVATE
    laufey_backend_common
  )
  add_test(NAME laufey_single_instance_test
           COMMAND laufey_single_instance_test)

  # The Windows jump list's portable half: the menu's flattening, the task's
  # argument and its quoting, routing a forwarded task launch to the click.
  add_executable(laufey_jump_list_test tests/jump_list_test.cc)
  target_link_libraries(laufey_jump_list_test PRIVATE
    laufey_backend_common
  )
  add_test(NAME laufey_jump_list_test COMMAND laufey_jump_list_test)

  # Passkey options parser, envelopes and ceremony lifecycle (no OS API).
  add_executable(laufey_passkey_test tests/passkey_test.cc)
  target_link_libraries(laufey_passkey_test PRIVATE
    laufey_backend_common
    Threads::Threads
  )
  add_test(NAME laufey_passkey_test COMMAND laufey_passkey_test)

  # Which document a top-frame message came from on WebKitGTK: the committed
  # origin, calls held while a navigation is pending.
  add_executable(laufey_committed_origin_test tests/committed_origin_test.cc)
  target_link_libraries(laufey_committed_origin_test PRIVATE
    laufey_backend_common
  )
  add_test(NAME laufey_committed_origin_test COMMAND laufey_committed_origin_test)

  # The web view WebAuthn bridge's browser checks: RP ID / Public Suffix
  # rules, clientDataJSON, secure context and frame decisions, DOMException
  # mapping, the parser's RP ID rule (no engine, no OS API).
  add_executable(laufey_webauthn_bridge_test tests/webauthn_bridge_test.cc)
  target_link_libraries(laufey_webauthn_bridge_test PRIVATE
    laufey_backend_common
    Threads::Threads
  )
  add_test(NAME laufey_webauthn_bridge_test COMMAND laufey_webauthn_bridge_test)

  # One view's WebAuthn bridge, the half the WKWebView and WebView2 back ends
  # share (laufey_webauthn_session.h), and the OS-authenticator answers
  # (CBOR attestation objects, OS-serialized clientDataJSON).
  add_executable(laufey_webauthn_session_test tests/webauthn_session_test.cc)
  target_link_libraries(laufey_webauthn_session_test PRIVATE
    laufey_backend_common
    Threads::Threads
  )
  add_test(NAME laufey_webauthn_session_test
           COMMAND laufey_webauthn_session_test)

  # The platform authenticator's engine-independent half
  # (laufey_platform_authenticator.h): tags, polkit action ids, key names,
  # COSE and DER encodings, the OS answers mapped, the ABI's argument checks.
  add_executable(laufey_platform_authenticator_test
                 tests/platform_authenticator_test.cc)
  target_link_libraries(laufey_platform_authenticator_test PRIVATE
    laufey_backend_common
    Threads::Threads
  )
  add_test(NAME laufey_platform_authenticator_test
           COMMAND laufey_platform_authenticator_test)

  if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    # Linux security keys (passkey_linux.cc): the pure parts here; whole
    # ceremonies against liblaufey_webauthn.so's virtual key when
    # LAUFEY_TEST_WEBAUTHN_LIBRARY names one built with `virt-test`.
    add_executable(laufey_passkey_linux_test tests/passkey_linux_test.cc)
    target_link_libraries(laufey_passkey_linux_test PRIVATE
      laufey_backend_common
      Threads::Threads
    )
    add_test(NAME laufey_passkey_linux_test COMMAND laufey_passkey_linux_test)
  endif()

  # The rendezvous behind the synchronous UI-thread calls (laufey_sync_call.h)
  # under load; the `tsan` CI job also runs it under ThreadSanitizer.
  add_executable(laufey_sync_call_test tests/sync_call_test.cc)
  target_link_libraries(laufey_sync_call_test PRIVATE
    laufey_backend_common
    Threads::Threads
  )
  add_test(NAME laufey_sync_call_test COMMAND laufey_sync_call_test)
  set_tests_properties(laufey_sync_call_test PROPERTIES TIMEOUT 300)

  # Window-state bookkeeping: state diffing, size constraints, normal-bounds
  # settling, screen matching and the app-lifetime flags (no OS API).
  add_executable(laufey_window_state_test tests/window_state_test.cc)
  target_link_libraries(laufey_window_state_test PRIVATE
    laufey_backend_common
  )
  add_test(NAME laufey_window_state_test COMMAND laufey_window_state_test)

  # Drag-and-drop dispatch, drag-out path checks, the file dialog slot and
  # option copying, file URIs, CF_HTML and clipboard format lists (no OS API).
  add_executable(laufey_io_test tests/io_test.cc)
  target_link_libraries(laufey_io_test PRIVATE laufey_backend_common)
  add_test(NAME laufey_io_test COMMAND laufey_io_test)

  # The native check on URLs the page asks the reserved open-external call
  # to open (laufey_external_links.h): string fixtures only.
  add_executable(laufey_external_links_test tests/external_links_test.cc)
  target_link_libraries(laufey_external_links_test PRIVATE laufey_backend_common)
  add_test(NAME laufey_external_links_test COMMAND laufey_external_links_test)

  # UTF-8 for text from a JavaScript engine: JSON \u escapes (surrogate
  # pairs, unpaired surrogates) and, on Windows, WideToUtf8 (no OS API
  # elsewhere).
  add_executable(laufey_utf8_test tests/utf8_test.cc)
  target_link_libraries(laufey_utf8_test PRIVATE laufey_backend_common)
  add_test(NAME laufey_utf8_test COMMAND laufey_utf8_test)

  # Accelerator parsing, the shortcut registry (with a fake OS side) and the
  # autostart entry format (no OS API).
  add_executable(laufey_system_test tests/system_test.cc)
  target_link_libraries(laufey_system_test PRIVATE laufey_backend_common)
  add_test(NAME laufey_system_test COMMAND laufey_system_test)

  # Menu template parsing and accelerators, the context-menu session, and
  # the notification core over a fake platform (no OS API).
  add_executable(laufey_menu_notifications_test
                 tests/menu_notifications_test.cc)
  target_link_libraries(laufey_menu_notifications_test PRIVATE
    laufey_backend_common
    Threads::Threads
  )
  add_test(NAME laufey_menu_notifications_test
           COMMAND laufey_menu_notifications_test)

  # Linux: a library the host loads after main() starts (the runtime) gets
  # the process's argc and argv in its .init_array functions; the host must
  # never change argv (CopyArgvWithoutDBusActivationArg). The probe library
  # reads argv there as Deno's does; the control copy is for the test's
  # negative control.
  if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    foreach(probe laufey_argv_probe laufey_argv_probe_control)
      add_library(${probe} MODULE tests/argv_probe_lib.cc)
    endforeach()
    add_executable(laufey_argv_init_array_test tests/argv_init_array_test.cc)
    target_link_libraries(laufey_argv_init_array_test PRIVATE
      laufey_backend_common
      ${CMAKE_DL_LIBS}
    )
    target_compile_definitions(laufey_argv_init_array_test PRIVATE
      LAUFEY_ARGV_PROBE_LIB="$<TARGET_FILE:laufey_argv_probe>"
      LAUFEY_ARGV_PROBE_CONTROL_LIB="$<TARGET_FILE:laufey_argv_probe_control>"
    )
    add_dependencies(laufey_argv_init_array_test
      laufey_argv_probe laufey_argv_probe_control)
    add_test(NAME laufey_argv_init_array_test
             COMMAND laufey_argv_init_array_test
                     --x --laufey-dbus-activated --y)
  endif()

  # UI-thread task dispatch (the delivery guarantee, over a fake queue) and
  # the auth session core: argument validation, the one-session slot and
  # the exactly-once result (no OS API).
  add_executable(laufey_auth_main_thread_test
                 tests/auth_main_thread_test.cc)
  target_link_libraries(laufey_auth_main_thread_test PRIVATE
    laufey_backend_common
    Threads::Threads
  )
  add_test(NAME laufey_auth_main_thread_test
           COMMAND laufey_auth_main_thread_test)

  # The decisions made from a platform-features probe: the cookie store,
  # the tray reason, the JSON (no bus).
  add_executable(laufey_platform_features_test tests/platform_features_test.cc)
  target_link_libraries(laufey_platform_features_test PRIVATE
    laufey_backend_common
  )
  add_test(NAME laufey_platform_features_test
           COMMAND laufey_platform_features_test)

  # Title bar preferences: the layout parser, the merge of the sources, the
  # JSON; macOS / Windows: the OS's answer (no bus).
  add_executable(laufey_title_bar_test tests/title_bar_test.cc)
  target_link_libraries(laufey_title_bar_test PRIVATE laufey_backend_common)
  add_test(NAME laufey_title_bar_test COMMAND laufey_title_bar_test)

  if(UNIX AND NOT APPLE)
    # Title bar preferences against a mock xdg-desktop-portal Settings and
    # GSettings' memory backend: the portal wins, SettingChanged is followed
    # live (GTestDBus; skipped without dbus-daemon / glib-compile-schemas).
    add_executable(laufey_title_bar_dbus_test tests/title_bar_dbus_test.cc)
    target_link_libraries(laufey_title_bar_dbus_test PRIVATE
      laufey_backend_common
    )
    add_test(NAME laufey_title_bar_dbus_test
             COMMAND laufey_title_bar_dbus_test)
    set_tests_properties(laufey_title_bar_dbus_test PROPERTIES
                         SKIP_RETURN_CODE 77
                         ENVIRONMENT "G_DEBUG=fatal-criticals")

    # File dialogs through xdg-desktop-portal's FileChooser against a mock
    # portal (GTestDBus) and GTK's chooser as the fallback, on a private Xvfb
    # (skipped without dbus-daemon / Xvfb).
    add_executable(laufey_file_chooser_dbus_test
                   tests/file_chooser_dbus_test.cc)
    target_link_libraries(laufey_file_chooser_dbus_test PRIVATE
      laufey_backend_common
      Threads::Threads
    )
    add_test(NAME laufey_file_chooser_dbus_test
             COMMAND laufey_file_chooser_dbus_test)
    set_tests_properties(laufey_file_chooser_dbus_test PROPERTIES
                         SKIP_RETURN_CODE 77)

    # The secure store: no provider, KWallet without the Secret Service, a
    # provider that never answers, a locked keyring (refused, never "not
    # found"), and a real gnome-keyring-daemon round trip on a private bus
    # (GTestDBus; skipped without dbus-daemon / libsecret).
    add_executable(laufey_secret_store_dbus_test
                   tests/secret_store_dbus_test.cc)
    target_link_libraries(laufey_secret_store_dbus_test PRIVATE
      laufey_backend_common
      Threads::Threads
    )
    add_test(NAME laufey_secret_store_dbus_test
             COMMAND laufey_secret_store_dbus_test)
    set_tests_properties(laufey_secret_store_dbus_test PROPERTIES
                         SKIP_RETURN_CODE 77)

    # The platform authenticator on Linux: polkit's CheckAuthorization
    # against a mock authority on a private bus (GTestDBus; skipped without
    # dbus-daemon), and software keys in an in-memory store through
    # liblaufey_webauthn.so when LAUFEY_TEST_WEBAUTHN_LIBRARY names one.
    add_executable(laufey_platform_authenticator_linux_test
                   tests/platform_authenticator_linux_test.cc)
    target_link_libraries(laufey_platform_authenticator_linux_test PRIVATE
      laufey_backend_common
      Threads::Threads
    )
    add_test(NAME laufey_platform_authenticator_linux_test
             COMMAND laufey_platform_authenticator_linux_test)
    set_tests_properties(laufey_platform_authenticator_linux_test PROPERTIES
                         SKIP_RETURN_CODE 77)

    # The Linux platform-features probe against mock services (a tray
    # watcher that comes and goes, a locked / unlocked Secret Service, the
    # portal versions) on a private D-Bus session bus (GTestDBus; skipped
    # without dbus-daemon).
    add_executable(laufey_platform_features_dbus_test
                   tests/platform_features_dbus_test.cc)
    target_link_libraries(laufey_platform_features_dbus_test PRIVATE
      laufey_backend_common
    )
    add_test(NAME laufey_platform_features_dbus_test
             COMMAND laufey_platform_features_dbus_test)
    # A GLib critical (the watcher subscription made off the thread that
    # runs the default main context, for one) fails the test.
    set_tests_properties(laufey_platform_features_dbus_test PROPERTIES
                         SKIP_RETURN_CODE 77
                         ENVIRONMENT "G_DEBUG=fatal-criticals")

    # Whether a CEF profile's cookie database holds cookies encrypted with
    # the OS key (v11 rows), read with the system SQLite (skipped without
    # libsqlite3).
    add_executable(laufey_cookie_db_test tests/cookie_db_test.cc)
    target_include_directories(laufey_cookie_db_test PRIVATE
      ${CMAKE_CURRENT_SOURCE_DIR}/src
    )
    target_link_libraries(laufey_cookie_db_test PRIVATE
      laufey_backend_common
    )
    add_test(NAME laufey_cookie_db_test COMMAND laufey_cookie_db_test)
    set_tests_properties(laufey_cookie_db_test PROPERTIES
                         SKIP_RETURN_CODE 77)

    # The freedesktop notification client against a mock server on a
    # private D-Bus session bus (GTestDBus; skipped without dbus-daemon).
    add_executable(laufey_notifications_dbus_test
                   tests/notifications_dbus_test.cc)
    target_link_libraries(laufey_notifications_dbus_test PRIVATE
      laufey_backend_common
    )
    add_test(NAME laufey_notifications_dbus_test
             COMMAND laufey_notifications_dbus_test)

    # The portal transport, D-Bus activation (org.freedesktop.Application
    # on the app's name), scheduled launches and systemd user timers
    # against a mock notification server, xdg-desktop-portal and systemd
    # user manager (GTestDBus; skipped without dbus-daemon).
    add_executable(laufey_notifications_portal_dbus_test
                   tests/notifications_portal_dbus_test.cc)
    target_link_libraries(laufey_notifications_portal_dbus_test PRIVATE
      laufey_backend_common
    )
    add_test(NAME laufey_notifications_portal_dbus_test
             COMMAND laufey_notifications_portal_dbus_test)
    set_tests_properties(laufey_notifications_portal_dbus_test PROPERTIES
                         SKIP_RETURN_CODE 77)

    # What is sent and reported follows the server's GetCapabilities (no
    # "actions", "body-markup"), and the facts' reasons (GTestDBus).
    add_executable(laufey_notifications_caps_dbus_test
                   tests/notifications_caps_dbus_test.cc)
    target_link_libraries(laufey_notifications_caps_dbus_test PRIVATE
      laufey_backend_common
    )
    add_test(NAME laufey_notifications_caps_dbus_test
             COMMAND laufey_notifications_caps_dbus_test)
    set_tests_properties(laufey_notifications_caps_dbus_test PROPERTIES
                         SKIP_RETURN_CODE 77)

    # The launcher badge (com.canonical.Unity.LauncherEntry) against a mock
    # dock (GTestDBus; skipped without dbus-daemon).
    add_executable(laufey_launcher_entry_dbus_test
                   tests/launcher_entry_dbus_test.cc)
    target_link_libraries(laufey_launcher_entry_dbus_test PRIVATE
      laufey_backend_common
    )
    add_test(NAME laufey_launcher_entry_dbus_test
             COMMAND laufey_launcher_entry_dbus_test)
    set_tests_properties(laufey_launcher_entry_dbus_test PROPERTIES
                         SKIP_RETURN_CODE 77)

    # The WebKitGTK custom-scheme response body: writes never block, a
    # pollable reader on a GMainContext, the queued-bytes cap, a reader that
    # went away (no WebKit).
    add_executable(laufey_scheme_body_stream_test
                   tests/scheme_body_stream_test.cc)
    target_link_libraries(laufey_scheme_body_stream_test PRIVATE
      laufey_backend_common
      Threads::Threads
    )
    add_test(NAME laufey_scheme_body_stream_test
             COMMAND laufey_scheme_body_stream_test)
    set_tests_properties(laufey_notifications_dbus_test PROPERTIES
                         SKIP_RETURN_CODE 77)
    # The stand-in notification server the Linux native e2e runs
    # (scripts/native-e2e-run.sh --menus-notifications).
    add_executable(laufey_mock_notification_server
                   tests/mock_notification_server.cc)
    target_link_libraries(laufey_mock_notification_server PRIVATE
      ${LAUFEY_COMMON_GTK_LIBRARIES}
    )
    target_include_directories(laufey_mock_notification_server PRIVATE
      ${LAUFEY_COMMON_GTK_INCLUDE_DIRS}
    )

    # The XDND drag source the Linux native e2e drags real files out of
    # with xdotool (scripts/native-e2e-run.sh --io).
    # (backend-common: laufey_gtk.h, and in a GTK 4 build the X11 window
    # calls that place it.)
    add_executable(laufey_xdnd_source tests/xdnd_source.cc)
    target_link_libraries(laufey_xdnd_source PRIVATE
      laufey_backend_common
    )

    # The GlobalShortcuts portal client against a mock portal on a private
    # D-Bus session bus (GTestDBus; skipped when dbus-daemon is missing).
    add_executable(laufey_shortcuts_portal_test
                   tests/shortcuts_portal_test.cc)
    target_link_libraries(laufey_shortcuts_portal_test PRIVATE
      laufey_backend_common
    )
    add_test(NAME laufey_shortcuts_portal_test
             COMMAND laufey_shortcuts_portal_test)
    set_tests_properties(laufey_shortcuts_portal_test PROPERTIES
                         SKIP_RETURN_CODE 77)

    # Quitting ends the GTK dialogs as a cancel, from the UI thread or
    # another one, nested ones too, and none is shown once quitting (private
    # Xvfb; skipped without it).
    add_executable(laufey_dialog_quit_test tests/dialog_quit_test.cc)
    target_link_libraries(laufey_dialog_quit_test PRIVATE
      laufey_backend_common
      Threads::Threads
    )
    add_test(NAME laufey_dialog_quit_test COMMAND laufey_dialog_quit_test)
    set_tests_properties(laufey_dialog_quit_test PROPERTIES
                         SKIP_RETURN_CODE 77)

    # A non-resizable window keeps the size it is given (it snapped to its
    # 800x600 default), and still takes a new one (private Xvfb; skipped
    # without it).
    add_executable(laufey_window_size_linux_test
                   tests/window_size_linux_test.cc)
    target_link_libraries(laufey_window_size_linux_test PRIVATE
      laufey_backend_common
    )
    add_test(NAME laufey_window_size_linux_test
             COMMAND laufey_window_size_linux_test)
    set_tests_properties(laufey_window_size_linux_test PROPERTIES
                         SKIP_RETURN_CODE 77
                         ENVIRONMENT "G_DEBUG=fatal-criticals")

    # SIGTERM / SIGINT / SIGHUP: the first quits through the callback on
    # the loop's thread, a second takes the default action.
    add_executable(laufey_termination_signals_test
                   tests/termination_signals_test.cc)
    target_link_libraries(laufey_termination_signals_test PRIVATE
      laufey_backend_common
      Threads::Threads
    )
    add_test(NAME laufey_termination_signals_test
             COMMAND laufey_termination_signals_test)

    # The UI-thread exit guard: exit() from another thread parks the UI
    # thread before the libraries' destructors run.
    # The "late" case's library: exit-time teardown registered after the
    # guard, and an exit() called from a library, as the runtime's is.
    add_library(laufey_exit_guard_late_lib MODULE
                tests/exit_guard_late_lib.cc)
    add_executable(laufey_exit_guard_test tests/exit_guard_test.cc)
    target_link_libraries(laufey_exit_guard_test PRIVATE
      laufey_backend_common
      ${CMAKE_DL_LIBS}
    )
    target_compile_definitions(laufey_exit_guard_test PRIVATE
      LAUFEY_EXIT_GUARD_LATE_LIB="$<TARGET_FILE:laufey_exit_guard_late_lib>"
    )
    add_dependencies(laufey_exit_guard_test laufey_exit_guard_late_lib)
    add_test(NAME laufey_exit_guard_test COMMAND laufey_exit_guard_test)

    # The clipboard through ext-data-control against the session's own
    # compositor (skipped outside a Wayland session with data-control).
    add_executable(laufey_clipboard_wayland_test
                   tests/clipboard_wayland_test.cc)
    target_link_libraries(laufey_clipboard_wayland_test PRIVATE
      laufey_backend_common
    )
    add_test(NAME laufey_clipboard_wayland_test
             COMMAND laufey_clipboard_wayland_test)
    set_tests_properties(laufey_clipboard_wayland_test PROPERTIES
                         SKIP_RETURN_CODE 77)

    # The X11 CLIPBOARD client (the mutter path) against a private Xvfb,
    # with a second X client in the test (skipped without Xvfb).
    add_executable(laufey_clipboard_x11_test tests/clipboard_x11_test.cc)
    target_link_libraries(laufey_clipboard_x11_test PRIVATE
      laufey_backend_common
      Threads::Threads
    )
    add_test(NAME laufey_clipboard_x11_test
             COMMAND laufey_clipboard_x11_test)
    set_tests_properties(laufey_clipboard_x11_test PROPERTIES
                         SKIP_RETURN_CODE 77)

    # KWin's blur (laufey_window_blur.h) against a compositor of the test's
    # own (libwayland-server) and a private Xvfb standing in for KWin.
    pkg_check_modules(LAUFEY_TEST_WAYLAND_SERVER wayland-server)
    if(LAUFEY_TEST_WAYLAND_SERVER_FOUND)
      add_executable(laufey_window_blur_test tests/window_blur_test.cc)
      target_include_directories(laufey_window_blur_test PRIVATE
        ${LAUFEY_TEST_WAYLAND_SERVER_INCLUDE_DIRS})
      target_link_libraries(laufey_window_blur_test PRIVATE
        laufey_backend_common
        ${LAUFEY_TEST_WAYLAND_SERVER_LIBRARIES}
        Threads::Threads
      )
      add_test(NAME laufey_window_blur_test COMMAND laufey_window_blur_test)
      set_tests_properties(laufey_window_blur_test PROPERTIES
                           SKIP_RETURN_CODE 77)
    endif()
  endif()

  if(WIN32)
    # The secure store against the real Credential Manager (and the
    # PasswordVault move); skipped (77) in a logon session without one
    # unless LAUFEY_SECRET_TEST_REQUIRE=1.
    add_executable(laufey_secret_store_win_test
                   tests/secret_store_win_test.cc)
    target_link_libraries(laufey_secret_store_win_test PRIVATE
      laufey_backend_common)
    add_test(NAME laufey_secret_store_win_test
             COMMAND laufey_secret_store_win_test)
    set_tests_properties(laufey_secret_store_win_test PROPERTIES
                         SKIP_RETURN_CODE 77)

    # The platform authenticator on Windows: NCrypt keys (software, and the
    # TPM where there is one), Windows Hello's availability (never a
    # prompt); skipped (77) without the Software Key Storage Provider.
    add_executable(laufey_platform_authenticator_win_test
                   tests/platform_authenticator_win_test.cc)
    target_link_libraries(laufey_platform_authenticator_win_test PRIVATE
      laufey_backend_common)
    add_test(NAME laufey_platform_authenticator_win_test
             COMMAND laufey_platform_authenticator_win_test)
    set_tests_properties(laufey_platform_authenticator_win_test PROPERTIES
                         SKIP_RETURN_CODE 77)

    # The OLE drag source the Windows native e2e drags real files out of
    # with SendInput (scripts/native-e2e-run.sh --io).
    add_executable(laufey_ole_drag_source tests/ole_drag_source.cc)
    target_link_libraries(laufey_ole_drag_source PRIVATE ole32 shell32 user32)
    if(MSVC)
      target_link_options(laufey_ole_drag_source PRIVATE
        /ENTRY:wmainCRTStartup)
    endif()
  endif()

  if(APPLE)
    # ASAuthorization error mapping (synthetic NSErrors, no ceremony).
    add_executable(laufey_passkey_mac_test tests/passkey_mac_test.mm)
    target_link_libraries(laufey_passkey_mac_test PRIVATE
      laufey_backend_common
    )
    target_compile_options(laufey_passkey_mac_test PRIVATE -fobjc-arc)
    add_test(NAME laufey_passkey_mac_test COMMAND laufey_passkey_mac_test)

    # The platform authenticator on macOS: login-keychain software keys
    # (made, used, listed, deleted; the signature verified), the Secure
    # Enclave refused without a keychain access group, LocalAuthentication's
    # availability (never a prompt).
    add_executable(laufey_platform_authenticator_mac_test
                   tests/platform_authenticator_mac_test.mm)
    target_link_libraries(laufey_platform_authenticator_mac_test PRIVATE
      laufey_backend_common
    )
    target_compile_options(laufey_platform_authenticator_mac_test PRIVATE
                           -fobjc-arc)
    add_test(NAME laufey_platform_authenticator_mac_test
             COMMAND laufey_platform_authenticator_mac_test)
    set_tests_properties(laufey_platform_authenticator_mac_test PROPERTIES
                         SKIP_RETURN_CODE 77)

    # The Close Window item the app menus get (no window, no app run).
    add_executable(laufey_menu_close_mac_test tests/menu_close_mac_test.mm)
    target_link_libraries(laufey_menu_close_mac_test PRIVATE
      laufey_backend_common "-framework Cocoa")
    target_compile_options(laufey_menu_close_mac_test PRIVATE -fobjc-arc)
    add_test(NAME laufey_menu_close_mac_test
             COMMAND laufey_menu_close_mac_test)

    # Opened URLs (application:openURLs:): every scheme passes through,
    # deep links, a default browser's http(s) links and file: URLs alike,
    # and a cold start's are held for the handler.
    add_executable(laufey_open_url_mac_test tests/open_url_mac_test.mm)
    target_link_libraries(laufey_open_url_mac_test PRIVATE
      laufey_backend_common)
    target_compile_options(laufey_open_url_mac_test PRIVATE -fobjc-arc)
    add_test(NAME laufey_open_url_mac_test COMMAND laufey_open_url_mac_test)

    # A window hidden by keeping it ordered in, invisible (an unthrottled
    # window on the WebView backend), and restored exactly.
    add_executable(laufey_hidden_window_mac_test
                   tests/hidden_window_mac_test.mm)
    target_link_libraries(laufey_hidden_window_mac_test PRIVATE
      laufey_backend_common "-framework Cocoa")
    target_compile_options(laufey_hidden_window_mac_test PRIVATE -fobjc-arc)
    add_test(NAME laufey_hidden_window_mac_test
             COMMAND laufey_hidden_window_mac_test)

    # The custom traffic-light position: the close button's top-left at
    # (x, y) from the window's top-left under a hidden title bar, kept
    # through resizes, title changes and AppKit's layout passes; reset and a
    # normal title bar keep AppKit's layout.
    add_executable(laufey_traffic_lights_mac_test
                   tests/traffic_lights_mac_test.mm)
    target_link_libraries(laufey_traffic_lights_mac_test PRIVATE
      laufey_backend_common "-framework Cocoa")
    target_compile_options(laufey_traffic_lights_mac_test PRIVATE -fobjc-arc)
    add_test(NAME laufey_traffic_lights_mac_test
             COMMAND laufey_traffic_lights_mac_test)

    # The drag pasteboard's files (the CEF backend's external drops).
    add_executable(laufey_io_mac_test tests/io_mac_test.mm)
    target_link_libraries(laufey_io_mac_test PRIVATE laufey_backend_common)
    target_compile_options(laufey_io_mac_test PRIVATE -fobjc-arc)
    add_test(NAME laufey_io_mac_test COMMAND laufey_io_mac_test)

    # The secure store in the login keychain: round trips, an item another
    # program wrote (never read here, in the way of a store), and that
    # another program can't read this app's items: the reader (a program of
    # its own, prompts off) is refused, and `security find-generic-password
    # -w` doesn't print the secret (LAUFEY_SECRET_TEST_SECURITY_CLI=1: it
    # puts up macOS's prompt on a desktop). Skipped (77) without a usable
    # login keychain unless LAUFEY_SECRET_TEST_REQUIRE=1.
    add_executable(laufey_secret_store_mac_reader
                   tests/secret_store_mac_reader.mm)
    target_link_libraries(laufey_secret_store_mac_reader PRIVATE
      "-framework Foundation" "-framework Security")
    target_compile_options(laufey_secret_store_mac_reader PRIVATE -fobjc-arc)
    add_executable(laufey_secret_store_mac_test
                   tests/secret_store_mac_test.mm)
    target_link_libraries(laufey_secret_store_mac_test PRIVATE
      laufey_backend_common
    )
    target_compile_options(laufey_secret_store_mac_test PRIVATE -fobjc-arc)
    target_compile_definitions(laufey_secret_store_mac_test PRIVATE
      LAUFEY_SECRET_READER="$<TARGET_FILE:laufey_secret_store_mac_reader>")
    add_dependencies(laufey_secret_store_mac_test
                     laufey_secret_store_mac_reader)
    add_test(NAME laufey_secret_store_mac_test
             COMMAND laufey_secret_store_mac_test)
    set_tests_properties(laufey_secret_store_mac_test PROPERTIES
                         SKIP_RETURN_CODE 77 TIMEOUT 120)

    # A CEF app's Safe Storage item of its own (laufey_cef_keychain.h): who
    # gets one, the rename of Chromium's item, OSCrypt's v10, and the one-time
    # migration of a mock-keychain profile into the login keychain (another
    # program is refused the item). Skipped (77) like the secure store test.
    add_executable(laufey_cef_keychain_mac_test
                   tests/cef_keychain_mac_test.mm)
    target_link_libraries(laufey_cef_keychain_mac_test PRIVATE
      laufey_backend_common sqlite3
    )
    target_compile_options(laufey_cef_keychain_mac_test PRIVATE -fobjc-arc)
    target_compile_definitions(laufey_cef_keychain_mac_test PRIVATE
      LAUFEY_SECRET_READER="$<TARGET_FILE:laufey_secret_store_mac_reader>")
    add_dependencies(laufey_cef_keychain_mac_test
                     laufey_secret_store_mac_reader)
    add_test(NAME laufey_cef_keychain_mac_test
             COMMAND laufey_cef_keychain_mac_test)
    set_tests_properties(laufey_cef_keychain_mac_test PROPERTIES
                         SKIP_RETURN_CODE 77 TIMEOUT 120)

    # The interposers reach the SecItem* calls of an image dlopened after
    # launch, as the CEF framework is: the test links the dylib (loaded at
    # launch), dlopens a module that calls SecItemCopyMatching, and checks
    # the renamer saw the query, and that its renamed copy is what ran. It
    # looks up an item that doesn't exist, data-less: nothing is stored.
    add_library(laufey_keychain_interpose_test_image MODULE
                tests/cef_keychain_interpose_image_mac.cc)
    target_link_libraries(laufey_keychain_interpose_test_image PRIVATE
      ${SECURITY_FRAMEWORK} "-framework CoreFoundation")
    add_executable(laufey_keychain_interpose_mac_test
                   tests/cef_keychain_interpose_mac_test.mm)
    target_link_libraries(laufey_keychain_interpose_mac_test PRIVATE
      laufey_keychain_interpose "-framework Foundation" "-framework Security")
    target_compile_options(laufey_keychain_interpose_mac_test PRIVATE
                           -fobjc-arc)
    target_compile_definitions(laufey_keychain_interpose_mac_test PRIVATE
      LAUFEY_INTERPOSE_TEST_IMAGE="$<TARGET_FILE:laufey_keychain_interpose_test_image>")
    set_target_properties(laufey_keychain_interpose_mac_test PROPERTIES
      BUILD_RPATH "$<TARGET_FILE_DIR:laufey_keychain_interpose>")
    add_dependencies(laufey_keychain_interpose_mac_test
                     laufey_keychain_interpose_test_image)
    add_test(NAME laufey_keychain_interpose_mac_test
             COMMAND laufey_keychain_interpose_mac_test)
  endif()
endif()

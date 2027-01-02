// Copyright 2025 Divy Srivastava. All rights reserved. MIT license.

#import <Cocoa/Cocoa.h>
#import <CommonCrypto/CommonDigest.h>
#import <UserNotifications/UserNotifications.h>
#import <WebKit/WebKit.h>

#include "runtime_loader.h"

#import <objc/message.h>
#include "laufey_backend_common.h"
#include "laufey_dock_progress.h"
#include "laufey_quit_request.h"
#include "laufey_media_capture.h"
#include "laufey_will_navigate.h"
#include "laufey_inspector_close_guard.h"
#include "laufey_io.h"
#include "laufey_hidden_window_mac.h"
#include "laufey_message_dialog.h"
#include "laufey_platform_features.h"
#include "laufey_single_instance.h"
#include "laufey_bridge_origin.h"
#include "laufey_downloads.h"
#include "laufey_navigation_guard.h"
#include "laufey_json.h"
#include "laufey_launch_config.h"
#include "laufey_menu.h"
#include "laufey_notifications.h"
#include "laufey_passkey.h"
#include "laufey_auth_session.h"
#include "laufey_scheme_cancel.h"
#include "laufey_scheme_registry.h"
#include "laufey_ui_tasks.h"
#include "laufey_system.h"
#include "laufey_window.h"
#include "laufey_accessibility.h"
#include "laufey_speech_recognition.h"
#include "child_webview_mac.h"
#include "autofill_bridge_mac.h"
#include "fedcm_bridge_mac.h"
#include "webauthn_bridge_mac.h"
#include "init_script.h"
#include "scheme_download.h"

#include <dlfcn.h>

#include <atomic>
#include <iostream>
#include <chrono>
#include <map>
#include <memory>
#include <mutex>

@class LaufeyScriptMessageHandler;
@class LaufeyWindowDelegate;
@class LaufeyUIDelegate;
@class LaufeyNavigationDelegate;

// Defined in main_mac.mm — appends a default Edit submenu (Cut/Copy/Paste/
// Select All/Undo/Redo) to the given menubar if no submenu in the tree
// already exposes -copy:. Cmd+C/V on macOS dispatch via the main menu, so
// this has to be present for them to work at all.
extern void EnsureEditMenu(NSMenu* menubar);

// The app's own application menu (API 56): owned by no window, shown while
// the key window has no menu of its own and while no window is key. Main
// thread only.
static NSMenu* g_app_menu = nil;

// Per-window state
struct MacWindowState {
  uint32_t window_id;
  NSWindow* window;
  WKWebView* webview;
  LaufeyScriptMessageHandler* message_handler;
  LaufeyWindowDelegate* window_delegate;
  id focus_observer;
  id blur_observer;
  id resize_observer;
  id move_observer;
  NSMenu* menu = nil;  // per-window menu (nil = no custom menu)
  LaufeyUIDelegate* ui_delegate;
  LaufeyNavigationDelegate* navigation_delegate;
  id title_observer = nil;  // KVO observer mirroring document.title
  // While click passthrough is active, keep feeding this window's mouse
  // events from the global (other-app) monitors.
  bool click_passthrough_forward = false;
  // Hidden by keeping it ordered in, invisible, rather than ordered out
  // (laufey_hidden_window_mac.h): an unthrottled window that didn't ask for
  // LAUFEY_WINDOW_FLAG_MACOS_HIDDEN_ORDER_OUT.
  bool hide_invisibly = false;
  // OS-attached parent window ID (API 70, 0 = top-level).
  uint32_t parent_window_id = 0;
  // Set once the app explicitly calls SetAlwaysOnTop / SetWindowLevel on this
  // window; until then, an attached child inherits its parent's window level.
  bool has_explicit_level = false;
};

static bool ApplyBackgroundThrottling(WKPreferences* preferences,
                                      int32_t policy);

class WKWebViewBackend : public LaufeyBackend {
 public:
  WKWebViewBackend();
  ~WKWebViewBackend() override;

  void CreateWindow(uint32_t window_id, int width, int height) override;
  void CreateWindowEx(uint32_t window_id, int width, int height,
                      uint32_t flags) override;
  bool CreateChildWindow(uint32_t window_id, uint32_t parent_window_id,
                         int width, int height, uint32_t flags) override;
  void CloseWindow(uint32_t window_id) override;

  void Navigate(uint32_t window_id, const std::string& url) override;
  // Record a scheme the embedder registered; every window created afterwards
  // installs the in-process URL scheme handler for it, next to "app".
  void RegisterSchemeHandler(const std::string& scheme) override;
  void OpenExternalURL(const std::string& url) override;
  void SetTitle(uint32_t window_id, const std::string& title) override;
  void ExecuteJs(uint32_t window_id, const std::string& script,
                 laufey_js_result_fn callback, void* callback_data) override;
  void Quit() override;
  void SetWindowSize(uint32_t window_id, int width, int height) override;
  void GetWindowSize(uint32_t window_id, int* width, int* height) override;
  void GetWindowOuterSize(uint32_t window_id, int* width, int* height) override;
  double GetWindowScaleFactor(uint32_t window_id) override;
  void SetWindowPosition(uint32_t window_id, int x, int y) override;
  void GetWindowPosition(uint32_t window_id, int* x, int* y) override;
  void GetWindowInnerPosition(uint32_t window_id, int* x, int* y) override;
  void SetResizable(uint32_t window_id, bool resizable) override;
  bool IsResizable(uint32_t window_id) override;
  void SetAlwaysOnTop(uint32_t window_id, bool always_on_top) override;
  bool IsAlwaysOnTop(uint32_t window_id) override;
  void SetWindowOpacity(uint32_t window_id, double opacity) override;
  double GetWindowOpacity(uint32_t window_id) override;
  void SetClickPassthrough(uint32_t window_id, bool enabled) override;
  bool IsClickPassthrough(uint32_t window_id) override;
  void SetClickPassthroughForward(uint32_t window_id, bool forward) override;
  bool IsClickPassthroughForward(uint32_t window_id) override;
  uint32_t OverlayCapabilities() override;
  void SetInputRegion(uint32_t window_id,
                      const laufey_common::InputRegion& region) override;
  bool SetVisibleOnAllWorkspaces(uint32_t window_id, bool visible,
                                 bool full_screen) override;
  bool SetWindowLevel(uint32_t window_id, int32_t level) override;
  int32_t GetBackgroundThrottling(uint32_t window_id) override;
  void SetTrayEventHandler(uint32_t tray_id, laufey_tray_event_fn handler,
                           void* user_data) override {
    laufey_common::SetTrayEventHandlerMac(tray_id, handler, user_data);
  }
  uint32_t TrayCapabilities() override {
    return laufey_common::TrayCapabilitiesMac();
  }
  bool PopUpTrayMenu(uint32_t tray_id) override {
    return laufey_common::PopUpTrayMenuMac(tray_id);
  }
  bool IsVisible(uint32_t window_id) override;
  void Show(uint32_t window_id) override;
  void Hide(uint32_t window_id) override;
  void Focus(uint32_t window_id) override;
  bool PostUiTask(void (*task)(void*), void* data) override;
  void SetSecondInstanceHandler(laufey_second_instance_fn handler,
                                void* user_data) override {
    laufey_common::SetSecondInstanceHandler(handler, user_data);
  }

  void InvokeJsCallback(uint32_t window_id, uint64_t callback_id,
                        laufey::ValuePtr args) override;
  void ReleaseJsCallback(uint32_t window_id, uint64_t callback_id) override;
  void RespondToJsCall(uint32_t window_id, uint64_t call_id,
                       laufey::ValuePtr result,
                       laufey::ValuePtr error) override;

  void Run() override;
  void FlushWebStorage() override;

  void SetApplicationMenu(uint32_t window_id, laufey_value_t* menu_template,
                          const laufey_backend_api_t* api,
                          laufey_menu_click_fn on_click,
                          void* on_click_data) override;

  bool SetAppMenu(laufey_value_t* menu_template,
                  const laufey_backend_api_t* api,
                  laufey_menu_click_fn on_click, void* on_click_data) override;

  void ShowContextMenu(uint32_t window_id, int x, int y,
                       laufey_value_t* menu_template,
                       const laufey_backend_api_t* api,
                       laufey_menu_click_fn on_click,
                       void* on_click_data) override;

  void OpenDevTools(uint32_t window_id) override;

  void PrintToPdf(uint32_t window_id, laufey_pdf_result_fn callback,
                  void* callback_data) override;

  int ShowDialog(uint32_t window_id, int dialog_type, const std::string& title,
                 const std::string& message, const std::string& default_value,
                 char** out_input_value) override;

  char* ReadClipboardText() override {
    return laufey_common::ClipboardReadTextMac();
  }
  void WriteClipboardText(const std::string& text) override {
    laufey_common::ClipboardWriteTextMac(text);
  }

  void SetDockBadge(const char* badge_or_null) override;
  void SetDockProgress(double progress, int state) override {
    laufey_common::SetDockProgress(progress, state);
  }
  void BounceDock(int type) override;
  void SetDockMenu(laufey_value_t* menu_template,
                   const laufey_backend_api_t* api,
                   laufey_menu_click_fn on_click, void* on_click_data) override;
  void SetDockVisible(bool visible) override;
  void SetDockReopenHandler(laufey_dock_reopen_fn handler,
                            void* user_data) override;

  void SetOpenUrlHandler(laufey_open_url_fn handler, void* user_data) override;
  bool TestTriggerOpenUrl(const char* url) override;

  uint32_t PasskeyCapabilities() override {
    return laufey_common::PasskeyCapabilitiesMac();
  }
  // The page WebAuthn provider hook (API 63; webauthn_bridge_mac.h).
  void SetWebAuthnProvider(laufey_webauthn_provider_fn handler, void* user_data,
                           uint32_t flags) override {
    laufey_webauthn_mac::SetProvider(handler, user_data, flags);
  }
  int32_t WebAuthnProviderRespond(uint64_t id, const char* json) override {
    return laufey_webauthn_mac::Respond(id, json);
  }
  // The autofill hook (API 67; autofill_bridge_mac.h).
  uint32_t AutofillCapabilities() override {
    return laufey_autofill_mac::Capabilities();
  }
  void SetAutofillHandler(laufey_autofill_fn handler,
                          void* user_data) override {
    laufey_autofill_mac::SetHandler(handler, user_data);
  }
  int32_t AutofillRespond(uint64_t id, const char* json) override {
    return laufey_autofill_mac::Respond(id, json);
  }
  // FedCM, the browser role (API 68; fedcm_bridge_mac.h).
  uint32_t FedcmCapabilities() override {
    return laufey_fedcm_mac::Capabilities();
  }
  void SetFedcmHandler(laufey_fedcm_handler_fn handler,
                       void* user_data) override {
    laufey_fedcm_mac::SetHandler(handler, user_data);
  }
  int32_t FedcmRespond(uint64_t id, const char* json) override {
    return laufey_fedcm_mac::Respond(id, json);
  }
  void Share(uint32_t window_id, const laufey_common::ShareRequest& request,
             laufey_share_fn callback, void* user_data) override;
  void PasskeyRequest(uint32_t window_id, uint32_t kind,
                      const char* options_json,
                      laufey_passkey_result_fn callback,
                      void* user_data) override;

  uint32_t AuthSessionCapabilities() override {
    return laufey_common::AuthSessionCapabilities();
  }
  void AuthSessionStart(uint32_t window_id, const char* url,
                        const char* callback, uint32_t flags,
                        laufey_auth_session_result_fn on_result,
                        void* user_data) override;

  uint32_t CreateTrayIcon() override;
  void DestroyTrayIcon(uint32_t tray_id) override;
  void SetTrayIcon(uint32_t tray_id, const void* png_bytes,
                   size_t len) override;
  void SetTrayTooltip(uint32_t tray_id, const char* tooltip_or_null) override;
  void SetTrayMenu(uint32_t tray_id, laufey_value_t* menu_template,
                   const laufey_backend_api_t* api,
                   laufey_menu_click_fn on_click, void* on_click_data) override;
  void SetTrayClickHandler(uint32_t tray_id, laufey_tray_click_fn handler,
                           void* user_data) override;
  void SetTrayDoubleClickHandler(uint32_t tray_id, laufey_tray_click_fn handler,
                                 void* user_data) override;
  void SetTrayIconDark(uint32_t tray_id, const void* png_bytes,
                       size_t len) override;
  bool GetTrayIconBounds(uint32_t tray_id, int* x, int* y, int* width,
                         int* height) override;

  uint32_t ShowNotification(laufey_value_t* options,
                            const laufey_backend_api_t* api,
                            laufey_notification_event_fn on_event,
                            void* user_data) override;
  void CloseNotification(uint32_t notification_id) override;

  void QueryPermission(int kind, laufey_permission_callback_fn cb,
                       void* user_data) override;
  void RequestPermission(int kind, laufey_permission_callback_fn cb,
                         void* user_data) override;

  // Notifications and menus (API >= 41): backend-common.
  uint32_t NotificationCapabilities() override {
    return laufey_common::NotificationCapabilities();
  }
  void SetNotificationResponseHandler(laufey_notification_response_fn handler,
                                      void* user_data) override {
    laufey_common::SetNotificationResponseHandler(handler, user_data);
  }
  void ListScheduledNotifications(laufey_notification_list_fn cb,
                                  void* user_data) override {
    laufey_common::ListScheduledNotifications(cb, user_data);
  }
  void CancelNotification(const char* tag) override {
    laufey_common::CancelNotification(tag);
  }
  bool TestNotificationRespond(const char* tag,
                               const char* action_id) override {
    return laufey_common::TestNotificationRespond(tag, action_id);
  }
  uint32_t MenuCapabilities() override {
    return LAUFEY_MENU_CAP_APP_MENU | LAUFEY_MENU_CAP_ACCELERATORS |
           LAUFEY_MENU_CAP_CONTEXT_MENU | LAUFEY_MENU_CAP_CONTEXT_CLOSED |
           LAUFEY_MENU_CAP_ICONS | LAUFEY_MENU_CAP_TOOLTIPS |
           LAUFEY_MENU_CAP_DESTRUCTIVE | LAUFEY_MENU_CAP_SNAPSHOT |
           LAUFEY_MENU_CAP_DOCK_MENU;
  }
  std::string MenuSnapshot(int32_t kind, uint32_t id) override {
    return laufey_common::MenuSnapshotMac(kind, id);
  }
  void ShowContextMenuEx(uint32_t window_id, int x, int y,
                         laufey_value_t* menu_template,
                         const laufey_backend_api_t* api,
                         laufey_menu_click_fn on_click, void* on_click_data,
                         laufey_menu_closed_fn on_closed,
                         void* on_closed_data) override;
  bool TestDismissContextMenu() override {
    return laufey_common::DismissOpenContextMenu();
  }
  bool TestTriggerMenuAccelerator(uint32_t window_id,
                                  const char* accelerator) override {
    return laufey_common::TestTriggerMenuAcceleratorMac(window_id, accelerator);
  }

  // Drag and drop, file dialogs, rich clipboard (API >= 39).
  void SetFileDropHandler(laufey_file_drop_fn handler,
                          void* user_data) override {
    laufey_common::SetFileDropHandler(handler, user_data);
  }
  bool TestTriggerFileDrop(uint32_t window_id, int phase, double x, double y,
                           const char* const* paths, size_t count) override;
  void StartFileDrag(uint32_t window_id, const char* const* paths, size_t count,
                     const uint8_t* icon_png, size_t icon_len,
                     laufey_drag_result_fn callback, void* user_data) override;
  uint32_t ShowFileDialog(uint32_t window_id,
                          const laufey_file_dialog_options_t* options,
                          laufey_file_dialog_result_fn callback,
                          void* user_data) override;
  uint32_t ShowMessageDialog(uint32_t window_id,
                             const laufey_message_dialog_options_t* options,
                             laufey_message_dialog_result_fn callback,
                             void* user_data) override;
  bool CancelFileDialog(uint32_t dialog_id) override {
    return laufey_common::CancelFileDialogMac(dialog_id);
  }
  bool TestFileDialogRespond(int action, const char* path) override {
    return laufey_common::TestFileDialogRespondMac(action, path);
  }
  uint32_t ClipboardCapabilities() override {
    return laufey_common::ClipboardCapabilitiesMac();
  }
  char* ReadClipboardHtml() override {
    return laufey_common::ClipboardReadHtmlMac();
  }
  bool WriteClipboardHtml(const std::string& html,
                          const char* text_or_null) override {
    return laufey_common::ClipboardWriteHtmlMac(html, text_or_null);
  }
  uint8_t* ReadClipboardImage(size_t* len_out) override {
    return laufey_common::ClipboardReadImageMac(len_out);
  }
  bool WriteClipboardImage(const uint8_t* png, size_t len) override {
    return laufey_common::ClipboardWriteImageMac(png, len);
  }
  char* ReadClipboardFormats() override {
    return laufey_common::ClipboardReadFormatsMac();
  }
  void SetClipboardChangeHandler(laufey_clipboard_change_fn handler,
                                 void* user_data) override {
    laufey_common::SetClipboardChangeHandler(handler, user_data);
  }

  // Global shortcuts, launch at login, DevTools (API >= 40).
  // The Carbon hot-key platform is installed on first use.
  static void EnsureShortcuts() {
    static std::once_flag once;
    std::call_once(once, [] {
      laufey_common::InstallShortcutPlatform(
          laufey_common::CreateShortcutPlatformMac());
    });
  }
  uint32_t SystemCapabilities() override {
    EnsureShortcuts();
    uint32_t caps =
        laufey_common::ShortcutCapabilities() | LAUFEY_SYSTEM_CAP_DEVTOOLS;
    if (laufey_common::GetLaunchAtLogin() != LAUFEY_LOGIN_ITEM_NOT_SUPPORTED)
      caps |= LAUFEY_SYSTEM_CAP_LAUNCH_AT_LOGIN;
    return caps;
  }
  void SetShortcutHandler(laufey_shortcut_fn handler,
                          void* user_data) override {
    laufey_common::SetShortcutHandler(handler, user_data);
  }
  void RegisterShortcut(const char* accelerator,
                        laufey_shortcut_result_fn callback,
                        void* user_data) override {
    EnsureShortcuts();
    laufey_common::RegisterShortcut(accelerator, callback, user_data);
  }
  bool UnregisterShortcut(const char* accelerator) override {
    return laufey_common::UnregisterShortcut(accelerator);
  }
  void UnregisterAllShortcuts() override {
    laufey_common::UnregisterAllShortcuts();
  }
  char* ListShortcuts() override {
    return laufey_common::ListShortcuts();
  }
  char* PlatformFeatures() override {
    return laufey_common::PlatformFeaturesJsonForAbi();
  }
  char* CanonicalizeAccelerator(const char* accelerator) override {
    return laufey_common::CanonicalizeAccelerator(accelerator);
  }
  bool TestTriggerShortcut(const char* accelerator) override {
    return laufey_common::TestTriggerShortcut(accelerator);
  }
  int GetLaunchAtLogin() override {
    return laufey_common::GetLaunchAtLogin();
  }
  int SetLaunchAtLogin(bool enabled, std::string* error) override {
    return laufey_common::SetLaunchAtLogin(enabled, error);
  }
  void CloseDevTools(uint32_t window_id) override;
  bool IsDevToolsOpen(uint32_t window_id) override;
  bool IsDevToolsEnabled(uint32_t window_id) override;

  // Window state, constraints, screens and chrome (API >= 38).
  uint32_t WindowCapabilities() override;
  void SetWindowState(uint32_t window_id, int action) override;
  uint32_t GetWindowState(uint32_t window_id) override;
  void SetWindowStateHandler(laufey_window_state_fn handler,
                             void* user_data) override;
  void SetWindowSizeConstraints(uint32_t window_id, int min_width,
                                int min_height, int max_width,
                                int max_height) override;
  void GetWindowSizeConstraints(uint32_t window_id, int* min_width,
                                int* min_height, int* max_width,
                                int* max_height) override;
  size_t GetScreens(laufey_screen_t* out, size_t capacity) override;
  int64_t GetWindowScreen(uint32_t window_id) override;
  size_t GetWindowZOrder(uint32_t* out, size_t capacity) override;
  bool GetPointerState(laufey_pointer_state_t* out) override;
  // Every window as laufey_common::NativeWindow. Main thread.
  std::vector<laufey_common::NativeWindow> NativeWindows();
  void SetDisplayChangedHandler(laufey_display_changed_fn handler,
                                void* user_data) override;
  bool SetWindowTitlebarStyle(uint32_t window_id, int style) override;
  bool SetWindowTitleVisibility(uint32_t window_id, int visibility) override;
  bool SetWindowToolbarStyle(uint32_t window_id, int style) override;
  // Child web views (API 58): child_webview_mac.mm, on the main thread.
  uint32_t WebViewCapabilities() override {
    return laufey_child_webview_mac::Capabilities();
  }
  uint32_t CreateWebView(uint32_t window_id, const std::string& options_json,
                         laufey_webview_event_fn on_event, void* user_data,
                         int32_t* status_out) override;
  bool WebViewSetBounds(uint32_t webview_id, double x, double y, double width,
                        double height) override;
  bool WebViewSetVisible(uint32_t webview_id, bool visible) override;
  int32_t WebViewNavigate(uint32_t webview_id, const std::string& url) override;
  bool WebViewCommand(uint32_t webview_id, int32_t command) override;
  std::string WebViewState(uint32_t webview_id) override;
  void WebViewEvaluate(uint32_t webview_id, const std::string& script,
                       laufey_webview_eval_fn callback,
                       void* user_data) override;
  void WebViewCapture(uint32_t webview_id, int32_t format, int32_t quality,
                      double scale, laufey_webview_capture_fn callback,
                      void* user_data) override;
  bool WebViewClose(uint32_t webview_id) override;
  bool WebViewSetZoom(uint32_t webview_id, double factor) override;
  double WebViewGetZoom(uint32_t webview_id) override;
  bool WebViewFind(uint32_t webview_id, const std::string& text,
                   uint32_t flags) override;
  bool WebViewStopFind(uint32_t webview_id) override;
  int32_t WebViewOpenDevTools(uint32_t webview_id) override;
  bool WebViewPrint(uint32_t webview_id) override;
  bool WebViewSetForwardKeys(uint32_t webview_id,
                             const std::vector<std::string>& keys) override;
  bool WebViewRestack(uint32_t window_id,
                      const std::vector<uint32_t>& bottom_to_top) override;
  int32_t WebViewDownloadControl(uint32_t webview_id, uint32_t download_id,
                                 int32_t action,
                                 const std::string& path) override;
  int32_t WebViewPermissionRespond(uint32_t webview_id, uint32_t request_id,
                                   bool allow) override;
  void WebViewClearData(const laufey_common::WebViewClearRequest& request,
                        laufey_webview_clear_data_fn done,
                        void* user_data) override;
  uint32_t WebViewContentRuleActions() override {
    return laufey_child_webview_mac::ContentRuleActions();
  }
  bool WebViewContentRulesUseMatcher() override {
    return false;
  }
  void WebViewContentRulesInstall(
      const std::string& identifier,
      std::shared_ptr<const laufey_common::ContentRuleList> list,
      const std::string& json,
      std::shared_ptr<laufey_common::ContentRulesAnswer> answer) override;
  void WebViewContentRulesRemove(
      const std::string& identifier,
      std::shared_ptr<laufey_common::ContentRulesAnswer> answer) override;
  void WebViewContentRulesApply() override {
    dispatch_async(dispatch_get_main_queue(), ^{
      laufey_child_webview_mac::ApplyContentRules();
    });
  }
  uint32_t WebViewCapabilitiesEx() override {
    return laufey_child_webview_mac::CapabilitiesEx();
  }
  int32_t WebViewLoadFile(uint32_t webview_id, const std::string& file_url,
                          const std::string& read_access_url) override;
  int32_t WebViewGetSecurityInfo(uint32_t webview_id,
                                 laufey_webview_eval_fn callback,
                                 void* user_data) override;
  int32_t WebViewCertErrorRespond(uint32_t webview_id, uint64_t request_id,
                                  bool allow) override;
  int32_t WebViewTerminateProcess(uint32_t webview_id) override;
  int32_t WebViewGetProcessInfo(uint32_t webview_id,
                                laufey_webview_eval_fn callback,
                                void* user_data) override;
  int32_t WebViewSetPrivacyPolicy(
      const std::string& partition,
      const laufey_common::WebViewPrivacyPolicy& policy,
      laufey_webview_eval_fn callback, void* user_data) override;
  int32_t WebViewSetInspectable(uint32_t webview_id, bool inspectable) override;
  int32_t WebViewIsInspectable(uint32_t webview_id) override;
  int32_t WebViewPrintToPdf(uint32_t webview_id,
                            const laufey_common::WebViewPdfOptions& opts,
                            laufey_webview_capture_fn callback,
                            void* user_data) override;
  int32_t WebViewSetMuted(uint32_t webview_id, bool muted) override;
  int32_t WebViewIsMuted(uint32_t webview_id) override;
  int32_t WebViewTogglePip(uint32_t webview_id, laufey_webview_eval_fn callback,
                           void* user_data) override;
  int32_t WebViewGetMediaState(uint32_t webview_id,
                               laufey_webview_eval_fn callback,
                               void* user_data) override;
  int32_t WebViewExtensionLoad(const std::string& partition,
                               const std::string& path,
                               laufey_webview_eval_fn callback,
                               void* user_data) override;
  int32_t WebViewExtensionList(const std::string& partition,
                               laufey_webview_eval_fn callback,
                               void* user_data) override;
  int32_t WebViewExtensionSetEnabled(const std::string& partition,
                                     const std::string& extension_id,
                                     bool enabled,
                                     laufey_webview_eval_fn callback,
                                     void* user_data) override;
  int32_t WebViewExtensionRemove(const std::string& partition,
                                 const std::string& extension_id,
                                 laufey_webview_eval_fn callback,
                                 void* user_data) override;
  int32_t WebViewExtensionOpenPopup(const std::string& partition,
                                    const std::string& extension_id,
                                    uint32_t webview_id) override;
  int32_t WebViewExtensionRespondPermission(uint64_t request_id,
                                            bool allow) override;
  int32_t WebViewSetSuspended(uint32_t webview_id, bool suspended,
                              laufey_webview_eval_fn callback,
                              void* user_data) override;
  int32_t WebViewIsSuspended(uint32_t webview_id) override;
  int32_t WebViewCaptureEx(uint32_t webview_id,
                           const laufey_common::WebViewCaptureOptions& opts,
                           laufey_webview_capture_fn callback,
                           void* user_data) override;
  int32_t WebViewListCookies(const std::string& partition,
                             const std::string& domain,
                             laufey_webview_eval_fn callback,
                             void* user_data) override;
  int32_t WebViewDeleteCookie(
      const std::string& partition,
      const laufey_common::WebViewDeleteCookieRequest& req,
      laufey_webview_eval_fn callback, void* user_data) override;
  int32_t WebViewSetNowPlaying(
      uint32_t webview_id,
      const laufey_common::WebViewNowPlayingFields& meta) override;
  int32_t WebViewPauseAllMediaPlayback(uint32_t webview_id) override;
  int32_t WebViewSetMediaPlaybackSuspended(uint32_t webview_id,
                                           bool suspended) override;
  void ShowWindowInactive(uint32_t window_id) override;
  bool IsAppActive() override;
  void SetAppActivationHandler(laufey_app_activation_fn handler,
                               void* user_data) override;
  int32_t WindowDownloadUrl(uint32_t window_id, const std::string& url,
                            const std::string& options_json) override;
  int32_t WebViewDownloadUrl(uint32_t webview_id, const std::string& url,
                             const std::string& options_json) override;
  bool GetAccessibilitySettings(char** json_out) override;
  void SetAccessibilityHandler(laufey_accessibility_fn handler,
                               void* user_data) override;
  bool SetWindowTrafficLightPosition(uint32_t window_id, int x, int y) override;
  bool SetWindowBackdrop(uint32_t window_id, int backdrop,
                         int material) override;
  bool SetWindowBackdropEx(uint32_t window_id, int backdrop, int material,
                           int vibrancy_state, double corner_radius) override;
  bool GetWindowNormalBounds(uint32_t window_id, int* x, int* y, int* width,
                             int* height) override;
  void SetQuitOnLastWindowClosed(bool quit) override;

  void HandleJsMessage(uint32_t window_id, uint64_t call_id,
                       const std::string& method, laufey::ValuePtr args,
                       const std::string& origin);

  // Called from the window delegate's windowWillClose: when AppKit closes
  // the NSWindow directly (windowShouldClose: returned YES because no
  // close-requested handler deferred). CloseWindow() never reaches this —
  // it detaches the delegate (via RemoveWindowState) before [window close].
  void OnWindowClosedByUser(uint32_t window_id);

 private:
  MacWindowState* GetWindow(uint32_t window_id);
  WKWebView* WebViewOf(uint32_t window_id);
  // DevTools closed while an open may still be answered (see CloseDevTools):
  // each window's guard, and the watch that closes them again while a close
  // holds (the latest close's number). Main thread only.
  std::map<uint32_t, laufey_common::InspectorCloseGuard> devtools_guards_;
  std::map<uint32_t, uint64_t> devtools_close_watch_;
  uint64_t devtools_close_watches_ = 0;
  void WatchDevToolsClose(uint32_t window_id, uint64_t watch);
  void RemoveWindowState(uint32_t window_id);
  void CreateWindowOnMain(uint32_t window_id, uint32_t parent_window_id,
                          NSWindow* parent_win, int width, int height,
                          uint32_t flags);
  void CollectAndDetachChildrenLocked(
      uint32_t parent_id, NSWindow* parent_win,
      std::vector<std::pair<uint32_t, NSWindow*>>* out);
  void PropagateLevelToChildrenLocked(uint32_t parent_id, NSWindow* parent_win);
  void InstallGlobalMonitors();
  void RemoveGlobalMonitors();
  // Install / remove the other-app (forwarding) monitors depending on
  // whether any window currently wants click-passthrough forwarding.
  // Main thread only.
  void UpdateForwardMonitors();
  // Frontmost visible window with passthrough + forwarding active whose
  // frame contains `screen_point`, or 0. Fills `out_win` on a hit.
  // Main thread only.
  uint32_t ForwardTargetAt(NSPoint screen_point, NSWindow** out_win);

  std::map<uint32_t, MacWindowState> windows_;
  std::mutex windows_mutex_;
  // Each window's background policy (API 51), from its creation flags,
  // recorded when create_window_ex is called: the window itself is created
  // on the main queue later. Guarded by windows_mutex_.
  std::map<uint32_t, int32_t> background_throttling_;
  // Held while a window created with LAUFEY_BACKGROUND_THROTTLING_NONE is
  // open (UpdateUnthrottledActivityLocked). Guarded by windows_mutex_.
  id<NSObject> unthrottled_activity_ = nil;
  void UpdateUnthrottledActivityLocked();

  // Set once the first WKWebViewConfiguration has been built, i.e. the
  // registered-scheme set has been read; a later RegisterSchemeHandler warns.
  std::atomic<bool> any_window_created_{false};

  // Global event monitors (installed once)
  id keyboard_monitor_ = nil;
  id mouse_monitor_ = nil;
  id mouse_move_monitor_ = nil;
  id scroll_monitor_ = nil;
  bool monitors_installed_ = false;

  // Forwarding monitors: NSEvent *global* monitors that observe mouse events
  // delivered to OTHER applications — which is what a passthrough window's
  // events become. Installed only while at least one window has forwarding
  // enabled, removed when the last one turns it off.
  id forward_mouse_monitor_ = nil;
  id forward_mouse_move_monitor_ = nil;
  id forward_scroll_monitor_ = nil;
};

// NSWindow → laufey_id mapping for event routing
static std::map<void*, uint32_t> g_nswindow_to_laufey_id;
static std::mutex g_nswindow_mutex;

static uint32_t LaufeyIdForNSWindow(NSWindow* win) {
  if (!win)
    return 0;
  std::lock_guard<std::mutex> lock(g_nswindow_mutex);
  auto it = g_nswindow_to_laufey_id.find((__bridge void*)win);
  return it != g_nswindow_to_laufey_id.end() ? it->second : 0;
}

static void RegisterNSWindow(NSWindow* win, uint32_t window_id) {
  std::lock_guard<std::mutex> lock(g_nswindow_mutex);
  g_nswindow_to_laufey_id[(__bridge void*)win] = window_id;
}

static void UnregisterNSWindow(NSWindow* win) {
  std::lock_guard<std::mutex> lock(g_nswindow_mutex);
  g_nswindow_to_laufey_id.erase((__bridge void*)win);
}

// A borderless NSWindow returns NO from
// -canBecomeKeyWindow/-canBecomeMainWindow by default, so a frameless window
// never takes key focus and its WKWebView never becomes first responder —
// killing all keyboard and mouse input. This subclass forces both to YES so
// frameless windows behave like normal ones.
// A non-activating panel (LAUFEY_WINDOW_FLAG_NO_ACTIVATE). AppKit lets a
// panel without a title bar (a frameless overlay) never become key, so
// focus() could not give it the keyboard. laufeyAllowKey is set by an
// explicit focus() (MacFocusWindow) and cleared when the panel gives the
// key status up, so a click alone still never takes the keyboard from the
// window that has it.
@interface LaufeyPanel : NSPanel
@property(nonatomic, assign) BOOL laufeyAllowKey;
@end

@implementation LaufeyPanel
- (BOOL)canBecomeKeyWindow {
  return self.laufeyAllowKey || [super canBecomeKeyWindow];
}
- (void)resignKeyWindow {
  [super resignKeyWindow];
  self.laufeyAllowKey = NO;
}
@end

@interface LaufeyKeyableWindow : NSWindow
@end

@implementation LaufeyKeyableWindow
- (BOOL)canBecomeKeyWindow {
  return YES;
}
- (BOOL)canBecomeMainWindow {
  return YES;
}
@end

// The WKWebView every window uses. It is the window's drag destination, so it
// is where file drags are seen: each phase goes to the file-drop handler with
// the native paths (from the dragging pasteboard's file URLs) before WebKit
// handles it, so the page keeps getting its own DOM drag events. A file drag
// is always accepted (copy), even where the page doesn't handle it, so the
// drop reaches the runtime; WebKit's answer still decides what the page does.
@interface LaufeyWebView : WKWebView
@property(nonatomic, assign) uint32_t laufeyWindowId;
@end

static std::vector<std::string> DraggedFilePaths(id<NSDraggingInfo> info) {
  std::vector<std::string> paths;
  NSArray<NSURL*>* urls = [[info draggingPasteboard]
      readObjectsForClasses:@[ [NSURL class] ]
                    options:@{
                      NSPasteboardURLReadingFileURLsOnlyKey : @YES
                    }];
  for (NSURL* url in urls) {
    if (url.isFileURL && url.path.length > 0)
      paths.emplace_back(url.path.UTF8String);
  }
  return paths;
}

@implementation LaufeyWebView {
  std::vector<std::string> _dragPaths;  // the current file drag's paths
  bool _fileDrag;
  NSDragOperation _webkitOp;  // WebKit's answer to the last enter / update
  NSPoint _lastPoint;
}

// A mouse move AppKit sends the first responder (not through a tracking
// area) over a visible child web view is that view's page's: the page would
// set the cursor of the element under the child (see
// KeepPageMovesOffChildren in child_webview_mac.mm).
- (void)mouseMoved:(NSEvent*)event {
  if (laufey_child_webview_mac::OwnsEventLocation((__bridge void*)event))
    return;
  [super mouseMoved:event];
}

- (NSPoint)laufeyDragPoint:(id<NSDraggingInfo>)info {
  NSPoint p = [self convertPoint:[info draggingLocation] fromView:nil];
  if (!self.isFlipped)
    p.y = NSHeight(self.bounds) - p.y;
  return p;
}

- (NSDragOperation)draggingEntered:(id<NSDraggingInfo>)info {
  NSDragOperation op = [super draggingEntered:info];
  _webkitOp = op;
  _dragPaths = DraggedFilePaths(info);
  _fileDrag = !_dragPaths.empty();
  if (!_fileDrag)
    return op;
  _lastPoint = [self laufeyDragPoint:info];
  laufey_common::DispatchFileDrop(self.laufeyWindowId, LAUFEY_DRAG_ENTER,
                                  _lastPoint.x, _lastPoint.y, _dragPaths,
                                  _dragPaths.size());
  return op == NSDragOperationNone ? NSDragOperationCopy : op;
}

- (NSDragOperation)draggingUpdated:(id<NSDraggingInfo>)info {
  NSDragOperation op = [super draggingUpdated:info];
  _webkitOp = op;
  if (!_fileDrag)
    return op;
  NSPoint p = [self laufeyDragPoint:info];
  if (!NSEqualPoints(p, _lastPoint)) {
    _lastPoint = p;
    laufey_common::DispatchFileDrop(self.laufeyWindowId, LAUFEY_DRAG_OVER, p.x,
                                    p.y, _dragPaths, _dragPaths.size());
  }
  return op == NSDragOperationNone ? NSDragOperationCopy : op;
}

- (void)draggingExited:(id<NSDraggingInfo>)info {
  [super draggingExited:info];
  if (!_fileDrag)
    return;
  _fileDrag = false;
  _dragPaths.clear();
  NSPoint p = [self laufeyDragPoint:info];
  laufey_common::DispatchFileDrop(self.laufeyWindowId, LAUFEY_DRAG_LEAVE, p.x,
                                  p.y, {}, 0);
}

- (BOOL)performDragOperation:(id<NSDraggingInfo>)info {
  if (!_fileDrag)
    return [super performDragOperation:info];
  std::vector<std::string> paths = std::move(_dragPaths);
  _dragPaths.clear();
  _fileDrag = false;
  NSPoint p = [self laufeyDragPoint:info];
  laufey_common::DispatchFileDrop(self.laufeyWindowId, LAUFEY_DRAG_DROP, p.x,
                                  p.y, paths, paths.size());
  if (_webkitOp == NSDragOperationNone) {
    // WebKit refused this drop; we only accepted it for the runtime. End
    // WebKit's drag session the way a cancelled drag would.
    [super draggingExited:info];
    return YES;
  }
  return [super performDragOperation:info];
}
@end

@interface LaufeyScriptMessageHandler : NSObject <WKScriptMessageHandler>
@property(nonatomic, assign) WKWebViewBackend* backend;
@property(nonatomic, assign) uint32_t windowId;
@end

@implementation LaufeyScriptMessageHandler

// Whether a message from a document with `origin` may be the web view's page
// at `url`: the same scheme, host and port (a missing port is the scheme's
// default, which WebKit reports as 0). A page without a host (HTML loaded
// with no base URL is about:blank, with an opaque origin) has no origin to
// compare, so only the main-frame check applies to it.
static bool LaufeyOriginMatchesURL(WKSecurityOrigin* origin, NSURL* url) {
  if (!origin)
    return false;
  if (!url || url.host.length == 0)
    return true;
  NSString* host = url.host;
  NSInteger port = url.port ? url.port.integerValue : 0;
  return [origin.protocol caseInsensitiveCompare:url.scheme] == NSOrderedSame &&
         [origin.host caseInsensitiveCompare:host] == NSOrderedSame &&
         origin.port == port;
}

// The HTML serialization of a frame's security origin (API 44: handed to the
// runtime with every call). WebKit reports a scheme's default port as 0.
static std::string LaufeyOriginString(WKSecurityOrigin* origin) {
  if (!origin)
    return laufey_common::kOpaqueOrigin;
  const char* scheme = origin.protocol.UTF8String;
  const char* host = origin.host.UTF8String;
  return laufey_common::SerializeOrigin(
      scheme ? scheme : "", host ? host : "",
      origin.port > 0 ? static_cast<int>(origin.port) : -1);
}

- (void)userContentController:(WKUserContentController*)userContentController
      didReceiveScriptMessage:(WKScriptMessage*)message {
  if (![message.name isEqualToString:@"laufey"])
    return;

  // WebKit exposes a script message handler to every frame (only the bridge
  // script is injected forMainFrameOnly), so a sub-frame, cross-origin
  // content included, could post here directly. Accept only the main frame,
  // and only while its document is still the web view's page (not a message
  // from a page navigated away from). Mirrors WebView2's source check and
  // CEF's main-frame-only binding.
  WKFrameInfo* frame = message.frameInfo;
  if (!frame || !frame.isMainFrame ||
      !LaufeyOriginMatchesURL(frame.securityOrigin, message.webView.URL)) {
    return;
  }

  if (![message.body isKindOfClass:[NSDictionary class]])
    return;

  // The body is whatever the page posted (structured-cloned into Foundation
  // objects), so check every type before using it: a message from a page is
  // never a reason to crash.
  NSDictionary* body = (NSDictionary*)message.body;

  id callIdObj = body[@"callId"];
  id methodObj = body[@"method"];
  id argsJson = body[@"args"];

  if (![callIdObj isKindOfClass:[NSNumber class]] ||
      ![methodObj isKindOfClass:[NSString class]])
    return;
  // The page's own number for the call, echoed back with the answer. A number
  // the bridge script can't have made (negative, fractional, past 2^53, NaN)
  // is not a call.
  double callIdDouble = [(NSNumber*)callIdObj doubleValue];
  if (!(callIdDouble >= 0 && callIdDouble <= 9007199254740992.0) ||
      callIdDouble != static_cast<double>(static_cast<uint64_t>(callIdDouble)))
    return;
  uint64_t call_id = static_cast<uint64_t>(callIdDouble);
  // UTF8String is NULL for a string that isn't valid UTF-16 (a lone
  // surrogate).
  const char* methodUtf8 = [(NSString*)methodObj UTF8String];
  if (!methodUtf8)
    return;
  std::string methodStr = methodUtf8;

  laufey::ValuePtr args = laufey::Value::List();
  if (argsJson && argsJson != [NSNull null]) {
    laufey::ValuePtr parsed;
    // dataWithJSONObject: throws for an object JSON can't hold (a Date, a
    // non-finite number), so ask first.
    if ([argsJson isKindOfClass:[NSArray class]] &&
        [NSJSONSerialization isValidJSONObject:argsJson]) {
      NSData* jsonData = [NSJSONSerialization dataWithJSONObject:argsJson
                                                         options:0
                                                           error:nil];
      if (jsonData) {
        std::string json(static_cast<const char*>(jsonData.bytes),
                         jsonData.length);
        parsed = json::ParseJson(json);
      }
    }
    if (!parsed || !parsed->IsList()) {
      // A call the runtime can't be handed: answer it, so the page's promise
      // doesn't wait forever.
      if (self.backend)
        self.backend->RespondToJsCall(
            self.windowId, call_id, nullptr,
            laufey::Value::String(
                "laufey: the call's arguments can't be passed to the app"));
      return;
    }
    args = parsed;
  }

  if (self.backend) {
    self.backend->HandleJsMessage(self.windowId, call_id, methodStr, args,
                                  LaufeyOriginString(frame.securityOrigin));
  }
}

@end

// --- Custom URL scheme handling (in-process transport) ---
//
// Serves "app" and every scheme the embedder registered (see
// RegisterSchemeHandler); the same handler object is installed for each.

class MacSchemeExchange;

// One in-flight WKURLSchemeTask: `stopped` is set when WebKit stops it
// (-stopURLSchemeTask:), after which it must not be messaged; `gate`
// reports that stop to the runtime (on_cancel) unless it finished first.
struct MacSchemeTaskState {
  std::atomic<bool> stopped{false};
  laufey_common::SchemeCancelGate gate;
  // Response bytes handed to the main queue and not yet given to WebKit
  // (backpressure, API 44).
  std::atomic<size_t> pending_bytes{0};
  // Set on the main thread before the runtime sees it; deleted (on the main
  // thread) only after gate.Finish().
  MacSchemeExchange* exchange = nullptr;
};

// The in-flight tasks of every scheme handler, by task. An entry goes when
// WebKit stops the task or when its exchange finishes, whichever is first.
static std::mutex g_scheme_tasks_mutex;
static std::map<void*, std::shared_ptr<MacSchemeTaskState>>& SchemeTasks() {
  static auto* tasks =
      new std::map<void*, std::shared_ptr<MacSchemeTaskState>>();
  return *tasks;
}

// Exchange wrapping a WKURLSchemeTask. WKURLSchemeTask methods must be invoked
// on the main thread, so each response step hops there; the task's `stopped`
// flag prevents messaging an already-cancelled task.
class MacSchemeExchange : public SchemeExchangeBase {
 public:
  MacSchemeExchange(id<WKURLSchemeTask> task, NSData* body,
                    std::shared_ptr<MacSchemeTaskState> state)
      : task_(task), body_(body), state_(std::move(state)) {}

  intptr_t ReadRequestBody(uint8_t* buf, size_t cap) override {
    if (cap == 0 || !body_)
      return 0;
    size_t total = body_.length;
    if (cursor_ >= total)
      return 0;
    size_t n = std::min(cap, total - cursor_);
    memcpy(buf, static_cast<const uint8_t*>(body_.bytes) + cursor_, n);
    cursor_ += n;
    return static_cast<intptr_t>(n);
  }

  void Begin(int status, const char* headers, size_t headers_len) override {
    auto pairs = LaufeyParseFlatHeaders(headers, headers_len);
    // For the navigation's response policy (a download from the app's
    // scheme, scheme_download.h).
    if (NSString* noted = task_.request.URL.absoluteString)
      laufey_common::SchemeResponseNotes::Instance().NoteResponse(
          noted.UTF8String ?: "", pairs);
    NSMutableDictionary* hdr = [NSMutableDictionary dictionary];
    for (const auto& [k, v] : pairs) {
      NSString* name = [NSString stringWithUTF8String:k.c_str()];
      NSString* value = [NSString stringWithUTF8String:v.c_str()];
      if (!name || !value)
        continue;  // not UTF-8
      // A header field may repeat (Set-Cookie); NSHTTPURLResponse takes a
      // dictionary, so join the values the way HTTP folds them, as
      // CFNetwork does for a network response.
      NSString* previous = hdr[name];
      hdr[name] = previous
                      ? [NSString stringWithFormat:@"%@, %@", previous, value]
                      : value;
    }
    NSURL* url = task_.request.URL;
    id<WKURLSchemeTask> task = task_;
    std::shared_ptr<MacSchemeTaskState> state = state_;
    began_.store(true);
    dispatch_async(dispatch_get_main_queue(), ^{
      if (state->stopped.load())
        return;
      NSHTTPURLResponse* resp =
          [[NSHTTPURLResponse alloc] initWithURL:url
                                      statusCode:status
                                     HTTPVersion:@"HTTP/1.1"
                                    headerFields:hdr];
      @try {
        [task didReceiveResponse:resp];
      } @catch (...) {
      }
    });
  }

  intptr_t WriteResponse(const uint8_t* buf, size_t len) override {
    if (state_->stopped.load())
      return -1;
    // Backpressure (API 44): every write is a copy queued for the main
    // thread, which hands it to WebKit. While the main thread is this far
    // behind, take nothing; the runtime writes the same bytes again later.
    if (state_->pending_bytes.load() >= laufey_common::kSchemeResponseHighWater)
      return 0;
    NSData* data = [NSData dataWithBytes:buf length:len];
    id<WKURLSchemeTask> task = task_;
    std::shared_ptr<MacSchemeTaskState> state = state_;
    state->pending_bytes.fetch_add(len);
    dispatch_async(dispatch_get_main_queue(), ^{
      state->pending_bytes.fetch_sub(len);
      if (state->stopped.load())
        return;
      @try {
        [task didReceiveData:data];
      } @catch (...) {
      }
    });
    return static_cast<intptr_t>(len);
  }

  void Finish() override {
    // No on_cancel from now on (and one in progress has returned).
    state_->gate.Finish();
    id<WKURLSchemeTask> task = task_;
    std::shared_ptr<MacSchemeTaskState> state = state_;
    bool began = began_.load();
    MacSchemeExchange* self = this;
    dispatch_async(dispatch_get_main_queue(), ^{
      if (!state->stopped.load()) {
        @try {
          if (began) {
            [task didFinish];
          } else {
            // Finished without a head: no response, so the request fails
            // (WebKit throws on didFinish before didReceiveResponse, which
            // left the request pending forever).
            [task
                didFailWithError:[NSError
                                     errorWithDomain:NSURLErrorDomain
                                                code:NSURLErrorBadServerResponse
                                            userInfo:nil]];
          }
        } @catch (...) {
        }
      }
      {
        std::lock_guard<std::mutex> lock(g_scheme_tasks_mutex);
        auto& tasks = SchemeTasks();
        auto it = tasks.find((__bridge void*)task);
        if (it != tasks.end() && it->second == state)
          tasks.erase(it);
      }
      delete self;
    });
  }

 private:
  id<WKURLSchemeTask> task_;
  NSData* body_;
  size_t cursor_ = 0;
  std::shared_ptr<MacSchemeTaskState> state_;
  std::atomic<bool> began_{false};
};

@interface LaufeyURLSchemeHandler : NSObject <WKURLSchemeHandler>
@property(nonatomic, assign) uint32_t windowId;
@end

// The frame a scheme task's request came from (API 56). WKURLSchemeTask
// has no public frame; WebKit's own `_frame` (WKFrameInfo, macOS 11+) is
// read where the task answers it, else the frame is unknown. Never read from
// the request's headers, which the page controls.
static void LaufeyOpenInBrowser(NSURL* url);

// How a top-level navigation started (API 56, LAUFEY_NAVIGATION_KIND_*):
// a link the user activated, a server redirect (WebKit's own `_isRedirect`,
// where the action answers it), a navigation another document's script
// started, or anything else (a form, typed, the embedder's).
static uint32_t LaufeyNavigationKind(WKNavigationAction* action) {
  if (action.navigationType == WKNavigationTypeLinkActivated)
    return LAUFEY_NAVIGATION_KIND_LINK;
  SEL redirect = NSSelectorFromString(@"_isRedirect");
  if ([action respondsToSelector:redirect] &&
      ((BOOL (*)(id, SEL))objc_msgSend)(action, redirect))
    return LAUFEY_NAVIGATION_KIND_REDIRECT;
  if (action.navigationType == WKNavigationTypeOther && action.sourceFrame)
    return LAUFEY_NAVIGATION_KIND_SCRIPT;
  return LAUFEY_NAVIGATION_KIND_OTHER;
}

// The navigation guard's decision for a top-level navigation of `windowId`
// to `url` (laufey_navigation_guard.h): `allow` loads it, otherwise it is
// cancelled and, when the guard says so, opened in the browser.
static void LaufeyApplyNavigationGuard(
    uint32_t windowId, const std::string& urlString, NSURL* url,
    WKNavigationActionPolicy allow,
    void (^decisionHandler)(WKNavigationActionPolicy)) {
  laufey_common::NavigationDecision decision =
      laufey_common::NavigationGuard::Instance().Decide(windowId, urlString);
  if (decision == laufey_common::NavigationDecision::kAllow) {
    decisionHandler(allow);
    return;
  }
  laufey_common::LogGuardedNavigation(urlString, decision);
  decisionHandler(WKNavigationActionPolicyCancel);
  if (decision == laufey_common::NavigationDecision::kOpenInBrowser)
    LaufeyOpenInBrowser(url);
}

static uint32_t LaufeySchemeTaskFrame(id<WKURLSchemeTask> task) {
  SEL selector = NSSelectorFromString(@"_frame");
  if (![(id)task respondsToSelector:selector])
    return LAUFEY_FRAME_UNKNOWN;
  id frame = ((id (*)(id, SEL))objc_msgSend)((id)task, selector);
  if (![frame isKindOfClass:[WKFrameInfo class]])
    return LAUFEY_FRAME_UNKNOWN;
  return ((WKFrameInfo*)frame).isMainFrame ? LAUFEY_FRAME_MAIN
                                           : LAUFEY_FRAME_SUB;
}

@implementation LaufeyURLSchemeHandler

- (void)webView:(WKWebView*)webView
    startURLSchemeTask:(id<WKURLSchemeTask>)task {
  NSURLRequest* req = task.request;
  std::string method =
      req.HTTPMethod ? std::string(req.HTTPMethod.UTF8String) : "GET";
  std::string url = req.URL.absoluteString.UTF8String;
  std::vector<std::pair<std::string, std::string>> headers;
  NSDictionary<NSString*, NSString*>* fields = req.allHTTPHeaderFields;
  for (NSString* key in fields) {
    headers.emplace_back(key.UTF8String, fields[key].UTF8String);
  }
  std::string flat = LaufeyFlattenHeaders(headers);
  laufey_common::SchemeResponseNotes::Instance().NoteRequest(url, method, flat);

  // Note: WKURLSchemeHandler does not expose the request body for all request
  // kinds (a long-standing WebKit limitation); HTTPBody is forwarded when
  // present.
  auto state = std::make_shared<MacSchemeTaskState>();
  {
    std::lock_guard<std::mutex> lock(g_scheme_tasks_mutex);
    SchemeTasks()[(__bridge void*)task] = state;
  }
  MacSchemeExchange* exchange =
      new MacSchemeExchange(task, req.HTTPBody, state);
  state->exchange = exchange;
  exchange->frame_kind = LaufeySchemeTaskFrame(task);
  RuntimeLoader::GetInstance()->DispatchSchemeRequest(self.windowId, exchange,
                                                      method, url, flat);
}

- (void)webView:(WKWebView*)webView
    stopURLSchemeTask:(id<WKURLSchemeTask>)task {
  std::shared_ptr<MacSchemeTaskState> state;
  {
    std::lock_guard<std::mutex> lock(g_scheme_tasks_mutex);
    auto& tasks = SchemeTasks();
    auto it = tasks.find((__bridge void*)task);
    if (it == tasks.end())
      return;
    state = it->second;
    state->stopped.store(true);
    tasks.erase(it);
  }
  // The page gave up on the request: tell the runtime, unless it finished.
  // The exchange is deleted on this thread, after gate.Finish().
  MacSchemeExchange* exchange = state->exchange;
  state->gate.Cancel([exchange] {
    RuntimeLoader::GetInstance()->DispatchSchemeCancel(exchange);
  });
}

@end

// ============================================================================
// Per-app website data store
// ============================================================================

// Namespace for the name-based (v5) UUIDs below. Fixed forever: changing it
// would orphan every app's stored data.
static const uuid_t kLaufeyDataStoreNamespace = {
    0x91, 0x48, 0x13, 0xaa, 0x31, 0x15, 0x47, 0x24,
    0x93, 0x7f, 0x29, 0xb5, 0x4f, 0x44, 0x13, 0x56};  // 914813aa-3115-4724-...

// RFC 9562 UUIDv5 (SHA-1) of `name` in kLaufeyDataStoreNamespace.
static NSUUID* LaufeyNameBasedUUID(const std::string& name) {
  std::string input(reinterpret_cast<const char*>(kLaufeyDataStoreNamespace),
                    sizeof(uuid_t));
  input += name;
  unsigned char digest[CC_SHA1_DIGEST_LENGTH];
  // SHA-1 is what RFC 9562 specifies for v5; this is an identifier, not a
  // security boundary.
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
  CC_SHA1(input.data(), static_cast<CC_LONG>(input.size()), digest);
#pragma clang diagnostic pop
  uuid_t bytes;
  memcpy(bytes, digest, sizeof(uuid_t));
  bytes[6] = (bytes[6] & 0x0f) | 0x50;  // version 5
  bytes[8] = (bytes[8] & 0x3f) | 0x80;  // RFC 9562 variant
  return [[NSUUID alloc] initWithUUIDBytes:bytes];
}

// The data store every WKWebView uses, or nil for the default store. WKWebView
// can't be pointed at an arbitrary directory, so a configured app data dir
// maps to a persistent identifier-based store (macOS 14+) instead: the UUIDv5
// of LAUFEY_DATA_DIR when that is set, else of LAUFEY_APP_ID. Without either,
// or before macOS 14, the default store (keyed by the host bundle id) is kept.
static WKWebsiteDataStore* LaufeyWebsiteDataStore() {
  static WKWebsiteDataStore* store = nil;
  static dispatch_once_t once;
  dispatch_once(&once, ^{
    const std::string& dir = laufey_common::AppDataDir();
    if (dir.empty())
      return;
    // AppDataDir() is non-empty, so it came from a valid data dir or,
    // failing that, from a valid app id (each from its environment variable
    // or the launch file, see laufey_launch_config.h).
    std::string data_dir = laufey_common::LaunchDataDir();
    std::string name = laufey_common::IsAbsolutePath(data_dir)
                           ? dir
                           : laufey_common::LaunchAppId();
    if (@available(macOS 14.0, *)) {
      store =
          [WKWebsiteDataStore dataStoreForIdentifier:LaufeyNameBasedUUID(name)];
    }
  });
  return store;
}

// Hands `url` to the OS browser (NSWorkspace), unless the open-external
// capture test hook records it instead (laufey_navigation_guard.h). The
// caller has already checked the URL (IsAllowedExternalLinkUrl).
static void LaufeyOpenInBrowser(NSURL* url) {
  if (!url)
    return;
  NSString* absolute = url.absoluteString;
  if (absolute && laufey_common::ExternalOpenCapture::Instance().Capture(
                      absolute.UTF8String))
    return;
  [[NSWorkspace sharedWorkspace] openURL:url];
}

@interface LaufeyUIDelegate : NSObject <WKUIDelegate>
@end

@implementation LaufeyUIDelegate

// getUserMedia (API 53; laufey_media_capture.h). WebKit hands the delegate
// the top-level document's origin and the asking frame; the web view's own
// URL is checked too, so a request from a page that is no longer the
// window's is refused. The decision handler is called exactly once, on the
// main thread. An allowed request still meets macOS's own consent (TCC):
// the app's Info.plist needs NSMicrophoneUsageDescription /
// NSCameraUsageDescription, and a hardened-runtime build the audio-input /
// camera entitlements.
- (void)webView:(WKWebView*)webView
    requestMediaCapturePermissionForOrigin:(WKSecurityOrigin*)origin
                          initiatedByFrame:(WKFrameInfo*)frame
                                      type:(WKMediaCaptureType)type
                           decisionHandler:
                               (void (^)(WKPermissionDecision decision))
                                   decisionHandler API_AVAILABLE(macos(12.0)) {
  uint32_t kinds = laufey_common::kMediaCaptureOther;
  switch (type) {
    case WKMediaCaptureTypeCamera:
      kinds = LAUFEY_MEDIA_CAPTURE_CAMERA;
      break;
    case WKMediaCaptureTypeMicrophone:
      kinds = LAUFEY_MEDIA_CAPTURE_MICROPHONE;
      break;
    case WKMediaCaptureTypeCameraAndMicrophone:
      kinds = LAUFEY_MEDIA_CAPTURE_MICROPHONE | LAUFEY_MEDIA_CAPTURE_CAMERA;
      break;
  }
  std::string requesting = frame ? LaufeyOriginString(frame.securityOrigin)
                                 : laufey_common::kOpaqueOrigin;
  std::string top = LaufeyOriginString(origin);
  NSString* page = webView.URL.absoluteString;
  if (!page || laufey_common::OriginOfUrl(page.UTF8String ?: "") != top)
    top = laufey_common::kOpaqueOrigin;
  uint32_t window_id = [webView isKindOfClass:[LaufeyWebView class]]
                           ? ((LaufeyWebView*)webView).laufeyWindowId
                           : 0;
  void (^handler)(WKPermissionDecision) = [decisionHandler copy];
  __weak WKWebView* weakView = webView;
  // On the main thread: a grant stands only while the web view's top-level
  // document is still of the origin the request was made for.
  void (^decide)(bool) = ^(bool allow) {
    WKWebView* view = weakView;
    NSString* now = view ? view.URL.absoluteString : nil;
    std::string current = now ? laufey_common::OriginOfUrl(now.UTF8String ?: "")
                              : std::string(laufey_common::kOpaqueOrigin);
    handler(laufey_common::MediaCaptureGrantStands(allow, top, current)
                ? WKPermissionDecisionGrant
                : WKPermissionDecisionDeny);
  };
  laufey_common::MediaCaptureRequests::Instance().Request(
      window_id, top, requesting, kinds, [decide](bool allow) {
        if ([NSThread isMainThread]) {
          decide(allow);
        } else {
          dispatch_async(dispatch_get_main_queue(), ^{
            decide(allow);
          });
        }
      });
}

// The page's window.outerWidth / outerHeight and screenX / screenY. WebKit
// asks its UI delegate for the window's frame through this informal
// WKUIDelegatePrivate method (Safari implements it) and answers 0 for all
// four when the delegate does not. WebKit flips the Cocoa frame itself.
- (void)_webView:(WKWebView*)webView
    getWindowFrameWithCompletionHandler:(void (^)(CGRect))completionHandler {
  NSWindow* window = [webView window];
  completionHandler(window ? NSRectToCGRect([window frame]) : CGRectZero);
}

// `target="_blank"` and `window.open()` request a new browsing context, which
// the Navigation API interceptor never sees. WKWebView has no popup support, so
// route http(s) destinations to the OS browser and create no new webview.
// WKNavigationAction says nothing public about a user gesture, but with
// javaScriptCanOpenWindowsAutomatically off (set on every configuration)
// WebKit's popup blocker calls this only for a request a user action started
// (laufey_external_links.h).
- (WKWebView*)webView:(WKWebView*)webView
    createWebViewWithConfiguration:(WKWebViewConfiguration*)configuration
               forNavigationAction:(WKNavigationAction*)navigationAction
                    windowFeatures:(WKWindowFeatures*)windowFeatures {
  NSURL* url = navigationAction.request.URL;
  NSString* absolute = url.absoluteString;
  if (absolute && DecideLaufeyPopup(absolute.UTF8String, true) ==
                      LaufeyPopupDecision::kOpenInBrowser) {
    LaufeyOpenInBrowser(url);
  }
  return nil;
}

- (void)webView:(WKWebView*)webView
    runJavaScriptAlertPanelWithMessage:(NSString*)message
                      initiatedByFrame:(WKFrameInfo*)frame
                     completionHandler:(void (^)(void))completionHandler {
  NSAlert* alert = [[NSAlert alloc] init];
  [alert setMessageText:message];
  [alert addButtonWithTitle:@"OK"];
  [alert setAlertStyle:NSAlertStyleInformational];
  [alert runModal];
  completionHandler();
}

- (void)webView:(WKWebView*)webView
    runJavaScriptConfirmPanelWithMessage:(NSString*)message
                        initiatedByFrame:(WKFrameInfo*)frame
                       completionHandler:
                           (void (^)(BOOL result))completionHandler {
  NSAlert* alert = [[NSAlert alloc] init];
  [alert setMessageText:message];
  [alert addButtonWithTitle:@"OK"];
  [alert addButtonWithTitle:@"Cancel"];
  [alert setAlertStyle:NSAlertStyleInformational];
  NSModalResponse response = [alert runModal];
  completionHandler(response == NSAlertFirstButtonReturn);
}

- (void)webView:(WKWebView*)webView
    runJavaScriptTextInputPanelWithPrompt:(NSString*)prompt
                              defaultText:(NSString*)defaultText
                         initiatedByFrame:(WKFrameInfo*)frame
                        completionHandler:(void (^)(NSString* _Nullable result))
                                              completionHandler {
  NSAlert* alert = [[NSAlert alloc] init];
  [alert setMessageText:prompt];
  [alert addButtonWithTitle:@"OK"];
  [alert addButtonWithTitle:@"Cancel"];
  NSTextField* input =
      [[NSTextField alloc] initWithFrame:NSMakeRect(0, 0, 300, 24)];
  [input setStringValue:defaultText ?: @""];
  [alert setAccessoryView:input];
  [alert.window setInitialFirstResponder:input];
  NSModalResponse response = [alert runModal];
  if (response == NSAlertFirstButtonReturn) {
    completionHandler([input stringValue]);
  } else {
    completionHandler(nil);
  }
}

// `<input type="file">`. WKWebView has no default handler; the host must
// present the open panel or the input stays inert. Honor multiple-selection and
// directory flags from the parameters, and attach as a sheet to the window.
- (void)webView:(WKWebView*)webView
    runOpenPanelWithParameters:(WKOpenPanelParameters*)parameters
              initiatedByFrame:(WKFrameInfo*)frame
             completionHandler:
                 (void (^)(NSArray<NSURL*>* _Nullable))completionHandler {
  NSOpenPanel* panel = [NSOpenPanel openPanel];
  [panel setAllowsMultipleSelection:parameters.allowsMultipleSelection];
  [panel setCanChooseDirectories:parameters.allowsDirectories];
  [panel setCanChooseFiles:!parameters.allowsDirectories];

  void (^handler)(NSModalResponse) = ^(NSModalResponse response) {
    if (response == NSModalResponseOK) {
      completionHandler([panel URLs]);
    } else {
      completionHandler(nil);
    }
  };

  NSWindow* window = webView.window;
  if (window) {
    [panel beginSheetModalForWindow:window completionHandler:handler];
  } else {
    handler([panel runModal]);
  }
}

@end

@interface LaufeyWindowDelegate : NSObject <NSWindowDelegate>
@property(nonatomic, assign) WKWebViewBackend* backend;
@property(nonatomic, assign) uint32_t windowId;
@end

@implementation LaufeyWindowDelegate

- (BOOL)windowShouldClose:(NSWindow*)sender {
  return RuntimeLoader::GetInstance()->DispatchCloseRequestedEvent(
             self.windowId)
             ? YES
             : NO;
}

// Fires only for AppKit-driven closes (windowShouldClose: returned YES):
// without it the backend's per-window state — the NSWindow strong ref
// (releasedWhenClosed:NO), notification observers, and the "laufey" script
// message handler — would leak, and the window id would stay live (get_size
// still reporting the old frame, show() able to resurrect the window).
// CloseWindow() detaches the delegate before [window close], so the
// programmatic path can't double-clean through here.
- (void)windowWillClose:(NSNotification*)notification {
  if (self.backend) {
    self.backend->OnWindowClosedByUser(self.windowId);
  }
}

@end

// Mirrors the page's `document.title` onto the NSWindow title via KVO on
// WKWebView.title, matching the Windows (DocumentTitleChanged) and Linux
// (notify::title) backends — macOS was the only backend where a page setting
// `document.title` never reached the OS-level window title
// (denoland/deno#35711). An empty title (page without <title>) is ignored so
// it doesn't clobber the host-set default (app name).
@interface LaufeyTitleObserver : NSObject
@property(nonatomic, weak) NSWindow* window;
@end

@implementation LaufeyTitleObserver

- (void)observeValueForKeyPath:(NSString*)keyPath
                      ofObject:(id)object
                        change:(NSDictionary*)change
                       context:(void*)context {
  if (![keyPath isEqualToString:@"title"]) {
    return;
  }
  NSString* title = change[NSKeyValueChangeNewKey];
  if ([title isKindOfClass:[NSString class]] && title.length > 0) {
    [self.window setTitle:title];
  }
}

@end

// Downloads (docs/downloads.md, laufey_downloads.h). WKWebView only writes a
// download when the navigation is turned into one and the host picks a
// destination, so a page-triggered download (an `<a download>` click, a
// `Content-Disposition: attachment` response, a blob export) is inert without
// the delegate methods below. The download policy decides whether to ask at
// all (the app's origins only, the frame that started it included, a few
// prompts a window at a time); the backend's save dialog (one file dialog at
// a time) decides where the bytes go; dismissing it cancels the download. A
// single instance serves every download of its window.
static std::string LaufeySecurityOriginString(WKSecurityOrigin* origin) {
  if (!origin || !origin.protocol)
    return "";
  std::string out = origin.protocol.UTF8String ?: "";
  out += "://";
  if (origin.host)
    out += origin.host.UTF8String ?: "";
  if (origin.port != 0)
    out += ":" + std::to_string(static_cast<long>(origin.port));
  return out;
}

API_AVAILABLE(macos(11.3))
@interface LaufeyDownloadDelegate : NSObject <WKDownloadDelegate>
@property(nonatomic, assign) WKWebViewBackend* backend;
@property(nonatomic, assign) uint32_t windowId;
// The origin of the frame each download started in (an `<a download>`
// click's source frame), for macOS before 15.2 (no originatingFrame).
@property(nonatomic, strong) NSMapTable<WKDownload*, NSString*>* initiators;
- (void)noteDownload:(WKDownload*)download initiator:(NSString*)initiator;
@end

@implementation LaufeyDownloadDelegate

- (void)noteDownload:(WKDownload*)download initiator:(NSString*)initiator {
  if (!initiator)
    return;
  if (!self.initiators)
    self.initiators = [NSMapTable weakToStrongObjectsMapTable];
  [self.initiators setObject:initiator forKey:download];
}

- (void)download:(WKDownload*)download
    decideDestinationUsingResponse:(NSURLResponse*)response
                 suggestedFilename:(NSString*)suggestedFilename
                 completionHandler:
                     (void (^)(NSURL* _Nullable))completionHandler {
  // The frame that started it (nil for a main-frame navigation WebKit
  // reports none for: its URL is the guard's already).
  std::string initiator;
#if defined(__MAC_15_2) && __MAC_OS_X_VERSION_MAX_ALLOWED >= __MAC_15_2
  // originatingFrame: the macOS 15.2 SDK and later.
  if (@available(macOS 15.2, *)) {
    if (download.originatingFrame)
      initiator =
          LaufeySecurityOriginString(download.originatingFrame.securityOrigin);
  }
#endif
  if (initiator.empty()) {
    NSString* noted = [self.initiators objectForKey:download];
    if (noted.UTF8String)
      initiator = noted.UTF8String;
  }
  NSString* original = download.originalRequest.URL.absoluteString;
  NSString* final_url = response.URL.absoluteString ?: original;
  std::string url = final_url.UTF8String ?: "";
  laufey_common::DownloadPolicy& policy =
      laufey_common::DownloadPolicy::Instance();
  laufey_common::DownloadDecision decision =
      laufey_common::DownloadDecision::kForeignOrigin;
  if (!self.backend || self.windowId == 0) {
    // No window to ask over: refuse.
  } else if (original && original.UTF8String &&
             policy.TakeEmbedderDownload(self.windowId, original.UTF8String)) {
    decision = laufey_common::DownloadDecision::kAsk;
  } else if (original && original.UTF8String &&
             !policy.OriginAllowed(self.windowId, original.UTF8String,
                                   initiator)) {
    url = original.UTF8String;
  } else {
    decision = policy.Decide(self.windowId, url, initiator);
  }
  if (decision != laufey_common::DownloadDecision::kAsk) {
    laufey_common::LogRefusedDownload(url, decision);
    completionHandler(nil);
    return;
  }

  void (^handler)(NSURL* _Nullable) = [completionHandler copy];
  WKWebViewBackend* backend = self.backend;
  uint32_t window_id = self.windowId;
  laufey_common::AskDownloadDestination(
      suggestedFilename.UTF8String ?: "",
      [backend, window_id](const laufey_file_dialog_options_t* options,
                           laufey_file_dialog_result_fn callback,
                           void* user_data) {
        return backend->ShowFileDialog(window_id, options, callback, user_data);
      },
      [handler](std::string path) {
        dispatch_async(dispatch_get_main_queue(), ^{
          if (path.empty()) {
            handler(nil);
            return;
          }
          NSString* chosen = [NSString stringWithUTF8String:path.c_str()];
          if (!chosen) {
            handler(nil);
            return;
          }
          // WKDownload refuses a destination that exists. The save panel
          // asked before replacing it, so a regular file there goes (never
          // a directory or a link's target).
          NSFileManager* fm = [NSFileManager defaultManager];
          NSDictionary* attrs = [fm attributesOfItemAtPath:chosen error:nil];
          if (attrs && [attrs[NSFileType] isEqualToString:NSFileTypeRegular]) {
            [fm removeItemAtPath:chosen error:nil];
          }
          handler([NSURL fileURLWithPath:chosen]);
        });
      });
}

@end

@interface LaufeyNavigationDelegate : NSObject <WKNavigationDelegate>
@property(nonatomic, assign) uint32_t windowId;
@property(nonatomic, assign) WKWebViewBackend* backend;
// LaufeyDownloadDelegate* (macOS 11.3+) — the weak WKDownload.delegate needs
// an owner that outlives the download, and this delegate is retained by the
// window's state.
@property(nonatomic, strong) id downloadDelegate;
@end

@implementation LaufeyNavigationDelegate

// The navigation guard (API 48, laufey_navigation_guard.h): a top-level
// navigation to an origin the window may not load is cancelled, and an
// http(s) destination opens in the OS browser. WebKit asks again for each
// server redirect, so a redirect to another origin is refused too. A
// navigation with no target frame is a new-window request, which the UI
// delegate's createWebView hook handles; a sub-frame is the page's CSP's.
- (void)webView:(WKWebView*)webView
    decidePolicyForNavigationAction:(WKNavigationAction*)navigationAction
                    decisionHandler:
                        (void (^)(WKNavigationActionPolicy))decisionHandler {
  WKFrameInfo* target = navigationAction.targetFrame;
  NSURL* url = navigationAction.request.URL;
  NSString* absolute = url.absoluteString;
  // `shouldPerformDownload` is set for `<a download>` clicks: the navigation
  // has to be turned into a download here or the engine drops it.
  WKNavigationActionPolicy allow = WKNavigationActionPolicyAllow;
  if (@available(macOS 11.3, *)) {
    if (navigationAction.shouldPerformDownload)
      allow = WKNavigationActionPolicyDownload;
  }
  // A download link to the app's own scheme: WebKit's download of it never
  // starts (scheme_download.h), so laufey saves it.
  if (allow != WKNavigationActionPolicyAllow && absolute.UTF8String &&
      laufey_common::IsAppSchemeUrl(absolute.UTF8String)) {
    decisionHandler(WKNavigationActionPolicyCancel);
    NSURLRequest* request = navigationAction.request;
    std::vector<std::pair<std::string, std::string>> headers;
    for (NSString* key in request.allHTTPHeaderFields) {
      NSString* value = request.allHTTPHeaderFields[key];
      if (key.UTF8String && value.UTF8String)
        headers.emplace_back(key.UTF8String, value.UTF8String);
    }
    WKFrameInfo* source = navigationAction.sourceFrame;
    [self startSchemeDownload:absolute.UTF8String
                    initiator:source ? LaufeySecurityOriginString(
                                           source.securityOrigin)
                                     : std::string()
                       method:request.HTTPMethod.UTF8String ?: "GET"
                      headers:LaufeyFlattenHeaders(headers)
                    suggested:""];
    return;
  }
  if (!target || !target.isMainFrame || !absolute) {
    decisionHandler(allow);
    return;
  }
  std::string urlString = absolute.UTF8String ? absolute.UTF8String : "";
  uint32_t windowId = self.windowId;
  // Will-navigate (API 56): the embedder sees the navigation first, and the
  // navigation waits for its answer (WebKit lets a decision come later).
  auto& will = laufey_common::WillNavigateRequests::Instance();
  bool embedder = will.TakeEmbedderNavigation(windowId, urlString);
  WKNavigationType type = navigationAction.navigationType;
  bool history =
      type == WKNavigationTypeBackForward || type == WKNavigationTypeReload;
  if (!embedder && !history && will.HandlerSet() &&
      laufey_common::WillNavigateReported(urlString)) {
    WKFrameInfo* source = navigationAction.sourceFrame;
    NSString* initiator = source ? source.request.URL.absoluteString : nil;
    void (^decide)(WKNavigationActionPolicy) = [decisionHandler copy];
    auto start =
        will.Ask(windowId, urlString, initiator.UTF8String ?: "",
                 LaufeyNavigationKind(navigationAction),
                 [decide, windowId, urlString, url, allow](uint32_t decision) {
                   dispatch_async(dispatch_get_main_queue(), ^{
                     if (decision == LAUFEY_NAVIGATION_ALLOW)
                       decide(allow);
                     else if (decision == LAUFEY_NAVIGATION_REFUSE)
                       decide(WKNavigationActionPolicyCancel);
                     else
                       LaufeyApplyNavigationGuard(windowId, urlString, url,
                                                  allow, decide);
                   });
                 });
    if (start == laufey_common::WillNavigateStart::kAsked)
      return;
  }
  LaufeyApplyNavigationGuard(windowId, urlString, url, allow, decisionHandler);
}

// The main frame committed a navigation to another document (WebKit doesn't
// call this for a same-document one): a microphone / camera request the old
// document waits on is refused, so a late answer never reaches the new one
// (laufey_media_capture.h); the same goes for a bridge call it made.
- (void)webView:(WKWebView*)webView
    didCommitNavigation:(WKNavigation*)navigation {
  laufey_common::MediaCaptureRequests::Instance().ForgetDocument(self.windowId);
  RuntimeLoader::GetInstance()->ForgetJsCallsOfDocument(self.windowId);
  laufey_webauthn_mac::DocumentChanging((__bridge void*)webView);
  // The old document's autofill events go; sub-frames' topOrigin is the new
  // document's (autofill_bridge_mac.h).
  laufey_autofill_mac::DocumentCommitted((__bridge void*)webView);
  // A pending FedCM request of the old document ends (fedcm_bridge_mac.h).
  laufey_fedcm_mac::DocumentCommitted((__bridge void*)webView);
}

// The main frame started a navigation: a WebAuthn ceremony of the page that
// may be leaving ends (webauthn_bridge_mac.h).
- (void)webView:(WKWebView*)webView
    didStartProvisionalNavigation:(WKNavigation*)navigation {
  laufey_webauthn_mac::DocumentChanging((__bridge void*)webView);
}

// Fired when a main-frame navigation finishes loading. Used to reveal a window
// created with LAUFEY_WINDOW_FLAG_HIDDEN once it has real content to show.
- (void)webView:(WKWebView*)webView
    didFinishNavigation:(WKNavigation*)navigation {
  RuntimeLoader::GetInstance()->DispatchPageLoadEvent(self.windowId);
}

// Downloads are opt-in: the navigation has to be turned into one (see
// decidePolicyForNavigationAction above, for `<a download>` clicks) or the
// engine cancels it. A response whose type can't be displayed (an attachment)
// is the other entry point. Everything else keeps the default allow path.
- (void)webView:(WKWebView*)webView
    decidePolicyForNavigationResponse:(WKNavigationResponse*)navigationResponse
                      decisionHandler:(void (^)(WKNavigationResponsePolicy))
                                          decisionHandler {
  NSURLResponse* response = navigationResponse.response;
  std::string url = response.URL.absoluteString.UTF8String ?: "";
  // What the response said: a scheme response's own headers as the app's
  // handler sent them (SchemeResponseNotes), else the engine's copy.
  laufey_common::SchemeResponseNotes::Note note;
  bool noted = laufey_common::IsAppSchemeUrl(url) &&
               laufey_common::SchemeResponseNotes::Instance().Find(url, &note);
  std::string disposition = note.disposition;
  if (!noted && [response isKindOfClass:[NSHTTPURLResponse class]]) {
    NSString* value = [(NSHTTPURLResponse*)response
        valueForHTTPHeaderField:@"Content-Disposition"];
    if (value.UTF8String)
      disposition = value.UTF8String;
  }
  // A download: an attachment (even of a type the view could show, as in a
  // browser), or a type it can't show.
  bool download = laufey_common::IsAttachmentDisposition(disposition) ||
                  !navigationResponse.canShowMIMEType;
  if (download && laufey_common::IsAppSchemeUrl(url)) {
    // WebKit's download of a scheme-handler load never starts
    // (scheme_download.h): cancel it and save the URL here.
    decisionHandler(WKNavigationResponsePolicyCancel);
    [self startSchemeDownload:url
                    initiator:""
                       method:noted ? note.method : "GET"
                      headers:note.flat_request_headers
                    suggested:laufey_common::SchemeDownloadName(
                                  url, disposition,
                                  response.suggestedFilename.UTF8String ?: "")];
    return;
  }
  WKNavigationResponsePolicy policy = WKNavigationResponsePolicyAllow;
  if (@available(macOS 11.3, *)) {
    if (download) {
      policy = WKNavigationResponsePolicyDownload;
    }
  }
  decisionHandler(policy);
}

// Saves `url`, on the app's own scheme, through the app's scheme handler
// (scheme_download.h): the download policy, the save dialog, then a GET.
- (void)startSchemeDownload:(const std::string&)url
                  initiator:(const std::string&)initiator
                     method:(const std::string&)method
                    headers:(const std::string&)flatHeaders
                  suggested:(const std::string&)suggested {
  WKWebViewBackend* backend = self.backend;
  uint32_t window_id = backend ? self.windowId : 0;
  laufey_webview::StartSchemeDownload(
      window_id, url, initiator, method, flatHeaders, suggested,
      [backend, window_id](const laufey_file_dialog_options_t* options,
                           laufey_file_dialog_result_fn callback,
                           void* user_data) {
        return backend->ShowFileDialog(window_id, options, callback, user_data);
      },
      [](std::function<void()> fn) {
        auto task = std::make_shared<std::function<void()>>(std::move(fn));
        dispatch_async(dispatch_get_main_queue(), ^{
          (*task)();
        });
      });
}

- (void)adoptDownload:(WKDownload*)download
            initiator:(WKFrameInfo*)frame API_AVAILABLE(macos(11.3)) {
  if (!self.downloadDelegate) {
    LaufeyDownloadDelegate* delegate = [[LaufeyDownloadDelegate alloc] init];
    delegate.backend = self.backend;
    delegate.windowId = self.windowId;
    self.downloadDelegate = delegate;
  }
  LaufeyDownloadDelegate* delegate =
      (LaufeyDownloadDelegate*)self.downloadDelegate;
  if (frame) {
    std::string origin = LaufeySecurityOriginString(frame.securityOrigin);
    [delegate noteDownload:download
                 initiator:[NSString stringWithUTF8String:origin.c_str()]];
  }
  download.delegate = delegate;
}

- (void)webView:(WKWebView*)webView
     navigationAction:(WKNavigationAction*)navigationAction
    didBecomeDownload:(WKDownload*)download API_AVAILABLE(macos(11.3)) {
  [self adoptDownload:download initiator:navigationAction.sourceFrame];
}

- (void)webView:(WKWebView*)webView
    navigationResponse:(WKNavigationResponse*)navigationResponse
     didBecomeDownload:(WKDownload*)download API_AVAILABLE(macos(11.3)) {
  [self adoptDownload:download initiator:nil];
}

@end

namespace {

// NSEvent → W3C key/code lives in backend-common
// (laufey_common::NSEventKeyToKey / NSEventKeyToCode). Local aliases keep the
// existing callers compiling.
inline std::string NSEventKeyToString(NSEvent* event) {
  return laufey_common::NSEventKeyToKey((__bridge void*)event);
}
inline std::string NSEventKeyCodeToCode(unsigned short keyCode) {
  return laufey_common::NSEventKeyToCode(keyCode);
}

// FlagsChanged has no `characters`. Map the hardware key to the Web `key`.
std::string ModifierKeyFromKeyCode(unsigned short keyCode) {
  switch (keyCode) {
    case 56:
    case 60:
      return "Shift";
    case 59:
    case 62:
      return "Control";
    case 58:
    case 61:
      return "Alt";
    case 54:
    case 55:
      return "Meta";
    default:
      return "";
  }
}

bool ModifierFlagIsDown(unsigned short keyCode, NSEventModifierFlags flags) {
  switch (keyCode) {
    case 56:
    case 60:
      return (flags & NSEventModifierFlagShift) != 0;
    case 59:
    case 62:
      return (flags & NSEventModifierFlagControl) != 0;
    case 58:
    case 61:
      return (flags & NSEventModifierFlagOption) != 0;
    case 54:
    case 55:
      return (flags & NSEventModifierFlagCommand) != 0;
    default:
      return false;
  }
}

// NSEvent.clickCount is 0 on some mouse-up deliveries. Keep the press count
// so `click.detail` matches a browser (1 for a single click).
int32_t ResolveClickCount(int state, int32_t click_count) {
  static int32_t last_click_count = 1;
  if (state == LAUFEY_MOUSE_PRESSED) {
    if (click_count < 1)
      click_count = 1;
    last_click_count = click_count;
    return click_count;
  }
  return click_count >= 1 ? click_count : last_click_count;
}

uint32_t NSModifierFlagsToLaufey(NSEventModifierFlags flags) {
  uint32_t modifiers = 0;
  if (flags & NSEventModifierFlagShift)
    modifiers |= LAUFEY_MOD_SHIFT;
  if (flags & NSEventModifierFlagControl)
    modifiers |= LAUFEY_MOD_CONTROL;
  if (flags & NSEventModifierFlagOption)
    modifiers |= LAUFEY_MOD_ALT;
  if (flags & NSEventModifierFlagCommand)
    modifiers |= LAUFEY_MOD_META;
  return modifiers;
}

int NSButtonToLaufey(NSInteger buttonNumber) {
  switch (buttonNumber) {
    case 0:
      return LAUFEY_MOUSE_BUTTON_LEFT;
    case 1:
      return LAUFEY_MOUSE_BUTTON_RIGHT;
    case 2:
      return LAUFEY_MOUSE_BUTTON_MIDDLE;
    case 3:
      return LAUFEY_MOUSE_BUTTON_BACK;
    case 4:
      return LAUFEY_MOUSE_BUTTON_FORWARD;
    default:
      return LAUFEY_MOUSE_BUTTON_LEFT;
  }
}

}  // namespace

// --- WKWebViewBackend implementation ---

WKWebViewBackend::WKWebViewBackend() {
  // "allowPopups": "window": a popup's view finds its new window's page.
  laufey_child_webview_mac::SetPageViewLookup([this](uint32_t window_id) {
    std::lock_guard<std::mutex> lock(windows_mutex_);
    MacWindowState* state = GetWindow(window_id);
    return state ? (__bridge void*)state->webview : nullptr;
  });
}

WKWebViewBackend::~WKWebViewBackend() {
  RemoveGlobalMonitors();
  // Close all remaining windows
  std::lock_guard<std::mutex> lock(windows_mutex_);
  for (auto& [wid, state] : windows_) {
    @autoreleasepool {
      if (state.focus_observer)
        [[NSNotificationCenter defaultCenter]
            removeObserver:state.focus_observer];
      if (state.blur_observer)
        [[NSNotificationCenter defaultCenter]
            removeObserver:state.blur_observer];
      if (state.resize_observer)
        [[NSNotificationCenter defaultCenter]
            removeObserver:state.resize_observer];
      if (state.move_observer)
        [[NSNotificationCenter defaultCenter]
            removeObserver:state.move_observer];
      if (state.webview) {
        [state.webview.configuration.userContentController
            removeScriptMessageHandlerForName:@"laufey"];
        laufey_webauthn_mac::Detach((__bridge void*)state.webview);
        laufey_autofill_mac::Detach((__bridge void*)state.webview);
        laufey_fedcm_mac::Detach((__bridge void*)state.webview);
      }
      // Detach the delegate: AppKit may keep an on-screen window alive past
      // this destructor, and its windowWillClose: would otherwise call back
      // into this destroyed backend.
      if (state.window)
        [state.window setDelegate:nil];
      UnregisterNSWindow(state.window);
    }
  }
  windows_.clear();
}

MacWindowState* WKWebViewBackend::GetWindow(uint32_t window_id) {
  auto it = windows_.find(window_id);
  return it != windows_.end() ? &it->second : nullptr;
}

// While a window that asked for BackgroundThrottling::None is open, the app
// holds a user-initiated NSProcessInfo activity, so macOS never puts the app
// into App Nap while that window is hidden (App Nap coalesces the timers of a
// napping app, and WebKit runs a page's web content process on the app's
// behalf). Idle system sleep is still allowed. Under windows_mutex_.
void WKWebViewBackend::UpdateUnthrottledActivityLocked() {
  bool wanted = false;
  for (const auto& [wid, policy] : background_throttling_) {
    if (policy == LAUFEY_BACKGROUND_THROTTLING_NONE) {
      wanted = true;
      break;
    }
  }
  NSProcessInfo* info = [NSProcessInfo processInfo];
  if (wanted && !unthrottled_activity_) {
    unthrottled_activity_ = [info
        beginActivityWithOptions:NSActivityUserInitiatedAllowingIdleSystemSleep
                          reason:@"a window's page runs unthrottled while "
                                 @"hidden (BackgroundThrottling::None)"];
  } else if (!wanted && unthrottled_activity_) {
    [info endActivity:unthrottled_activity_];
    unthrottled_activity_ = nil;
  }
}

void WKWebViewBackend::RemoveWindowState(uint32_t window_id) {
  background_throttling_.erase(window_id);
  UpdateUnthrottledActivityLocked();
  auto it = windows_.find(window_id);
  if (it == windows_.end())
    return;

  // Its child web views close with it (each fires CLOSED).
  laufey_child_webview_mac::CloseAllForWindow(window_id);

  auto& state = it->second;
  @autoreleasepool {
    if (state.focus_observer)
      [[NSNotificationCenter defaultCenter]
          removeObserver:state.focus_observer];
    if (state.blur_observer)
      [[NSNotificationCenter defaultCenter] removeObserver:state.blur_observer];
    if (state.resize_observer)
      [[NSNotificationCenter defaultCenter]
          removeObserver:state.resize_observer];
    if (state.move_observer)
      [[NSNotificationCenter defaultCenter] removeObserver:state.move_observer];
    if (state.webview && state.title_observer)
      [state.webview removeObserver:state.title_observer forKeyPath:@"title"];
    if (state.webview) {
      [state.webview.configuration.userContentController
          removeScriptMessageHandlerForName:@"laufey"];
      laufey_webauthn_mac::Detach((__bridge void*)state.webview);
      laufey_autofill_mac::Detach((__bridge void*)state.webview);
      laufey_fedcm_mac::Detach((__bridge void*)state.webview);
    }
    if (state.window) {
      [state.window setDelegate:nil];
      laufey_common::MacUnwatchWindowState((__bridge void*)state.window);
    }
    UnregisterNSWindow(state.window);
  }
  laufey_common::ForgetWindow(window_id);
  windows_.erase(it);
}

void WKWebViewBackend::CollectAndDetachChildrenLocked(
    uint32_t parent_id, NSWindow* parent_win,
    std::vector<std::pair<uint32_t, NSWindow*>>* out) {
  std::vector<uint32_t> child_ids;
  for (auto& [cid, st] : windows_) {
    if (st.parent_window_id == parent_id)
      child_ids.push_back(cid);
  }
  for (uint32_t cid : child_ids) {
    auto it = windows_.find(cid);
    if (it == windows_.end())
      continue;
    NSWindow* child_win = it->second.window;
    if (child_win) {
      if (NSWindow* attached_parent = [child_win parentWindow])
        [attached_parent removeChildWindow:child_win];
      else if (parent_win)
        [parent_win removeChildWindow:child_win];
    }
    // Recursively detach any grandchildren too.
    CollectAndDetachChildrenLocked(cid, child_win, out);
    RemoveWindowState(cid);
    if (child_win)
      out->push_back({cid, child_win});
  }
}

void WKWebViewBackend::PropagateLevelToChildrenLocked(uint32_t parent_id,
                                                      NSWindow* parent_win) {
  if (!parent_win)
    return;
  NSWindowLevel level = [parent_win level];
  for (auto& [cid, st] : windows_) {
    if (st.parent_window_id != parent_id || st.has_explicit_level || !st.window)
      continue;
    [st.window setLevel:level];
    if ([st.window parentWindow] == parent_win) {
      [st.window orderWindow:NSWindowAbove
                  relativeTo:[parent_win windowNumber]];
    }
    PropagateLevelToChildrenLocked(cid, st.window);
  }
}

void WKWebViewBackend::OnWindowClosedByUser(uint32_t window_id) {
  // Main thread (AppKit delivers windowWillClose: there); safe to take the
  // lock and tear down state while the window finishes closing.
  NSWindow* win = nil;
  std::vector<std::pair<uint32_t, NSWindow*>> closed_children;
  {
    std::lock_guard<std::mutex> lock(windows_mutex_);
    if (auto* state = GetWindow(window_id)) {
      win = state->window;
      if (win) {
        if (NSWindow* parent_win = [win parentWindow])
          [parent_win removeChildWindow:win];
      }
    }
    CollectAndDetachChildrenLocked(window_id, win, &closed_children);
    RemoveWindowState(window_id);
  }
  // A microphone / camera request it waits on is refused (outside the lock).
  laufey_common::MediaCaptureRequests::Instance().ForgetWindow(window_id);
  laufey_common::WillNavigateRequests::Instance().ForgetWindow(window_id);
  // A passkey sheet anchored to the window ends with it (`cancelled`).
  // Outside the lock: the result callback may re-enter the backend.
  if (win) {
    laufey_common::PasskeyWindowClosing((__bridge const void*)win);
    // So does an auth session sheet (`cancelled`).
    laufey_common::AuthSessionWindowClosing((__bridge const void*)win);
  }
  for (auto& [cid, child_win] : closed_children) {
    laufey_common::MediaCaptureRequests::Instance().ForgetWindow(cid);
    laufey_common::WillNavigateRequests::Instance().ForgetWindow(cid);
    laufey_common::PasskeyWindowClosing((__bridge const void*)child_win);
    laufey_common::AuthSessionWindowClosing((__bridge const void*)child_win);
    laufey_common::MacForgetInvisibleHide((__bridge void*)child_win);
    [child_win close];
  }
}

void WKWebViewBackend::InstallGlobalMonitors() {
  if (monitors_installed_)
    return;
  monitors_installed_ = true;

  keyboard_monitor_ = [NSEvent
      addLocalMonitorForEventsMatchingMask:(NSEventMaskKeyDown |
                                            NSEventMaskKeyUp |
                                            NSEventMaskFlagsChanged)
                                   handler:^NSEvent*(NSEvent* event) {
                                     NSWindow* win = [event window];
                                     uint32_t wid = LaufeyIdForNSWindow(win);
                                     if (wid == 0)
                                       return event;
                                     // Keys typed into a child web view are
                                     // its page's (API 58): never the
                                     // window's keyboard events. Its
                                     // forwarded / unhandled keys reach the
                                     // embedder as the view's KEY events.
                                     if (laufey_child_webview_mac::
                                             OwnsResponder((__bridge void*)win
                                                               .firstResponder))
                                       return event;

                                     uint32_t modifiers =
                                         NSModifierFlagsToLaufey(
                                             [event modifierFlags]);
                                     if ([event type] ==
                                         NSEventTypeFlagsChanged) {
                                       unsigned short kc = [event keyCode];
                                       std::string key =
                                           ModifierKeyFromKeyCode(kc);
                                       if (key.empty())
                                         return event;
                                       int state =
                                           ModifierFlagIsDown(
                                               kc, [event modifierFlags])
                                               ? LAUFEY_KEY_PRESSED
                                               : LAUFEY_KEY_RELEASED;
                                       std::string code =
                                           NSEventKeyCodeToCode(kc);
                                       RuntimeLoader::GetInstance()
                                           ->DispatchKeyboardEvent(
                                               wid, state, key.c_str(),
                                               code.c_str(), modifiers, false);
                                       return event;
                                     }

                                     int state =
                                         ([event type] == NSEventTypeKeyDown)
                                             ? LAUFEY_KEY_PRESSED
                                             : LAUFEY_KEY_RELEASED;
                                     std::string key =
                                         NSEventKeyToString(event);
                                     std::string code =
                                         NSEventKeyCodeToCode([event keyCode]);
                                     bool repeat = [event isARepeat];

                                     RuntimeLoader::GetInstance()
                                         ->DispatchKeyboardEvent(
                                             wid, state, key.c_str(),
                                             code.c_str(), modifiers, repeat);

                                     return event;
                                   }];

  mouse_monitor_ = [NSEvent
      addLocalMonitorForEventsMatchingMask:(NSEventMaskLeftMouseDown |
                                            NSEventMaskLeftMouseUp |
                                            NSEventMaskRightMouseDown |
                                            NSEventMaskRightMouseUp |
                                            NSEventMaskOtherMouseDown |
                                            NSEventMaskOtherMouseUp)
                                   handler:^NSEvent*(NSEvent* event) {
                                     NSWindow* win = [event window];
                                     uint32_t wid = LaufeyIdForNSWindow(win);
                                     if (wid == 0)
                                       return event;
                                     // Clicks, moves and scrolls inside a child
                                     // web view are its page's (API 58), never
                                     // the window's.
                                     if (laufey_child_webview_mac::
                                             OwnsEventLocation(
                                                 (__bridge void*)event))
                                       return event;

                                     int state;
                                     switch ([event type]) {
                                       case NSEventTypeLeftMouseDown:
                                       case NSEventTypeRightMouseDown:
                                       case NSEventTypeOtherMouseDown:
                                         state = LAUFEY_MOUSE_PRESSED;
                                         break;
                                       default:
                                         state = LAUFEY_MOUSE_RELEASED;
                                         break;
                                     }

                                     int button =
                                         NSButtonToLaufey([event buttonNumber]);
                                     uint32_t modifiers =
                                         NSModifierFlagsToLaufey(
                                             [event modifierFlags]);
                                     int32_t click_count = ResolveClickCount(
                                         state, (int32_t)[event clickCount]);

                                     NSPoint loc = [event locationInWindow];
                                     double x = loc.x;
                                     double y = 0;
                                     if (win) {
                                       y = [win contentLayoutRect].size.height -
                                           loc.y;
                                     }

                                     RuntimeLoader::GetInstance()
                                         ->DispatchMouseClickEvent(
                                             wid, state, button, x, y,
                                             modifiers, click_count);

                                     return event;
                                   }];

  mouse_move_monitor_ = [NSEvent
      addLocalMonitorForEventsMatchingMask:(NSEventMaskMouseMoved |
                                            NSEventMaskLeftMouseDragged |
                                            NSEventMaskRightMouseDragged |
                                            NSEventMaskOtherMouseDragged)
                                   handler:^NSEvent*(NSEvent* event) {
                                     NSWindow* win = [event window];
                                     uint32_t wid = LaufeyIdForNSWindow(win);
                                     if (wid == 0)
                                       return event;
                                     // Clicks, moves and scrolls inside a child
                                     // web view are its page's (API 58), never
                                     // the window's.
                                     if (laufey_child_webview_mac::
                                             OwnsEventLocation(
                                                 (__bridge void*)event))
                                       return event;

                                     uint32_t modifiers =
                                         NSModifierFlagsToLaufey(
                                             [event modifierFlags]);
                                     NSPoint loc = [event locationInWindow];
                                     double x = loc.x;
                                     double y = 0;
                                     if (win) {
                                       y = [win contentLayoutRect].size.height -
                                           loc.y;
                                     }

                                     RuntimeLoader::GetInstance()
                                         ->DispatchMouseMoveEvent(wid, x, y,
                                                                  modifiers);
                                     return event;
                                   }];

  scroll_monitor_ = [NSEvent
      addLocalMonitorForEventsMatchingMask:NSEventMaskScrollWheel
                                   handler:^NSEvent*(NSEvent* event) {
                                     NSWindow* win = [event window];
                                     uint32_t wid = LaufeyIdForNSWindow(win);
                                     if (wid == 0)
                                       return event;
                                     // Clicks, moves and scrolls inside a child
                                     // web view are its page's (API 58), never
                                     // the window's.
                                     if (laufey_child_webview_mac::
                                             OwnsEventLocation(
                                                 (__bridge void*)event))
                                       return event;

                                     double delta_x = [event scrollingDeltaX];
                                     double delta_y = [event scrollingDeltaY];
                                     uint32_t modifiers =
                                         NSModifierFlagsToLaufey(
                                             [event modifierFlags]);

                                     int32_t delta_mode =
                                         [event hasPreciseScrollingDeltas]
                                             ? LAUFEY_WHEEL_DELTA_PIXEL
                                             : LAUFEY_WHEEL_DELTA_LINE;

                                     NSPoint loc = [event locationInWindow];
                                     double x = loc.x;
                                     double y = 0;
                                     if (win) {
                                       y = [win contentLayoutRect].size.height -
                                           loc.y;
                                     }

                                     RuntimeLoader::GetInstance()
                                         ->DispatchWheelEvent(
                                             wid, delta_x, delta_y, x, y,
                                             modifiers, delta_mode);
                                     return event;
                                   }];
}

void WKWebViewBackend::RemoveGlobalMonitors() {
  @autoreleasepool {
    if (keyboard_monitor_) {
      [NSEvent removeMonitor:keyboard_monitor_];
      keyboard_monitor_ = nil;
    }
    if (mouse_monitor_) {
      [NSEvent removeMonitor:mouse_monitor_];
      mouse_monitor_ = nil;
    }
    if (mouse_move_monitor_) {
      [NSEvent removeMonitor:mouse_move_monitor_];
      mouse_move_monitor_ = nil;
    }
    if (scroll_monitor_) {
      [NSEvent removeMonitor:scroll_monitor_];
      scroll_monitor_ = nil;
    }
    if (forward_mouse_monitor_) {
      [NSEvent removeMonitor:forward_mouse_monitor_];
      forward_mouse_monitor_ = nil;
    }
    if (forward_mouse_move_monitor_) {
      [NSEvent removeMonitor:forward_mouse_move_monitor_];
      forward_mouse_move_monitor_ = nil;
    }
    if (forward_scroll_monitor_) {
      [NSEvent removeMonitor:forward_scroll_monitor_];
      forward_scroll_monitor_ = nil;
    }
  }
}

void WKWebViewBackend::CreateWindow(uint32_t window_id, int width, int height) {
  CreateWindowEx(window_id, width, height, 0);
}

void WKWebViewBackend::CreateWindowEx(uint32_t window_id, int width, int height,
                                      uint32_t flags) {
  {
    std::lock_guard<std::mutex> lock(windows_mutex_);
    background_throttling_[window_id] =
        laufey_common::BackgroundThrottlingFromFlags(flags);
    UpdateUnthrottledActivityLocked();
  }
  dispatch_async(dispatch_get_main_queue(), ^{
    @autoreleasepool {
      CreateWindowOnMain(window_id, 0, nil, width, height, flags);
    }
  });
}

bool WKWebViewBackend::CreateChildWindow(uint32_t window_id,
                                         uint32_t parent_window_id, int width,
                                         int height, uint32_t flags) {
  if (parent_window_id == 0 || parent_window_id == window_id)
    return false;
  __block bool created = false;
  bool ran = laufey_common::RunOnMainSync(^{
    @autoreleasepool {
      NSWindow* parent_win = nil;
      {
        std::lock_guard<std::mutex> lock(windows_mutex_);
        if (auto* parent = GetWindow(parent_window_id)) {
          parent_win = parent->window;
          background_throttling_[window_id] =
              laufey_common::BackgroundThrottlingFromFlags(flags);
          UpdateUnthrottledActivityLocked();
        }
      }
      if (!parent_win)
        return;
      CreateWindowOnMain(window_id, parent_window_id, parent_win, width, height,
                         flags);
      created = true;
    }
  });
  return ran && created;
}

void WKWebViewBackend::CreateWindowOnMain(uint32_t window_id,
                                          uint32_t parent_window_id,
                                          NSWindow* parent_win, int width,
                                          int height, uint32_t flags) {
  InstallGlobalMonitors();

  bool frameless = (flags & LAUFEY_WINDOW_FLAG_FRAMELESS) != 0;
  bool no_activate = (flags & LAUFEY_WINDOW_FLAG_NO_ACTIVATE) != 0;
  bool transparent = (flags & LAUFEY_WINDOW_FLAG_TRANSPARENT) != 0;
  // Ignored on a frameless window, which has no title bar to begin with.
  bool transparent_titlebar =
      !frameless && (flags & LAUFEY_WINDOW_FLAG_TRANSPARENT_TITLEBAR) != 0;

  NSRect frame = NSMakeRect(0, 0, width, height);
  NSWindowStyleMask style = NSWindowStyleMaskClosable |
                            NSWindowStyleMaskMiniaturizable |
                            NSWindowStyleMaskResizable;
  if (frameless) {
    // Drop the title bar and standard chrome; borderless content area.
    style = NSWindowStyleMaskBorderless | NSWindowStyleMaskResizable;
  } else {
    style |= NSWindowStyleMaskTitled;
  }
  if (transparent_titlebar) {
    // Let the content view extend the full height of the window, up under
    // the title bar (made transparent below).
    style |= NSWindowStyleMaskFullSizeContentView;
  }

  NSWindow* window;
  if (no_activate) {
    // A real non-activating NSPanel can take key focus without activating
    // the app. When attached to a parent window (API 70), it shares the
    // parent's level and Space instead of floating globally above all apps.
    style |= NSWindowStyleMaskNonactivatingPanel;
    NSPanel* panel =
        [[LaufeyPanel alloc] initWithContentRect:frame
                                       styleMask:style
                                         backing:NSBackingStoreBuffered
                                           defer:NO];
    [panel setBecomesKeyOnlyIfNeeded:YES];
    [panel setHidesOnDeactivate:NO];
    if (parent_win) {
      [panel setFloatingPanel:NO];
      [panel setLevel:[parent_win level]];
      [panel setCollectionBehavior:NSWindowCollectionBehaviorTransient |
                                   NSWindowCollectionBehaviorIgnoresCycle];
    } else {
      [panel setFloatingPanel:YES];
      [panel setLevel:NSPopUpMenuWindowLevel];
      [panel setCollectionBehavior:NSWindowCollectionBehaviorCanJoinAllSpaces |
                                   NSWindowCollectionBehaviorTransient |
                                   NSWindowCollectionBehaviorIgnoresCycle];
    }
    window = panel;
  } else if (frameless) {
    // Borderless windows must be told they can become key/main, otherwise
    // they receive no keyboard or mouse input (see LaufeyKeyableWindow).
    window =
        [[LaufeyKeyableWindow alloc] initWithContentRect:frame
                                               styleMask:style
                                                 backing:NSBackingStoreBuffered
                                                   defer:NO];
    if (parent_win) {
      [window setLevel:[parent_win level]];
      [window setCollectionBehavior:NSWindowCollectionBehaviorTransient |
                                    NSWindowCollectionBehaviorIgnoresCycle];
    }
  } else {
    window = [[NSWindow alloc] initWithContentRect:frame
                                         styleMask:style
                                           backing:NSBackingStoreBuffered
                                             defer:NO];
    if (parent_win) {
      [window setLevel:[parent_win level]];
      [window setCollectionBehavior:NSWindowCollectionBehaviorTransient |
                                    NSWindowCollectionBehaviorIgnoresCycle];
    }
  }
  // Under ARC this object's lifetime is owned entirely by our strong
  // references (the windows_ map, the local `win` in CloseWindow, and the
  // event-monitor / notification blocks that capture it). AppKit's legacy
  // default is releasedWhenClosed == YES, which makes `[window close]`
  // perform an *extra* release that ARC never balances. That over-release
  // deallocates the window while it is still referenced, and the stale
  // pointer is drained on the next main-thread autorelease-pool cleanup —
  // an EXC_BAD_ACCESS (freed 0xa1a1a1a1 pattern) seconds after the window
  // closes. Opt out so ARC is the sole owner of the window's lifetime.
  [window setReleasedWhenClosed:NO];

  if (transparent_titlebar) {
    // Hidden/inset title bar (Electron `titleBarStyle: 'hidden'`): the web
    // content fills the whole window, including the strip behind the title
    // bar, which is made transparent with its text hidden so the standard
    // traffic-light buttons float over the page. The app insets its own UI
    // to clear the buttons. Mirrors the CEF backend's transparent-titlebar
    // path (ConfigureNSWindowTransparentTitlebarForCefHandle).
    window.titlebarAppearsTransparent = YES;
    window.titleVisibility = NSWindowTitleHidden;
  }

  [window center];

  LaufeyWindowDelegate* delegate = [[LaufeyWindowDelegate alloc] init];
  delegate.backend = this;
  delegate.windowId = window_id;
  [window setDelegate:delegate];

  LaufeyScriptMessageHandler* handler =
      [[LaufeyScriptMessageHandler alloc] init];
  handler.backend = this;
  handler.windowId = window_id;

  WKWebViewConfiguration* config = [[WKWebViewConfiguration alloc] init];
  if (WKWebsiteDataStore* store = LaufeyWebsiteDataStore()) {
    config.websiteDataStore = store;
  }
  // window.open() without a user gesture is blocked by WebKit (the
  // default on macOS lets a page open windows at will), so the
  // createWebView hook only sees requests a user action started.
  config.preferences.javaScriptCanOpenWindowsAutomatically = NO;
  // A window that is not on screen (created hidden, hidden, minimized,
  // covered) keeps running its page, throttled unless its flags say
  // otherwise (API 51). WKWebView's own default on macOS 14+ is Suspend,
  // which froze the page of a window created hidden about a second after
  // it loaded: its timers, the runtime's events and its sockets stopped
  // until the window showed. WebKit reads the policy when it sets the
  // page up (a change on a live page has no effect), hence a creation
  // flag.
  ApplyBackgroundThrottling(
      config.preferences, laufey_common::BackgroundThrottlingFromFlags(flags));
  // Test hook: WebKit's stand-in capture devices, so the e2e battery's
  // getUserMedia has a microphone and camera on a machine without one
  // (laufey_media_capture.h). An SPI preference: KVC, guarded.
  if (laufey_common::MockCaptureDevicesForTests()) {
    @try {
      [config.preferences setValue:@YES forKey:@"mockCaptureDevicesEnabled"];
    } @catch (NSException* e) {
      std::cerr << "laufey: test hook: mockCaptureDevicesEnabled: "
                << e.reason.UTF8String << std::endl;
    }
    // What the engine reads back, for the e2e log (once per process).
    static bool logged = false;
    if (!logged) {
      logged = true;
      for (NSString* key in @[
             @"mockCaptureDevicesEnabled", @"mediaDevicesEnabled",
             @"mediaStreamEnabled", @"peerConnectionEnabled"
           ]) {
        NSString* value = @"(no such preference)";
        @try {
          value = [[config.preferences valueForKey:key] description];
        } @catch (NSException*) {
        }
        std::cerr << "laufey: test hook: WKPreferences " << key.UTF8String
                  << " = " << (value ? value.UTF8String : "nil") << std::endl;
      }
    }
  }
  [config.userContentController addScriptMessageHandler:handler name:@"laufey"];

  // Install the in-process scheme handler for "app" and for every scheme
  // the embedder registered through register_scheme_handler (must be set
  // on the configuration before the WKWebView is created, which is why a
  // scheme has to be registered before its first window). One handler
  // serves them all: requests are bridged into the runtime's memory
  // transport, which dispatches on the URL; if no runtime handler is
  // registered the exchange is finished immediately. WKWebView treats
  // handled schemes as secure contexts with `<scheme>://<host>` origins,
  // so nothing else is needed for them to behave like https origins.
  LaufeyURLSchemeHandler* schemeHandler = [[LaufeyURLSchemeHandler alloc] init];
  schemeHandler.windowId = window_id;
  for (const std::string& scheme :
       laufey_common::SchemeRegistry::GetInstance()->Snapshot()) {
    NSString* name = @(scheme.c_str());
    // WebKit owns http/https/file/data/... and -setURLSchemeHandler:
    // raises for them; skip rather than crash on a bad registration.
    if ([WKWebView handlesURLScheme:name]) {
      std::cerr << "laufey: scheme \"" << scheme
                << "\" is handled natively by WebKit; not installing the "
                   "in-process handler for it"
                << std::endl;
      continue;
    }
    [config setURLSchemeHandler:schemeHandler forURLScheme:name];
  }
  any_window_created_.store(true);

  std::string initScript =
      BuildInitScript(RuntimeLoader::GetInstance()->GetJsNamespace(),
                      "window.webkit.messageHandlers.laufey.postMessage({\n"
                      "            callId: callId,\n"
                      "            method: path.join('.'),\n"
                      "            args: processedArgs\n"
                      "          });",
                      "", RuntimeLoader::GetInstance()->BridgeGuardJs());
  WKUserScript* script = [[WKUserScript alloc]
        initWithSource:[NSString stringWithUTF8String:initScript.c_str()]
         injectionTime:WKUserScriptInjectionTimeAtDocumentStart
      forMainFrameOnly:YES];
  [config.userContentController addUserScript:script];

  // DevTools (API 40): on unless the app launched with
  // LAUFEY_INSPECTABLE=0 / "inspectable": false. `inspectable` (macOS
  // 13.3+, set below) governs Safari's Web Inspector and the context
  // menu's Inspect Element; developerExtrasEnabled (read when the web
  // view is created) is the switch before 13.3.
  const bool inspectable = laufey_common::LaunchInspectable();
  @try {
    [config.preferences setValue:@(inspectable)
                          forKey:@"developerExtrasEnabled"];
  } @catch (NSException*) {
  }
  LaufeyWebView* webview = [[LaufeyWebView alloc] initWithFrame:frame
                                                  configuration:config];
  webview.laufeyWindowId = window_id;
  // WebAuthn through the app's provider (API 63; webauthn_bridge_mac.h).
  laufey_webauthn_mac::Attach((__bridge void*)webview, window_id, 0);
  // The autofill hook (API 67; autofill_bridge_mac.h): no partition.
  laufey_autofill_mac::Attach((__bridge void*)webview, window_id, 0, nullptr);
  // FedCM, the browser role (API 68; fedcm_bridge_mac.h): no partition.
  laufey_fedcm_mac::Attach((__bridge void*)webview, window_id, 0, nullptr);
  // BackgroundThrottling::None: WebKit takes a page whose window is not
  // on screen (ordered out, minimized, covered) for an occluded one and
  // throttles it whatever the scheduling policy says; with occlusion
  // detection off the view counts as visible while it is in a window, so
  // the page keeps its timers and rendering. WebKit SPI
  // (WKWebViewPrivate, as WebKitTestRunner uses it), asked for by
  // selector.
  if (laufey_common::BackgroundThrottlingFromFlags(flags) ==
      LAUFEY_BACKGROUND_THROTTLING_NONE) {
    SEL occlusion =
        NSSelectorFromString(@"_setWindowOcclusionDetectionEnabled:");
    if ([webview respondsToSelector:occlusion])
      ((void (*)(id, SEL, BOOL))objc_msgSend)(webview, occlusion, NO);
  }
  if ([webview respondsToSelector:@selector(setInspectable:)]) {
    [webview setInspectable:inspectable];
  }
  LaufeyUIDelegate* uiDelegate = [[LaufeyUIDelegate alloc] init];
  webview.UIDelegate = uiDelegate;
  LaufeyNavigationDelegate* navDelegate =
      [[LaufeyNavigationDelegate alloc] init];
  navDelegate.windowId = window_id;
  navDelegate.backend = this;
  webview.navigationDelegate = navDelegate;

  if (transparent) {
    // Make the window non-opaque with a clear backdrop and stop the
    // WKWebView from painting its own opaque background, so any region the
    // page leaves transparent shows whatever is behind the window.
    [window setOpaque:NO];
    [window setBackgroundColor:[NSColor clearColor]];
    // `drawsBackground` is an undocumented but long-stable WKWebView
    // property; KVC keeps us off the private @interface.
    @try {
      [webview setValue:@NO forKey:@"drawsBackground"];
    } @catch (NSException*) {
      // Older/newer WebKit without the key: fall back to a clear layer.
    }
  }

  [window setContentView:webview];
  // Route input into the web content once the window becomes key.
  [window makeFirstResponder:webview];

  RegisterNSWindow(window, window_id);
  // Window-state events and the normal-bounds tracker (API 38).
  laufey_common::MacWatchWindowState((__bridge void*)window, window_id);
  if (transparent_titlebar) {
    laufey_common::MacNoteTitlebarStyle((__bridge void*)window,
                                        LAUFEY_TITLEBAR_HIDDEN);
  }

  // Per-window notification observers
  id focus_obs = [[NSNotificationCenter defaultCenter]
      addObserverForName:NSWindowDidBecomeKeyNotification
                  object:window
                   queue:nil
              usingBlock:^(NSNotification*) {
                RuntimeLoader::GetInstance()->DispatchFocusedEvent(window_id,
                                                                   1);
                // Swap to this window's menu
                std::lock_guard<std::mutex> lock(windows_mutex_);
                auto* state = GetWindow(window_id);
                if (state && state->menu) {
                  [NSApp setMainMenu:state->menu];
                } else if (g_app_menu) {
                  // No menu of its own: the app's (API 56).
                  [NSApp setMainMenu:g_app_menu];
                }
              }];

  id blur_obs = [[NSNotificationCenter defaultCenter]
      addObserverForName:NSWindowDidResignKeyNotification
                  object:window
                   queue:nil
              usingBlock:^(NSNotification*) {
                RuntimeLoader::GetInstance()->DispatchFocusedEvent(window_id,
                                                                   0);
                // The app's menu (API 56) until a window with its own
                // becomes key: what the bar shows with no window key.
                if (g_app_menu)
                  [NSApp setMainMenu:g_app_menu];
              }];

  id resize_obs = [[NSNotificationCenter defaultCenter]
      addObserverForName:NSWindowDidResizeNotification
                  object:window
                   queue:nil
              usingBlock:^(NSNotification* note) {
                NSWindow* w = [note object];
                if (w) {
                  NSRect f = [[w contentView] frame];
                  RuntimeLoader::GetInstance()->DispatchResizeEvent(
                      window_id, (int)f.size.width, (int)f.size.height);
                }
              }];

  id move_obs = [[NSNotificationCenter defaultCenter]
      addObserverForName:NSWindowDidMoveNotification
                  object:window
                   queue:nil
              usingBlock:^(NSNotification* note) {
                NSWindow* w = [note object];
                if (w) {
                  // Report top-left global coordinates, matching the
                  // convention SetWindowPosition/GetWindowPosition use —
                  // the raw Cocoa bottom-left origin previously leaked
                  // through here (denoland/deno#36119).
                  NSRect f = [w frame];
                  NSScreen* primary = [[NSScreen screens] firstObject];
                  CGFloat screenH = primary ? primary.frame.size.height : 0;
                  RuntimeLoader::GetInstance()->DispatchMoveEvent(
                      window_id, (int)f.origin.x,
                      (int)(screenH - f.origin.y - f.size.height));
                }
              }];

  LaufeyTitleObserver* titleObserver = [[LaufeyTitleObserver alloc] init];
  titleObserver.window = window;
  [webview addObserver:titleObserver
            forKeyPath:@"title"
               options:NSKeyValueObservingOptionNew
               context:nil];

  MacWindowState state;
  state.window_id = window_id;
  state.window = window;
  state.webview = webview;
  state.hide_invisibly = laufey_common::HidesInvisiblyFromFlags(flags);
  state.parent_window_id = parent_window_id;
  state.message_handler = handler;
  state.window_delegate = delegate;
  state.ui_delegate = uiDelegate;
  state.navigation_delegate = navDelegate;
  state.focus_observer = focus_obs;
  state.blur_observer = blur_obs;
  state.resize_observer = resize_obs;
  state.move_observer = move_obs;
  state.title_observer = titleObserver;

  {
    std::lock_guard<std::mutex> lock(windows_mutex_);
    windows_[window_id] = state;
  }

  bool hidden = (flags & LAUFEY_WINDOW_FLAG_HIDDEN) != 0;
  if (hidden) {
    // Leave the window unmapped; the embedder reveals it later (typically
    // from a page-load handler) so the empty initial frame is never shown.
    // An unthrottled one is ordered in, invisible, so its page runs at
    // full rate before it is ever shown.
    if (laufey_common::HidesInvisiblyFromFlags(flags))
      laufey_common::MacHideInvisibly((__bridge void*)window);
  } else if (parent_win) {
    // Attach above the parent window; shares the parent's level and Space
    // without stealing focus when no_activate is set.
    [parent_win addChildWindow:window ordered:NSWindowAbove];
    if (!no_activate)
      [window makeKeyAndOrderFront:nil];
  } else if (no_activate) {
    // Show without activating the app / stealing focus.
    [window orderFrontRegardless];
  } else {
    laufey_common::MacRevealWindowAtLaunch((__bridge void*)window);
  }
}

void WKWebViewBackend::CloseWindow(uint32_t window_id) {
  dispatch_async(dispatch_get_main_queue(), ^{
    @autoreleasepool {
      NSWindow* win = nil;
      std::vector<std::pair<uint32_t, NSWindow*>> closed_children;
      {
        std::lock_guard<std::mutex> lock(windows_mutex_);
        auto it = windows_.find(window_id);
        if (it == windows_.end())
          return;
        win = it->second.window;
        if (win) {
          if (NSWindow* parent_win = [win parentWindow])
            [parent_win removeChildWindow:win];
        }
        CollectAndDetachChildrenLocked(window_id, win, &closed_children);
        RemoveWindowState(window_id);
      }
      if (!win)
        return;
      // See OnWindowClosedByUser.
      laufey_common::PasskeyWindowClosing((__bridge const void*)win);
      laufey_common::AuthSessionWindowClosing((__bridge const void*)win);
      // Not restored first: that would show it for a moment.
      laufey_common::MacForgetInvisibleHide((__bridge void*)win);
      [win close];
      for (auto& [cid, child_win] : closed_children) {
        laufey_common::MediaCaptureRequests::Instance().ForgetWindow(cid);
        laufey_common::WillNavigateRequests::Instance().ForgetWindow(cid);
        laufey_common::PasskeyWindowClosing((__bridge const void*)child_win);
        laufey_common::AuthSessionWindowClosing(
            (__bridge const void*)child_win);
        laufey_common::MacForgetInvisibleHide((__bridge void*)child_win);
        [child_win close];
      }
    }
  });
}

// --- Child web views (API 58) ---

uint32_t WKWebViewBackend::CreateWebView(uint32_t window_id,
                                         const std::string& options_json,
                                         laufey_webview_event_fn on_event,
                                         void* user_data, int32_t* status_out) {
  laufey_common::WebViewOptions options;
  std::string error;
  int32_t status =
      laufey_common::ParseWebViewOptions(options_json, &options, &error);
  // "downloads": "app" / "permissions": "app" (API 59) are refused where the
  // engine can't hand them to the app.
  if (status == LAUFEY_WEBVIEW_OK) {
    status = laufey_common::CheckWebViewOptionsSupported(
        options, WebViewCapabilities(), &error);
  }
  if (status != LAUFEY_WEBVIEW_OK) {
    *status_out = status;
    return 0;
  }
  __block uint32_t id = 0;
  __block int32_t result = LAUFEY_WEBVIEW_NO_WINDOW;
  const laufey_common::WebViewOptions* opts = &options;
  bool ran = laufey_common::RunOnMainSync(^{
    WKWebView* page = nil;
    {
      std::lock_guard<std::mutex> lock(windows_mutex_);
      if (MacWindowState* state = GetWindow(window_id))
        page = state->webview;
    }
    if (!page) {
      result = LAUFEY_WEBVIEW_NO_WINDOW;
      return;
    }
    id = laufey_child_webview_mac::Create(window_id, (__bridge void*)page,
                                          *opts, on_event, user_data, &result);
  });
  *status_out = ran ? result : LAUFEY_WEBVIEW_FAILED;
  return ran ? id : 0;
}

bool WKWebViewBackend::WebViewSetBounds(uint32_t webview_id, double x, double y,
                                        double width, double height) {
  __block bool ok = false;
  laufey_common::RunOnMainSync(^{
    ok = laufey_child_webview_mac::SetBounds(webview_id, x, y, width, height);
  });
  return ok;
}

bool WKWebViewBackend::WebViewSetVisible(uint32_t webview_id, bool visible) {
  __block bool ok = false;
  laufey_common::RunOnMainSync(^{
    ok = laufey_child_webview_mac::SetVisible(webview_id, visible);
  });
  return ok;
}

int32_t WKWebViewBackend::WebViewNavigate(uint32_t webview_id,
                                          const std::string& url) {
  __block int32_t status = LAUFEY_WEBVIEW_CLOSED;
  std::string copy = url;
  laufey_common::RunOnMainSync(^{
    status = laufey_child_webview_mac::Navigate(webview_id, copy);
  });
  return status;
}

bool WKWebViewBackend::WebViewCommand(uint32_t webview_id, int32_t command) {
  __block bool ok = false;
  laufey_common::RunOnMainSync(^{
    ok = laufey_child_webview_mac::Command(webview_id, command);
  });
  return ok;
}

std::string WKWebViewBackend::WebViewState(uint32_t webview_id) {
  __block std::string state;
  laufey_common::RunOnMainSync(^{
    state = laufey_child_webview_mac::State(webview_id);
  });
  return state;
}

void WKWebViewBackend::WebViewEvaluate(uint32_t webview_id,
                                       const std::string& script,
                                       laufey_webview_eval_fn callback,
                                       void* user_data) {
  std::string copy = script;
  dispatch_async(dispatch_get_main_queue(), ^{
    laufey_child_webview_mac::Evaluate(webview_id, copy, callback, user_data);
  });
}

void WKWebViewBackend::WebViewCapture(uint32_t webview_id, int32_t format,
                                      int32_t quality, double scale,
                                      laufey_webview_capture_fn callback,
                                      void* user_data) {
  dispatch_async(dispatch_get_main_queue(), ^{
    laufey_child_webview_mac::Capture(webview_id, format, quality, scale,
                                      callback, user_data);
  });
}

bool WKWebViewBackend::WebViewRestack(
    uint32_t /*window_id*/, const std::vector<uint32_t>& bottom_to_top) {
  __block bool ok = false;
  std::vector<uint32_t> order = bottom_to_top;
  laufey_common::RunOnMainSync(^{
    ok = laufey_child_webview_mac::Restack(order);
  });
  return ok;
}

bool WKWebViewBackend::WebViewClose(uint32_t webview_id) {
  __block bool ok = false;
  laufey_common::RunOnMainSync(^{
    ok = laufey_child_webview_mac::Close(webview_id);
  });
  return ok;
}

bool WKWebViewBackend::WebViewSetZoom(uint32_t webview_id, double factor) {
  __block bool ok = false;
  laufey_common::RunOnMainSync(^{
    ok = laufey_child_webview_mac::SetZoom(webview_id, factor);
  });
  return ok;
}

double WKWebViewBackend::WebViewGetZoom(uint32_t webview_id) {
  __block double zoom = 0;
  laufey_common::RunOnMainSync(^{
    zoom = laufey_child_webview_mac::GetZoom(webview_id);
  });
  return zoom;
}

bool WKWebViewBackend::WebViewFind(uint32_t webview_id, const std::string& text,
                                   uint32_t flags) {
  __block bool ok = false;
  std::string copy = text;
  laufey_common::RunOnMainSync(^{
    ok = laufey_child_webview_mac::FindInPage(webview_id, copy, flags);
  });
  return ok;
}

bool WKWebViewBackend::WebViewStopFind(uint32_t webview_id) {
  __block bool ok = false;
  laufey_common::RunOnMainSync(^{
    ok = laufey_child_webview_mac::StopFindInPage(webview_id);
  });
  return ok;
}

int32_t WKWebViewBackend::WebViewOpenDevTools(uint32_t webview_id) {
  __block int32_t status = LAUFEY_WEBVIEW_CLOSED;
  laufey_common::RunOnMainSync(^{
    status = laufey_child_webview_mac::OpenDevTools(webview_id);
  });
  return status;
}

bool WKWebViewBackend::WebViewPrint(uint32_t webview_id) {
  __block bool ok = false;
  laufey_common::RunOnMainSync(^{
    ok = laufey_child_webview_mac::Print(webview_id);
  });
  return ok;
}

bool WKWebViewBackend::WebViewSetForwardKeys(
    uint32_t webview_id, const std::vector<std::string>& keys) {
  __block bool ok = false;
  std::vector<std::string> copy = keys;
  laufey_common::RunOnMainSync(^{
    ok = laufey_child_webview_mac::SetForwardKeys(webview_id, copy);
  });
  return ok;
}

int32_t WKWebViewBackend::WebViewDownloadControl(uint32_t webview_id,
                                                 uint32_t download_id,
                                                 int32_t action,
                                                 const std::string& path) {
  __block int32_t status = LAUFEY_WEBVIEW_CLOSED;
  std::string copy = path;
  laufey_common::RunOnMainSync(^{
    status = laufey_child_webview_mac::DownloadControl(webview_id, download_id,
                                                       action, copy);
  });
  return status;
}

int32_t WKWebViewBackend::WebViewPermissionRespond(uint32_t webview_id,
                                                   uint32_t request_id,
                                                   bool allow) {
  __block int32_t status = LAUFEY_WEBVIEW_CLOSED;
  laufey_common::RunOnMainSync(^{
    status = laufey_child_webview_mac::PermissionRespond(webview_id, request_id,
                                                         allow);
  });
  return status;
}

void WKWebViewBackend::WebViewClearData(
    const laufey_common::WebViewClearRequest& request,
    laufey_webview_clear_data_fn done, void* user_data) {
  laufey_common::WebViewClearRequest copy = request;
  dispatch_async(dispatch_get_main_queue(), ^{
    laufey_child_webview_mac::ClearData(copy, done, user_data);
  });
}

// API 66: WebKit compiles the JSON laufey validated; the list is installed
// (ContentRules) and applied on the main thread, then answered.
void WKWebViewBackend::WebViewContentRulesInstall(
    const std::string& identifier,
    std::shared_ptr<const laufey_common::ContentRuleList> list,
    const std::string& json,
    std::shared_ptr<laufey_common::ContentRulesAnswer> answer) {
  std::string id = identifier;
  std::string source = json;
  dispatch_async(dispatch_get_main_queue(), ^{
    laufey_child_webview_mac::CompileContentRules(
        id, source,
        [id, list, answer](int32_t status, const std::string& error) {
          if (status != LAUFEY_WEBVIEW_OK) {
            answer->Fail(status, error);
            return;
          }
          if (!laufey_common::FinishContentRulesAdd(
                  id, list, laufey_child_webview_mac::ContentRuleActions(),
                  answer,
                  [] { laufey_child_webview_mac::ApplyContentRules(); }))
            // A new list over the limit: never applied, dropped again.
            laufey_child_webview_mac::RemoveContentRules(id, [] {});
        });
  });
}

void WKWebViewBackend::WebViewContentRulesRemove(
    const std::string& identifier,
    std::shared_ptr<laufey_common::ContentRulesAnswer> answer) {
  std::string id = identifier;
  dispatch_async(dispatch_get_main_queue(), ^{
    laufey_child_webview_mac::RemoveContentRules(id,
                                                 [answer] { answer->Ok(); });
  });
}

int32_t WKWebViewBackend::WebViewLoadFile(uint32_t webview_id,
                                          const std::string& file_url,
                                          const std::string& read_access_url) {
  __block int32_t status = LAUFEY_WEBVIEW_CLOSED;
  std::string f = file_url;
  std::string r = read_access_url;
  laufey_common::RunOnMainSync(^{
    status = laufey_child_webview_mac::LoadFile(webview_id, f, r);
  });
  return status;
}

int32_t WKWebViewBackend::WebViewGetSecurityInfo(
    uint32_t webview_id, laufey_webview_eval_fn callback, void* user_data) {
  __block int32_t status = LAUFEY_WEBVIEW_CLOSED;
  laufey_common::RunOnMainSync(^{
    status = laufey_child_webview_mac::GetSecurityInfo(webview_id, callback,
                                                       user_data);
  });
  return status;
}

int32_t WKWebViewBackend::WebViewCertErrorRespond(uint32_t webview_id,
                                                  uint64_t request_id,
                                                  bool allow) {
  __block int32_t status = LAUFEY_WEBVIEW_CLOSED;
  laufey_common::RunOnMainSync(^{
    status = laufey_child_webview_mac::CertErrorRespond(webview_id, request_id,
                                                        allow);
  });
  return status;
}

int32_t WKWebViewBackend::WebViewTerminateProcess(uint32_t webview_id) {
  __block int32_t status = LAUFEY_WEBVIEW_CLOSED;
  laufey_common::RunOnMainSync(^{
    status = laufey_child_webview_mac::TerminateProcess(webview_id);
  });
  return status;
}

int32_t WKWebViewBackend::WebViewGetProcessInfo(uint32_t webview_id,
                                                laufey_webview_eval_fn callback,
                                                void* user_data) {
  __block int32_t status = LAUFEY_WEBVIEW_CLOSED;
  laufey_common::RunOnMainSync(^{
    status = laufey_child_webview_mac::GetProcessInfo(webview_id, callback,
                                                      user_data);
  });
  return status;
}

int32_t WKWebViewBackend::WebViewSetPrivacyPolicy(
    const std::string& partition,
    const laufey_common::WebViewPrivacyPolicy& policy,
    laufey_webview_eval_fn callback, void* user_data) {
  __block int32_t status = LAUFEY_WEBVIEW_FAILED;
  std::string part = partition;
  laufey_common::WebViewPrivacyPolicy pol = policy;
  laufey_common::RunOnMainSync(^{
    status = laufey_child_webview_mac::SetPrivacyPolicy(part, pol, callback,
                                                        user_data);
  });
  return status;
}

int32_t WKWebViewBackend::WebViewSetInspectable(uint32_t webview_id,
                                                bool inspectable) {
  __block int32_t status = LAUFEY_WEBVIEW_CLOSED;
  laufey_common::RunOnMainSync(^{
    status = laufey_child_webview_mac::SetInspectable(webview_id, inspectable);
  });
  return status;
}

int32_t WKWebViewBackend::WebViewIsInspectable(uint32_t webview_id) {
  __block int32_t res = -1;
  laufey_common::RunOnMainSync(^{
    res = laufey_child_webview_mac::IsInspectable(webview_id);
  });
  return res;
}

int32_t WKWebViewBackend::WebViewPrintToPdf(
    uint32_t webview_id, const laufey_common::WebViewPdfOptions& opts,
    laufey_webview_capture_fn callback, void* user_data) {
  __block int32_t status = LAUFEY_WEBVIEW_CLOSED;
  laufey_common::WebViewPdfOptions copy = opts;
  laufey_common::RunOnMainSync(^{
    status = laufey_child_webview_mac::PrintToPdf(webview_id, copy, callback,
                                                  user_data);
  });
  return status;
}

int32_t WKWebViewBackend::WebViewSetMuted(uint32_t webview_id, bool muted) {
  __block int32_t status = LAUFEY_WEBVIEW_CLOSED;
  laufey_common::RunOnMainSync(^{
    status = laufey_child_webview_mac::SetMuted(webview_id, muted);
  });
  return status;
}

int32_t WKWebViewBackend::WebViewIsMuted(uint32_t webview_id) {
  __block int32_t res = -1;
  laufey_common::RunOnMainSync(^{
    res = laufey_child_webview_mac::IsMuted(webview_id);
  });
  return res;
}

int32_t WKWebViewBackend::WebViewTogglePip(uint32_t webview_id,
                                           laufey_webview_eval_fn callback,
                                           void* user_data) {
  __block int32_t status = LAUFEY_WEBVIEW_CLOSED;
  laufey_common::RunOnMainSync(^{
    status =
        laufey_child_webview_mac::TogglePip(webview_id, callback, user_data);
  });
  return status;
}

int32_t WKWebViewBackend::WebViewGetMediaState(uint32_t webview_id,
                                               laufey_webview_eval_fn callback,
                                               void* user_data) {
  __block int32_t status = LAUFEY_WEBVIEW_CLOSED;
  laufey_common::RunOnMainSync(^{
    status = laufey_child_webview_mac::GetMediaState(webview_id, callback,
                                                     user_data);
  });
  return status;
}

int32_t WKWebViewBackend::WebViewExtensionLoad(const std::string& partition,
                                               const std::string& path,
                                               laufey_webview_eval_fn callback,
                                               void* user_data) {
  __block int32_t status = LAUFEY_WEBVIEW_UNSUPPORTED;
  std::string part = partition;
  std::string ext_path = path;
  laufey_common::RunOnMainSync(^{
    status = laufey_child_webview_mac::ExtensionLoad(part, ext_path, callback,
                                                     user_data);
  });
  return status;
}

int32_t WKWebViewBackend::WebViewExtensionList(const std::string& partition,
                                               laufey_webview_eval_fn callback,
                                               void* user_data) {
  __block int32_t status = LAUFEY_WEBVIEW_UNSUPPORTED;
  std::string part = partition;
  laufey_common::RunOnMainSync(^{
    status = laufey_child_webview_mac::ExtensionList(part, callback, user_data);
  });
  return status;
}

int32_t WKWebViewBackend::WebViewExtensionSetEnabled(
    const std::string& partition, const std::string& extension_id, bool enabled,
    laufey_webview_eval_fn callback, void* user_data) {
  __block int32_t status = LAUFEY_WEBVIEW_UNSUPPORTED;
  std::string part = partition;
  std::string eid = extension_id;
  laufey_common::RunOnMainSync(^{
    status = laufey_child_webview_mac::ExtensionSetEnabled(part, eid, enabled,
                                                           callback, user_data);
  });
  return status;
}

int32_t WKWebViewBackend::WebViewExtensionRemove(
    const std::string& partition, const std::string& extension_id,
    laufey_webview_eval_fn callback, void* user_data) {
  __block int32_t status = LAUFEY_WEBVIEW_UNSUPPORTED;
  std::string part = partition;
  std::string eid = extension_id;
  laufey_common::RunOnMainSync(^{
    status = laufey_child_webview_mac::ExtensionRemove(part, eid, callback,
                                                       user_data);
  });
  return status;
}

int32_t WKWebViewBackend::WebViewExtensionOpenPopup(
    const std::string& partition, const std::string& extension_id,
    uint32_t webview_id) {
  __block int32_t status = LAUFEY_WEBVIEW_UNSUPPORTED;
  std::string part = partition;
  std::string eid = extension_id;
  laufey_common::RunOnMainSync(^{
    status =
        laufey_child_webview_mac::ExtensionOpenPopup(part, eid, webview_id);
  });
  return status;
}

int32_t WKWebViewBackend::WebViewExtensionRespondPermission(uint64_t request_id,
                                                            bool allow) {
  __block int32_t status = LAUFEY_WEBVIEW_UNSUPPORTED;
  laufey_common::RunOnMainSync(^{
    status =
        laufey_child_webview_mac::ExtensionRespondPermission(request_id, allow);
  });
  return status;
}

int32_t WKWebViewBackend::WebViewSetSuspended(uint32_t webview_id,
                                              bool suspended,
                                              laufey_webview_eval_fn callback,
                                              void* user_data) {
  __block int32_t status = LAUFEY_WEBVIEW_UNSUPPORTED;
  laufey_common::RunOnMainSync(^{
    status = laufey_child_webview_mac::SetSuspended(webview_id, suspended,
                                                    callback, user_data);
  });
  return status;
}

int32_t WKWebViewBackend::WebViewIsSuspended(uint32_t webview_id) {
  __block int32_t res = -1;
  laufey_common::RunOnMainSync(^{
    res = laufey_child_webview_mac::IsSuspended(webview_id);
  });
  return res;
}

int32_t WKWebViewBackend::WebViewCaptureEx(
    uint32_t webview_id, const laufey_common::WebViewCaptureOptions& opts,
    laufey_webview_capture_fn callback, void* user_data) {
  __block int32_t status = LAUFEY_WEBVIEW_UNSUPPORTED;
  laufey_common::WebViewCaptureOptions copy = opts;
  laufey_common::RunOnMainSync(^{
    status = laufey_child_webview_mac::CaptureEx(webview_id, copy, callback,
                                                 user_data);
  });
  return status;
}

int32_t WKWebViewBackend::WebViewListCookies(const std::string& partition,
                                             const std::string& domain,
                                             laufey_webview_eval_fn callback,
                                             void* user_data) {
  __block int32_t status = LAUFEY_WEBVIEW_UNSUPPORTED;
  std::string part = partition;
  std::string dom = domain;
  laufey_common::RunOnMainSync(^{
    status =
        laufey_child_webview_mac::ListCookies(part, dom, callback, user_data);
  });
  return status;
}

int32_t WKWebViewBackend::WebViewDeleteCookie(
    const std::string& partition,
    const laufey_common::WebViewDeleteCookieRequest& req,
    laufey_webview_eval_fn callback, void* user_data) {
  __block int32_t status = LAUFEY_WEBVIEW_UNSUPPORTED;
  std::string part = partition;
  laufey_common::WebViewDeleteCookieRequest copy = req;
  laufey_common::RunOnMainSync(^{
    status =
        laufey_child_webview_mac::DeleteCookie(part, copy, callback, user_data);
  });
  return status;
}

int32_t WKWebViewBackend::WebViewSetNowPlaying(
    uint32_t webview_id, const laufey_common::WebViewNowPlayingFields& meta) {
  __block int32_t status = LAUFEY_WEBVIEW_UNSUPPORTED;
  laufey_common::WebViewNowPlayingFields copy = meta;
  laufey_common::RunOnMainSync(^{
    status = laufey_child_webview_mac::SetNowPlaying(webview_id, copy);
  });
  return status;
}

int32_t WKWebViewBackend::WebViewPauseAllMediaPlayback(uint32_t webview_id) {
  __block int32_t status = LAUFEY_WEBVIEW_CLOSED;
  laufey_common::RunOnMainSync(^{
    status = laufey_child_webview_mac::PauseAllMediaPlayback(webview_id);
  });
  return status;
}

int32_t WKWebViewBackend::WebViewSetMediaPlaybackSuspended(uint32_t webview_id,
                                                           bool suspended) {
  __block int32_t status = LAUFEY_WEBVIEW_CLOSED;
  laufey_common::RunOnMainSync(^{
    status = laufey_child_webview_mac::SetMediaPlaybackSuspended(webview_id,
                                                                 suspended);
  });
  return status;
}

void WKWebViewBackend::OpenExternalURL(const std::string& url) {
  if (laufey_common::ExternalOpenCapture::Instance().Capture(url))
    return;
  std::string urlCopy = url;
  dispatch_async(dispatch_get_main_queue(), ^{
    @autoreleasepool {
      NSURL* nsurl =
          [NSURL URLWithString:[NSString stringWithUTF8String:urlCopy.c_str()]];
      if (nsurl) {
        [[NSWorkspace sharedWorkspace] openURL:nsurl];
      }
    }
  });
}

void WKWebViewBackend::RegisterSchemeHandler(const std::string& scheme) {
  // Any thread (the runtime registers from its own thread). The registry is
  // read when each WKWebViewConfiguration is built, so a scheme registered
  // after a window exists only reaches windows created later — the documented
  // contract is to register before the first window.
  if (!laufey_common::IsValidSchemeName(scheme)) {
    std::cerr << "laufey: ignoring invalid URL scheme name \"" << scheme
              << "\" passed to register_scheme_handler" << std::endl;
    return;
  }
  bool added = laufey_common::SchemeRegistry::GetInstance()->Add(scheme);
  if (added && any_window_created_.load()) {
    std::cerr << "laufey: scheme \"" << scheme
              << "\" was registered after a window was created; existing "
                 "windows will not serve it (register schemes before the "
                 "first window)"
              << std::endl;
  }
}

void WKWebViewBackend::Navigate(uint32_t window_id, const std::string& url) {
  std::string urlCopy = url;
  dispatch_async(dispatch_get_main_queue(), ^{
    @autoreleasepool {
      std::lock_guard<std::mutex> lock(windows_mutex_);
      auto* state = GetWindow(window_id);
      if (!state)
        return;

      if (urlCopy.find("data:text/html,") == 0) {
        NSString* html = [NSString stringWithUTF8String:urlCopy.c_str() + 15];
        html = [html stringByRemovingPercentEncoding];
        [state->webview loadHTMLString:html baseURL:nil];
        return;
      }

      NSURL* nsurl =
          [NSURL URLWithString:[NSString stringWithUTF8String:urlCopy.c_str()]];
      if (nsurl && nsurl.scheme && nsurl.scheme.length > 0) {
        NSURLRequest* request = [NSURLRequest requestWithURL:nsurl];
        [state->webview loadRequest:request];
      } else {
        NSString* path = [NSString stringWithUTF8String:urlCopy.c_str()];
        NSURL* fileURL = [NSURL fileURLWithPath:path];
        if (fileURL) {
          [state->webview loadFileURL:fileURL allowingReadAccessToURL:fileURL];
        }
      }
    }
  });
}

void WKWebViewBackend::SetTitle(uint32_t window_id, const std::string& title) {
  std::string titleCopy = title;
  dispatch_async(dispatch_get_main_queue(), ^{
    @autoreleasepool {
      std::lock_guard<std::mutex> lock(windows_mutex_);
      auto* state = GetWindow(window_id);
      if (state) {
        [state->window
            setTitle:[NSString stringWithUTF8String:titleCopy.c_str()]];
      }
    }
  });
}

void WKWebViewBackend::ExecuteJs(uint32_t window_id, const std::string& script,
                                 laufey_js_result_fn callback,
                                 void* callback_data) {
  std::string scriptCopy = script;
  dispatch_async(dispatch_get_main_queue(), ^{
    @autoreleasepool {
      std::lock_guard<std::mutex> lock(windows_mutex_);
      auto* state = GetWindow(window_id);
      if (!state) {
        if (callback)
          callback(nullptr, nullptr, callback_data);
        return;
      }
      if (!callback) {
        [state->webview
            evaluateJavaScript:[NSString
                                   stringWithUTF8String:scriptCopy.c_str()]
             completionHandler:nil];
        return;
      }
      [state->webview
          evaluateJavaScript:[NSString stringWithUTF8String:scriptCopy.c_str()]
           completionHandler:^(id result, NSError* error) {
             if (error) {
               std::string errMsg = [[error localizedDescription] UTF8String];
               auto errVal = laufey::Value::String(errMsg);
               laufey_value errLaufey(errVal);
               callback(nullptr, &errLaufey, callback_data);
               return;
             }
             if (!result || [result isKindOfClass:[NSNull class]]) {
               callback(nullptr, nullptr, callback_data);
               return;
             }
             // Convert the result to JSON, then parse it back into a
             // laufey::Value
             NSError* jsonError = nil;
             NSData* jsonData = nil;
             if ([NSJSONSerialization isValidJSONObject:@[ result ]]) {
               // Wrap in array to handle primitives
               jsonData = [NSJSONSerialization dataWithJSONObject:@[ result ]
                                                          options:0
                                                            error:&jsonError];
             }
             if (jsonData) {
               NSString* jsonStr =
                   [[NSString alloc] initWithData:jsonData
                                         encoding:NSUTF8StringEncoding];
               // Parse the wrapped array, extract first element
               auto parsed = json::ParseJson([jsonStr UTF8String]);
               if (parsed && parsed->IsList() && !parsed->GetList().empty()) {
                 laufey_value resultLaufey(parsed->GetList()[0]);
                 callback(&resultLaufey, nullptr, callback_data);
               } else {
                 callback(nullptr, nullptr, callback_data);
               }
             } else if ([result isKindOfClass:[NSNumber class]]) {
               // Handle numbers that aren't valid JSON objects on their own
               NSNumber* num = (NSNumber*)result;
               const char* objcType = [num objCType];
               if (strcmp(objcType, @encode(BOOL)) == 0 ||
                   strcmp(objcType, @encode(char)) == 0) {
                 auto val = laufey::Value::Bool([num boolValue]);
                 laufey_value laufey(val);
                 callback(&laufey, nullptr, callback_data);
               } else if (strcmp(objcType, @encode(int)) == 0 ||
                          strcmp(objcType, @encode(long)) == 0 ||
                          strcmp(objcType, @encode(long long)) == 0) {
                 auto val = laufey::Value::Int([num intValue]);
                 laufey_value laufey(val);
                 callback(&laufey, nullptr, callback_data);
               } else {
                 auto val = laufey::Value::Double([num doubleValue]);
                 laufey_value laufey(val);
                 callback(&laufey, nullptr, callback_data);
               }
             } else if ([result isKindOfClass:[NSString class]]) {
               // NULL for a string that isn't valid UTF-16.
               const char* utf8 = [(NSString*)result UTF8String];
               auto val = laufey::Value::String(utf8 ? utf8 : "");
               laufey_value laufey(val);
               callback(&laufey, nullptr, callback_data);
             } else {
               callback(nullptr, nullptr, callback_data);
             }
           }];
    }
  });
}

void WKWebViewBackend::PrintToPdf(uint32_t window_id,
                                  laufey_pdf_result_fn callback,
                                  void* callback_data) {
  if (!callback)
    return;
  dispatch_async(dispatch_get_main_queue(), ^{
    @autoreleasepool {
      // Scope the lock to the lookup only: the callback is an arbitrary user
      // FnOnce that may re-enter backend APIs taking this same non-recursive
      // mutex on this thread. Using the webview after unlock is safe because
      // window teardown also runs on this (main) thread.
      WKWebView* webview = nil;
      {
        std::lock_guard<std::mutex> lock(windows_mutex_);
        auto* state = GetWindow(window_id);
        if (state)
          webview = state->webview;
      }
      if (!webview) {
        callback(nullptr, 0, "window not found", callback_data);
        return;
      }
      if (@available(macOS 11.0, *)) {
        WKPDFConfiguration* config = [[WKPDFConfiguration alloc] init];
        [webview
            createPDFWithConfiguration:config
                     completionHandler:^(NSData* pdfData, NSError* error) {
                       if (error || !pdfData) {
                         std::string msg =
                             error ? [[error localizedDescription] UTF8String]
                                   : "failed to create PDF";
                         callback(nullptr, 0, msg.c_str(), callback_data);
                         return;
                       }
                       const uint8_t* bytes =
                           static_cast<const uint8_t*>([pdfData bytes]);
                       size_t len = [pdfData length];
                       callback(len ? bytes : nullptr, len, nullptr,
                                callback_data);
                     }];
      } else {
        callback(nullptr, 0, "print_to_pdf requires macOS 11 or newer",
                 callback_data);
      }
    }
  });
}

void WKWebViewBackend::Share(uint32_t window_id,
                             const laufey_common::ShareRequest& request,
                             laufey_share_fn callback, void* user_data) {
  laufey_common::ShareRequest copy = request;
  dispatch_async(dispatch_get_main_queue(), ^{
    @autoreleasepool {
      NSWindow* win = nil;
      if (window_id != 0) {
        std::lock_guard<std::mutex> lock(windows_mutex_);
        if (auto* state = GetWindow(window_id))
          win = state->window;
        if (!win) {
          laufey_common::ShareReport(
              callback, user_data, LAUFEY_SHARE_FAILED,
              "window " + std::to_string(window_id) + " not found");
          return;
        }
      }
      laufey_common::ShareShowMac((__bridge void*)win, copy, callback,
                                  user_data);
    }
  });
}

void WKWebViewBackend::PasskeyRequest(uint32_t window_id, uint32_t kind,
                                      const char* options_json,
                                      laufey_passkey_result_fn callback,
                                      void* user_data) {
  // Any thread. Refusals (no API, invalid options, busy) answer here,
  // synchronously; a started ceremony moves to the main thread.
  if (laufey_common::PasskeyCapabilitiesMac() == 0) {
    laufey_common::PasskeyReportNotSupported(callback, user_data);
    return;
  }
  std::shared_ptr<laufey_common::PasskeyCeremony> ceremony =
      laufey_common::PasskeyBegin(kind, options_json, callback, user_data);
  if (!ceremony)
    return;
  dispatch_async(dispatch_get_main_queue(), ^{
    @autoreleasepool {
      NSWindow* win = nil;
      bool found = window_id == 0;
      if (window_id != 0) {
        std::lock_guard<std::mutex> lock(windows_mutex_);
        if (auto* state = GetWindow(window_id)) {
          win = state->window;
          found = win != nil;
        }
      }
      if (!found) {
        ceremony->Finish(laufey_common::PasskeyErrorEnvelope(
            laufey_common::kPasskeyUnknown,
            "window " + std::to_string(window_id) + " not found"));
        return;
      }
      // nil: the key / main window (see PasskeyStartMac).
      laufey_common::PasskeyStartMac(ceremony, (__bridge void*)win);
    }
  });
}

void WKWebViewBackend::AuthSessionStart(uint32_t window_id, const char* url,
                                        const char* callback, uint32_t flags,
                                        laufey_auth_session_result_fn on_result,
                                        void* user_data) {
  // Any thread. Refusals (invalid arguments, busy) answer here,
  // synchronously; a started session moves to the main thread.
  std::shared_ptr<laufey_common::AuthSession> session =
      laufey_common::AuthSessionBegin(laufey_common::AuthSessionCapabilities(),
                                      url, callback, flags, on_result,
                                      user_data);
  if (!session)
    return;
  dispatch_async(dispatch_get_main_queue(), ^{
    @autoreleasepool {
      NSWindow* win = nil;
      if (window_id != 0) {
        std::lock_guard<std::mutex> lock(windows_mutex_);
        if (auto* state = GetWindow(window_id))
          win = state->window;
      }
      if (window_id != 0 && !win) {
        session->Finish(LAUFEY_AUTH_SESSION_INVALID,
                        "window " + std::to_string(window_id) + " not found");
        return;
      }
      // nil: the key / main window (see AuthSessionStartMac).
      laufey_common::AuthSessionStartMac(session, (__bridge void*)win);
    }
  });
}

// WKWebsiteDataStoreSyncLocalStorage (WebKit's C SPI, WKWebsiteDataStoreRef.h,
// exported since 2020): the network process commits every localStorage
// transaction still open, then answers. A WKWebsiteDataStore is the
// WKWebsiteDataStoreRef (WebKit's API objects are toll-free bridged; WebKit's
// own LocalStoragePersistence test passes one so). Looked up at run time, so
// a WebKit without it only skips the flush.
using LaufeySyncLocalStorageFn = void (*)(const void* data_store, void* context,
                                          void (*callback)(void* context));

// How long the flush may hold the end of the app.
static constexpr double kFlushWebStorageSeconds = 2.0;

void WKWebViewBackend::FlushWebStorage() {
  // No window, no web view: nothing stored, and no network process to ask.
  if (!any_window_created_.load())
    return;
  static LaufeySyncLocalStorageFn sync =
      reinterpret_cast<LaufeySyncLocalStorageFn>(
          dlsym(RTLD_DEFAULT, "WKWebsiteDataStoreSyncLocalStorage"));
  if (!sync)
    return;
  WKWebsiteDataStore* store = LaufeyWebsiteDataStore();
  if (!store)
    store = [WKWebsiteDataStore defaultDataStore];
  // Heap-held: should the deadline pass first, the reply still has somewhere
  // to land (leaked then, once per process).
  auto* done = new std::atomic<bool>(false);
  sync((__bridge const void*)store, done, [](void* context) {
    static_cast<std::atomic<bool>*>(context)->store(true);
  });
  // The reply comes through the main run loop: run it until then.
  CFAbsoluteTime deadline =
      CFAbsoluteTimeGetCurrent() + kFlushWebStorageSeconds;
  while (!done->load() && CFAbsoluteTimeGetCurrent() < deadline)
    CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.02, true);
  if (done->load())
    delete done;
  else
    std::cerr << "laufey: localStorage was not confirmed written within "
              << kFlushWebStorageSeconds << " s of the app ending" << std::endl;
}

void WKWebViewBackend::Quit() {
  laufey_common::MarkQuitting();
  // A passkey dialog still open ends with the app (`cancelled`): the OS
  // operation is cancelled before the windows go, so its dialog doesn't
  // outlive the app.
  laufey_common::PasskeyAppQuitting();
  // AppKit is waiting on applicationShouldTerminate:'s answer: going ahead
  // ends the app through applicationWillTerminate:.
  if (laufey_common::AnswerQuitRequest(true))
    return;
  dispatch_async(dispatch_get_main_queue(), ^{
    [NSApp stop:nil];
    NSEvent* event = [NSEvent otherEventWithType:NSEventTypeApplicationDefined
                                        location:NSMakePoint(0, 0)
                                   modifierFlags:0
                                       timestamp:0
                                    windowNumber:0
                                         context:nil
                                         subtype:0
                                           data1:0
                                           data2:0];
    [NSApp postEvent:event atStart:YES];
  });
}

// AppKit's global coordinate space is bottom-left-anchored to the *primary*
// screen ([[NSScreen screens] firstObject], the one with the menu bar), while
// the laufey API speaks top-left global coordinates. Converting against the
// window's *current* screen — its local height, ignoring its global origin
// offset — lands windows in the wrong place on any multi-display setup
// (denoland/deno#36119). Always convert against the primary screen.
static CGFloat PrimaryScreenHeight() {
  NSScreen* primary = [[NSScreen screens] firstObject];
  return primary ? primary.frame.size.height : 0;
}

void WKWebViewBackend::SetWindowSize(uint32_t window_id, int width,
                                     int height) {
  dispatch_async(dispatch_get_main_queue(), ^{
    @autoreleasepool {
      std::lock_guard<std::mutex> lock(windows_mutex_);
      auto* state = GetWindow(window_id);
      if (state) {
        // Content size, matching CreateWindow's initWithContentRect: —
        // setting the *frame* size here made setSize(w, h) produce a window
        // whose page area was smaller than an identically-sized CreateWindow
        // by the title-bar height (denoland/deno#36119).
        int w = width, h = height;
        // -setContentSize: ignores contentMinSize / contentMaxSize.
        laufey_common::ClampSizeForWindow(window_id, &w, &h);
        [state->window setContentSize:NSMakeSize(w, h)];
      }
    }
  });
}

double WKWebViewBackend::GetWindowScaleFactor(uint32_t window_id) {
  __block double result = 1.0;
  laufey_common::RunOnMainSync(^{
    std::lock_guard<std::mutex> lock(windows_mutex_);
    auto* state = GetWindow(window_id);
    if (state) {
      result = (double)[state->window backingScaleFactor];
    }
  });
  return result;
}

void WKWebViewBackend::GetWindowSize(uint32_t window_id, int* width,
                                     int* height) {
  __block int w = 0, h = 0;
  laufey_common::RunOnMainSync(^{
    std::lock_guard<std::mutex> lock(windows_mutex_);
    auto* state = GetWindow(window_id);
    if (state) {
      // Content size, for symmetry with CreateWindow / SetWindowSize and the
      // resize event.
      NSRect content =
          [state->window contentRectForFrameRect:[state->window frame]];
      w = static_cast<int>(content.size.width);
      h = static_cast<int>(content.size.height);
    }
  });
  if (width)
    *width = w;
  if (height)
    *height = h;
}

void WKWebViewBackend::GetWindowOuterSize(uint32_t window_id, int* width,
                                          int* height) {
  __block int w = 0, h = 0;
  laufey_common::RunOnMainSync(^{
    std::lock_guard<std::mutex> lock(windows_mutex_);
    auto* state = GetWindow(window_id);
    if (state) {
      NSRect frame = [state->window frame];
      w = static_cast<int>(frame.size.width);
      h = static_cast<int>(frame.size.height);
    }
  });
  if (width)
    *width = w;
  if (height)
    *height = h;
}

void WKWebViewBackend::SetWindowPosition(uint32_t window_id, int x, int y) {
  dispatch_async(dispatch_get_main_queue(), ^{
    @autoreleasepool {
      std::lock_guard<std::mutex> lock(windows_mutex_);
      auto* state = GetWindow(window_id);
      if (state) {
        NSRect frame = [state->window frame];
        CGFloat flippedY = PrimaryScreenHeight() - y - frame.size.height;
        [state->window setFrameOrigin:NSMakePoint(x, flippedY)];
      }
    }
  });
}

void WKWebViewBackend::GetWindowInnerPosition(uint32_t window_id, int* x,
                                              int* y) {
  __block int px = 0, py = 0;
  laufey_common::RunOnMainSync(^{
    std::lock_guard<std::mutex> lock(windows_mutex_);
    auto* state = GetWindow(window_id);
    if (state) {
      NSRect content =
          [state->window contentRectForFrameRect:[state->window frame]];
      px = static_cast<int>(content.origin.x);
      py = static_cast<int>(PrimaryScreenHeight() - content.origin.y -
                            content.size.height);
    }
  });
  if (x)
    *x = px;
  if (y)
    *y = py;
}

void WKWebViewBackend::GetWindowPosition(uint32_t window_id, int* x, int* y) {
  __block int px = 0, py = 0;
  laufey_common::RunOnMainSync(^{
    std::lock_guard<std::mutex> lock(windows_mutex_);
    auto* state = GetWindow(window_id);
    if (state) {
      NSRect frame = [state->window frame];
      px = static_cast<int>(frame.origin.x);
      py = static_cast<int>(PrimaryScreenHeight() - frame.origin.y -
                            frame.size.height);
    }
  });
  if (x)
    *x = px;
  if (y)
    *y = py;
}

void WKWebViewBackend::SetResizable(uint32_t window_id, bool resizable) {
  dispatch_async(dispatch_get_main_queue(), ^{
    @autoreleasepool {
      std::lock_guard<std::mutex> lock(windows_mutex_);
      auto* state = GetWindow(window_id);
      if (state) {
        NSWindowStyleMask mask = [state->window styleMask];
        if (resizable) {
          mask |= NSWindowStyleMaskResizable;
        } else {
          mask &= ~NSWindowStyleMaskResizable;
        }
        [state->window setStyleMask:mask];
      }
    }
  });
}

bool WKWebViewBackend::IsResizable(uint32_t window_id) {
  __block bool result = false;
  laufey_common::RunOnMainSync(^{
    std::lock_guard<std::mutex> lock(windows_mutex_);
    auto* state = GetWindow(window_id);
    if (state) {
      result = ([state->window styleMask] & NSWindowStyleMaskResizable) != 0;
    }
  });
  return result;
}

void WKWebViewBackend::SetAlwaysOnTop(uint32_t window_id, bool always_on_top) {
  dispatch_async(dispatch_get_main_queue(), ^{
    @autoreleasepool {
      std::lock_guard<std::mutex> lock(windows_mutex_);
      auto* state = GetWindow(window_id);
      if (state) {
        state->has_explicit_level = true;
        [state->window setLevel:always_on_top ? NSFloatingWindowLevel
                                              : NSNormalWindowLevel];
        PropagateLevelToChildrenLocked(window_id, state->window);
      }
    }
  });
}

bool WKWebViewBackend::IsAlwaysOnTop(uint32_t window_id) {
  __block bool result = false;
  laufey_common::RunOnMainSync(^{
    std::lock_guard<std::mutex> lock(windows_mutex_);
    auto* state = GetWindow(window_id);
    if (state) {
      result = [state->window level] >= NSFloatingWindowLevel;
    }
  });
  return result;
}

void WKWebViewBackend::SetWindowOpacity(uint32_t window_id, double opacity) {
  if (opacity < 0.0)
    opacity = 0.0;
  if (opacity > 1.0)
    opacity = 1.0;
  dispatch_async(dispatch_get_main_queue(), ^{
    @autoreleasepool {
      std::lock_guard<std::mutex> lock(windows_mutex_);
      auto* state = GetWindow(window_id);
      if (state) {
        // A hidden unthrottled window takes it when shown
        // (laufey_hidden_window_mac.h).
        laufey_common::MacSetWindowAlpha((__bridge void*)state->window,
                                         opacity);
      }
    }
  });
}

double WKWebViewBackend::GetWindowOpacity(uint32_t window_id) {
  __block double result = 1.0;
  laufey_common::RunOnMainSync(^{
    std::lock_guard<std::mutex> lock(windows_mutex_);
    auto* state = GetWindow(window_id);
    if (state) {
      result = laufey_common::MacWindowAlpha((__bridge void*)state->window);
    }
  });
  return result;
}

void WKWebViewBackend::SetClickPassthrough(uint32_t window_id, bool enabled) {
  dispatch_async(dispatch_get_main_queue(), ^{
    @autoreleasepool {
      std::lock_guard<std::mutex> lock(windows_mutex_);
      auto* state = GetWindow(window_id);
      if (state) {
        // Recorded apart from an input region's own toggling (API 50).
        laufey_common::MacSetClickPassthrough((__bridge void*)state->window,
                                              enabled);
      }
    }
  });
}

bool WKWebViewBackend::IsClickPassthrough(uint32_t window_id) {
  __block bool result = false;
  laufey_common::RunOnMainSync(^{
    std::lock_guard<std::mutex> lock(windows_mutex_);
    auto* state = GetWindow(window_id);
    if (state) {
      result =
          laufey_common::MacIsClickPassthrough((__bridge void*)state->window);
    }
  });
  return result;
}

uint32_t WKWebViewBackend::OverlayCapabilities() {
  return LAUFEY_OVERLAY_CAP_CLICK_PASSTHROUGH |
         LAUFEY_OVERLAY_CAP_PASSTHROUGH_FORWARD |
         LAUFEY_OVERLAY_CAP_INPUT_REGION | LAUFEY_OVERLAY_CAP_ALL_WORKSPACES |
         LAUFEY_OVERLAY_CAP_VISIBLE_ON_FULL_SCREEN |
         LAUFEY_OVERLAY_CAP_WINDOW_LEVELS | LAUFEY_OVERLAY_CAP_TRANSPARENT |
         LAUFEY_OVERLAY_CAP_ACTIVATION_POLICY |
         LAUFEY_OVERLAY_CAP_NON_ACTIVATING;
}

void WKWebViewBackend::SetInputRegion(
    uint32_t window_id, const laufey_common::InputRegion& region) {
  laufey_common::InputRegion copy = region;
  dispatch_async(dispatch_get_main_queue(), ^{
    @autoreleasepool {
      NSWindow* win = nil;
      {
        std::lock_guard<std::mutex> lock(windows_mutex_);
        if (auto* state = GetWindow(window_id))
          win = state->window;
      }
      if (win)
        laufey_common::MacSetInputRegion((__bridge void*)win, copy);
    }
  });
}

bool WKWebViewBackend::SetVisibleOnAllWorkspaces(uint32_t window_id,
                                                 bool visible,
                                                 bool full_screen) {
  dispatch_async(dispatch_get_main_queue(), ^{
    @autoreleasepool {
      NSWindow* win = nil;
      {
        std::lock_guard<std::mutex> lock(windows_mutex_);
        if (auto* state = GetWindow(window_id))
          win = state->window;
      }
      if (win)
        laufey_common::MacSetVisibleOnAllWorkspaces((__bridge void*)win,
                                                    visible, full_screen);
    }
  });
  return true;
}

bool WKWebViewBackend::SetWindowLevel(uint32_t window_id, int32_t level) {
  dispatch_async(dispatch_get_main_queue(), ^{
    @autoreleasepool {
      std::lock_guard<std::mutex> lock(windows_mutex_);
      auto* state = GetWindow(window_id);
      if (state && state->window) {
        state->has_explicit_level = true;
        laufey_common::MacSetWindowLevel((__bridge void*)state->window, level);
        PropagateLevelToChildrenLocked(window_id, state->window);
      }
    }
  });
  return true;
}

// WKPreferences for a LAUFEY_BACKGROUND_THROTTLING_* policy, before the web
// view is created: inactiveSchedulingPolicy (macOS 14+; WebKit never suspends
// a page before), and for NONE also WebKit's hidden-page DOM timer throttling
// off, so the page's timers keep their rate while it is not on screen
// (Electron's backgroundThrottling: false). That switch is WebKit SPI
// (WKPreferencesPrivate), asked for by selector: where it is gone, NONE
// still never freezes the page but its timers run at most once a second.
static bool ApplyBackgroundThrottling(WKPreferences* preferences,
                                      int32_t policy) {
  if (@available(macOS 14.0, *)) {
    WKInactiveSchedulingPolicy native = WKInactiveSchedulingPolicyThrottle;
    if (policy == LAUFEY_BACKGROUND_THROTTLING_NONE)
      native = WKInactiveSchedulingPolicyNone;
    else if (policy == LAUFEY_BACKGROUND_THROTTLING_SUSPEND)
      native = WKInactiveSchedulingPolicySuspend;
    preferences.inactiveSchedulingPolicy = native;
    if (policy == LAUFEY_BACKGROUND_THROTTLING_NONE) {
      SEL timers =
          NSSelectorFromString(@"_setHiddenPageDOMTimerThrottlingEnabled:");
      if ([preferences respondsToSelector:timers])
        ((void (*)(id, SEL, BOOL))objc_msgSend)(preferences, timers, NO);
    }
    return true;
  }
  return false;
}

int32_t WKWebViewBackend::GetBackgroundThrottling(uint32_t window_id) {
  if (@available(macOS 14.0, *)) {
  } else {
    return -1;
  }
  std::lock_guard<std::mutex> lock(windows_mutex_);
  auto it = background_throttling_.find(window_id);
  return it != background_throttling_.end() ? it->second : -1;
}

void WKWebViewBackend::SetClickPassthroughForward(uint32_t window_id,
                                                  bool forward) {
  dispatch_async(dispatch_get_main_queue(), ^{
    @autoreleasepool {
      {
        std::lock_guard<std::mutex> lock(windows_mutex_);
        auto* state = GetWindow(window_id);
        if (!state)
          return;
        state->click_passthrough_forward = forward;
      }
      UpdateForwardMonitors();
    }
  });
}

bool WKWebViewBackend::IsClickPassthroughForward(uint32_t window_id) {
  __block bool result = false;
  laufey_common::RunOnMainSync(^{
    std::lock_guard<std::mutex> lock(windows_mutex_);
    auto* state = GetWindow(window_id);
    if (state) {
      result = state->click_passthrough_forward;
    }
  });
  return result;
}

uint32_t WKWebViewBackend::ForwardTargetAt(NSPoint screen_point,
                                           NSWindow** out_win) {
  std::lock_guard<std::mutex> lock(windows_mutex_);
  // orderedWindows is front-to-back, so overlapping forwarding windows
  // resolve to the one visually on top.
  for (NSWindow* win in [NSApp orderedWindows]) {
    uint32_t wid = LaufeyIdForNSWindow(win);
    if (wid == 0)
      continue;
    auto it = windows_.find(wid);
    if (it == windows_.end())
      continue;
    // Forwarding only reports events the OS routed elsewhere *because of
    // passthrough*; without ignoresMouseEvents an event over this frame that
    // reached another app was simply over an occluding window.
    if (!it->second.click_passthrough_forward || ![win ignoresMouseEvents] ||
        !laufey_common::MacWindowShown((__bridge void*)win))
      continue;
    if (!NSPointInRect(screen_point, [win frame]))
      continue;
    if (out_win)
      *out_win = win;
    return wid;
  }
  return 0;
}

void WKWebViewBackend::UpdateForwardMonitors() {
  bool any_forwarding = false;
  {
    std::lock_guard<std::mutex> lock(windows_mutex_);
    for (auto& [id, state] : windows_) {
      if (state.click_passthrough_forward) {
        any_forwarding = true;
        break;
      }
    }
  }

  if (!any_forwarding) {
    if (forward_mouse_monitor_) {
      [NSEvent removeMonitor:forward_mouse_monitor_];
      forward_mouse_monitor_ = nil;
    }
    if (forward_mouse_move_monitor_) {
      [NSEvent removeMonitor:forward_mouse_move_monitor_];
      forward_mouse_move_monitor_ = nil;
    }
    if (forward_scroll_monitor_) {
      [NSEvent removeMonitor:forward_scroll_monitor_];
      forward_scroll_monitor_ = nil;
    }
    return;
  }
  if (forward_mouse_monitor_)
    return;

  // Global monitors observe events delivered to OTHER applications — exactly
  // what a passthrough window's events become. (They never fire for events
  // this app receives itself, so there is no double dispatch with the local
  // monitors above.) A global monitor event carries no NSWindow, so
  // locationInWindow is already in screen coordinates.
  forward_mouse_monitor_ = [NSEvent
      addGlobalMonitorForEventsMatchingMask:(NSEventMaskLeftMouseDown |
                                             NSEventMaskLeftMouseUp |
                                             NSEventMaskRightMouseDown |
                                             NSEventMaskRightMouseUp |
                                             NSEventMaskOtherMouseDown |
                                             NSEventMaskOtherMouseUp)
                                    handler:^(NSEvent* event) {
                                      NSPoint screen_point =
                                          [event window]
                                              ? [[event window]
                                                    convertPointToScreen:
                                                        [event
                                                            locationInWindow]]
                                              : [event locationInWindow];
                                      NSWindow* win = nil;
                                      uint32_t wid =
                                          ForwardTargetAt(screen_point, &win);
                                      if (wid == 0)
                                        return;

                                      int state;
                                      switch ([event type]) {
                                        case NSEventTypeLeftMouseDown:
                                        case NSEventTypeRightMouseDown:
                                        case NSEventTypeOtherMouseDown:
                                          state = LAUFEY_MOUSE_PRESSED;
                                          break;
                                        default:
                                          state = LAUFEY_MOUSE_RELEASED;
                                          break;
                                      }
                                      int button = NSButtonToLaufey(
                                          [event buttonNumber]);
                                      uint32_t modifiers =
                                          NSModifierFlagsToLaufey(
                                              [event modifierFlags]);
                                      int32_t click_count = ResolveClickCount(
                                          state, (int32_t)[event clickCount]);

                                      NSPoint local = [win
                                          convertPointFromScreen:screen_point];
                                      double x = local.x;
                                      double y =
                                          [win contentLayoutRect].size.height -
                                          local.y;

                                      RuntimeLoader::GetInstance()
                                          ->DispatchMouseClickEvent(
                                              wid, state, button, x, y,
                                              modifiers, click_count);
                                    }];

  forward_mouse_move_monitor_ = [NSEvent
      addGlobalMonitorForEventsMatchingMask:(NSEventMaskMouseMoved |
                                             NSEventMaskLeftMouseDragged |
                                             NSEventMaskRightMouseDragged |
                                             NSEventMaskOtherMouseDragged)
                                    handler:^(NSEvent* event) {
                                      NSPoint screen_point =
                                          [event window]
                                              ? [[event window]
                                                    convertPointToScreen:
                                                        [event
                                                            locationInWindow]]
                                              : [event locationInWindow];
                                      NSWindow* win = nil;
                                      uint32_t wid =
                                          ForwardTargetAt(screen_point, &win);
                                      if (wid == 0)
                                        return;

                                      uint32_t modifiers =
                                          NSModifierFlagsToLaufey(
                                              [event modifierFlags]);
                                      NSPoint local = [win
                                          convertPointFromScreen:screen_point];
                                      double x = local.x;
                                      double y =
                                          [win contentLayoutRect].size.height -
                                          local.y;

                                      RuntimeLoader::GetInstance()
                                          ->DispatchMouseMoveEvent(wid, x, y,
                                                                   modifiers);
                                    }];

  forward_scroll_monitor_ = [NSEvent
      addGlobalMonitorForEventsMatchingMask:NSEventMaskScrollWheel
                                    handler:^(NSEvent* event) {
                                      NSPoint screen_point =
                                          [event window]
                                              ? [[event window]
                                                    convertPointToScreen:
                                                        [event
                                                            locationInWindow]]
                                              : [event locationInWindow];
                                      NSWindow* win = nil;
                                      uint32_t wid =
                                          ForwardTargetAt(screen_point, &win);
                                      if (wid == 0)
                                        return;

                                      double delta_x = [event scrollingDeltaX];
                                      double delta_y = [event scrollingDeltaY];
                                      uint32_t modifiers =
                                          NSModifierFlagsToLaufey(
                                              [event modifierFlags]);
                                      int32_t delta_mode =
                                          [event hasPreciseScrollingDeltas]
                                              ? LAUFEY_WHEEL_DELTA_PIXEL
                                              : LAUFEY_WHEEL_DELTA_LINE;

                                      NSPoint local = [win
                                          convertPointFromScreen:screen_point];
                                      double x = local.x;
                                      double y =
                                          [win contentLayoutRect].size.height -
                                          local.y;

                                      RuntimeLoader::GetInstance()
                                          ->DispatchWheelEvent(
                                              wid, delta_x, delta_y, x, y,
                                              modifiers, delta_mode);
                                    }];
}

bool WKWebViewBackend::IsVisible(uint32_t window_id) {
  __block bool result = false;
  laufey_common::RunOnMainSync(^{
    std::lock_guard<std::mutex> lock(windows_mutex_);
    auto* state = GetWindow(window_id);
    if (state) {
      result = laufey_common::MacWindowShown((__bridge void*)state->window);
    }
  });
  return result;
}

void WKWebViewBackend::Show(uint32_t window_id) {
  dispatch_async(dispatch_get_main_queue(), ^{
    @autoreleasepool {
      NSWindow* win = nil;
      WKWebView* web = nil;
      NSWindow* parent_win = nil;
      bool explicit_level = false;
      {
        std::lock_guard<std::mutex> lock(windows_mutex_);
        auto* state = GetWindow(window_id);
        if (state) {
          win = state->window;
          web = state->webview;
          explicit_level = state->has_explicit_level;
          if (state->parent_window_id != 0) {
            if (auto* parent = GetWindow(state->parent_window_id))
              parent_win = parent->window;
          }
        }
      }
      if (!win)
        return;
      laufey_common::MacRestoreFromInvisibleHide((__bridge void*)win);
      if (parent_win) {
        if (!explicit_level)
          [win setLevel:[parent_win level]];
        if ([win parentWindow] != parent_win) {
          [parent_win addChildWindow:win ordered:NSWindowAbove];
        } else {
          [win orderWindow:NSWindowAbove relativeTo:[parent_win windowNumber]];
        }
        if (!laufey_common::MacIsNonActivatingWindow((__bridge void*)win))
          [win makeKeyAndOrderFront:nil];
      } else if (laufey_common::MacIsNonActivatingWindow((__bridge void*)win)) {
        // A non-activating panel never activates the app and never takes
        // the keyboard by being shown, as when it is created shown; focus()
        // is how it becomes key.
        laufey_common::MacShowWithoutActivating((__bridge void*)win);
      } else {
        // The reveal of a window created hidden (Deno Desktop shows its
        // first window once the page has loaded): at launch it must come
        // in front of the app the user started it from.
        laufey_common::MacRevealWindowAtLaunch((__bridge void*)win);
      }
      if (web)
        [win makeFirstResponder:web];
    }
  });
}

void WKWebViewBackend::ShowWindowInactive(uint32_t window_id) {
  dispatch_async(dispatch_get_main_queue(), ^{
    @autoreleasepool {
      NSWindow* win = nil;
      NSWindow* parent_win = nil;
      bool explicit_level = false;
      {
        std::lock_guard<std::mutex> lock(windows_mutex_);
        auto* state = GetWindow(window_id);
        if (state) {
          win = state->window;
          explicit_level = state->has_explicit_level;
          if (state->parent_window_id != 0) {
            if (auto* parent = GetWindow(state->parent_window_id))
              parent_win = parent->window;
          }
        }
      }
      if (!win)
        return;
      laufey_common::MacRestoreFromInvisibleHide((__bridge void*)win);
      if (parent_win) {
        if (!explicit_level)
          [win setLevel:[parent_win level]];
        if ([win parentWindow] != parent_win) {
          [parent_win addChildWindow:win ordered:NSWindowAbove];
        } else {
          [win orderWindow:NSWindowAbove relativeTo:[parent_win windowNumber]];
        }
      } else {
        laufey_common::MacOrderFrontInactive((__bridge void*)win);
      }
    }
  });
}

bool WKWebViewBackend::IsAppActive() {
  return laufey_common::MacIsAppActive();
}

void WKWebViewBackend::SetAppActivationHandler(laufey_app_activation_fn handler,
                                               void* user_data) {
  laufey_common::MacSetAppActivationHandler(handler, user_data);
}

int32_t WKWebViewBackend::WindowDownloadUrl(
    uint32_t window_id, const std::string& url,
    const std::string& /*options_json*/) {
  if (@available(macOS 11.3, *)) {
    __block int32_t status = LAUFEY_WEBVIEW_NO_WINDOW;
    laufey_common::RunOnMainSync(^{
      @autoreleasepool {
        WKWebView* web = nil;
        LaufeyNavigationDelegate* nav = nil;
        {
          std::lock_guard<std::mutex> lock(windows_mutex_);
          auto* state = GetWindow(window_id);
          if (state) {
            web = state->webview;
            nav = state->navigation_delegate;
          }
        }
        if (!web)
          return;
        NSString* url_str = [NSString stringWithUTF8String:url.c_str()];
        NSURL* nsurl = url_str ? [NSURL URLWithString:url_str] : nil;
        if (!nsurl) {
          status = LAUFEY_WEBVIEW_INVALID;
          return;
        }
        laufey_common::DownloadPolicy::Instance().NoteEmbedderDownload(
            window_id, url);
        NSURLRequest* req = [NSURLRequest requestWithURL:nsurl];
        [web startDownloadUsingRequest:req
                     completionHandler:^(WKDownload* dl) {
                       if (dl && nav) {
                         [nav adoptDownload:dl initiator:nil];
                       }
                     }];
        status = LAUFEY_WEBVIEW_OK;
      }
    });
    return status;
  }
  return LAUFEY_WEBVIEW_UNSUPPORTED;
}

int32_t WKWebViewBackend::WebViewDownloadUrl(uint32_t webview_id,
                                             const std::string& url,
                                             const std::string& options_json) {
  __block int32_t status = LAUFEY_WEBVIEW_CLOSED;
  laufey_common::RunOnMainSync(^{
    @autoreleasepool {
      status =
          laufey_child_webview_mac::DownloadUrl(webview_id, url, options_json);
    }
  });
  return status;
}

bool WKWebViewBackend::GetAccessibilitySettings(char** json_out) {
  return laufey_common::MacGetAccessibilitySettingsJson(json_out);
}

void WKWebViewBackend::SetAccessibilityHandler(laufey_accessibility_fn handler,
                                               void* user_data) {
  laufey_common::MacSetAccessibilityHandler(handler, user_data);
}

void WKWebViewBackend::Hide(uint32_t window_id) {
  dispatch_async(dispatch_get_main_queue(), ^{
    @autoreleasepool {
      NSWindow* win = nil;
      bool invisibly = false;
      {
        std::lock_guard<std::mutex> lock(windows_mutex_);
        auto* state = GetWindow(window_id);
        if (state) {
          win = state->window;
          invisibly = state->hide_invisibly;
        }
      }
      if (!win)
        return;
      // An unthrottled window stays ordered in, invisible, so WebKit keeps
      // its page at full rate (laufey_hidden_window_mac.h); a full-screen
      // one, and every other, is ordered out.
      if (invisibly && laufey_common::MacHideInvisibly((__bridge void*)win))
        return;
      if (NSWindow* parent_win = [win parentWindow])
        [parent_win removeChildWindow:win];
      [win orderOut:nil];
    }
  });
}

void WKWebViewBackend::Focus(uint32_t window_id) {
  dispatch_async(dispatch_get_main_queue(), ^{
    @autoreleasepool {
      NSWindow* win = nil;
      WKWebView* web = nil;
      NSWindow* parent_win = nil;
      bool explicit_level = false;
      {
        std::lock_guard<std::mutex> lock(windows_mutex_);
        auto* state = GetWindow(window_id);
        if (state) {
          win = state->window;
          web = state->webview;
          explicit_level = state->has_explicit_level;
          if (state->parent_window_id != 0) {
            if (auto* parent = GetWindow(state->parent_window_id))
              parent_win = parent->window;
          }
        }
      }
      if (win) {
        // Focusing a hidden window shows it.
        laufey_common::MacRestoreFromInvisibleHide((__bridge void*)win);
        if (parent_win) {
          if (!explicit_level)
            [win setLevel:[parent_win level]];
          if ([win parentWindow] != parent_win)
            [parent_win addChildWindow:win ordered:NSWindowAbove];
        }
        // Activates ignoring other apps without touching the activation
        // policy: an Accessory app's window comes to the front and is key.
        laufey_common::MacFocusWindow((__bridge void*)win);
        if (web)
          [win makeFirstResponder:web];
      }
    }
  });
}

bool WKWebViewBackend::PostUiTask(void (*task)(void*), void* data) {
  dispatch_async(dispatch_get_main_queue(), ^{
    task(data);
  });
  return true;
}

void WKWebViewBackend::InvokeJsCallback(uint32_t window_id,
                                        uint64_t callback_id,
                                        laufey::ValuePtr args) {
  std::string argsJson = json::Serialize(args);
  std::string script = BuildInvokeCallbackScript(callback_id, argsJson);
  dispatch_async(dispatch_get_main_queue(), ^{
    @autoreleasepool {
      std::lock_guard<std::mutex> lock(windows_mutex_);
      NSString* js = [NSString stringWithUTF8String:script.c_str()];
      // window_id == 0 means broadcast to all windows
      if (window_id == 0) {
        for (auto& [wid, state] : windows_) {
          [state.webview evaluateJavaScript:js completionHandler:nil];
        }
      } else {
        auto* state = GetWindow(window_id);
        if (state) {
          [state->webview evaluateJavaScript:js completionHandler:nil];
        }
      }
    }
  });
}

void WKWebViewBackend::ReleaseJsCallback(uint32_t window_id,
                                         uint64_t callback_id) {
  std::string script = BuildReleaseCallbackScript(callback_id);
  dispatch_async(dispatch_get_main_queue(), ^{
    @autoreleasepool {
      std::lock_guard<std::mutex> lock(windows_mutex_);
      NSString* js = [NSString stringWithUTF8String:script.c_str()];
      if (window_id == 0) {
        for (auto& [wid, state] : windows_) {
          [state.webview evaluateJavaScript:js completionHandler:nil];
        }
      } else {
        auto* state = GetWindow(window_id);
        if (state) {
          [state->webview evaluateJavaScript:js completionHandler:nil];
        }
      }
    }
  });
}

void WKWebViewBackend::RespondToJsCall(uint32_t window_id, uint64_t call_id,
                                       laufey::ValuePtr result,
                                       laufey::ValuePtr error) {
  std::string resultJson = json::Serialize(result);
  std::string errorJson = error ? json::Serialize(error) : "null";
  std::string script = BuildRespondScript(call_id, resultJson, errorJson,
                                          static_cast<bool>(error));
  dispatch_async(dispatch_get_main_queue(), ^{
    @autoreleasepool {
      std::lock_guard<std::mutex> lock(windows_mutex_);
      auto* state = GetWindow(window_id);
      if (!state)
        return;
      NSString* js = [NSString stringWithUTF8String:script.c_str()];
      [state->webview evaluateJavaScript:js completionHandler:nil];
    }
  });
}

void WKWebViewBackend::Run() {
  @autoreleasepool {
    [NSApp run];
  }
}

void WKWebViewBackend::HandleJsMessage(uint32_t window_id, uint64_t call_id,
                                       const std::string& method,
                                       laufey::ValuePtr args,
                                       const std::string& origin) {
  RuntimeLoader::GetInstance()->OnJsCall(window_id, call_id, method, args,
                                         origin);
}

// --- Application Menu / Context Menu ---
//
// Menu construction lives in backend-common
// (laufey_common::BuildNSMenuFromValue).

void WKWebViewBackend::SetApplicationMenu(uint32_t window_id,
                                          laufey_value_t* menu_template,
                                          const laufey_backend_api_t* api,
                                          laufey_menu_click_fn on_click,
                                          void* on_click_data) {
  // Parsed here: the template is the caller's only for this call.
  auto entries = std::make_shared<std::vector<laufey_common::MenuEntry>>(
      laufey_common::ParseMenuTemplate(menu_template, api, true));
  dispatch_async(dispatch_get_main_queue(), ^{
    NSMenu* menubar = laufey_common::BuildNSMenuFromEntries(
        *entries, on_click, on_click_data, window_id);
    EnsureEditMenu(menubar);
    laufey_common::EnsureCloseWindowItem(menubar);
    {
      std::lock_guard<std::mutex> lock(windows_mutex_);
      auto* state = GetWindow(window_id);
      if (!state)
        return;
      state->menu = menubar;
    }
    laufey_common::RegisterWindowMenuMac(window_id, menubar);
    // If this window is currently the key window, apply immediately
    NSWindow* keyWin = [NSApp keyWindow];
    uint32_t keyWid = LaufeyIdForNSWindow(keyWin);
    if (keyWid == window_id) {
      [NSApp setMainMenu:menubar];
    }
  });
}

bool WKWebViewBackend::SetAppMenu(laufey_value_t* menu_template,
                                  const laufey_backend_api_t* api,
                                  laufey_menu_click_fn on_click,
                                  void* on_click_data) {
  std::shared_ptr<std::vector<laufey_common::MenuEntry>> entries;
  if (menu_template) {
    entries = std::make_shared<std::vector<laufey_common::MenuEntry>>(
        laufey_common::ParseMenuTemplate(menu_template, api, true));
  }
  // Clicks reach the app-level handler too, with window id 0.
  laufey_common::AppMenuClickFn click =
      laufey_common::WrapAppMenuClick(on_click, on_click_data);
  dispatch_async(dispatch_get_main_queue(), ^{
    NSMenu* menubar = nil;
    if (entries) {
      menubar = laufey_common::BuildNSMenuFromEntries(*entries, click.fn,
                                                      click.data, 0);
      EnsureEditMenu(menubar);
      laufey_common::EnsureCloseWindowItem(menubar);
    }
    g_app_menu = menubar;
    if (!menubar)
      return;
    uint32_t keyWid = LaufeyIdForNSWindow([NSApp keyWindow]);
    bool keyHasOwn = false;
    if (keyWid > 0) {
      std::lock_guard<std::mutex> lock(windows_mutex_);
      auto* state = GetWindow(keyWid);
      keyHasOwn = state && state->menu;
    }
    if (!keyHasOwn)
      [NSApp setMainMenu:menubar];
  });
  return true;
}

void WKWebViewBackend::ShowContextMenu(uint32_t window_id, int x, int y,
                                       laufey_value_t* menu_template,
                                       const laufey_backend_api_t* api,
                                       laufey_menu_click_fn on_click,
                                       void* on_click_data) {
  ShowContextMenuEx(window_id, x, y, menu_template, api, on_click,
                    on_click_data, nullptr, nullptr);
}

void WKWebViewBackend::ShowContextMenuEx(uint32_t window_id, int x, int y,
                                         laufey_value_t* menu_template,
                                         const laufey_backend_api_t* api,
                                         laufey_menu_click_fn on_click,
                                         void* on_click_data,
                                         laufey_menu_closed_fn on_closed,
                                         void* on_closed_data) {
  auto entries = std::make_shared<std::vector<laufey_common::MenuEntry>>(
      laufey_common::ParseMenuTemplate(menu_template, api, true));
  // Not a main-queue block: the menu's tracking loop must leave the main
  // queue free for the UI-thread calls made while it is open.
  laufey_common::RunFromMainRunLoopMac([this, window_id, x, y, entries,
                                        on_click, on_click_data, on_closed,
                                        on_closed_data] {
    NSWindow* win = nil;
    {
      std::lock_guard<std::mutex> lock(windows_mutex_);
      auto* state = GetWindow(window_id);
      if (state)
        win = state->window;
    }
    // The content view is the WKWebView (flipped: top-left, as the page).
    laufey_common::ShowContextMenuMac(
        win ? (__bridge void*)[win contentView] : nullptr, x, y, *entries,
        on_click, on_click_data, on_closed, on_closed_data, window_id);
  });
}

// Runs `block` on the main thread and waits (inline when already there; see
// laufey_ui_tasks.h).
using laufey_common::RunOnMainSync;

// The web view's _WKInspector (private; what Safari's Develop menu drives),
// or nil.
static id InspectorOf(WKWebView* webview) {
  @try {
    return [webview valueForKey:@"_inspector"];
  } @catch (NSException*) {
    return nil;
  }
}

// The window's web view, read under the lock. Callers act on it after the
// lock is released: opening or closing the inspector changes the key window,
// and the key-window observers take the same lock.
WKWebView* WKWebViewBackend::WebViewOf(uint32_t window_id) {
  std::lock_guard<std::mutex> lock(windows_mutex_);
  auto* state = GetWindow(window_id);
  return state ? state->webview : nil;
}

// Whether `inspector` (a _WKInspector) answers YES to `name`.
static bool InspectorFlag(id inspector, NSString* name) {
  SEL sel = NSSelectorFromString(name);
  return inspector && [inspector respondsToSelector:sel] &&
         reinterpret_cast<BOOL (*)(id, SEL)>(objc_msgSend)(inspector, sel);
}

// WebKit opens the inspector in two steps: `show` makes its page at once
// (isConnected), asks the inspected page's web process to start, and opens
// the inspector (isVisible) when that process answers. A `close` in between
// drops the page, but the answer still arrives and opens a new one, and more
// than one answer can be outstanding (WebInspectorUIProxy::connect,
// openLocalInspectorFrontend). Each window's InspectorCloseGuard
// (laufey_inspector_close_guard.h) holds a close made within 10 s of an
// open_devtools, or while the inspector is still opening, for 10 s: it reads
// as closed meanwhile, and a watch closes it again every time it opens in
// that time (there is no event for it: isVisible is polled). Only an open
// ends it. Main thread.
static int64_t DevToolsNowUsec() {
  return std::chrono::duration_cast<std::chrono::microseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

void WKWebViewBackend::WatchDevToolsClose(uint32_t window_id, uint64_t watch) {
  auto w = devtools_close_watch_.find(window_id);
  // Replaced by a later close (its own watch runs).
  if (w == devtools_close_watch_.end() || w->second != watch)
    return;
  auto g = devtools_guards_.find(window_id);
  int64_t now = DevToolsNowUsec();
  WKWebView* webview = WebViewOf(window_id);
  id inspector = webview ? InspectorOf(webview) : nil;
  if (!inspector || g == devtools_guards_.end() || !g->second.Closing(now)) {
    // The hold lapsed or an open ended it; the window may be gone.
    devtools_close_watch_.erase(w);
    if (!webview)
      devtools_guards_.erase(window_id);
    return;
  }
  if (InspectorFlag(inspector, @"isVisible") && g->second.EngineShown(now)) {
    if ([inspector respondsToSelector:@selector(close)])
      [inspector performSelector:@selector(close)];
    g->second.EngineClosed();
  }
  dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 100 * NSEC_PER_MSEC),
                 dispatch_get_main_queue(), ^{
                   WatchDevToolsClose(window_id, watch);
                 });
}

void WKWebViewBackend::OpenDevTools(uint32_t window_id) {
  if (!laufey_common::LaunchInspectable())
    return;
  dispatch_async(dispatch_get_main_queue(), ^{
    WKWebView* webview = WebViewOf(window_id);
    if (!webview)
      return;
    devtools_guards_[window_id].ApiOpen(DevToolsNowUsec());
    // WKWebView._inspector.show is available on macOS 13.3+
    @try {
      id inspector = [webview valueForKey:@"_inspector"];
      if (inspector) {
        [inspector performSelector:@selector(show)];
      }
    } @catch (NSException*) {
      // Fallback: not available on this macOS version
    }
  });
}

void WKWebViewBackend::CloseDevTools(uint32_t window_id) {
  dispatch_async(dispatch_get_main_queue(), ^{
    WKWebView* webview = WebViewOf(window_id);
    if (!webview)
      return;
    id inspector = InspectorOf(webview);
    if (inspector) {
      // A `show` may still be answered (an open moments ago, or one still
      // opening): hold the close, and close it again whenever it opens.
      laufey_common::InspectorCloseGuard& guard = devtools_guards_[window_id];
      int64_t now = DevToolsNowUsec();
      if (InspectorFlag(inspector, @"isVisible"))
        guard.EngineShown(now);
      else
        guard.EngineClosed();
      guard.ApiClose(now, InspectorFlag(inspector, @"isConnected"));
      if (guard.Closing(now)) {
        uint64_t watch = ++devtools_close_watches_;
        devtools_close_watch_[window_id] = watch;
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 100 * NSEC_PER_MSEC),
                       dispatch_get_main_queue(), ^{
                         WatchDevToolsClose(window_id, watch);
                       });
      }
    }
    if (inspector && [inspector respondsToSelector:@selector(close)])
      [inspector performSelector:@selector(close)];
  });
}

bool WKWebViewBackend::IsDevToolsOpen(uint32_t window_id) {
  __block bool open = false;
  RunOnMainSync(^{
    std::lock_guard<std::mutex> lock(windows_mutex_);
    auto* state = GetWindow(window_id);
    if (!state || !state->webview)
      return;
    id inspector = InspectorOf(state->webview);
    bool visible = InspectorFlag(inspector, @"isVisible");
    // While a close holds it reads as closed (CloseDevTools).
    auto g = devtools_guards_.find(window_id);
    open = g == devtools_guards_.end()
               ? visible
               : g->second.ReadsOpen(DevToolsNowUsec(), visible);
  });
  return open;
}

bool WKWebViewBackend::IsDevToolsEnabled(uint32_t window_id) {
  if (window_id == 0)
    return laufey_common::LaunchInspectable();
  __block bool enabled = false;
  RunOnMainSync(^{
    std::lock_guard<std::mutex> lock(windows_mutex_);
    auto* state = GetWindow(window_id);
    if (!state || !state->webview)
      return;
    // Read back what the engine was given.
    if ([state->webview respondsToSelector:@selector(isInspectable)]) {
      enabled = reinterpret_cast<BOOL (*)(id, SEL)>(objc_msgSend)(
          state->webview, @selector(isInspectable));
      return;
    }
    @try {
      enabled = [[state->webview.configuration.preferences
          valueForKey:@"developerExtrasEnabled"] boolValue];
    } @catch (NSException*) {
    }
  });
  return enabled;
}

int WKWebViewBackend::ShowDialog(uint32_t /*window_id*/, int dialog_type,
                                 const std::string& title,
                                 const std::string& message,
                                 const std::string& default_value,
                                 char** out_input_value) {
  return laufey_common::ShowDialogMac(dialog_type, title, message,
                                      default_value, out_input_value);
}

// --- Dock (macOS) ---
//
// Dock menu + reopen handler storage lives in backend-common; the
// AppDelegate in main_mac.mm reads via laufey_common::{Get,Set,Fire}*.

void WKWebViewBackend::SetDockBadge(const char* badge_or_null) {
  laufey_common::SetDockBadgeMac(badge_or_null);
}

void WKWebViewBackend::BounceDock(int type) {
  laufey_common::BounceDockMac(type);
}

void WKWebViewBackend::SetDockMenu(laufey_value_t* menu_template,
                                   const laufey_backend_api_t* api,
                                   laufey_menu_click_fn on_click,
                                   void* on_click_data) {
  if (!menu_template) {
    dispatch_async(dispatch_get_main_queue(), ^{
      laufey_common::SetDockMenuMac(nil);
    });
    return;
  }
  dispatch_async(dispatch_get_main_queue(), ^{
    // window_id = 0 because the dock menu is app-scoped.
    NSMenu* menu = laufey_common::BuildNSMenuFromValue(
        menu_template, api, on_click, on_click_data, 0);
    laufey_common::SetDockMenuMac(menu);
  });
}

void WKWebViewBackend::SetDockVisible(bool visible) {
  laufey_common::SetDockVisibleMac(visible);
}

void WKWebViewBackend::SetDockReopenHandler(laufey_dock_reopen_fn handler,
                                            void* user_data) {
  laufey_common::SetDockReopenHandlerMac(handler, user_data);
}

// --- Deep links / custom URL schemes (macOS) ---
//
// Storage and the cold-start buffer live in backend-common; AppDelegate's
// application:openURLs: (main_mac.mm) is what feeds them.

void WKWebViewBackend::SetOpenUrlHandler(laufey_open_url_fn handler,
                                         void* user_data) {
  laufey_common::SetOpenUrlHandlerMac(handler, user_data);
}

bool WKWebViewBackend::TestTriggerOpenUrl(const char* url) {
  return laufey_common::TestTriggerOpenUrlMac(url);
}

// --- Tray / status-bar icon (macOS) ---
//
// Thin trampolines over backend-common/src/tray_mac.mm.

// --- Window state, constraints, screens and chrome (API >= 38) ---
//
// The NSWindow work is laufey_common's (window_mac.mm, shared with CEF);
// these resolve the window on the main thread and hand it over.

// RunOnMainSync (above, with the DevTools code) runs the block on the main
// thread and waits.

// ---------------------------------------------------------------------------
// Drag and drop, file dialogs (API >= 39)
// ---------------------------------------------------------------------------

bool WKWebViewBackend::TestTriggerFileDrop(uint32_t window_id, int phase,
                                           double x, double y,
                                           const char* const* paths,
                                           size_t count) {
  // The OS path dispatches on the main thread; so does the hook.
  __block bool delivered = false;
  void (^body)(void) = ^{
    delivered = laufey_common::TestTriggerFileDrop(window_id, phase, x, y,
                                                   paths, count);
  };
  laufey_common::RunOnMainSync(body);
  return delivered;
}

void WKWebViewBackend::StartFileDrag(uint32_t window_id,
                                     const char* const* paths, size_t count,
                                     const uint8_t* icon_png, size_t icon_len,
                                     laufey_drag_result_fn callback,
                                     void* user_data) {
  auto* req = new laufey_common::DragOutRequest();
  req->callback = callback;
  req->user_data = user_data;
  WKWebView* webview = nil;
  {
    std::lock_guard<std::mutex> lock(windows_mutex_);
    if (auto* state = GetWindow(window_id))
      webview = state->webview;
  }
  if (!webview ||
      !laufey_common::ValidateDragPaths(paths, count, &req->paths)) {
    req->Finish(LAUFEY_DRAG_RESULT_FAILED);
    delete req;
    return;
  }
  if (icon_png && icon_len > 0)
    req->icon_png.assign(icon_png, icon_png + icon_len);
  laufey_common::StartFileDragMac((__bridge void*)webview, req);
}

uint32_t WKWebViewBackend::ShowFileDialog(
    uint32_t window_id, const laufey_file_dialog_options_t* options,
    laufey_file_dialog_result_fn callback, void* user_data) {
  laufey_common::ParentResolver parent;
  if (window_id != 0) {
    parent = [this, window_id]() -> void* {
      std::lock_guard<std::mutex> lock(windows_mutex_);
      auto* state = GetWindow(window_id);
      return state ? (__bridge void*)state->window : nullptr;
    };
  }
  return laufey_common::ShowFileDialogMac(std::move(parent), options, callback,
                                          user_data);
}

uint32_t WKWebViewBackend::ShowMessageDialog(
    uint32_t window_id, const laufey_message_dialog_options_t* options,
    laufey_message_dialog_result_fn callback, void* user_data) {
  laufey_common::ParentResolver parent;
  if (window_id != 0) {
    parent = [this, window_id]() -> void* {
      std::lock_guard<std::mutex> lock(windows_mutex_);
      auto* state = GetWindow(window_id);
      return state ? (__bridge void*)state->window : nullptr;
    };
  }
  return laufey_common::ShowMessageDialogMac(std::move(parent), options,
                                             callback, user_data);
}

uint32_t WKWebViewBackend::WindowCapabilities() {
  return LAUFEY_WINDOW_CAP_STATE | LAUFEY_WINDOW_CAP_STATE_EVENTS |
         LAUFEY_WINDOW_CAP_SIZE_CONSTRAINTS | LAUFEY_WINDOW_CAP_SCREENS |
         LAUFEY_WINDOW_CAP_DISPLAY_EVENTS | LAUFEY_WINDOW_CAP_TITLEBAR_HIDDEN |
         LAUFEY_WINDOW_CAP_TITLEBAR_HIDDEN_INSET |
         LAUFEY_WINDOW_CAP_TRAFFIC_LIGHT_POSITION | LAUFEY_WINDOW_CAP_VIBRANCY |
         // API 62: set_window_backdrop_ex's vibrancy state and exact corners.
         LAUFEY_WINDOW_CAP_VIBRANCY_STATE |
         LAUFEY_WINDOW_CAP_BACKDROP_CORNER_RADIUS |
         LAUFEY_WINDOW_CAP_NORMAL_BOUNDS | LAUFEY_WINDOW_CAP_KEEP_ALIVE |
         LAUFEY_WINDOW_CAP_SET_POSITION | LAUFEY_WINDOW_CAP_FILE_DROP |
         LAUFEY_WINDOW_CAP_FILE_DROP_ENTER_PATHS |
         LAUFEY_WINDOW_CAP_FILE_DRAG_OUT | LAUFEY_WINDOW_CAP_FILE_DIALOGS |
         LAUFEY_WINDOW_CAP_FILE_DIALOG_FILES_AND_DIRECTORIES |
         LAUFEY_WINDOW_CAP_FILE_DIALOG_MODAL |
         LAUFEY_WINDOW_CAP_MESSAGE_DIALOGS |
         // API 60: AppKit lists the app's windows front to back and tells
         // the pointer and the window under it anywhere on screen.
         LAUFEY_WINDOW_CAP_Z_ORDER | LAUFEY_WINDOW_CAP_POINTER_STATE |
         // API 57: NSWindow.titleVisibility; toolbarStyle on macOS 11+.
         LAUFEY_WINDOW_CAP_TITLE_HIDDEN |
         (laufey_common::MacToolbarStyleAvailable()
              ? LAUFEY_WINDOW_CAP_TOOLBAR_STYLE
              : 0u) |
         // API 70: NSWindow addChildWindow:ordered:NSWindowAbove.
         LAUFEY_WINDOW_CAP_CHILD_WINDOW |
         // API 71: SFSpeechRecognizer on-device/live speech recognition.
         (laufey_common::SpeechRecognitionSupported()
              ? LAUFEY_WINDOW_CAP_SPEECH_RECOGNITION
              : 0u) |
         // API 74: orderFront: without activating or making key.
         LAUFEY_WINDOW_CAP_SHOW_INACTIVE;
}

void WKWebViewBackend::SetWindowState(uint32_t window_id, int action) {
  dispatch_async(dispatch_get_main_queue(), ^{
    @autoreleasepool {
      NSWindow* window = nil;
      {
        std::lock_guard<std::mutex> lock(windows_mutex_);
        if (auto* state = GetWindow(window_id))
          window = state->window;
      }
      // Outside the lock: zoom / miniaturize post notifications whose
      // observers take it.
      if (window)
        laufey_common::MacSetWindowState((__bridge void*)window, action);
    }
  });
}

uint32_t WKWebViewBackend::GetWindowState(uint32_t window_id) {
  __block uint32_t result = 0;
  RunOnMainSync(^{
    NSWindow* window = nil;
    {
      std::lock_guard<std::mutex> lock(windows_mutex_);
      if (auto* state = GetWindow(window_id))
        window = state->window;
    }
    if (window)
      result = laufey_common::MacGetWindowState((__bridge void*)window);
  });
  return result;
}

void WKWebViewBackend::SetWindowStateHandler(laufey_window_state_fn handler,
                                             void* user_data) {
  laufey_common::SetWindowStateHandler(handler, user_data);
}

void WKWebViewBackend::SetWindowSizeConstraints(uint32_t window_id,
                                                int min_width, int min_height,
                                                int max_width, int max_height) {
  laufey_common::SizeConstraints c = laufey_common::SetSizeConstraints(
      window_id, min_width, min_height, max_width, max_height);
  dispatch_async(dispatch_get_main_queue(), ^{
    @autoreleasepool {
      NSWindow* window = nil;
      {
        std::lock_guard<std::mutex> lock(windows_mutex_);
        if (auto* state = GetWindow(window_id))
          window = state->window;
      }
      if (window)
        laufey_common::MacApplySizeConstraints((__bridge void*)window, c);
    }
  });
}

void WKWebViewBackend::GetWindowSizeConstraints(uint32_t window_id,
                                                int* min_width, int* min_height,
                                                int* max_width,
                                                int* max_height) {
  laufey_common::SizeConstraints c =
      laufey_common::GetSizeConstraints(window_id);
  if (min_width)
    *min_width = c.min_width;
  if (min_height)
    *min_height = c.min_height;
  if (max_width)
    *max_width = c.max_width;
  if (max_height)
    *max_height = c.max_height;
}

size_t WKWebViewBackend::GetScreens(laufey_screen_t* out, size_t capacity) {
  return laufey_common::CopyScreens(laufey_common::MacGetScreens(), out,
                                    capacity);
}

int64_t WKWebViewBackend::GetWindowScreen(uint32_t window_id) {
  __block int64_t result = 0;
  RunOnMainSync(^{
    NSWindow* window = nil;
    {
      std::lock_guard<std::mutex> lock(windows_mutex_);
      if (auto* state = GetWindow(window_id))
        window = state->window;
    }
    if (window)
      result = laufey_common::MacScreenForWindow((__bridge void*)window);
  });
  return result;
}

std::vector<laufey_common::NativeWindow> WKWebViewBackend::NativeWindows() {
  std::vector<laufey_common::NativeWindow> windows;
  std::lock_guard<std::mutex> lock(windows_mutex_);
  for (auto& entry : windows_) {
    laufey_common::NativeWindow w;
    w.id = entry.first;
    w.handle = reinterpret_cast<uintptr_t>((__bridge void*)entry.second.window);
    windows.push_back(w);
  }
  return windows;
}

size_t WKWebViewBackend::GetWindowZOrder(uint32_t* out, size_t capacity) {
  __block std::vector<uint32_t> ids;
  laufey_common::RunOnMainSync(^{
    ids = laufey_common::MacWindowZOrder(NativeWindows());
  });
  return laufey_common::CopyWindowIds(ids, out, capacity);
}

bool WKWebViewBackend::GetPointerState(laufey_pointer_state_t* out) {
  __block laufey_pointer_state_t state = {};
  bool ok = laufey_common::RunOnMainSync(^{
    laufey_common::MacPointerState(NativeWindows(), &state);
  });
  if (ok)
    *out = state;
  return ok;
}

void WKWebViewBackend::SetDisplayChangedHandler(
    laufey_display_changed_fn handler, void* user_data) {
  laufey_common::SetDisplayChangedHandler(handler, user_data);
  if (handler)
    laufey_common::MacInstallDisplayWatcher();
}

bool WKWebViewBackend::SetWindowTitlebarStyle(uint32_t window_id, int style) {
  __block bool result = false;
  RunOnMainSync(^{
    NSWindow* window = nil;
    {
      std::lock_guard<std::mutex> lock(windows_mutex_);
      if (auto* state = GetWindow(window_id))
        window = state->window;
    }
    if (window)
      result =
          laufey_common::MacSetTitlebarStyle((__bridge void*)window, style);
  });
  return result;
}

bool WKWebViewBackend::SetWindowTitleVisibility(uint32_t window_id,
                                                int visibility) {
  __block bool result = false;
  RunOnMainSync(^{
    NSWindow* window = nil;
    {
      std::lock_guard<std::mutex> lock(windows_mutex_);
      if (auto* state = GetWindow(window_id))
        window = state->window;
    }
    if (window)
      result = laufey_common::MacSetTitleVisibility((__bridge void*)window,
                                                    visibility);
  });
  return result;
}

bool WKWebViewBackend::SetWindowToolbarStyle(uint32_t window_id, int style) {
  __block bool result = false;
  RunOnMainSync(^{
    NSWindow* window = nil;
    {
      std::lock_guard<std::mutex> lock(windows_mutex_);
      if (auto* state = GetWindow(window_id))
        window = state->window;
    }
    if (window)
      result = laufey_common::MacSetToolbarStyle((__bridge void*)window, style);
  });
  return result;
}

bool WKWebViewBackend::SetWindowTrafficLightPosition(uint32_t window_id, int x,
                                                     int y) {
  __block bool result = false;
  RunOnMainSync(^{
    NSWindow* window = nil;
    {
      std::lock_guard<std::mutex> lock(windows_mutex_);
      if (auto* state = GetWindow(window_id))
        window = state->window;
    }
    if (window)
      result = laufey_common::MacSetTrafficLightPosition((__bridge void*)window,
                                                         x, y);
  });
  return result;
}

bool WKWebViewBackend::SetWindowBackdrop(uint32_t window_id, int backdrop,
                                         int material) {
  return SetWindowBackdropEx(window_id, backdrop, material,
                             LAUFEY_VIBRANCY_STATE_FOLLOWS_WINDOW, -1);
}

bool WKWebViewBackend::SetWindowBackdropEx(uint32_t window_id, int backdrop,
                                           int material, int vibrancy_state,
                                           double corner_radius) {
  __block bool result = false;
  RunOnMainSync(^{
    NSWindow* window = nil;
    WKWebView* webview = nil;
    {
      std::lock_guard<std::mutex> lock(windows_mutex_);
      if (auto* state = GetWindow(window_id)) {
        window = state->window;
        webview = state->webview;
      }
    }
    if (window && webview)
      result = laufey_common::MacSetVibrancyEx(
          (__bridge void*)window, (__bridge void*)webview, backdrop, material,
          vibrancy_state, corner_radius);
  });
  return result;
}

bool WKWebViewBackend::GetWindowNormalBounds(uint32_t window_id, int* x, int* y,
                                             int* width, int* height) {
  __block bool found = false;
  __block laufey_common::Bounds bounds;
  RunOnMainSync(^{
    NSWindow* window = nil;
    {
      std::lock_guard<std::mutex> lock(windows_mutex_);
      if (auto* state = GetWindow(window_id))
        window = state->window;
    }
    if (!window)
      return;
    found = true;
    if (laufey_common::MacGetWindowState((__bridge void*)window) == 0) {
      bounds = laufey_common::MacWindowBounds((__bridge void*)window);
    } else if (!laufey_common::GetCommittedNormalBounds(window_id, &bounds)) {
      bounds = laufey_common::MacWindowBounds((__bridge void*)window);
    }
  });
  if (!found)
    return false;
  if (x)
    *x = bounds.x;
  if (y)
    *y = bounds.y;
  if (width)
    *width = bounds.width;
  if (height)
    *height = bounds.height;
  return true;
}

void WKWebViewBackend::SetQuitOnLastWindowClosed(bool quit) {
  laufey_common::SetQuitOnLastWindowClosed(quit);
}

uint32_t WKWebViewBackend::CreateTrayIcon() {
  return laufey_common::CreateTrayIconMac();
}

void WKWebViewBackend::DestroyTrayIcon(uint32_t tray_id) {
  laufey_common::DestroyTrayIconMac(tray_id);
}

void WKWebViewBackend::SetTrayIcon(uint32_t tray_id, const void* png_bytes,
                                   size_t len) {
  laufey_common::SetTrayIconMac(tray_id, png_bytes, len);
}

void WKWebViewBackend::SetTrayIconDark(uint32_t tray_id, const void* png_bytes,
                                       size_t len) {
  laufey_common::SetTrayIconDarkMac(tray_id, png_bytes, len);
}

bool WKWebViewBackend::GetTrayIconBounds(uint32_t tray_id, int* x, int* y,
                                         int* width, int* height) {
  return laufey_common::GetTrayIconBoundsMac(tray_id, x, y, width, height);
}

void WKWebViewBackend::SetTrayDoubleClickHandler(uint32_t tray_id,
                                                 laufey_tray_click_fn handler,
                                                 void* user_data) {
  laufey_common::SetTrayDoubleClickHandlerMac(tray_id, handler, user_data);
}

void WKWebViewBackend::SetTrayTooltip(uint32_t tray_id,
                                      const char* tooltip_or_null) {
  laufey_common::SetTrayTooltipMac(tray_id, tooltip_or_null);
}

void WKWebViewBackend::SetTrayMenu(uint32_t tray_id,
                                   laufey_value_t* menu_template,
                                   const laufey_backend_api_t* api,
                                   laufey_menu_click_fn on_click,
                                   void* on_click_data) {
  laufey_common::SetTrayMenuMac(tray_id, menu_template, api, on_click,
                                on_click_data);
}

void WKWebViewBackend::SetTrayClickHandler(uint32_t tray_id,
                                           laufey_tray_click_fn handler,
                                           void* user_data) {
  laufey_common::SetTrayClickHandlerMac(tray_id, handler, user_data);
}
// --- Notifications (macOS WebView) ---
//
// Thin trampolines over backend-common/src/notifications_mac.mm
// (UNUserNotificationCenter-backed). Migrated from NSUserNotification
// (deprecated in macOS 11) to align with the CEF backend.

uint32_t WKWebViewBackend::ShowNotification(
    laufey_value_t* options, const laufey_backend_api_t* api,
    laufey_notification_event_fn on_event, void* user_data) {
  laufey_common::NotificationOptions opts =
      laufey_common::ParseNotificationOptions(options, api);
  return laufey_common::ShowNotification(opts, on_event, user_data);
}

void WKWebViewBackend::CloseNotification(uint32_t notification_id) {
  laufey_common::CloseNotification(notification_id);
}

// Notification permissions: UNUserNotificationCenter, app-scoped (the
// process, not the page).
void WKWebViewBackend::QueryPermission(int kind,
                                       laufey_permission_callback_fn cb,
                                       void* user_data) {
  laufey_common::QueryNotificationPermission(kind, cb, user_data);
}

void WKWebViewBackend::RequestPermission(int kind,
                                         laufey_permission_callback_fn cb,
                                         void* user_data) {
  laufey_common::RequestNotificationPermission(kind, cb, user_data);
}

LaufeyBackend* CreateLaufeyBackend() {
  return new WKWebViewBackend();
}

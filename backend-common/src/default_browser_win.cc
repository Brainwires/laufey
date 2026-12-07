// Copyright 2026 Brainwires. All rights reserved. MIT license.
//
// The default web browser on Windows (API 65). Windows 10 and 11 let only
// the user choose the default browser (the UserChoice keys are hashed and
// guarded), so an app can report whether it is the default and open
// Settings > Default apps at itself, never set it.
//
// The app must be registered the way Default Programs expects; an installer
// writes it (denext's MSI does, in the install's own hive, HKCU per-user or
// HKLM per-machine), named by the app id (LoginItemName: LAUFEY_APP_ID /
// "appId"):
//
//   Software\RegisteredApplications
//     <app id> = "Software\Clients\StartMenuInternet\<app id>\Capabilities"
//   Software\Clients\StartMenuInternet\<app id>\Capabilities
//     ApplicationName, ApplicationDescription, ApplicationIcon
//     URLAssociations: http = <ProgID>, https = <ProgID>
//     FileAssociations: .htm = <ProgID>, .html = <ProgID>
//   Software\Classes\<ProgID>
//     (default) = "<App> URL", FriendlyTypeName, URL Protocol = ""
//     DefaultIcon, shell\open\command = "<exe>" -- "%1"
//
// The status asks IApplicationAssociationRegistration::QueryCurrentDefault
// for http and https (AT_URLPROTOCOL, AL_EFFECTIVE) and compares the ProgID
// it answers with the one URLAssociations names. Setting opens
// ms-settings:defaultapps?registeredAppUser=<app id> (registeredAppMachine
// for an HKLM registration), else
// IApplicationAssociationRegistrationUI::LaunchAdvancedAssociationUI. See
// docs/default-browser.md.

#include <windows.h>

#include <shellapi.h>
#include <shobjidl.h>

#include <cstdio>
#include <string>
#include <vector>

#include "laufey_backend_common.h"
#include "laufey_default_browser.h"
#include "laufey_system.h"  // LoginItemName

namespace laufey_common {

namespace {

const wchar_t kRegisteredApps[] = L"Software\\RegisteredApplications";

// A REG_SZ value, or false.
bool ReadString(HKEY root, const std::wstring& key, const wchar_t* name,
                std::wstring* out) {
  DWORD size = 0;
  if (RegGetValueW(root, key.c_str(), name, RRF_RT_REG_SZ, nullptr, nullptr,
                   &size) != ERROR_SUCCESS ||
      size == 0) {
    return false;
  }
  std::vector<wchar_t> buf(size / sizeof(wchar_t) + 1);
  if (RegGetValueW(root, key.c_str(), name, RRF_RT_REG_SZ, nullptr, buf.data(),
                   &size) != ERROR_SUCCESS) {
    return false;
  }
  *out = std::wstring(buf.data());
  return !out->empty();
}

// The app's browser registration: its name, the hive, and the ProgIDs its
// Capabilities\URLAssociations names for http and https.
struct Registration {
  std::wstring name;
  bool per_machine = false;
  std::wstring http_prog_id;
  std::wstring https_prog_id;
};

// Per-user first (it wins in HKCR too), then per-machine.
bool FindRegistration(Registration* out) {
  std::wstring name = Utf8ToWide(LoginItemName());
  if (name.empty())
    return false;
  for (HKEY root : {HKEY_CURRENT_USER, HKEY_LOCAL_MACHINE}) {
    std::wstring caps;
    if (!ReadString(root, kRegisteredApps, name.c_str(), &caps))
      continue;
    Registration r;
    r.name = name;
    r.per_machine = root == HKEY_LOCAL_MACHINE;
    std::wstring assoc = caps + L"\\URLAssociations";
    ReadString(root, assoc, L"http", &r.http_prog_id);
    ReadString(root, assoc, L"https", &r.https_prog_id);
    if (r.http_prog_id.empty() || r.https_prog_id.empty())
      continue;
    *out = r;
    return true;
  }
  return false;
}

// COM for this thread for the scope (MTA unless the thread already chose).
class ComScope {
 public:
  explicit ComScope(DWORD model) {
    HRESULT hr = CoInitializeEx(nullptr, model | COINIT_DISABLE_OLE1DDE);
    uninit_ = SUCCEEDED(hr);
    ok_ = SUCCEEDED(hr) || hr == RPC_E_CHANGED_MODE;
  }
  ~ComScope() {
    if (uninit_)
      CoUninitialize();
  }
  bool ok() const {
    return ok_;
  }

 private:
  bool uninit_ = false;
  bool ok_ = false;
};

// Whether the effective handler of `scheme` is `prog_id`. False (with
// `error`) when the OS can't say.
bool IsCurrentDefault(IApplicationAssociationRegistration* reg,
                      const wchar_t* scheme, const std::wstring& prog_id,
                      std::string* error) {
  LPWSTR current = nullptr;
  HRESULT hr =
      reg->QueryCurrentDefault(scheme, AT_URLPROTOCOL, AL_EFFECTIVE, &current);
  if (FAILED(hr) || !current) {
    // No handler at all is not an error.
    if (hr != HRESULT_FROM_WIN32(ERROR_NO_ASSOCIATION) && error) {
      char buf[16];
      std::snprintf(buf, sizeof(buf), "0x%08lx",
                    static_cast<unsigned long>(hr));
      *error = std::string("QueryCurrentDefault failed: ") + buf;
    }
    return false;
  }
  bool same = CompareStringOrdinal(current, -1, prog_id.c_str(), -1, TRUE) ==
              CSTR_EQUAL;
  CoTaskMemFree(current);
  return same;
}

const char kOnlyUser[] =
    "Windows lets only the user choose the default browser: "
    "set_default_browser opens Settings > Default apps at this app";

}  // namespace

bool ReadDefaultBrowserStatus(DefaultBrowserStatus* out) {
  *out = DefaultBrowserStatus();
  Registration reg;
  if (!FindRegistration(&reg)) {
    out->reason =
        "the app isn't registered as a browser (no "
        "Software\\RegisteredApplications\\" +
        LoginItemName() +
        " naming a Capabilities key with URLAssociations for http and "
        "https, in HKCU or HKLM): its installer must register it";
    return true;
  }
  out->reason = kOnlyUser;
  ComScope com(COINIT_MULTITHREADED);
  if (!com.ok()) {
    out->reason = "COM could not be initialized";
    return false;
  }
  IApplicationAssociationRegistration* assoc = nullptr;
  HRESULT hr =
      CoCreateInstance(CLSID_ApplicationAssociationRegistration, nullptr,
                       CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&assoc));
  if (FAILED(hr) || !assoc) {
    out->reason = "IApplicationAssociationRegistration is unavailable";
    return false;
  }
  std::string error;
  out->http = IsCurrentDefault(assoc, L"http", reg.http_prog_id, &error);
  out->https = IsCurrentDefault(assoc, L"https", reg.https_prog_id, &error);
  assoc->Release();
  if (!error.empty()) {
    out->reason = error;
    return false;
  }
  return true;
}

void SetDefaultBrowserPlatform(
    std::function<void(int32_t, const DefaultBrowserStatus&)> done) {
  // ShellExecute wants a single-threaded apartment.
  ComScope com(COINIT_APARTMENTTHREADED);
  DefaultBrowserStatus status;
  ReadDefaultBrowserStatus(&status);
  if (status.http && status.https) {
    status.reason.clear();
    done(LAUFEY_DEFAULT_BROWSER_OK, status);
    return;
  }
  Registration reg;
  if (!FindRegistration(&reg)) {
    done(LAUFEY_DEFAULT_BROWSER_NOT_SUPPORTED, status);
    return;
  }
  std::wstring uri =
      Utf8ToWide(DefaultAppsSettingsUri(WideToUtf8(reg.name), reg.per_machine));
  HINSTANCE r = ShellExecuteW(nullptr, L"open", uri.c_str(), nullptr, nullptr,
                              SW_SHOWNORMAL);
  if (reinterpret_cast<INT_PTR>(r) > 32) {
    done(LAUFEY_DEFAULT_BROWSER_SETTINGS_OPENED, status);
    return;
  }
  // Older Windows 10 builds without the deep link: the association UI,
  // which opens Settings > Default apps there.
  IApplicationAssociationRegistrationUI* ui = nullptr;
  HRESULT hr =
      CoCreateInstance(CLSID_ApplicationAssociationRegistrationUI, nullptr,
                       CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&ui));
  if (SUCCEEDED(hr) && ui) {
    hr = ui->LaunchAdvancedAssociationUI(reg.name.c_str());
    ui->Release();
    if (SUCCEEDED(hr)) {
      done(LAUFEY_DEFAULT_BROWSER_SETTINGS_OPENED, status);
      return;
    }
  }
  char buf[16];
  std::snprintf(buf, sizeof(buf), "0x%08lx", static_cast<unsigned long>(hr));
  status.reason =
      std::string("could not open Settings > Default apps (") + buf + ")";
  done(LAUFEY_DEFAULT_BROWSER_FAILED, status);
}

}  // namespace laufey_common

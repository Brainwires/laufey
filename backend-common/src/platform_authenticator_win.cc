// Copyright 2026 Brainwires. All rights reserved. MIT license.
//
// The platform authenticator on Windows (API 64). See
// laufey_platform_authenticator.h.
//
// User verification: Windows Hello's UserConsentVerifier, through
// IUserConsentVerifierInterop::RequestVerificationForWindowAsync so that the
// dialog is owned by the app's window (a desktop app can't use the
// CoreWindow-bound RequestVerificationAsync). Its availability is checked
// first (CheckAvailabilityAsync), so a machine without Hello answers
// "unavailable" with why instead of an error. The timeout cancels the
// operation (IAsyncInfo::Cancel), which closes the dialog.
//
// Keys: NCrypt, ECDSA P-256 (BCRYPT_ECDSA_P256_ALGORITHM), per user, never
// exportable: the Microsoft Platform Crypto Provider (the TPM) when it opens
// and takes P-256 (TPM 2.0), else the Microsoft Software Key Storage
// Provider (the key file encrypted with the user's DPAPI key, export policy
// 0), reported as "software". The key's NCrypt name is its PlatformKeyName.
// LAUFEY_KEY_REQUIRE_USER_VERIFICATION is enforced by laufey ("app"): every
// signature asks Windows Hello first. NCrypt's own NCRYPT_UI_POLICY is not
// Windows Hello (a password dialog of its own on the software provider, a
// TPM usage PIN on the platform one), and Windows Hello's own key provider
// (Passport) binds keys to the Hello container rather than to the app, so
// neither is used; a program running as the same user can use these keys
// (Windows keeps no boundary between a user's programs here), as with the
// Credential Manager.

#include "laufey_platform_authenticator.h"

#include <windows.h>

#include <ncrypt.h>
#include <roapi.h>
#include <UserConsentVerifierInterop.h>
#include <windows.foundation.h>
#include <windows.security.credentials.ui.h>
#include <wrl/client.h>
#include <wrl/event.h>
#include <wrl/wrappers/corewrappers.h>

#include <cstdio>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "laufey_backend_common.h"
#include "laufey_launch_config.h"
#include "laufey_notifications.h"

namespace laufey_common {

namespace {

using Microsoft::WRL::Callback;
using Microsoft::WRL::ComPtr;
using Microsoft::WRL::Wrappers::HStringReference;
namespace wf = ABI::Windows::Foundation;
namespace ui = ABI::Windows::Security::Credentials::UI;

// UserVerificationFromWindows*'s tables are written in these values.
static_assert(ui::UserConsentVerifierAvailability_Available == 0, "UCV");
static_assert(ui::UserConsentVerifierAvailability_DeviceNotPresent == 1, "UCV");
static_assert(ui::UserConsentVerifierAvailability_NotConfiguredForUser == 2,
              "UCV");
static_assert(ui::UserConsentVerifierAvailability_DisabledByPolicy == 3, "UCV");
static_assert(ui::UserConsentVerifierAvailability_DeviceBusy == 4, "UCV");
static_assert(ui::UserConsentVerificationResult_Verified == 0, "UCV");
static_assert(ui::UserConsentVerificationResult_RetriesExhausted == 5, "UCV");
static_assert(ui::UserConsentVerificationResult_Canceled == 6, "UCV");

// How long the availability check may take.
constexpr DWORD kAvailabilityTimeoutMs = 5000;

// Initializes the Windows Runtime on this thread for the scope (or uses the
// apartment the thread already has).
class RoScope {
 public:
  RoScope() {
    owned_ = SUCCEEDED(RoInitialize(RO_INIT_MULTITHREADED));
  }
  ~RoScope() {
    if (owned_)
      RoUninitialize();
  }

 private:
  bool owned_ = false;
};

bool IsOurs(HWND hwnd) {
  DWORD pid = 0;
  if (hwnd)
    GetWindowThreadProcessId(hwnd, &pid);
  return pid == GetCurrentProcessId();
}

BOOL CALLBACK FindVisibleOwnWindow(HWND hwnd, LPARAM out) {
  if (IsOurs(hwnd) && IsWindowVisible(hwnd) && !GetWindow(hwnd, GW_OWNER)) {
    *reinterpret_cast<HWND*>(out) = hwnd;
    return FALSE;
  }
  return TRUE;
}

// The dialog's owner when the caller named no window: the foreground window
// when it is ours, else the first visible top-level window of this process
// (as passkey_win.cc picks it).
HWND DefaultOwner() {
  HWND foreground = GetForegroundWindow();
  if (foreground && IsOurs(foreground))
    return foreground;
  HWND found = nullptr;
  EnumWindows(FindVisibleOwnWindow, reinterpret_cast<LPARAM>(&found));
  return found;
}

// A manual-reset event the completion handler may still set after the
// waiter gave up: shared by both.
struct Event {
  Event() : handle(CreateEventW(nullptr, TRUE, FALSE, nullptr)) {}
  ~Event() {
    if (handle)
      CloseHandle(handle);
  }
  HANDLE handle;
};

enum class Wait { kDone, kTimedOut, kFailed };

// Waits up to `ms` for `op`; on a timeout cancels it (and waits briefly for
// the cancellation to land). `*result` on kDone.
template <typename T>
Wait WaitFor(wf::IAsyncOperation<T>* op, DWORD ms, T* result) {
  auto done = std::make_shared<Event>();
  if (!done->handle)
    return Wait::kFailed;
  HRESULT hr = op->put_Completed(
      Callback<wf::IAsyncOperationCompletedHandler<T>>(
          [done](wf::IAsyncOperation<T>*, wf::AsyncStatus) -> HRESULT {
            SetEvent(done->handle);
            return S_OK;
          })
          .Get());
  if (FAILED(hr))
    return Wait::kFailed;
  if (WaitForSingleObject(done->handle, ms) != WAIT_OBJECT_0) {
    ComPtr<wf::IAsyncInfo> info;
    if (SUCCEEDED(op->QueryInterface(IID_PPV_ARGS(&info))))
      info->Cancel();
    WaitForSingleObject(done->handle, 5000);
    return Wait::kTimedOut;
  }
  ComPtr<wf::IAsyncInfo> info;
  wf::AsyncStatus status = wf::AsyncStatus::Error;
  if (FAILED(op->QueryInterface(IID_PPV_ARGS(&info))) ||
      FAILED(info->get_Status(&status)) ||
      status != wf::AsyncStatus::Completed || FAILED(op->GetResults(result)))
    return Wait::kFailed;
  return Wait::kDone;
}

std::string Hex(HRESULT hr) {
  char buf[16];
  std::snprintf(buf, sizeof(buf), "0x%08lx", static_cast<unsigned long>(hr));
  return buf;
}

// Windows Hello's availability: kVerified when it can verify now.
UserVerificationOutcome HelloAvailability() {
  ComPtr<ui::IUserConsentVerifierStatics> statics;
  HRESULT hr = RoGetActivationFactory(
      HStringReference(
          RuntimeClass_Windows_Security_Credentials_UI_UserConsentVerifier)
          .Get(),
      IID_PPV_ARGS(&statics));
  UserVerificationOutcome o;
  o.result = UserVerification::kUnavailable;
  if (FAILED(hr) || !statics) {
    o.reason =
        "Windows Hello's UserConsentVerifier isn't available (" + Hex(hr) + ")";
    return o;
  }
  ComPtr<wf::IAsyncOperation<ui::UserConsentVerifierAvailability>> op;
  hr = statics->CheckAvailabilityAsync(&op);
  if (FAILED(hr) || !op) {
    o.reason =
        "Windows Hello's availability can't be checked (" + Hex(hr) + ")";
    return o;
  }
  ui::UserConsentVerifierAvailability availability =
      ui::UserConsentVerifierAvailability_DeviceNotPresent;
  Wait w = WaitFor(op.Get(), kAvailabilityTimeoutMs, &availability);
  if (w != Wait::kDone) {
    o.reason = w == Wait::kTimedOut
                   ? "Windows Hello didn't say whether it is available"
                   : "Windows Hello's availability check failed";
    return o;
  }
  return UserVerificationFromWindowsAvailability(
      static_cast<int>(availability));
}

// --- NCrypt
// ----------------------------------------------------------------------

class Handle {
 public:
  Handle() = default;
  explicit Handle(NCRYPT_HANDLE h) : h_(h) {}
  ~Handle() {
    reset();
  }
  Handle(const Handle&) = delete;
  Handle& operator=(const Handle&) = delete;
  Handle(Handle&& o) noexcept : h_(o.h_) {
    o.h_ = 0;
  }
  Handle& operator=(Handle&& o) noexcept {
    if (this != &o) {
      reset();
      h_ = o.h_;
      o.h_ = 0;
    }
    return *this;
  }
  void reset() {
    if (h_)
      NCryptFreeObject(h_);
    h_ = 0;
  }
  NCRYPT_HANDLE get() const {
    return h_;
  }
  NCRYPT_HANDLE release() {
    NCRYPT_HANDLE h = h_;
    h_ = 0;
    return h;
  }
  NCRYPT_HANDLE* out() {
    reset();
    return &h_;
  }

 private:
  NCRYPT_HANDLE h_ = 0;
};

struct Provider {
  Handle handle;
  KeyProtection protection = KeyProtection::kSoftware;
};

// The TPM's provider when it is there and takes P-256 (`why` otherwise).
bool OpenTpm(Provider* out, std::string* why) {
  NCRYPT_PROV_HANDLE h = 0;
  SECURITY_STATUS st =
      NCryptOpenStorageProvider(&h, MS_PLATFORM_CRYPTO_PROVIDER, 0);
  if (st != ERROR_SUCCESS) {
    *why =
        "no TPM (the Platform Crypto Provider doesn't open: " + Hex(st) + ")";
    return false;
  }
  Handle handle(h);
  st = NCryptIsAlgSupported(h, BCRYPT_ECDSA_P256_ALGORITHM, 0);
  if (st != ERROR_SUCCESS) {
    *why = "the TPM has no P-256 (a TPM 1.2?)";
    return false;
  }
  out->handle = std::move(handle);
  out->protection = KeyProtection::kTpm;
  return true;
}

bool OpenSoftware(Provider* out, std::string* why) {
  NCRYPT_PROV_HANDLE h = 0;
  SECURITY_STATUS st =
      NCryptOpenStorageProvider(&h, MS_KEY_STORAGE_PROVIDER, 0);
  if (st != ERROR_SUCCESS) {
    *why = "the Software Key Storage Provider doesn't open (" + Hex(st) + ")";
    return false;
  }
  out->handle = Handle(h);
  out->protection = KeyProtection::kSoftware;
  return true;
}

// The providers a key may be in, the TPM first.
std::vector<Provider> Providers() {
  std::vector<Provider> out;
  std::string why;
  Provider p;
  if (OpenTpm(&p, &why))
    out.push_back(std::move(p));
  Provider s;
  if (OpenSoftware(&s, &why))
    out.push_back(std::move(s));
  return out;
}

struct Found {
  Handle key;
  KeyProtection protection = KeyProtection::kSoftware;
  bool require_user_verification = false;
};

bool FindKey(const std::string& tag, Found* out) {
  std::string app = LaunchAppId();
  for (Provider& p : Providers()) {
    for (bool uv : {false, true}) {
      std::wstring name = Utf8ToWide(PlatformKeyName(app, tag, uv));
      NCRYPT_KEY_HANDLE key = 0;
      if (NCryptOpenKey(p.handle.get(), &key, name.c_str(), 0,
                        NCRYPT_SILENT_FLAG) == ERROR_SUCCESS) {
        out->key = Handle(key);
        out->protection = p.protection;
        out->require_user_verification = uv;
        return true;
      }
    }
  }
  return false;
}

bool PublicKeyOf(NCRYPT_KEY_HANDLE key, std::vector<uint8_t>* out) {
  DWORD size = 0;
  if (NCryptExportKey(key, 0, BCRYPT_ECCPUBLIC_BLOB, nullptr, nullptr, 0, &size,
                      0) != ERROR_SUCCESS ||
      size < sizeof(BCRYPT_ECCKEY_BLOB))
    return false;
  std::vector<uint8_t> blob(size);
  if (NCryptExportKey(key, 0, BCRYPT_ECCPUBLIC_BLOB, nullptr, blob.data(), size,
                      &size, 0) != ERROR_SUCCESS)
    return false;
  const auto* header = reinterpret_cast<const BCRYPT_ECCKEY_BLOB*>(blob.data());
  if (header->dwMagic != BCRYPT_ECDSA_PUBLIC_P256_MAGIC ||
      header->cbKey != 32 || size < sizeof(BCRYPT_ECCKEY_BLOB) + 64)
    return false;
  const uint8_t* xy = blob.data() + sizeof(BCRYPT_ECCKEY_BLOB);
  out->assign(1, 0x04);
  out->insert(out->end(), xy, xy + 64);
  return true;
}

KeyStatus DescribeKey(const std::string& tag, const Found& f, PlatformKey* key,
                      std::string* reason) {
  key->tag = tag;
  key->protection = f.protection;
  key->user_verification = f.require_user_verification
                               ? KeyUserVerification::kApp
                               : KeyUserVerification::kNone;
  if (!PublicKeyOf(f.key.get(), &key->public_key)) {
    *reason = "the key's public half can't be read";
    return KeyStatus::kFailed;
  }
  return KeyStatus::kOk;
}

}  // namespace

uint32_t PlatformAuthenticatorCapabilities(std::string* reason) {
  RoScope ro;
  uint32_t caps = LAUFEY_AUTHENTICATOR_CAP_KEYS;
  std::string why;
  UserVerificationOutcome hello = HelloAvailability();
  if (hello.result == UserVerification::kVerified)
    caps |= LAUFEY_AUTHENTICATOR_CAP_USER_VERIFICATION;
  else
    why = hello.reason;
  Provider tpm;
  std::string tpm_why;
  if (OpenTpm(&tpm, &tpm_why))
    caps |= LAUFEY_AUTHENTICATOR_CAP_KEYS_TPM;
  else
    why += (why.empty() ? "" : "; ") + tpm_why;
  *reason = why;
  return caps;
}

UserVerificationOutcome VerifyUserBlocking(void* native_window,
                                           const std::string& reason,
                                           const std::string& /*polkit*/,
                                           uint32_t timeout_ms) {
  RoScope ro;
  UserVerificationOutcome available = HelloAvailability();
  if (available.result != UserVerification::kVerified)
    return available;
  UserVerificationOutcome o;
  HWND hwnd = static_cast<HWND>(native_window);
  if (!hwnd)
    hwnd = DefaultOwner();
  if (!hwnd) {
    o.result = UserVerification::kFailed;
    o.reason = "no window of this app to own the Windows Hello dialog";
    return o;
  }
  ComPtr<IUserConsentVerifierInterop> interop;
  HRESULT hr = RoGetActivationFactory(
      HStringReference(
          RuntimeClass_Windows_Security_Credentials_UI_UserConsentVerifier)
          .Get(),
      IID_PPV_ARGS(&interop));
  if (FAILED(hr) || !interop) {
    o.result = UserVerification::kUnavailable;
    o.reason =
        "Windows Hello's window interop isn't available (" + Hex(hr) + ")";
    return o;
  }
  std::wstring message = Utf8ToWide(reason);
  ComPtr<wf::IAsyncOperation<ui::UserConsentVerificationResult>> op;
  hr = interop->RequestVerificationForWindowAsync(
      hwnd,
      HStringReference(message.c_str(), static_cast<UINT>(message.size()))
          .Get(),
      IID_PPV_ARGS(&op));
  if (FAILED(hr) || !op) {
    o.result = UserVerification::kFailed;
    o.reason = "Windows Hello refused the request (" + Hex(hr) + ")";
    return o;
  }
  ui::UserConsentVerificationResult result =
      ui::UserConsentVerificationResult_Canceled;
  switch (WaitFor(op.Get(), timeout_ms, &result)) {
    case Wait::kDone:
      return UserVerificationFromWindowsResult(static_cast<int>(result));
    case Wait::kTimedOut:
      o.result = UserVerification::kCancelled;
      o.reason = "the user didn't verify in time";
      return o;
    case Wait::kFailed:
      break;
  }
  o.result = UserVerification::kFailed;
  o.reason = "Windows Hello's verification failed";
  return o;
}

KeyStatus PlatformKeyCreate(const std::string& tag, uint32_t flags,
                            PlatformKey* key, std::string* reason) {
  Found existing;
  if (FindKey(tag, &existing)) {
    *reason = "a key with this tag exists";
    return KeyStatus::kExists;
  }
  bool uv = flags & LAUFEY_KEY_REQUIRE_USER_VERIFICATION;
  Provider provider;
  std::string tpm_why;
  if (!OpenTpm(&provider, &tpm_why)) {
    if (flags & LAUFEY_KEY_HARDWARE_ONLY) {
      *reason = tpm_why;
      return KeyStatus::kUnavailable;
    }
    if (!OpenSoftware(&provider, reason))
      return KeyStatus::kUnavailable;
  }
  std::wstring name = Utf8ToWide(PlatformKeyName(LaunchAppId(), tag, uv));
  Found made;
  NCRYPT_KEY_HANDLE h = 0;
  SECURITY_STATUS st =
      NCryptCreatePersistedKey(provider.handle.get(), &h,
                               BCRYPT_ECDSA_P256_ALGORITHM, name.c_str(), 0, 0);
  if (st == static_cast<SECURITY_STATUS>(NTE_EXISTS)) {
    *reason = "a key with this tag exists";
    return KeyStatus::kExists;
  }
  if (st != ERROR_SUCCESS) {
    *reason = "the key can't be made (" + Hex(st) + ")";
    return KeyStatus::kFailed;
  }
  made.key = Handle(h);
  made.protection = provider.protection;
  made.require_user_verification = uv;
  if (provider.protection == KeyProtection::kSoftware) {
    // Never exportable (the provider's default too, said explicitly).
    DWORD policy = 0;
    st = NCryptSetProperty(h, NCRYPT_EXPORT_POLICY_PROPERTY,
                           reinterpret_cast<PBYTE>(&policy), sizeof(policy),
                           NCRYPT_PERSIST_FLAG);
    if (st != ERROR_SUCCESS) {
      *reason = "the key's export policy can't be set (" + Hex(st) + ")";
      return KeyStatus::kFailed;  // not finalized: nothing persisted
    }
  }
  st = NCryptFinalizeKey(h, NCRYPT_SILENT_FLAG);
  if (st != ERROR_SUCCESS) {
    *reason = "the key can't be made (" + Hex(st) + ")";
    return KeyStatus::kFailed;
  }
  return DescribeKey(tag, made, key, reason);
}

KeyStatus PlatformKeySign(void* native_window, const std::string& tag,
                          const std::vector<uint8_t>& data,
                          const std::string& prompt,
                          const std::string& polkit_action, uint32_t timeout_ms,
                          std::vector<uint8_t>* der, std::string* reason) {
  Found found;
  if (!FindKey(tag, &found)) {
    *reason = "no key with this tag";
    return KeyStatus::kNotFound;
  }
  if (found.require_user_verification) {
    UserVerificationOutcome o =
        VerifyUserBlocking(native_window, prompt, polkit_action, timeout_ms);
    KeyStatus st = KeyStatusFromUserVerification(o);
    if (st != KeyStatus::kOk) {
      *reason = o.reason;
      return st;
    }
  }
  std::string digest = Sha256Digest(std::string(data.begin(), data.end()));
  DWORD size = 0;
  SECURITY_STATUS st = NCryptSignHash(
      found.key.get(), nullptr, reinterpret_cast<PBYTE>(&digest[0]),
      static_cast<DWORD>(digest.size()), nullptr, 0, &size, NCRYPT_SILENT_FLAG);
  if (st != ERROR_SUCCESS || size != 64) {
    *reason = "the signature failed (" + Hex(st) + ")";
    return KeyStatus::kFailed;
  }
  std::vector<uint8_t> raw(size);
  st = NCryptSignHash(found.key.get(), nullptr,
                      reinterpret_cast<PBYTE>(&digest[0]),
                      static_cast<DWORD>(digest.size()), raw.data(), size,
                      &size, NCRYPT_SILENT_FLAG);
  if (st != ERROR_SUCCESS || size != 64) {
    *reason = "the signature failed (" + Hex(st) + ")";
    return KeyStatus::kFailed;
  }
  *der = EcdsaRawToDer(raw);
  if (der->empty()) {
    *reason = "NCrypt returned a malformed signature";
    return KeyStatus::kFailed;
  }
  return KeyStatus::kOk;
}

KeyStatus PlatformKeyGet(const std::string& tag, PlatformKey* key,
                         std::string* reason) {
  Found found;
  if (!FindKey(tag, &found)) {
    *reason = "no key with this tag";
    return KeyStatus::kNotFound;
  }
  return DescribeKey(tag, found, key, reason);
}

KeyStatus PlatformKeyDelete(const std::string& tag, std::string* reason) {
  Found found;
  if (!FindKey(tag, &found)) {
    *reason = "no key with this tag";
    return KeyStatus::kNotFound;
  }
  SECURITY_STATUS st = NCryptDeleteKey(found.key.get(), NCRYPT_SILENT_FLAG);
  if (st != ERROR_SUCCESS) {
    *reason = "the key can't be deleted (" + Hex(st) + ")";
    return KeyStatus::kFailed;
  }
  found.key.release();  // NCryptDeleteKey freed the handle
  return KeyStatus::kOk;
}

KeyStatus PlatformKeyList(const std::string& prefix,
                          std::vector<PlatformKey>* keys, std::string* reason) {
  std::string app = LaunchAppId();
  std::map<std::string, PlatformKey> by_tag;
  for (Provider& p : Providers()) {
    NCryptKeyName* item = nullptr;
    PVOID state = nullptr;
    while (NCryptEnumKeys(p.handle.get(), nullptr, &item, &state,
                          NCRYPT_SILENT_FLAG) == ERROR_SUCCESS) {
      std::string name = WideToUtf8(item->pszName ? item->pszName : L"");
      NCryptFreeBuffer(item);
      item = nullptr;
      std::string tag;
      bool uv = false;
      if (!ParsePlatformKeyName(app, name, &tag, &uv) ||
          tag.compare(0, prefix.size(), prefix) != 0 || by_tag.count(tag))
        continue;
      Found f;
      NCRYPT_KEY_HANDLE h = 0;
      std::wstring wname = Utf8ToWide(name);
      if (NCryptOpenKey(p.handle.get(), &h, wname.c_str(), 0,
                        NCRYPT_SILENT_FLAG) != ERROR_SUCCESS)
        continue;
      f.key = Handle(h);
      f.protection = p.protection;
      f.require_user_verification = uv;
      PlatformKey key;
      std::string why;
      if (DescribeKey(tag, f, &key, &why) == KeyStatus::kOk)
        by_tag[tag] = key;
    }
    if (state)
      NCryptFreeBuffer(state);
  }
  (void)reason;
  for (auto& [tag, key] : by_tag)
    keys->push_back(std::move(key));
  return KeyStatus::kOk;
}

}  // namespace laufey_common

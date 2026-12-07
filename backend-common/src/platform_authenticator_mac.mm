// Copyright 2026 Brainwires. All rights reserved. MIT license.
//
// The platform authenticator on macOS (API 64). See
// laufey_platform_authenticator.h.
//
// User verification: LocalAuthentication's
// LAPolicyDeviceOwnerAuthentication (Touch ID, a paired Apple Watch, or the
// account password). macOS shows its own panel: LAContext takes no window.
// The timeout invalidates the context, which dismisses the panel.
//
// Keys: SecKeyCreateRandomKey, EC P-256, never extractable.
//   - An app signed with a keychain access group (SecretKeychainKind() ==
//     "data-protection", the secure store's own test) keeps its keys in the
//     data-protection keychain: in the Secure Enclave where the Mac has one
//     (kSecAttrTokenIDSecureEnclave, kSecAccessControlPrivateKeyUsage),
//     else in software there. LAUFEY_KEY_REQUIRE_USER_VERIFICATION adds
//     kSecAccessControlUserPresence: the key can't sign until the user is
//     verified ("os"); the signature's LAContext carries the prompt and the
//     timeout.
//   - Any other build (unsigned, ad-hoc, no access group) can't use the
//     data-protection keychain, and so has no Secure Enclave keys (macOS
//     refuses them with errSecMissingEntitlement): its keys are software
//     keys in the login keychain, whose default access list trusts only the
//     creating app; a key needing user verification gets verify_user before
//     each signature ("app"). A rebuilt unsigned or ad-hoc app is another
//     app to the login keychain's access list: macOS asks before it uses
//     an older build's key (the signature waits for that answer, which the
//     timeout can't dismiss).
// Each key's kSecAttrApplicationTag is its PlatformKeyName.

#include "laufey_platform_authenticator.h"

#import <Foundation/Foundation.h>
#import <LocalAuthentication/LocalAuthentication.h>
#import <Security/Security.h>

#include <atomic>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "laufey_launch_config.h"
#include "laufey_secret_store.h"

// UserVerificationFromLaError's table is written in LAError's values.
static_assert(LAErrorAuthenticationFailed == -1, "LAError");
static_assert(LAErrorUserCancel == -2, "LAError");
static_assert(LAErrorUserFallback == -3, "LAError");
static_assert(LAErrorSystemCancel == -4, "LAError");
static_assert(LAErrorPasscodeNotSet == -5, "LAError");
static_assert(LAErrorBiometryNotAvailable == -6, "LAError");
static_assert(LAErrorBiometryNotEnrolled == -7, "LAError");
static_assert(LAErrorBiometryLockout == -8, "LAError");
static_assert(LAErrorAppCancel == -9, "LAError");
static_assert(LAErrorInvalidContext == -10, "LAError");
static_assert(LAErrorNotInteractive == -1004, "LAError");

namespace laufey_common {

namespace {

constexpr char kUnsignedReason[] =
    "Secure Enclave keys need the app signed with a keychain access group "
    "(the keychain-access-groups entitlement); this build isn't";
constexpr char kNoEnclaveReason[] = "this Mac has no Secure Enclave";

std::atomic<bool> g_login_for_testing{false};

bool DataProtection() {
  return !g_login_for_testing &&
         std::strcmp(SecretKeychainKind(), "data-protection") == 0;
}

std::string Utf8(NSString* s) {
  return s ? std::string([s UTF8String] ?: "") : std::string();
}

std::string Describe(NSError* e) {
  return e ? Utf8(e.localizedDescription) : std::string();
}

std::string DescribeCf(CFErrorRef e) {
  if (!e)
    return "";
  NSError* ns = (__bridge NSError*)e;
  return Utf8(ns.domain) + " " + std::to_string(ns.code) + ": " + Describe(ns);
}

// Whether this Mac has a Secure Enclave: an ephemeral key made in it (no
// keychain item, so no entitlement involved). Asked once.
bool SecureEnclavePresent() {
  static bool present = [] {
    @autoreleasepool {
      SecAccessControlRef ac = SecAccessControlCreateWithFlags(
          kCFAllocatorDefault, kSecAttrAccessibleWhenUnlockedThisDeviceOnly,
          kSecAccessControlPrivateKeyUsage, nullptr);
      if (!ac)
        return false;
      NSDictionary* attrs = @{
        (id)kSecAttrKeyType : (id)kSecAttrKeyTypeECSECPrimeRandom,
        (id)kSecAttrKeySizeInBits : @256,
        (id)kSecAttrTokenID : (id)kSecAttrTokenIDSecureEnclave,
        (id)kSecPrivateKeyAttrs : @{
          (id)kSecAttrIsPermanent : @NO,
          (id)kSecAttrAccessControl : (__bridge_transfer id)ac,
        },
      };
      SecKeyRef key =
          SecKeyCreateRandomKey((__bridge CFDictionaryRef)attrs, nullptr);
      if (!key)
        return false;
      CFRelease(key);
      return true;
    }
  }();
  return present;
}

NSData* Bytes(const std::string& s) {
  return [NSData dataWithBytes:s.data() length:s.size()];
}

NSMutableDictionary* PrivateKeyQuery(bool data_protection) {
  NSMutableDictionary* q = [@{
    (id)kSecClass : (id)kSecClassKey,
    (id)kSecAttrKeyType : (id)kSecAttrKeyTypeECSECPrimeRandom,
    (id)kSecAttrKeyClass : (id)kSecAttrKeyClassPrivate,
  } mutableCopy];
  q[(id)kSecUseDataProtectionKeychain] = data_protection ? @YES : @NO;
  return q;
}

// The keychains a key may be in, the data-protection one first.
std::vector<bool> Keychains() {
  if (DataProtection())
    return {true, false};
  return {false};
}

bool PublicKeyOf(SecKeyRef priv, std::vector<uint8_t>* out) {
  SecKeyRef pub = SecKeyCopyPublicKey(priv);
  if (!pub)
    return false;
  CFDataRef data = SecKeyCopyExternalRepresentation(pub, nullptr);
  CFRelease(pub);
  if (!data)
    return false;
  const uint8_t* p = CFDataGetBytePtr(data);
  out->assign(p, p + CFDataGetLength(data));
  CFRelease(data);
  return IsP256Point(*out);
}

struct Found {
  bool data_protection = false;
  bool require_user_verification = false;
  bool secure_enclave = false;
  std::string name;
  SecKeyRef ref = nullptr;  // owned
};

void Release(Found* f) {
  if (f->ref)
    CFRelease(f->ref);
  f->ref = nullptr;
}

bool IsSecureEnclave(NSDictionary* attrs) {
  id token = attrs[(id)kSecAttrTokenID];
  return
      [token isKindOfClass:[NSString class]] &&
      [token isEqualToString:(__bridge NSString*)kSecAttrTokenIDSecureEnclave];
}

// The key `tag` of this app (either user-verification variant), its ref
// bound to `context` when given. kNotFound, or kUnavailable with `reason`.
KeyStatus FindKey(const std::string& tag, LAContext* context, Found* out,
                  std::string* reason) {
  std::string app = LaunchAppId();
  for (bool dp : Keychains()) {
    for (bool uv : {false, true}) {
      std::string name = PlatformKeyName(app, tag, uv);
      NSMutableDictionary* q = PrivateKeyQuery(dp);
      q[(id)kSecAttrApplicationTag] = Bytes(name);
      q[(id)kSecReturnRef] = @YES;
      q[(id)kSecReturnAttributes] = @YES;
      q[(id)kSecMatchLimit] = (id)kSecMatchLimitOne;
      if (context)
        q[(id)kSecUseAuthenticationContext] = context;
      CFTypeRef result = nullptr;
      OSStatus st = SecItemCopyMatching((__bridge CFDictionaryRef)q, &result);
      if (st == errSecItemNotFound)
        continue;
      if (st != errSecSuccess || !result) {
        *reason = "the keychain refused the lookup (OSStatus " +
                  std::to_string(st) + ")";
        return KeyStatus::kUnavailable;
      }
      NSDictionary* item = (__bridge_transfer NSDictionary*)result;
      id ref = item[(id)kSecValueRef];
      if (!ref) {
        *reason = "the keychain returned no key";
        return KeyStatus::kUnavailable;
      }
      out->data_protection = dp;
      out->require_user_verification = uv;
      out->secure_enclave = IsSecureEnclave(item);
      out->name = name;
      out->ref = (SecKeyRef)CFBridgingRetain(ref);
      return KeyStatus::kOk;
    }
  }
  return KeyStatus::kNotFound;
}

KeyUserVerification UserVerificationOf(const Found& f) {
  if (!f.require_user_verification)
    return KeyUserVerification::kNone;
  return f.data_protection ? KeyUserVerification::kOs
                           : KeyUserVerification::kApp;
}

KeyStatus DescribeKey(const std::string& tag, const Found& f, PlatformKey* key,
                      std::string* reason) {
  key->tag = tag;
  key->protection = f.secure_enclave ? KeyProtection::kSecureEnclave
                                     : KeyProtection::kSoftware;
  key->user_verification = UserVerificationOf(f);
  if (!PublicKeyOf(f.ref, &key->public_key)) {
    *reason = "the key's public half can't be read";
    return KeyStatus::kFailed;
  }
  return KeyStatus::kOk;
}

// A failed signature's status: the user's answer (LocalAuthentication's
// error, or the keychain's OSStatus for it) or a failure.
KeyStatus SignatureError(CFErrorRef error, std::string* reason) {
  NSError* e = (__bridge NSError*)error;
  if (e && [e.domain isEqualToString:LAErrorDomain]) {
    UserVerificationOutcome o =
        UserVerificationFromLaError(e.code, Describe(e));
    *reason = o.reason;
    return KeyStatusFromUserVerification(o);
  }
  if (e && [e.domain isEqualToString:NSOSStatusErrorDomain]) {
    switch (e.code) {
      case errSecUserCanceled:
        *reason = "the user dismissed the verification";
        return KeyStatus::kCancelled;
      case errSecAuthFailed:
        *reason = "the user couldn't be verified";
        return KeyStatus::kCancelled;
      case errSecInteractionNotAllowed:
        *reason = "macOS can't ask the user now (no interactive session)";
        return KeyStatus::kUnavailable;
      default:
        break;
    }
  }
  *reason = "the signature failed (" + DescribeCf(error) + ")";
  return KeyStatus::kFailed;
}

}  // namespace

void SetPlatformKeysLoginKeychainForTesting(bool on) {
  g_login_for_testing = on;
}

uint32_t PlatformAuthenticatorCapabilities(std::string* reason) {
  @autoreleasepool {
    uint32_t caps = LAUFEY_AUTHENTICATOR_CAP_KEYS;
    std::string why;
    LAContext* context = [[LAContext alloc] init];
    NSError* error = nil;
    if ([context canEvaluatePolicy:LAPolicyDeviceOwnerAuthentication
                             error:&error]) {
      caps |= LAUFEY_AUTHENTICATOR_CAP_USER_VERIFICATION;
    } else {
      why = UserVerificationFromLaError(error ? error.code : -1004,
                                        Describe(error))
                .reason;
    }
    if (DataProtection()) {
      caps |= LAUFEY_AUTHENTICATOR_CAP_KEYS_BOUND_USER_VERIFICATION;
      if (SecureEnclavePresent())
        caps |= LAUFEY_AUTHENTICATOR_CAP_KEYS_SECURE_ENCLAVE;
      else
        why += (why.empty() ? "" : "; ") + std::string(kNoEnclaveReason);
    } else {
      why += (why.empty() ? "" : "; ") + std::string(kUnsignedReason);
    }
    *reason = why;
    return caps;
  }
}

UserVerificationOutcome VerifyUserBlocking(void* /*native_window*/,
                                           const std::string& reason,
                                           const std::string& /*polkit*/,
                                           uint32_t timeout_ms) {
  @autoreleasepool {
    LAContext* context = [[LAContext alloc] init];
    NSError* error = nil;
    if (![context canEvaluatePolicy:LAPolicyDeviceOwnerAuthentication
                              error:&error]) {
      UserVerificationOutcome o = UserVerificationFromLaError(
          error ? error.code : -1004, Describe(error));
      // Nothing was asked: whatever the code, nothing here can verify.
      if (o.result != UserVerification::kFailed)
        o.result = UserVerification::kUnavailable;
      return o;
    }
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    __block long code = 0;
    __block std::string what;
    __block bool la_domain = true;
    NSString* text = [NSString stringWithUTF8String:reason.c_str()] ?: @"";
    [context evaluatePolicy:LAPolicyDeviceOwnerAuthentication
            localizedReason:text
                      reply:^(BOOL ok, NSError* e) {
                        if (!ok) {
                          code = e ? e.code : -1;
                          what = Describe(e);
                          la_domain =
                              !e || [e.domain isEqualToString:LAErrorDomain];
                        }
                        dispatch_semaphore_signal(done);
                      }];
    if (dispatch_semaphore_wait(
            done,
            dispatch_time(DISPATCH_TIME_NOW, static_cast<int64_t>(timeout_ms) *
                                                 NSEC_PER_MSEC)) != 0) {
      [context invalidate];  // dismisses the panel; the reply follows
      dispatch_semaphore_wait(
          done, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC));
      UserVerificationOutcome o;
      o.result = UserVerification::kCancelled;
      o.reason = "the user didn't verify in time";
      return o;
    }
    if (!la_domain) {
      UserVerificationOutcome o;
      o.result = UserVerification::kFailed;
      o.reason = "LocalAuthentication failed: " + what;
      return o;
    }
    return UserVerificationFromLaError(code, what);
  }
}

KeyStatus PlatformKeyCreate(const std::string& tag, uint32_t flags,
                            PlatformKey* key, std::string* reason) {
  @autoreleasepool {
    Found existing;
    KeyStatus st = FindKey(tag, nil, &existing, reason);
    Release(&existing);
    if (st == KeyStatus::kOk) {
      *reason = "a key with this tag exists";
      return KeyStatus::kExists;
    }
    if (st != KeyStatus::kNotFound)
      return st;
    reason->clear();

    bool uv = flags & LAUFEY_KEY_REQUIRE_USER_VERIFICATION;
    bool dp = DataProtection();
    bool enclave = dp && SecureEnclavePresent();
    if ((flags & LAUFEY_KEY_HARDWARE_ONLY) && !enclave) {
      *reason = dp ? kNoEnclaveReason : kUnsignedReason;
      return KeyStatus::kUnavailable;
    }
    std::string name = PlatformKeyName(LaunchAppId(), tag, uv);
    NSMutableDictionary* priv = [@{
      (id)kSecAttrIsPermanent : @YES,
      (id)kSecAttrApplicationTag : Bytes(name),
      (id)kSecAttrLabel :
          [NSString stringWithUTF8String:("laufey key " + tag).c_str()],
    } mutableCopy];
    if (dp) {
      SecAccessControlCreateFlags ac_flags = 0;
      if (enclave)
        ac_flags |= kSecAccessControlPrivateKeyUsage;
      if (uv)
        ac_flags |= kSecAccessControlUserPresence;
      CFErrorRef ac_error = nullptr;
      SecAccessControlRef ac = SecAccessControlCreateWithFlags(
          kCFAllocatorDefault, kSecAttrAccessibleWhenUnlockedThisDeviceOnly,
          ac_flags, &ac_error);
      if (!ac) {
        *reason = "the key's access control can't be made (" +
                  DescribeCf(ac_error) + ")";
        if (ac_error)
          CFRelease(ac_error);
        return KeyStatus::kFailed;
      }
      priv[(id)kSecAttrAccessControl] = (__bridge_transfer id)ac;
    }
    if (!enclave)
      priv[(id)kSecAttrIsExtractable] = @NO;
    NSMutableDictionary* attrs = [@{
      (id)kSecAttrKeyType : (id)kSecAttrKeyTypeECSECPrimeRandom,
      (id)kSecAttrKeySizeInBits : @256,
      (id)kSecPrivateKeyAttrs : priv,
    } mutableCopy];
    attrs[(id)kSecUseDataProtectionKeychain] = dp ? @YES : @NO;
    if (enclave)
      attrs[(id)kSecAttrTokenID] = (id)kSecAttrTokenIDSecureEnclave;
    else
      attrs[(id)kSecAttrIsExtractable] = @NO;  // read here by older keychains
    CFErrorRef error = nullptr;
    SecKeyRef priv_key =
        SecKeyCreateRandomKey((__bridge CFDictionaryRef)attrs, &error);
    if (!priv_key) {
      NSError* e = (__bridge NSError*)error;
      KeyStatus status = KeyStatus::kFailed;
      if (e && e.code == errSecMissingEntitlement) {
        *reason = kUnsignedReason;
        status = KeyStatus::kUnavailable;
      } else if (e && e.code == errSecDuplicateItem) {
        *reason = "a key with this tag exists";
        status = KeyStatus::kExists;
      } else {
        *reason = "the key can't be made (" + DescribeCf(error) + ")";
      }
      if (error)
        CFRelease(error);
      return status;
    }
    // A software key must not leave the keychain: if this keychain still
    // hands out the private key's bytes, the key is removed and refused
    // rather than kept with a promise it doesn't hold.
    if (!enclave) {
      CFDataRef exported = SecKeyCopyExternalRepresentation(priv_key, nullptr);
      if (exported) {
        CFRelease(exported);
        CFRelease(priv_key);
        NSMutableDictionary* q = PrivateKeyQuery(dp);
        q[(id)kSecAttrApplicationTag] = Bytes(name);
        SecItemDelete((__bridge CFDictionaryRef)q);
        *reason = "this keychain can't hold a key that never leaves it";
        return KeyStatus::kUnavailable;
      }
    }
    Found made;
    made.data_protection = dp;
    made.require_user_verification = uv;
    made.secure_enclave = enclave;
    made.name = name;
    made.ref = priv_key;
    KeyStatus status = DescribeKey(tag, made, key, reason);
    Release(&made);
    return status;
  }
}

KeyStatus PlatformKeySign(void* native_window, const std::string& tag,
                          const std::vector<uint8_t>& data,
                          const std::string& prompt,
                          const std::string& polkit_action, uint32_t timeout_ms,
                          std::vector<uint8_t>* der, std::string* reason) {
  @autoreleasepool {
    Found found;
    KeyStatus st = FindKey(tag, nil, &found, reason);
    if (st != KeyStatus::kOk) {
      if (st == KeyStatus::kNotFound)
        *reason = "no key with this tag";
      return st;
    }
    LAContext* context = nil;
    if (found.require_user_verification && found.data_protection) {
      // The OS asks when the key is used: the ref bound to a context that
      // carries the prompt, and that the timeout can invalidate.
      Release(&found);
      context = [[LAContext alloc] init];
      context.localizedReason =
          [NSString stringWithUTF8String:prompt.c_str()] ?: @"";
      st = FindKey(tag, context, &found, reason);
      if (st != KeyStatus::kOk)
        return st;
    } else if (found.require_user_verification) {
      UserVerificationOutcome o =
          VerifyUserBlocking(native_window, prompt, polkit_action, timeout_ms);
      st = KeyStatusFromUserVerification(o);
      if (st != KeyStatus::kOk) {
        Release(&found);
        *reason = o.reason;
        return st;
      }
    }
    // The signature blocks while LocalAuthentication's panel is up.
    auto finished = std::make_shared<std::atomic<bool>>(false);
    if (context) {
      LAContext* c = context;
      dispatch_after(
          dispatch_time(DISPATCH_TIME_NOW,
                        static_cast<int64_t>(timeout_ms) * NSEC_PER_MSEC),
          dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            if (!*finished)
              [c invalidate];
          });
    }
    CFErrorRef error = nullptr;
    CFDataRef signature = SecKeyCreateSignature(
        found.ref, kSecKeyAlgorithmECDSASignatureMessageX962SHA256,
        (__bridge CFDataRef)[NSData dataWithBytes:data.data()
                                           length:data.size()],
        &error);
    *finished = true;
    Release(&found);
    if (!signature) {
      KeyStatus status = SignatureError(error, reason);
      if (error)
        CFRelease(error);
      return status;
    }
    const uint8_t* p = CFDataGetBytePtr(signature);
    der->assign(p, p + CFDataGetLength(signature));
    CFRelease(signature);
    return KeyStatus::kOk;
  }
}

KeyStatus PlatformKeyGet(const std::string& tag, PlatformKey* key,
                         std::string* reason) {
  @autoreleasepool {
    Found found;
    KeyStatus st = FindKey(tag, nil, &found, reason);
    if (st != KeyStatus::kOk) {
      if (st == KeyStatus::kNotFound)
        *reason = "no key with this tag";
      return st;
    }
    st = DescribeKey(tag, found, key, reason);
    Release(&found);
    return st;
  }
}

KeyStatus PlatformKeyDelete(const std::string& tag, std::string* reason) {
  @autoreleasepool {
    Found found;
    KeyStatus st = FindKey(tag, nil, &found, reason);
    Release(&found);
    if (st != KeyStatus::kOk) {
      if (st == KeyStatus::kNotFound)
        *reason = "no key with this tag";
      return st;
    }
    NSMutableDictionary* q = PrivateKeyQuery(found.data_protection);
    q[(id)kSecAttrApplicationTag] = Bytes(found.name);
    OSStatus os = SecItemDelete((__bridge CFDictionaryRef)q);
    if (os != errSecSuccess && os != errSecItemNotFound) {
      *reason = "the keychain refused the deletion (OSStatus " +
                std::to_string(os) + ")";
      return KeyStatus::kUnavailable;
    }
    return KeyStatus::kOk;
  }
}

KeyStatus PlatformKeyList(const std::string& prefix,
                          std::vector<PlatformKey>* keys, std::string* reason) {
  @autoreleasepool {
    std::string app = LaunchAppId();
    std::map<std::string, PlatformKey> by_tag;
    for (bool dp : Keychains()) {
      NSMutableDictionary* q = PrivateKeyQuery(dp);
      q[(id)kSecReturnRef] = @YES;
      q[(id)kSecReturnAttributes] = @YES;
      q[(id)kSecMatchLimit] = (id)kSecMatchLimitAll;
      CFTypeRef result = nullptr;
      OSStatus st = SecItemCopyMatching((__bridge CFDictionaryRef)q, &result);
      if (st == errSecItemNotFound)
        continue;
      if (st != errSecSuccess || !result) {
        *reason = "the keychain refused the lookup (OSStatus " +
                  std::to_string(st) + ")";
        return KeyStatus::kUnavailable;
      }
      NSArray* items = (__bridge_transfer NSArray*)result;
      for (NSDictionary* item in items) {
        NSData* tag_data = item[(id)kSecAttrApplicationTag];
        if (![tag_data isKindOfClass:[NSData class]])
          continue;
        std::string name(static_cast<const char*>(tag_data.bytes),
                         tag_data.length);
        Found f;
        std::string tag;
        if (!ParsePlatformKeyName(app, name, &tag,
                                  &f.require_user_verification) ||
            tag.compare(0, prefix.size(), prefix) != 0 || by_tag.count(tag))
          continue;
        id ref = item[(id)kSecValueRef];
        if (!ref)
          continue;
        f.data_protection = dp;
        f.secure_enclave = IsSecureEnclave(item);
        f.name = name;
        f.ref = (__bridge SecKeyRef)ref;  // the array owns it
        PlatformKey key;
        std::string why;
        if (DescribeKey(tag, f, &key, &why) == KeyStatus::kOk)
          by_tag[tag] = key;
      }
    }
    for (auto& [tag, key] : by_tag)
      keys->push_back(std::move(key));
    return KeyStatus::kOk;
  }
}

}  // namespace laufey_common

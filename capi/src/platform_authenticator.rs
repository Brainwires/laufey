// Copyright 2026 Brainwires. All rights reserved. MIT license.

//! The platform authenticator (API 64): what an app needs to be a real
//! authenticator behind its WebAuthn provider
//! ([`set_webauthn_provider`](crate::set_webauthn_provider)): the OS
//! verifying the user ([`verify_user`]) and non-exportable P-256 signing
//! keys ([`key_create`], [`key_sign`], [`key_get`], [`key_delete`],
//! [`key_list`]). macOS: LocalAuthentication and the Secure Enclave (else
//! Keychain software keys); Windows: Windows Hello and NCrypt (the TPM, else
//! the Software Key Storage Provider); Linux: polkit and software keys
//! sealed in the Secret Service. The WebView backend; on CEF and Winit the
//! entry points are NULL and every call answers
//! [`KeyError::NotSupported`] / [`UserVerification::Unavailable`]. The key
//! calls block (call them off the UI thread and off an async runtime's
//! workers). Binary values are unpadded base64url strings, as in the
//! provider's documents. See docs/webviews.md ("Being the authenticator").

use std::ffi::{c_char, c_void, CStr, CString};
use std::time::Duration;

use crate::io::take_backend_string;
use crate::{api, ffi, LaufeyBackendApi};

/// What [`authenticator_capabilities`] found (`LAUFEY_AUTHENTICATOR_CAP_*`).
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct AuthenticatorCapabilities(pub u32);

impl AuthenticatorCapabilities {
  /// [`verify_user`] can ask the user now.
  pub fn user_verification(&self) -> bool {
    self.0 & ffi::LAUFEY_AUTHENTICATOR_CAP_USER_VERIFICATION != 0
  }
  /// The key calls work.
  pub fn keys(&self) -> bool {
    self.0 & ffi::LAUFEY_AUTHENTICATOR_CAP_KEYS != 0
  }
  /// [`key_create`] makes Secure Enclave keys (macOS, signed with a
  /// keychain access group).
  pub fn secure_enclave_keys(&self) -> bool {
    self.0 & ffi::LAUFEY_AUTHENTICATOR_CAP_KEYS_SECURE_ENCLAVE != 0
  }
  /// [`key_create`] makes TPM keys (Windows).
  pub fn tpm_keys(&self) -> bool {
    self.0 & ffi::LAUFEY_AUTHENTICATOR_CAP_KEYS_TPM != 0
  }
  /// [`KeyFlags::require_user_verification`] is enforced by the OS on the
  /// key itself (macOS data-protection keychain); elsewhere laufey verifies
  /// the user before each signature.
  pub fn bound_user_verification(&self) -> bool {
    self.0 & ffi::LAUFEY_AUTHENTICATOR_CAP_KEYS_BOUND_USER_VERIFICATION != 0
  }
}

/// What this backend can do, and why user verification or hardware keys
/// are missing; `None` where the backend has no platform authenticator.
/// Asks the OS: may block for a few seconds.
pub fn authenticator_capabilities(
) -> Option<(AuthenticatorCapabilities, Option<String>)> {
  authenticator_capabilities_with(api())
}

fn authenticator_capabilities_with(
  api: &LaufeyBackendApi,
) -> Option<(AuthenticatorCapabilities, Option<String>)> {
  let f = api.authenticator_capabilities?;
  let mut reason: *mut c_char = std::ptr::null_mut();
  let caps = unsafe { f(api.backend_data, &mut reason) };
  let reason = unsafe { take_backend_string(api, reason) };
  Some((AuthenticatorCapabilities(caps), reason))
}

/// A user verification's result (`LAUFEY_USER_VERIFICATION_*`).
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum UserVerification {
  Verified,
  /// Dismissed, or not answered within the timeout.
  Cancelled,
  /// Nothing here can verify the user (no Windows Hello, no polkit agent,
  /// no polkit action, ...).
  Unavailable,
  /// Not verified (wrong password, too many attempts), or bad arguments.
  Failed,
}

/// [`verify_user`]'s answer: the result and, unless verified, why.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct UserVerificationOutcome {
  pub result: UserVerification,
  pub reason: Option<String>,
}

fn verification_of(result: i32) -> UserVerification {
  match result {
    0 => UserVerification::Verified,
    1 => UserVerification::Cancelled,
    2 => UserVerification::Unavailable,
    _ => UserVerification::Failed,
  }
}

type Done = Box<dyn FnOnce(UserVerificationOutcome) + Send>;

unsafe extern "C" fn verify_trampoline(
  user_data: *mut c_void,
  result: i32,
  reason: *const c_char,
) {
  let done = unsafe { Box::from_raw(user_data as *mut Done) };
  let reason = (!reason.is_null()).then(|| {
    unsafe { CStr::from_ptr(reason) }
      .to_string_lossy()
      .into_owned()
  });
  done(UserVerificationOutcome {
    result: verification_of(result),
    reason,
  });
}

fn millis(timeout: Duration) -> u32 {
  timeout.as_millis().min(u32::MAX as u128) as u32
}

/// Asks the OS to verify the user, `reason` shown in its prompt (on Linux
/// the reason goes to the polkit action's message as `$(laufey.reason)`,
/// and `polkit_action` names the action the app installs; ignored
/// elsewhere). `window_id` owns Windows Hello's dialog (0: the app's
/// foreground window). `timeout` zero: 120 s. `done` runs exactly once, on
/// any thread.
pub fn verify_user<F>(
  window_id: u32,
  reason: &str,
  polkit_action: Option<&str>,
  timeout: Duration,
  done: F,
) where
  F: FnOnce(UserVerificationOutcome) + Send + 'static,
{
  verify_user_with(api(), window_id, reason, polkit_action, timeout, done)
}

fn verify_user_with<F>(
  api: &LaufeyBackendApi,
  window_id: u32,
  reason: &str,
  polkit_action: Option<&str>,
  timeout: Duration,
  done: F,
) where
  F: FnOnce(UserVerificationOutcome) + Send + 'static,
{
  let fail = |result, why: &str| UserVerificationOutcome {
    result,
    reason: Some(why.to_string()),
  };
  let Some(f) = api.verify_user else {
    done(fail(
      UserVerification::Unavailable,
      "this backend has no platform authenticator",
    ));
    return;
  };
  let (Ok(text), Ok(action)) = (
    CString::new(reason),
    CString::new(polkit_action.unwrap_or("")),
  ) else {
    done(fail(
      UserVerification::Failed,
      "a NUL byte in the arguments",
    ));
    return;
  };
  let boxed: Box<Done> = Box::new(Box::new(done));
  unsafe {
    f(
      api.backend_data,
      window_id,
      text.as_ptr(),
      action.as_ptr(),
      millis(timeout),
      Some(verify_trampoline),
      Box::into_raw(boxed) as *mut c_void,
    )
  };
}

/// Why a key call didn't do what was asked (`LAUFEY_KEY_*`).
#[derive(Debug, Clone, PartialEq, Eq)]
pub enum KeyError {
  /// This backend has no platform authenticator (CEF, Winit).
  NotSupported,
  /// No key with that tag.
  NotFound(String),
  /// The OS facility can't answer: the reason says which and what to do.
  Unavailable(String),
  /// Bad arguments, or the OS call failed.
  Failed(String),
  /// [`key_sign`]: the user didn't verify.
  Cancelled(String),
  /// [`key_create`]: the tag is taken.
  Exists(String),
}

impl std::fmt::Display for KeyError {
  fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
    match self {
      KeyError::NotSupported => {
        f.write_str("this backend has no platform authenticator")
      }
      KeyError::NotFound(r)
      | KeyError::Unavailable(r)
      | KeyError::Failed(r)
      | KeyError::Cancelled(r)
      | KeyError::Exists(r) => f.write_str(r),
    }
  }
}

impl std::error::Error for KeyError {}

/// How [`key_create`] makes a key.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct KeyFlags {
  /// Every signature needs the user verified.
  pub require_user_verification: bool,
  /// Secure Enclave or TPM only: [`KeyError::Unavailable`] instead of a
  /// software key.
  pub hardware_only: bool,
}

impl KeyFlags {
  fn bits(self) -> u32 {
    let mut bits = 0;
    if self.require_user_verification {
      bits |= ffi::LAUFEY_KEY_REQUIRE_USER_VERIFICATION;
    }
    if self.hardware_only {
      bits |= ffi::LAUFEY_KEY_HARDWARE_ONLY;
    }
    bits
  }
}

/// [`key_sign`]'s output: DER (what WebAuthn's ES256 signatures are) or raw
/// r || s (64 bytes; JOSE, WebCrypto).
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum SignatureFormat {
  Der,
  Raw,
}

fn c(s: &str, what: &str) -> Result<CString, KeyError> {
  CString::new(s)
    .map_err(|_| KeyError::Failed(format!("the {what} contains a NUL byte")))
}

/// The result of a key call: `out` on OK, else the error for `status`.
fn finish(
  api: &LaufeyBackendApi,
  status: i32,
  out: *mut c_char,
  reason: *mut c_char,
) -> Result<String, KeyError> {
  let out = unsafe { take_backend_string(api, out) };
  let reason = unsafe { take_backend_string(api, reason) }
    .unwrap_or_else(|| "the key call failed".to_string());
  match status as u32 {
    ffi::LAUFEY_KEY_OK => Ok(out.unwrap_or_default()),
    ffi::LAUFEY_KEY_NOT_FOUND => Err(KeyError::NotFound(reason)),
    ffi::LAUFEY_KEY_UNAVAILABLE => Err(KeyError::Unavailable(reason)),
    ffi::LAUFEY_KEY_CANCELLED => Err(KeyError::Cancelled(reason)),
    ffi::LAUFEY_KEY_EXISTS => Err(KeyError::Exists(reason)),
    _ => Err(KeyError::Failed(reason)),
  }
}

/// Makes the key `tag` (1..128 of A-Z a-z 0-9 . _ -) and answers its
/// document: `{"tag","protection":"secure-enclave"|"tpm"|"software",
/// "userVerification":"none"|"os"|"app","algorithm":-7,"publicKey",
/// "cosePublicKey"}`.
pub fn key_create(tag: &str, flags: KeyFlags) -> Result<String, KeyError> {
  key_create_with(api(), tag, flags)
}

fn key_create_with(
  api: &LaufeyBackendApi,
  tag: &str,
  flags: KeyFlags,
) -> Result<String, KeyError> {
  let f = api.key_create.ok_or(KeyError::NotSupported)?;
  let t = c(tag, "tag")?;
  let (mut out, mut reason) = (std::ptr::null_mut(), std::ptr::null_mut());
  let status = unsafe {
    f(
      api.backend_data,
      t.as_ptr(),
      flags.bits(),
      &mut out,
      &mut reason,
    )
  };
  finish(api, status, out, reason)
}

/// Signs `data_b64url` (base64url; WebAuthn: authenticatorData ||
/// clientDataHash) with the key `tag`: ECDSA P-256 over SHA-256(data), as
/// base64url. A key needing user verification asks for it first with
/// `prompt` (and `polkit_action` on Linux), owned by `window_id`, within
/// `timeout` (zero: 120 s).
#[allow(clippy::too_many_arguments)]
pub fn key_sign(
  window_id: u32,
  tag: &str,
  data_b64url: &str,
  format: SignatureFormat,
  prompt: &str,
  polkit_action: Option<&str>,
  timeout: Duration,
) -> Result<String, KeyError> {
  key_sign_with(
    api(),
    window_id,
    tag,
    data_b64url,
    format,
    prompt,
    polkit_action,
    timeout,
  )
}

#[allow(clippy::too_many_arguments)]
fn key_sign_with(
  api: &LaufeyBackendApi,
  window_id: u32,
  tag: &str,
  data_b64url: &str,
  format: SignatureFormat,
  prompt: &str,
  polkit_action: Option<&str>,
  timeout: Duration,
) -> Result<String, KeyError> {
  let f = api.key_sign.ok_or(KeyError::NotSupported)?;
  let (t, d) = (c(tag, "tag")?, c(data_b64url, "data")?);
  let (p, a) = (
    c(prompt, "prompt")?,
    c(polkit_action.unwrap_or(""), "action")?,
  );
  let format = match format {
    SignatureFormat::Der => ffi::LAUFEY_KEY_SIGNATURE_DER,
    SignatureFormat::Raw => ffi::LAUFEY_KEY_SIGNATURE_RAW,
  };
  let (mut out, mut reason) = (std::ptr::null_mut(), std::ptr::null_mut());
  let status = unsafe {
    f(
      api.backend_data,
      window_id,
      t.as_ptr(),
      d.as_ptr(),
      format,
      p.as_ptr(),
      a.as_ptr(),
      millis(timeout),
      &mut out,
      &mut reason,
    )
  };
  finish(api, status, out, reason)
}

/// The key `tag`'s document.
pub fn key_get(tag: &str) -> Result<String, KeyError> {
  key_get_with(api(), tag)
}

fn key_get_with(api: &LaufeyBackendApi, tag: &str) -> Result<String, KeyError> {
  let f = api.key_get.ok_or(KeyError::NotSupported)?;
  let t = c(tag, "tag")?;
  let (mut out, mut reason) = (std::ptr::null_mut(), std::ptr::null_mut());
  let status =
    unsafe { f(api.backend_data, t.as_ptr(), &mut out, &mut reason) };
  finish(api, status, out, reason)
}

/// Deletes the key `tag` for good.
pub fn key_delete(tag: &str) -> Result<(), KeyError> {
  key_delete_with(api(), tag)
}

fn key_delete_with(api: &LaufeyBackendApi, tag: &str) -> Result<(), KeyError> {
  let f = api.key_delete.ok_or(KeyError::NotSupported)?;
  let t = c(tag, "tag")?;
  let mut reason = std::ptr::null_mut();
  let status = unsafe { f(api.backend_data, t.as_ptr(), &mut reason) };
  finish(api, status, std::ptr::null_mut(), reason).map(|_| ())
}

/// The app's keys whose tag starts with `tag_prefix` ("" for all), as a
/// JSON array of key documents sorted by tag.
pub fn key_list(tag_prefix: &str) -> Result<String, KeyError> {
  key_list_with(api(), tag_prefix)
}

fn key_list_with(
  api: &LaufeyBackendApi,
  tag_prefix: &str,
) -> Result<String, KeyError> {
  let f = api.key_list.ok_or(KeyError::NotSupported)?;
  let t = c(tag_prefix, "tag prefix")?;
  let (mut out, mut reason) = (std::ptr::null_mut(), std::ptr::null_mut());
  let status =
    unsafe { f(api.backend_data, t.as_ptr(), &mut out, &mut reason) };
  finish(api, status, out, reason)
}

#[cfg(test)]
mod tests {
  use super::*;
  use std::sync::mpsc;

  unsafe extern "C" fn fake_string_free(_: *mut c_void, s: *mut c_char) {
    drop(unsafe { CString::from_raw(s) });
  }

  fn out(s: &str) -> *mut c_char {
    CString::new(s).unwrap().into_raw()
  }

  unsafe extern "C" fn fake_caps(
    _: *mut c_void,
    reason: *mut *mut c_char,
  ) -> u32 {
    unsafe { *reason = out("no TPM") };
    ffi::LAUFEY_AUTHENTICATOR_CAP_KEYS
      | ffi::LAUFEY_AUTHENTICATOR_CAP_USER_VERIFICATION
  }

  unsafe extern "C" fn fake_verify(
    _: *mut c_void,
    window_id: u32,
    reason: *const c_char,
    action: *const c_char,
    timeout_ms: u32,
    callback: Option<unsafe extern "C" fn(*mut c_void, i32, *const c_char)>,
    user_data: *mut c_void,
  ) {
    let reason = unsafe { CStr::from_ptr(reason) }.to_str().unwrap();
    let action = unsafe { CStr::from_ptr(action) }.to_str().unwrap();
    assert_eq!((window_id, timeout_ms), (3, 1500));
    let callback = callback.unwrap();
    match (reason, action) {
      ("Sign in", "") => unsafe { callback(user_data, 0, std::ptr::null()) },
      _ => {
        let why = CString::new("no polkit agent").unwrap();
        unsafe { callback(user_data, 2, why.as_ptr()) }
      }
    }
  }

  unsafe extern "C" fn fake_create(
    _: *mut c_void,
    tag: *const c_char,
    flags: u32,
    key_json: *mut *mut c_char,
    reason: *mut *mut c_char,
  ) -> i32 {
    let tag = unsafe { CStr::from_ptr(tag) }.to_str().unwrap();
    match tag {
      "taken" => {
        unsafe { *reason = out("a key with this tag exists") };
        ffi::LAUFEY_KEY_EXISTS as i32
      }
      _ => {
        assert_eq!(
          flags,
          ffi::LAUFEY_KEY_REQUIRE_USER_VERIFICATION
            | ffi::LAUFEY_KEY_HARDWARE_ONLY
        );
        unsafe { *key_json = out("{\"tag\":\"k\"}") };
        0
      }
    }
  }

  unsafe extern "C" fn fake_sign(
    _: *mut c_void,
    window_id: u32,
    _: *const c_char,
    data: *const c_char,
    format: u32,
    prompt: *const c_char,
    action: *const c_char,
    timeout_ms: u32,
    signature: *mut *mut c_char,
    reason: *mut *mut c_char,
  ) -> i32 {
    assert_eq!((window_id, timeout_ms), (0, 0));
    assert_eq!(
      unsafe { CStr::from_ptr(prompt) }.to_str(),
      Ok("Use passkey")
    );
    assert_eq!(
      unsafe { CStr::from_ptr(action) }.to_str(),
      Ok("dev.app.verify")
    );
    if unsafe { CStr::from_ptr(data) }.to_bytes() == b"no" {
      unsafe { *reason = out("the user dismissed the verification") };
      return ffi::LAUFEY_KEY_CANCELLED as i32;
    }
    assert_eq!(format, ffi::LAUFEY_KEY_SIGNATURE_RAW);
    unsafe { *signature = out("c2ln") };
    0
  }

  unsafe extern "C" fn fake_get(
    _: *mut c_void,
    _: *const c_char,
    _: *mut *mut c_char,
    reason: *mut *mut c_char,
  ) -> i32 {
    unsafe { *reason = out("no key with this tag") };
    ffi::LAUFEY_KEY_NOT_FOUND as i32
  }

  unsafe extern "C" fn fake_delete(
    _: *mut c_void,
    _: *const c_char,
    _: *mut *mut c_char,
  ) -> i32 {
    0
  }

  unsafe extern "C" fn fake_list(
    _: *mut c_void,
    prefix: *const c_char,
    keys: *mut *mut c_char,
    _: *mut *mut c_char,
  ) -> i32 {
    assert_eq!(unsafe { CStr::from_ptr(prefix) }.to_str(), Ok("site."));
    unsafe { *keys = out("[]") };
    0
  }

  fn fake() -> LaufeyBackendApi {
    let mut fake: LaufeyBackendApi = unsafe { std::mem::zeroed() };
    fake.string_free = Some(fake_string_free);
    fake.authenticator_capabilities = Some(fake_caps);
    fake.verify_user = Some(fake_verify);
    fake.key_create = Some(fake_create);
    fake.key_sign = Some(fake_sign);
    fake.key_get = Some(fake_get);
    fake.key_delete = Some(fake_delete);
    fake.key_list = Some(fake_list);
    fake
  }

  #[test]
  fn not_supported_without_the_entry_points() {
    let none: LaufeyBackendApi = unsafe { std::mem::zeroed() };
    assert_eq!(authenticator_capabilities_with(&none), None);
    assert_eq!(
      key_create_with(&none, "k", KeyFlags::default()),
      Err(KeyError::NotSupported)
    );
    assert_eq!(key_get_with(&none, "k"), Err(KeyError::NotSupported));
    assert_eq!(key_delete_with(&none, "k"), Err(KeyError::NotSupported));
    assert_eq!(key_list_with(&none, ""), Err(KeyError::NotSupported));
    let (tx, rx) = mpsc::channel();
    verify_user_with(&none, 0, "r", None, Duration::ZERO, move |o| {
      tx.send(o).unwrap()
    });
    assert_eq!(rx.recv().unwrap().result, UserVerification::Unavailable);
  }

  #[test]
  fn capabilities_map_to_the_header_bits() {
    let (caps, reason) = authenticator_capabilities_with(&fake()).unwrap();
    assert!(caps.keys() && caps.user_verification());
    assert!(!caps.secure_enclave_keys() && !caps.tpm_keys());
    assert!(!caps.bound_user_verification());
    assert_eq!(reason.as_deref(), Some("no TPM"));
    let all = AuthenticatorCapabilities(
      ffi::LAUFEY_AUTHENTICATOR_CAP_KEYS_SECURE_ENCLAVE
        | ffi::LAUFEY_AUTHENTICATOR_CAP_KEYS_TPM
        | ffi::LAUFEY_AUTHENTICATOR_CAP_KEYS_BOUND_USER_VERIFICATION,
    );
    assert!(all.secure_enclave_keys() && all.tpm_keys());
    assert!(all.bound_user_verification() && !all.keys());
  }

  #[test]
  fn verification_outcomes() {
    let api = fake();
    let t = Duration::from_millis(1500);
    let (tx, rx) = mpsc::channel();
    let tx2 = tx.clone();
    verify_user_with(&api, 3, "Sign in", None, t, move |o| tx.send(o).unwrap());
    assert_eq!(
      rx.recv().unwrap(),
      UserVerificationOutcome {
        result: UserVerification::Verified,
        reason: None
      }
    );
    verify_user_with(&api, 3, "Sign in", Some("dev.app.verify"), t, move |o| {
      tx2.send(o).unwrap()
    });
    assert_eq!(
      rx.recv().unwrap(),
      UserVerificationOutcome {
        result: UserVerification::Unavailable,
        reason: Some("no polkit agent".into())
      }
    );
    let (tx, rx) = mpsc::channel();
    verify_user_with(&api, 3, "nul\0", None, t, move |o| tx.send(o).unwrap());
    assert_eq!(rx.recv().unwrap().result, UserVerification::Failed);
    assert_eq!(verification_of(1), UserVerification::Cancelled);
    assert_eq!(verification_of(3), UserVerification::Failed);
    assert_eq!(verification_of(99), UserVerification::Failed);
  }

  #[test]
  fn key_calls() {
    let api = fake();
    let both = KeyFlags {
      require_user_verification: true,
      hardware_only: true,
    };
    assert_eq!(
      key_create_with(&api, "k", both),
      Ok("{\"tag\":\"k\"}".into())
    );
    assert_eq!(
      key_create_with(&api, "taken", both),
      Err(KeyError::Exists("a key with this tag exists".into()))
    );
    assert!(matches!(
      key_create_with(&api, "n\0", both),
      Err(KeyError::Failed(_))
    ));
    let sign = |data| {
      key_sign_with(
        &api,
        0,
        "k",
        data,
        SignatureFormat::Raw,
        "Use passkey",
        Some("dev.app.verify"),
        Duration::ZERO,
      )
    };
    assert_eq!(sign("ZGF0YQ"), Ok("c2ln".into()));
    assert_eq!(
      sign("no"),
      Err(KeyError::Cancelled(
        "the user dismissed the verification".into()
      ))
    );
    assert_eq!(
      key_get_with(&api, "k"),
      Err(KeyError::NotFound("no key with this tag".into()))
    );
    assert_eq!(key_delete_with(&api, "k"), Ok(()));
    assert_eq!(key_list_with(&api, "site."), Ok("[]".into()));
  }
}

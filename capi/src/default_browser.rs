// Copyright 2026 Brainwires. All rights reserved. MIT license.

//! The default web browser (API 65): whether the app handles http and https
//! ([`default_browser_status`]) and asking to become that handler
//! ([`set_default_browser`]). macOS: LaunchServices (NSWorkspace; the
//! system asks the user to confirm); Windows: the association registry is
//! read, and setting opens Settings > Default apps (only the user chooses);
//! Linux: `xdg-settings`. The WebView and CEF backends; on Winit and iOS the
//! entry points are NULL and every call answers
//! [`DefaultBrowserResult::NotSupported`]. See docs/default-browser.md.

use std::ffi::{c_char, c_void, CStr};

use crate::io::take_backend_string;
use crate::{api, ffi, LaufeyBackendApi};

/// A default-browser result (`LAUFEY_DEFAULT_BROWSER_*`).
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum DefaultBrowserResult {
  /// Read, or the app is now the default.
  Ok,
  /// The user kept another browser, or the OS left the default as it was.
  Declined,
  /// Windows: Settings > Default apps opened for the user to pick the app.
  SettingsOpened,
  /// The app can't be the default as installed (the status says why), or
  /// the backend has no default-browser entry points.
  NotSupported,
  /// The OS call failed.
  Failed,
}

impl DefaultBrowserResult {
  fn from_raw(raw: i32) -> Self {
    match raw as u32 {
      ffi::LAUFEY_DEFAULT_BROWSER_OK => Self::Ok,
      ffi::LAUFEY_DEFAULT_BROWSER_DECLINED => Self::Declined,
      ffi::LAUFEY_DEFAULT_BROWSER_SETTINGS_OPENED => Self::SettingsOpened,
      ffi::LAUFEY_DEFAULT_BROWSER_NOT_SUPPORTED => Self::NotSupported,
      _ => Self::Failed,
    }
  }
}

/// The status document the backend answers when it has none to give (no
/// entry point here).
const UNSUPPORTED_STATUS: &str = "{\"isDefault\":false,\"canSet\":false,\
\"reason\":\"this backend has no default-browser support\",\
\"schemes\":{\"http\":false,\"https\":false}}";

/// Whether the app is the default web browser: the result and the status
/// JSON (`{"isDefault","canSet","reason"?,"schemes":{"http","https"}}`).
/// Asks the OS (Linux runs xdg-settings): may block briefly, so call it off
/// the UI thread.
pub fn default_browser_status() -> (DefaultBrowserResult, String) {
  default_browser_status_with(api())
}

fn default_browser_status_with(
  api: &LaufeyBackendApi,
) -> (DefaultBrowserResult, String) {
  let Some(f) = api.default_browser_status else {
    return (
      DefaultBrowserResult::NotSupported,
      UNSUPPORTED_STATUS.into(),
    );
  };
  let mut json: *mut c_char = std::ptr::null_mut();
  let raw = unsafe { f(api.backend_data, &mut json) };
  let json = unsafe { take_backend_string(api, json) }
    .unwrap_or_else(|| UNSUPPORTED_STATUS.into());
  (DefaultBrowserResult::from_raw(raw), json)
}

type DefaultBrowserCallback =
  Box<dyn FnOnce(DefaultBrowserResult, String) + Send>;

unsafe extern "C" fn default_browser_trampoline(
  user_data: *mut c_void,
  result: i32,
  status_json: *const c_char,
) {
  if user_data.is_null() {
    return;
  }
  // SAFETY: the box made in set_default_browser_with; the backend calls it
  // exactly once.
  let cb = unsafe { Box::from_raw(user_data as *mut DefaultBrowserCallback) };
  let json = if status_json.is_null() {
    UNSUPPORTED_STATUS.to_string()
  } else {
    unsafe { CStr::from_ptr(status_json) }
      .to_string_lossy()
      .into_owned()
  };
  cb(DefaultBrowserResult::from_raw(result), json);
}

/// Ask to make the app the default web browser. `callback` runs exactly
/// once, on any thread, with the result and the status afterwards. macOS
/// shows its own confirmation; Windows opens Settings
/// ([`DefaultBrowserResult::SettingsOpened`]).
pub fn set_default_browser<F>(callback: F)
where
  F: FnOnce(DefaultBrowserResult, String) + Send + 'static,
{
  set_default_browser_with(api(), callback)
}

fn set_default_browser_with<F>(api: &LaufeyBackendApi, callback: F)
where
  F: FnOnce(DefaultBrowserResult, String) + Send + 'static,
{
  let Some(f) = api.set_default_browser else {
    callback(
      DefaultBrowserResult::NotSupported,
      UNSUPPORTED_STATUS.into(),
    );
    return;
  };
  let boxed: Box<DefaultBrowserCallback> = Box::new(Box::new(callback));
  unsafe {
    f(
      api.backend_data,
      Some(default_browser_trampoline),
      Box::into_raw(boxed) as *mut c_void,
    )
  };
}

#[cfg(test)]
mod tests {
  use super::*;
  use std::ffi::CString;
  use std::sync::mpsc;

  unsafe extern "C" fn fake_string_free(_: *mut c_void, s: *mut c_char) {
    drop(unsafe { CString::from_raw(s) });
  }

  const STATUS: &str = "{\"isDefault\":true,\"canSet\":true,\
\"schemes\":{\"http\":true,\"https\":true}}";

  unsafe extern "C" fn fake_status(
    _: *mut c_void,
    json: *mut *mut c_char,
  ) -> i32 {
    unsafe { *json = CString::new(STATUS).unwrap().into_raw() };
    ffi::LAUFEY_DEFAULT_BROWSER_OK as i32
  }

  unsafe extern "C" fn fake_set(
    _: *mut c_void,
    done: Option<unsafe extern "C" fn(*mut c_void, i32, *const c_char)>,
    user_data: *mut c_void,
  ) -> i32 {
    let json = CString::new(STATUS).unwrap();
    let result = ffi::LAUFEY_DEFAULT_BROWSER_SETTINGS_OPENED as i32;
    unsafe { done.unwrap()(user_data, result, json.as_ptr()) };
    result
  }

  #[test]
  fn not_supported_without_the_entry_points() {
    let none: LaufeyBackendApi = unsafe { std::mem::zeroed() };
    let (result, json) = default_browser_status_with(&none);
    assert_eq!(result, DefaultBrowserResult::NotSupported);
    assert!(json.contains("\"canSet\":false"));
    let (tx, rx) = mpsc::channel();
    set_default_browser_with(&none, move |r, j| {
      let _ = tx.send((r, j));
    });
    let (r, j) = rx.recv().unwrap();
    assert_eq!(r, DefaultBrowserResult::NotSupported);
    assert_eq!(j, UNSUPPORTED_STATUS);
  }

  #[test]
  fn reads_the_status_and_frees_it() {
    let mut api: LaufeyBackendApi = unsafe { std::mem::zeroed() };
    api.default_browser_status = Some(fake_status);
    api.string_free = Some(fake_string_free);
    assert_eq!(
      default_browser_status_with(&api),
      (DefaultBrowserResult::Ok, STATUS.to_string())
    );
  }

  #[test]
  fn set_reports_the_callback_once() {
    let mut api: LaufeyBackendApi = unsafe { std::mem::zeroed() };
    api.set_default_browser = Some(fake_set);
    let (tx, rx) = mpsc::channel();
    set_default_browser_with(&api, move |r, j| {
      let _ = tx.send((r, j));
    });
    assert_eq!(
      rx.recv().unwrap(),
      (DefaultBrowserResult::SettingsOpened, STATUS.to_string())
    );
    assert!(rx.try_recv().is_err());
  }

  #[test]
  fn results_map_from_the_header() {
    for (raw, want) in [
      (ffi::LAUFEY_DEFAULT_BROWSER_OK, DefaultBrowserResult::Ok),
      (
        ffi::LAUFEY_DEFAULT_BROWSER_DECLINED,
        DefaultBrowserResult::Declined,
      ),
      (
        ffi::LAUFEY_DEFAULT_BROWSER_SETTINGS_OPENED,
        DefaultBrowserResult::SettingsOpened,
      ),
      (
        ffi::LAUFEY_DEFAULT_BROWSER_NOT_SUPPORTED,
        DefaultBrowserResult::NotSupported,
      ),
      (
        ffi::LAUFEY_DEFAULT_BROWSER_FAILED,
        DefaultBrowserResult::Failed,
      ),
    ] {
      assert_eq!(DefaultBrowserResult::from_raw(raw as i32), want);
    }
    assert_eq!(
      DefaultBrowserResult::from_raw(99),
      DefaultBrowserResult::Failed
    );
  }
}

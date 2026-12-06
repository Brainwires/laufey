// Copyright 2025 Divy Srivastava. All rights reserved. MIT license.

//! The app as its web views' WebAuthn provider (API 63): a page's
//! `navigator.credentials.create` / `.get`, after the backend's browser
//! checks (the document's origin from the engine, a secure context, the RP
//! ID against that origin and the Public Suffix List, the clientDataJSON
//! built by the backend), reaches the handler as a
//! [`WebAuthnProviderEvent::Request`]; the app answers it with
//! [`webauthn_provider_respond`]. See docs/webviews.md ("WebAuthn provider")
//! for the event and answer documents. WebKitGTK, WKWebView (macOS 11+) and
//! WebView2 ([`WebViewCapabilities::webauthn_provider`](crate::WebViewCapabilities)).

use std::ffi::{c_char, c_void, CStr, CString};
use std::sync::{Arc, Mutex, OnceLock};

use crate::{api, ffi};

/// What the provider is, as the page sees it through `PublicKeyCredential`'s
/// static methods.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct WebAuthnProviderFlags {
  /// A user-verifying platform authenticator
  /// (`isUserVerifyingPlatformAuthenticatorAvailable()` is true).
  pub platform: bool,
  /// Answers `mediation: "conditional"` requests
  /// (`isConditionalMediationAvailable()` is true).
  pub conditional: bool,
}

impl WebAuthnProviderFlags {
  fn bits(self) -> u32 {
    let mut bits = 0;
    if self.platform {
      bits |= ffi::LAUFEY_WEBAUTHN_PROVIDER_PLATFORM;
    }
    if self.conditional {
      bits |= ffi::LAUFEY_WEBAUTHN_PROVIDER_CONDITIONAL;
    }
    bits
  }
}

/// An event for the provider, on the backend's UI thread (return promptly;
/// answer from anywhere).
#[derive(Clone, Debug, PartialEq, Eq)]
pub enum WebAuthnProviderEvent {
  /// A ceremony to answer once with [`webauthn_provider_respond`]: `json` is
  /// the whole event document (id, kind, origin, rpId, clientDataJSON,
  /// options, ...).
  Request { id: u64, json: String },
  /// Ceremony `id` ended unanswered (the page aborted or navigated, the view
  /// closed, the timeout): an answer to it is refused.
  Cancel { id: u64 },
}

type Handler = Arc<dyn Fn(WebAuthnProviderEvent) + Send + Sync>;

fn store() -> &'static Mutex<Option<Handler>> {
  static STORE: OnceLock<Mutex<Option<Handler>>> = OnceLock::new();
  STORE.get_or_init(|| Mutex::new(None))
}

/// The `"id"` every event document starts with (`{"id":<n>,...}`).
fn event_id(json: &str) -> Option<u64> {
  let rest = json.strip_prefix("{\"id\":")?;
  let end = rest
    .find(|c: char| !c.is_ascii_digit())
    .unwrap_or(rest.len());
  rest[..end].parse().ok()
}

fn event_of(kind: u32, json: String) -> Option<WebAuthnProviderEvent> {
  let id = event_id(&json)?;
  match kind {
    ffi::LAUFEY_WEBAUTHN_PROVIDER_REQUEST => {
      Some(WebAuthnProviderEvent::Request { id, json })
    }
    ffi::LAUFEY_WEBAUTHN_PROVIDER_CANCEL => {
      Some(WebAuthnProviderEvent::Cancel { id })
    }
    _ => None,
  }
}

unsafe extern "C" fn provider_trampoline(
  _user_data: *mut c_void,
  kind: u32,
  json: *const c_char,
) {
  if json.is_null() {
    return;
  }
  let text = CStr::from_ptr(json).to_string_lossy().into_owned();
  let handler = store().lock().unwrap().clone();
  if let (Some(handler), Some(event)) = (handler, event_of(kind, text)) {
    handler(event);
  }
}

/// Whether the backend has the provider hook (API 63; WebKitGTK, WKWebView,
/// WebView2).
pub fn webauthn_provider_supported() -> bool {
  api().set_webauthn_provider.is_some()
}

/// Becomes the WebAuthn provider of every web view and window page (pages
/// loaded after the call). Without a provider, or when it answers
/// `{"type":"fallthrough"}`, ceremonies go to security keys where the backend
/// has them. A no-op where [`webauthn_provider_supported`] is false.
pub fn set_webauthn_provider<F>(flags: WebAuthnProviderFlags, handler: F)
where
  F: Fn(WebAuthnProviderEvent) + Send + Sync + 'static,
{
  *store().lock().unwrap() = Some(Arc::new(handler));
  let api = api();
  if let Some(set) = api.set_webauthn_provider {
    unsafe {
      set(
        api.backend_data,
        Some(provider_trampoline),
        std::ptr::null_mut(),
        flags.bits(),
      )
    };
  }
}

/// Stops being the provider; unanswered ceremonies fail with
/// NotAllowedError.
pub fn clear_webauthn_provider() {
  let api = api();
  if let Some(set) = api.set_webauthn_provider {
    unsafe { set(api.backend_data, None, std::ptr::null_mut(), 0) };
  }
  *store().lock().unwrap() = None;
}

/// Answers request `id` once: `{"type":"credential","credential":{...}}`,
/// `{"type":"error","name":"NotAllowedError"}` or `{"type":"fallthrough"}`.
/// False for an unknown (answered, cancelled) id, a document that isn't a
/// JSON object, or a backend without the hook.
pub fn webauthn_provider_respond(id: u64, response_json: &str) -> bool {
  let Ok(text) = CString::new(response_json) else {
    return false;
  };
  let api = api();
  match api.webauthn_provider_respond {
    Some(respond) => unsafe {
      respond(api.backend_data, id, text.as_ptr())
        == ffi::LAUFEY_WEBVIEW_OK as i32
    },
    None => false,
  }
}

#[cfg(test)]
mod tests {
  use super::*;

  #[test]
  fn events_are_read_from_the_document() {
    assert_eq!(
      event_of(
        ffi::LAUFEY_WEBAUTHN_PROVIDER_REQUEST,
        "{\"id\":42,\"kind\":\"get\"}".into()
      ),
      Some(WebAuthnProviderEvent::Request {
        id: 42,
        json: "{\"id\":42,\"kind\":\"get\"}".into()
      })
    );
    assert_eq!(
      event_of(ffi::LAUFEY_WEBAUTHN_PROVIDER_CANCEL, "{\"id\":7}".into()),
      Some(WebAuthnProviderEvent::Cancel { id: 7 })
    );
    assert_eq!(event_of(9, "{\"id\":7}".into()), None);
    assert_eq!(
      event_of(ffi::LAUFEY_WEBAUTHN_PROVIDER_CANCEL, "{}".into()),
      None
    );
  }

  #[test]
  fn flags_map_to_the_header_bits() {
    assert_eq!(WebAuthnProviderFlags::default().bits(), 0);
    assert_eq!(
      WebAuthnProviderFlags {
        platform: true,
        conditional: true
      }
      .bits(),
      ffi::LAUFEY_WEBAUTHN_PROVIDER_PLATFORM
        | ffi::LAUFEY_WEBAUTHN_PROVIDER_CONDITIONAL
    );
  }
}

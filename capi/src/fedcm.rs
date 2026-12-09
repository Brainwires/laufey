// Copyright 2025 Divy Srivastava. All rights reserved. MIT license.

//! FedCM in web views, the browser role (API 68): a page's
//! `navigator.credentials.get({ identity })` is carried out by the backend,
//! which makes every request to the identity provider itself under FedCM's
//! privacy rules (the well-known file, the config, the accounts with the
//! IdP's cookies, the client metadata, the ID assertion with its CORS check),
//! and asks the app (the browser UI) only to show the account chooser: a
//! [`FedcmEvent::Request`] the app answers with [`fedcm_respond`]. See
//! docs/webviews.md ("FedCM") for the event and answer documents.
//! [`fedcm_capabilities`] says where it runs.

use std::ffi::{c_char, c_void, CStr, CString};
use std::sync::{Arc, Mutex, OnceLock};

use crate::{api, ffi};

/// Where the backend's FedCM runs.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub enum FedcmSupport {
  /// No FedCM here (CEF, Winit, iOS, or a backend that doesn't wire it).
  #[default]
  Unsupported,
  /// A page-world shim forwarding to the backend's isolated world
  /// (WKWebView, WebKitGTK).
  Isolated,
  /// The same shim in the page's own world (WebView2).
  MainWorld,
}

impl FedcmSupport {
  fn from_raw(raw: u32) -> Self {
    match raw {
      ffi::LAUFEY_FEDCM_ISOLATED => FedcmSupport::Isolated,
      ffi::LAUFEY_FEDCM_MAIN_WORLD => FedcmSupport::MainWorld,
      _ => FedcmSupport::Unsupported,
    }
  }
}

/// An event for the app, on the backend's UI thread (return promptly;
/// answer from anywhere).
#[derive(Clone, Debug, PartialEq, Eq)]
pub enum FedcmEvent {
  /// A request to answer once with [`fedcm_respond`]: `json` is the whole
  /// event document (`"kind":"choose"` with the accounts, or
  /// `"kind":"signin-needed"` with the IdP's `loginUrl`).
  Request { id: u64, json: String },
  /// Request `id` ended unanswered (the page aborted or navigated, the view
  /// closed): an answer to it is refused.
  Cancel { id: u64 },
}

type Handler = Arc<dyn Fn(FedcmEvent) + Send + Sync>;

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

fn event_of(kind: u32, json: String) -> Option<FedcmEvent> {
  let id = event_id(&json)?;
  match kind {
    ffi::LAUFEY_FEDCM_EVENT_REQUEST => Some(FedcmEvent::Request { id, json }),
    ffi::LAUFEY_FEDCM_EVENT_CANCEL => Some(FedcmEvent::Cancel { id }),
    _ => None,
  }
}

unsafe extern "C" fn fedcm_trampoline(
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

/// Where FedCM runs on this backend ([`FedcmSupport::Unsupported`] when the
/// backend lacks the entry point).
pub fn fedcm_capabilities() -> FedcmSupport {
  let api = api();
  match api.fedcm_capabilities {
    Some(caps) => FedcmSupport::from_raw(unsafe { caps(api.backend_data) }),
    None => FedcmSupport::Unsupported,
  }
}

/// Becomes the FedCM handler of every web view: each page request that
/// passes the backend's checks and fetches reaches `handler`. Without a
/// handler, a page's request rejects `NotAllowedError` before anything is
/// fetched. A no-op where the backend has no FedCM.
pub fn set_fedcm_handler<F>(handler: F)
where
  F: Fn(FedcmEvent) + Send + Sync + 'static,
{
  *store().lock().unwrap() = Some(Arc::new(handler));
  let api = api();
  if let Some(set) = api.set_fedcm_handler {
    unsafe {
      set(
        api.backend_data,
        Some(fedcm_trampoline),
        std::ptr::null_mut(),
      )
    };
  }
}

/// Stops handling FedCM; unanswered requests reject `NotAllowedError`.
pub fn clear_fedcm_handler() {
  let api = api();
  if let Some(set) = api.set_fedcm_handler {
    unsafe { set(api.backend_data, None, std::ptr::null_mut()) };
  }
  *store().lock().unwrap() = None;
}

/// Answers request `id` once: `{"accountId":"..."}` (one of the chooser's
/// accounts; `"disclosureTextShown": true` when the app showed the
/// disclosure text), `{"retry":true}` (a signin-needed request whose
/// `canRetry` is true) or `{"cancel":true}`. False for an unknown
/// (answered, cancelled) id, an answer the request doesn't take, a document
/// that isn't a JSON object, or a backend without FedCM.
pub fn fedcm_respond(id: u64, answer_json: &str) -> bool {
  let Ok(text) = CString::new(answer_json) else {
    return false;
  };
  let api = api();
  match api.fedcm_respond {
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
        ffi::LAUFEY_FEDCM_EVENT_REQUEST,
        "{\"id\":42,\"kind\":\"choose\"}".into()
      ),
      Some(FedcmEvent::Request {
        id: 42,
        json: "{\"id\":42,\"kind\":\"choose\"}".into()
      })
    );
    assert_eq!(
      event_of(ffi::LAUFEY_FEDCM_EVENT_CANCEL, "{\"id\":7}".into()),
      Some(FedcmEvent::Cancel { id: 7 })
    );
    assert_eq!(event_of(9, "{\"id\":7}".into()), None);
    assert_eq!(event_of(ffi::LAUFEY_FEDCM_EVENT_CANCEL, "{}".into()), None);
  }

  #[test]
  fn support_maps_from_the_header_values() {
    assert_eq!(
      FedcmSupport::from_raw(ffi::LAUFEY_FEDCM_UNSUPPORTED),
      FedcmSupport::Unsupported
    );
    assert_eq!(
      FedcmSupport::from_raw(ffi::LAUFEY_FEDCM_ISOLATED),
      FedcmSupport::Isolated
    );
    assert_eq!(
      FedcmSupport::from_raw(ffi::LAUFEY_FEDCM_MAIN_WORLD),
      FedcmSupport::MainWorld
    );
    assert_eq!(FedcmSupport::from_raw(99), FedcmSupport::Unsupported);
  }
}

// Copyright 2026 Brainwires. All rights reserved. MIT license.

//! The app as its web views' password manager (API 67): the backend's
//! autofill hook reports what a page's login forms do (found, focused, the
//! key icon or a chooser entry clicked, submitted) as [`AutofillEvent`]s,
//! with the frame's origin from the engine, and the app answers with
//! [`autofill_respond`]: an offer (laufey draws a key icon and an account
//! chooser), a fill (only for a click the user made) or none. Field values
//! reach the app only in `submit` events. See docs/webviews.md ("Autofill
//! hook") for the event and answer documents. WKWebView (macOS 11+) and
//! WebKitGTK (2.40+) ([`autofill_capabilities`]); WebView2 and CEF report
//! nothing for now; the entry points are NULL on Winit and iOS.

use std::ffi::{c_char, c_void, CStr, CString};
use std::sync::{Arc, Mutex, OnceLock};

use crate::{api, ffi, LaufeyBackendApi};

/// Where the autofill hook works (`LAUFEY_AUTOFILL_CAP_*`).
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct AutofillCapabilities(pub u32);

impl AutofillCapabilities {
  /// The hook fires on this backend.
  pub fn supported(&self) -> bool {
    self.isolated_world() || self.main_world()
  }
  /// The hook's script and message handler run in a script world of
  /// laufey's own: page script can neither forge events nor read answers.
  pub fn isolated_world(&self) -> bool {
    self.0 & ffi::LAUFEY_AUTOFILL_CAP_ISOLATED_WORLD != 0
  }
  /// The hook's script shares the page's world (reserved; no engine reports
  /// it yet).
  pub fn main_world(&self) -> bool {
    self.0 & ffi::LAUFEY_AUTOFILL_CAP_MAIN_WORLD != 0
  }
  /// Forms in iframes same-origin with every ancestor are reported.
  pub fn same_origin_frames(&self) -> bool {
    self.0 & ffi::LAUFEY_AUTOFILL_CAP_SAME_ORIGIN_FRAMES != 0
  }
  /// Forms in cross-origin iframes are reported, with the engine's origin
  /// for the frame and `sameOriginWithAncestors: false`.
  pub fn cross_origin_frames(&self) -> bool {
    self.0 & ffi::LAUFEY_AUTOFILL_CAP_CROSS_ORIGIN_FRAMES != 0
  }
}

/// What this backend's autofill hook can do; nothing without the entry
/// point. Any thread.
pub fn autofill_capabilities() -> AutofillCapabilities {
  autofill_capabilities_with(api())
}

fn autofill_capabilities_with(api: &LaufeyBackendApi) -> AutofillCapabilities {
  match api.autofill_capabilities {
    Some(caps) => AutofillCapabilities(unsafe { caps(api.backend_data) }),
    None => AutofillCapabilities::default(),
  }
}

/// An event's `kind`.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum AutofillEventKind {
  /// Login forms appeared (or changed): answer with an offer or none.
  FormFound,
  /// A reported field got focus: answer with an offer or none.
  Focus,
  /// The user clicked a field's key icon: answer with a fill (only when
  /// `userActivation` is true) or none.
  KeyIcon,
  /// The user picked a chooser entry (an account id, or `"generate"`):
  /// answer with a fill (only when `userActivation` is true) or none.
  Pick,
  /// A form was submitted, with its `values`: takes no answer.
  Submit,
}

impl AutofillEventKind {
  fn from_name(name: &str) -> Option<Self> {
    match name {
      "form-found" => Some(Self::FormFound),
      "focus" => Some(Self::Focus),
      "key-icon" => Some(Self::KeyIcon),
      "pick" => Some(Self::Pick),
      "submit" => Some(Self::Submit),
      _ => None,
    }
  }
}

/// An autofill event, on the backend's UI thread (return promptly; answer
/// from anywhere). `json` is the whole event document (id, kind, webviewId,
/// windowId, partition, frame, and the kind's members).
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct AutofillEvent {
  pub id: u64,
  pub kind: AutofillEventKind,
  pub json: String,
}

/// Why [`autofill_respond`] did not answer.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum AutofillRespondError {
  /// No such event is waiting (answered, dropped, a submit, unknown), or the
  /// answer is malformed.
  Invalid,
  /// An answer this event can't take (values in an offer, a fill to
  /// anything but a user's click); the event still waits.
  Refused,
  /// The backend has no autofill hook.
  Unsupported,
}

type Handler = Arc<dyn Fn(AutofillEvent) + Send + Sync>;

fn store() -> &'static Mutex<Option<Handler>> {
  static STORE: OnceLock<Mutex<Option<Handler>>> = OnceLock::new();
  STORE.get_or_init(|| Mutex::new(None))
}

/// The `"id"` and `"kind"` every event document starts with
/// (`{"id":<n>,"kind":"<kind>",...}`).
fn event_of(json: String) -> Option<AutofillEvent> {
  let rest = json.strip_prefix("{\"id\":")?;
  let end = rest
    .find(|c: char| !c.is_ascii_digit())
    .unwrap_or(rest.len());
  let id = rest[..end].parse().ok()?;
  let rest = rest[end..].strip_prefix(",\"kind\":\"")?;
  let kind = AutofillEventKind::from_name(&rest[..rest.find('"')?])?;
  Some(AutofillEvent { id, kind, json })
}

unsafe extern "C" fn autofill_trampoline(
  _user_data: *mut c_void,
  json: *const c_char,
) {
  if json.is_null() {
    return;
  }
  let text = CStr::from_ptr(json).to_string_lossy().into_owned();
  let handler = store().lock().unwrap().clone();
  if let (Some(handler), Some(event)) = (handler, event_of(text)) {
    handler(event);
  }
}

/// Receives the autofill events of every web view and window page (pages
/// loaded after the first registration run the hook). A no-op where
/// [`autofill_capabilities`] reports nothing.
pub fn set_autofill_handler<F>(handler: F)
where
  F: Fn(AutofillEvent) + Send + Sync + 'static,
{
  *store().lock().unwrap() = Some(Arc::new(handler));
  let api = api();
  if let Some(set) = api.set_autofill_handler {
    unsafe {
      set(
        api.backend_data,
        Some(autofill_trampoline),
        std::ptr::null_mut(),
      )
    };
  }
}

/// Stops receiving autofill events; the unanswered ones are dropped (pages
/// get no answer, which they need none of).
pub fn clear_autofill_handler() {
  let api = api();
  if let Some(set) = api.set_autofill_handler {
    unsafe { set(api.backend_data, None, std::ptr::null_mut()) };
  }
  *store().lock().unwrap() = None;
}

/// Answers event `id` at most once: `{"kind":"offer","fields":[...],
/// "accounts":[{"id","label","site"?}],"generate":bool}` to `form-found` /
/// `focus`, `{"kind":"fill","values":{...}}` to a `key-icon` / `pick` whose
/// `userActivation` is true, `{"kind":"none"}` to any of the four.
pub fn autofill_respond(
  id: u64,
  answer_json: &str,
) -> Result<(), AutofillRespondError> {
  autofill_respond_with(api(), id, answer_json)
}

fn autofill_respond_with(
  api: &LaufeyBackendApi,
  id: u64,
  answer_json: &str,
) -> Result<(), AutofillRespondError> {
  let Ok(text) = CString::new(answer_json) else {
    return Err(AutofillRespondError::Invalid);
  };
  let Some(respond) = api.autofill_respond else {
    return Err(AutofillRespondError::Unsupported);
  };
  match unsafe { respond(api.backend_data, id, text.as_ptr()) } as u32 {
    ffi::LAUFEY_WEBVIEW_OK => Ok(()),
    ffi::LAUFEY_WEBVIEW_NOT_ALLOWED => Err(AutofillRespondError::Refused),
    _ => Err(AutofillRespondError::Invalid),
  }
}

#[cfg(test)]
mod tests {
  use super::*;

  #[test]
  fn events_are_read_from_the_document() {
    let json = "{\"id\":42,\"kind\":\"key-icon\",\"webviewId\":0}";
    assert_eq!(
      event_of(json.into()),
      Some(AutofillEvent {
        id: 42,
        kind: AutofillEventKind::KeyIcon,
        json: json.into()
      })
    );
    for (name, kind) in [
      ("form-found", AutofillEventKind::FormFound),
      ("focus", AutofillEventKind::Focus),
      ("pick", AutofillEventKind::Pick),
      ("submit", AutofillEventKind::Submit),
    ] {
      let json = format!("{{\"id\":7,\"kind\":\"{name}\"}}");
      assert_eq!(event_of(json).map(|e| e.kind), Some(kind));
    }
    assert_eq!(event_of("{\"id\":7,\"kind\":\"steal\"}".into()), None);
    assert_eq!(event_of("{\"id\":7}".into()), None);
    assert_eq!(event_of("{}".into()), None);
  }

  #[test]
  fn capabilities_map_to_the_header_bits() {
    let none: LaufeyBackendApi = unsafe { std::mem::zeroed() };
    assert_eq!(
      autofill_capabilities_with(&none),
      AutofillCapabilities::default()
    );
    assert!(!AutofillCapabilities::default().supported());
    let mac = AutofillCapabilities(
      ffi::LAUFEY_AUTOFILL_CAP_ISOLATED_WORLD
        | ffi::LAUFEY_AUTOFILL_CAP_SAME_ORIGIN_FRAMES
        | ffi::LAUFEY_AUTOFILL_CAP_CROSS_ORIGIN_FRAMES,
    );
    assert!(mac.supported() && mac.isolated_world() && !mac.main_world());
    assert!(mac.same_origin_frames() && mac.cross_origin_frames());
    let main = AutofillCapabilities(ffi::LAUFEY_AUTOFILL_CAP_MAIN_WORLD);
    assert!(main.supported() && !main.isolated_world());
  }

  unsafe extern "C" fn fake_respond(
    _data: *mut c_void,
    id: u64,
    _json: *const c_char,
  ) -> i32 {
    match id {
      1 => ffi::LAUFEY_WEBVIEW_OK as i32,
      2 => ffi::LAUFEY_WEBVIEW_NOT_ALLOWED as i32,
      _ => ffi::LAUFEY_WEBVIEW_INVALID as i32,
    }
  }

  #[test]
  fn respond_maps_the_statuses() {
    let none: LaufeyBackendApi = unsafe { std::mem::zeroed() };
    assert_eq!(
      autofill_respond_with(&none, 1, "{\"kind\":\"none\"}"),
      Err(AutofillRespondError::Unsupported)
    );
    let mut api: LaufeyBackendApi = unsafe { std::mem::zeroed() };
    api.autofill_respond = Some(fake_respond);
    let none_answer = "{\"kind\":\"none\"}";
    assert_eq!(autofill_respond_with(&api, 1, none_answer), Ok(()));
    assert_eq!(
      autofill_respond_with(&api, 2, none_answer),
      Err(AutofillRespondError::Refused)
    );
    assert_eq!(
      autofill_respond_with(&api, 3, none_answer),
      Err(AutofillRespondError::Invalid)
    );
    assert_eq!(
      autofill_respond_with(&api, 1, "a\0b"),
      Err(AutofillRespondError::Invalid)
    );
  }
}

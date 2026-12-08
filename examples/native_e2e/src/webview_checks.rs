//! Child web views (API 58): part of the window-api battery.
//!
//! A loopback server serves two pages; a web view in the battery's window
//! loads them and must report its load / title / URL events, follow back /
//! forward, report its state, evaluate in an isolated world without the
//! page's bridge, capture, refuse non-http(s) URLs, hold at most
//! LAUFEY_WEBVIEW_MAX_PER_WINDOW views per window, and fire CLOSED once.
//! Where reported: zoom round trips, find reports a FIND_RESULT, and
//! open_devtools answers NOT_ALLOWED with the app's DevTools off (it is not
//! called with them on: it would open a window mid-battery; print never is).
//! A backend without web views (Winit) must say so and refuse to create one.
//! Evaluate also runs on a page whose CSP refuses eval; BLUR and hiding a
//! focused view hand the focus back with their FOCUS "reason"; "forwardKeys"
//! entries marked '!' are accepted where reported. On macOS CEF a click
//! into a view reaches its page and leaves the view's overlay window key,
//! and a key typed then reaches the view's page (input_reaches_view). On
//! macOS WKWebView a Cmd-click on a link raises NEW_WINDOW with a tab
//! disposition and loads nothing (modifier_click_new_window). On macOS
//! (WKWebView, CEF) a click that runs window.open() under "allowPopups":
//! "window" opens a new window with the popup's view (popup_window_opens).

use std::io::{BufRead, BufReader, Write};
use std::net::TcpListener;
use std::sync::{Arc, Mutex};
use std::time::Duration;

use laufey::{
  CaptureFormat, WebViewBounds, WebViewError, WebViewEvent, WebViewEventKind,
  WebViewOptions, Window,
};

use crate::{check, na};

const PAGE_A: &str = "<!doctype html><title>webview-a</title>\
<script>console.warn('webview-a says hi')</script>\
<a id=next href=\"/b\">next</a>";
const PAGE_B: &str = "<!doctype html><title>webview-b</title><p>b</p>";
// A text field filling the view; the page counts its mouse-downs and -ups in
// a data attribute (evaluate runs in an isolated world: the page's globals
// are not visible there, its DOM is).
const PAGE_INPUT: &str = "<!doctype html><title>webview-input</title>\
<body style=\"margin:0\"><input id=t style=\"box-sizing:border-box;\
width:100%;height:100vh;font-size:40px\"><script>\
const g={mousedown:0,mouseup:0};\
const put=()=>document.documentElement.dataset.got=JSON.stringify(g);\
addEventListener('mousedown',()=>{g.mousedown++;put()},true);\
addEventListener('mouseup',()=>{g.mouseup++;put()},true);put();</script>";
// A link to /b filling the view (modifier_click_new_window).
const PAGE_LINK: &str = "<!doctype html><title>webview-link</title>\
<body style=\"margin:0\"><a id=l href=\"/b\" style=\"display:block;\
width:100%;height:100vh\">b</a>";
// A link filling the view whose click opens /b with window.open() and
// window features (popup_window_opens).
const PAGE_OPENER: &str = "<!doctype html><title>webview-opener</title>\
<body style=\"margin:0\"><a id=l href=\"/b\" style=\"display:block;\
width:100%;height:100vh\" onclick=\"window.open('/b','p',\
'width=420,height=300');return false\">open</a>";
// Served with a CSP that refuses eval (and every script).
const PAGE_CSP: &str = "<!doctype html><title>webview-csp</title><p>csp</p>";
const CSP_HEADER: &str =
  "Content-Security-Policy: default-src 'none'; script-src 'none'\r\n";

pub(crate) fn serve() -> Option<String> {
  let listener = TcpListener::bind("127.0.0.1:0").ok()?;
  let port = listener.local_addr().ok()?.port();
  std::thread::spawn(move || {
    for stream in listener.incoming().flatten() {
      std::thread::spawn(move || {
        let mut reader = BufReader::new(match stream.try_clone() {
          Ok(s) => s,
          Err(_) => return,
        });
        let mut line = String::new();
        if reader.read_line(&mut line).is_err() {
          return;
        }
        loop {
          let mut h = String::new();
          match reader.read_line(&mut h) {
            Ok(0) | Err(_) => break,
            Ok(_) if h == "\r\n" || h == "\n" => break,
            Ok(_) => {}
          }
        }
        let path = line.split_whitespace().nth(1).unwrap_or("/");
        let (body, extra) = if path.starts_with("/b") {
          (PAGE_B, "")
        } else if path.starts_with("/input") {
          (PAGE_INPUT, "")
        } else if path.starts_with("/link") {
          (PAGE_LINK, "")
        } else if path.starts_with("/opener") {
          (PAGE_OPENER, "")
        } else if path.starts_with("/csp") {
          (PAGE_CSP, CSP_HEADER)
        } else {
          (PAGE_A, "")
        };
        let response = format!(
          "HTTP/1.1 200 OK\r\nContent-Type: text/html; charset=utf-8\r\nContent-Length: {}\r\n{extra}Connection: close\r\n\r\n{body}",
          body.len()
        );
        let mut out = stream;
        let _ = out.write_all(response.as_bytes());
      });
    }
  });
  Some(format!("http://127.0.0.1:{port}"))
}

pub(crate) type Events = Arc<Mutex<Vec<WebViewEvent>>>;

pub(crate) fn recorder(
) -> (Events, impl Fn(WebViewEvent) + Send + Sync + 'static) {
  let events: Events = Arc::new(Mutex::new(Vec::new()));
  let sink = events.clone();
  (events, move |e| sink.lock().unwrap().push(e))
}

/// Waits (up to `secs`) for an event of `kind` whose detail contains
/// `needle`.
pub(crate) async fn saw(
  events: &Events,
  kind: WebViewEventKind,
  needle: &str,
  secs: u64,
) -> bool {
  for _ in 0..secs * 20 {
    if events
      .lock()
      .unwrap()
      .iter()
      .any(|e| e.kind == kind && e.detail_json.contains(needle))
    {
      return true;
    }
    tokio::time::sleep(Duration::from_millis(50)).await;
  }
  false
}

/// Waits (up to `secs`) for a FIND_RESULT whose `matches` passes `pred`.
async fn saw_find(events: &Events, pred: fn(u64) -> bool, secs: u64) -> bool {
  for _ in 0..secs * 20 {
    if events.lock().unwrap().iter().any(|e| {
      e.kind == WebViewEventKind::FindResult
        && e
          .detail_json
          .split("\"matches\":")
          .nth(1)
          .and_then(|t| t.split(',').next())
          .and_then(|t| t.parse::<u64>().ok())
          .is_some_and(pred)
    }) {
      return true;
    }
    tokio::time::sleep(Duration::from_millis(50)).await;
  }
  false
}

pub(crate) fn count(events: &Events, kind: WebViewEventKind) -> usize {
  events
    .lock()
    .unwrap()
    .iter()
    .filter(|e| e.kind == kind)
    .count()
}

pub(crate) async fn evaluate(
  view: laufey::WebView,
  script: &str,
) -> Result<String, laufey::WebViewFailure> {
  let (tx, rx) = tokio::sync::oneshot::channel();
  view.evaluate(script, move |r| {
    let _ = tx.send(r);
  });
  match tokio::time::timeout(Duration::from_secs(20), rx).await {
    Ok(Ok(r)) => r,
    _ => Err(laufey::WebViewFailure {
      code: "timeout",
      message: "no answer".into(),
    }),
  }
}

pub(crate) fn bounds(x: f64, y: f64, w: f64, h: f64) -> WebViewBounds {
  WebViewBounds {
    x,
    y,
    width: w,
    height: h,
  }
}

pub async fn run(w: &Window) {
  let caps = laufey::webview_capabilities();
  eprintln!("[e2e] webview capabilities = {:#x}", caps.0);
  if !caps.supported() {
    na("child web views (not supported by this backend)");
    let refused = laufey::create_webview(
      w.id(),
      &WebViewOptions {
        url: "https://example.com/".into(),
        ..Default::default()
      },
      |_| {},
    );
    check(
      "create_webview is refused as unsupported where not reported",
      refused == Err(WebViewError::Unsupported),
    );
    return;
  }
  check("web views name their engine", caps.engine().is_some());
  let Some(base) = serve() else {
    check("web view checks: a loopback server", false);
    return;
  };

  // Refusals before anything loads.
  let bad = |url: &str| WebViewOptions {
    url: url.into(),
    bounds: bounds(0.0, 0.0, 10.0, 10.0),
    ..Default::default()
  };
  for url in [
    "file:///etc/hosts",
    "data:text/html,x",
    "javascript:1",
    "about:blank",
  ] {
    check(
      &format!("create_webview refuses {url}"),
      laufey::create_webview(w.id(), &bad(url), |_| {})
        == Err(WebViewError::NotAllowedUrl),
    );
  }
  check(
    "create_webview refuses a bad partition as invalid",
    laufey::create_webview(
      w.id(),
      &WebViewOptions {
        partition: Some("../app".into()),
        ..bad("https://example.com/")
      },
      |_| {},
    ) == Err(WebViewError::Invalid),
  );
  check(
    "create_webview refuses an unknown window",
    laufey::create_webview(999_999, &bad("https://example.com/"), |_| {})
      == Err(WebViewError::NoWindow),
  );

  // A view that loads page A, then B.
  let (events, sink) = recorder();
  let created = laufey::create_webview(
    w.id(),
    &WebViewOptions {
      url: format!("{base}/a"),
      bounds: bounds(20.0, 30.0, 300.0, 200.0),
      partition: Some("ephemeral:e2e".into()),
      ..Default::default()
    },
    sink,
  );
  let Ok(view) = created else {
    check(&format!("create_webview succeeds ({created:?})"), false);
    return;
  };
  check(
    "a web view reports loading, then complete",
    saw(&events, WebViewEventKind::Load, "\"loading\"", 20).await
      && saw(&events, WebViewEventKind::Load, "\"complete\"", 20).await,
  );
  check(
    "a web view reports its page's title",
    saw(&events, WebViewEventKind::Title, "webview-a", 20).await,
  );
  check(
    "a web view reports its URL (no history yet)",
    saw(&events, WebViewEventKind::Url, "\"canGoBack\":false", 20).await,
  );
  check(
    "a web view reports its page's console",
    saw(&events, WebViewEventKind::Console, "webview-a says hi", 20).await,
  );
  let state = view.state().unwrap_or_default();
  check(
    "webview_state reports url, title, bounds and visibility",
    state.contains(&format!("\"url\":\"{base}/a\""))
      && state.contains("\"title\":\"webview-a\"")
      && state.contains(
        "\"bounds\":{\"x\":20,\"y\":30,\"width\":300,\"height\":200}",
      )
      && state.contains("\"visible\":true"),
  );

  check(
    "navigate to page B",
    view.navigate(&format!("{base}/b")).is_ok(),
  );
  check(
    "after a navigation the URL event can go back",
    saw(&events, WebViewEventKind::Url, "\"canGoBack\":true", 20).await
      && saw(&events, WebViewEventKind::Title, "webview-b", 20).await,
  );
  check("back()", view.back());
  check(
    "back() returns to page A",
    saw(&events, WebViewEventKind::Url, "\"canGoForward\":true", 20).await,
  );
  check(
    "navigate refuses non-http(s)",
    view.navigate("file:///etc/hosts") == Err(WebViewError::NotAllowedUrl)
      && view.navigate("javascript:alert(1)")
        == Err(WebViewError::NotAllowedUrl),
  );

  check(
    "set_bounds",
    view.set_bounds(bounds(10.0, 12.0, 240.0, 160.0)),
  );
  check("set_visible(false)", view.set_visible(false));
  let state = view.state().unwrap_or_default();
  check(
    "state follows set_bounds / set_visible",
    state
      .contains("\"bounds\":{\"x\":10,\"y\":12,\"width\":240,\"height\":160}")
      && state.contains("\"visible\":false"),
  );
  check(
    "set_bounds refuses a negative size",
    !view.set_bounds(bounds(0.0, 0.0, -1.0, 10.0)),
  );
  view.set_visible(true);

  if caps.evaluate() {
    tokio::time::sleep(Duration::from_millis(500)).await;
    let title = evaluate(view, "document.title").await;
    check(
      &format!("evaluate reads the DOM ({title:?})"),
      title.as_deref() == Ok("\"webview-a\""),
    );
    check(
      "evaluate returns JSON",
      evaluate(view, "1 + 1").await.as_deref() == Ok("2")
        && evaluate(view, "Promise.resolve({ a: [1, 'x'] })")
          .await
          .as_deref()
          == Ok("{\"a\":[1,\"x\"]}")
        && evaluate(view, "undefined").await.as_deref() == Ok("null"),
    );
    check(
      "evaluate reports a throw",
      evaluate(view, "throw new Error('boom')")
        .await
        .is_err_and(|f| f.code == "error" && f.message.contains("boom")),
    );
    check(
      "evaluate refuses a function as not serializable",
      evaluate(view, "() => 1")
        .await
        .is_err_and(|f| f.code == "not_serializable"),
    );
    // The page's own window bridge never reaches a web view.
    check(
      "a web view's page has no bridge",
      evaluate(
        view,
        "typeof globalThis.Laufey + ':' + typeof globalThis.Deno",
      )
      .await
      .as_deref()
        == Ok("\"undefined:undefined\""),
    );
  } else {
    na("evaluate (not supported by this backend)");
  }

  if caps.evaluate() {
    csp_evaluate(w, &base).await;
  }

  focus_reasons(view, &events, caps).await;

  input_reaches_view(w, &base, caps).await;
  modifier_click_new_window(w, &base, caps).await;
  popup_window_opens(w, &base, caps).await;

  if caps.capture() {
    let (tx, rx) = tokio::sync::oneshot::channel();
    view.capture(CaptureFormat::Png, 0, None, move |r| {
      let _ = tx.send(r);
    });
    let png = tokio::time::timeout(Duration::from_secs(20), rx).await;
    let ok = matches!(&png, Ok(Ok(Ok(bytes))) if bytes.starts_with(b"\x89PNG"));
    check("capture returns a PNG", ok);
    // Timing for the snapshot pattern (an <img> swapped in while HTML
    // covers the view): reported, not gated, as runners vary.
    for (label, format, scale) in [
      ("png device", CaptureFormat::Png, None),
      ("jpeg device", CaptureFormat::Jpeg, None),
      ("jpeg 1x", CaptureFormat::Jpeg, Some(1.0)),
      ("png 1x", CaptureFormat::Png, Some(1.0)),
    ] {
      let started = std::time::Instant::now();
      let (tx, rx) = tokio::sync::oneshot::channel();
      view.capture(format, 80, scale, move |r| {
        let _ = tx.send(r.map(|b| b.len()));
      });
      let got = tokio::time::timeout(Duration::from_secs(20), rx).await;
      eprintln!(
        "[e2e] INFO capture {label}: {:?} in {} ms",
        got.ok().and_then(|r| r.ok()),
        started.elapsed().as_millis()
      );
    }
  } else {
    na("capture (not supported by this backend)");
  }

  // Zoom, find, DevTools (API 58, where reported).
  if caps.zoom() {
    check("set_zoom(1.5)", view.set_zoom(1.5));
    let zoom = view.zoom();
    check(
      &format!("zoom() reads set_zoom back ({zoom:?})"),
      zoom.is_some_and(|z| (z - 1.5).abs() < 0.01),
    );
    check(
      "set_zoom refuses a factor outside 0.25..5",
      !view.set_zoom(10.0) && !view.set_zoom(0.1) && !view.set_zoom(f64::NAN),
    );
    check("set_zoom(1)", view.set_zoom(1.0));
  } else {
    check(
      "zoom is refused where not reported",
      !view.set_zoom(1.5) && view.zoom().is_none(),
    );
  }
  if caps.find() {
    // Page A's text holds "next" (its link).
    check("find(\"next\")", view.find("next", true, false));
    check(
      "find reports a FIND_RESULT with a match on page A",
      saw_find(&events, |m| m >= 1, 20).await,
    );
    check(
      "find reports no match for text page A lacks",
      view.find("zq-not-on-the-page", true, false)
        && saw_find(&events, |m| m == 0, 20).await,
    );
    check("stop_find()", view.stop_find());
  } else {
    check(
      "find is refused where not reported",
      !view.find("next", true, false),
    );
  }
  if caps.devtools() {
    if laufey::devtools_enabled() {
      na("web view open_devtools (would open a window mid-battery)");
    } else {
      check(
        "open_devtools is NOT_ALLOWED with the app's DevTools off",
        view.open_devtools() == Err(WebViewError::NotAllowed),
      );
    }
  } else {
    check(
      "open_devtools is refused where not reported",
      view.open_devtools().is_err(),
    );
  }

  // contextMenu / clipboard options are accepted (and checked).
  for (label, options) in [
    (
      "contextMenu \"app\" with the clipboard options",
      WebViewOptions {
        context_menu: Some("app".into()),
        clipboard_read: Some(true),
        clipboard_write: Some(false),
        ..bad(&format!("{base}/b"))
      },
    ),
    (
      "contextMenu \"native\"",
      WebViewOptions {
        context_menu: Some("native".into()),
        ..bad(&format!("{base}/b"))
      },
    ),
  ] {
    let created = laufey::create_webview(w.id(), &options, |_| {});
    check(
      &format!("create_webview accepts {label} ({created:?})"),
      created.is_ok(),
    );
    if let Ok(v) = created {
      v.close();
    }
  }
  check(
    "create_webview refuses an unknown contextMenu",
    laufey::create_webview(
      w.id(),
      &WebViewOptions {
        context_menu: Some("none".into()),
        ..bad(&format!("{base}/b"))
      },
      |_| {},
    ) == Err(WebViewError::Invalid),
  );

  // "forwardKeys" (the keys themselves need a real key press).
  let forward = laufey::create_webview(
    w.id(),
    &WebViewOptions {
      forward_keys: Some(vec!["CmdOrCtrl+1".into(), "Meta+Shift+L".into()]),
      ..bad(&format!("{base}/b"))
    },
    |_| {},
  );
  check(
    &format!("create_webview accepts forwardKeys ({forward:?})"),
    forward.is_ok(),
  );
  if let Ok(v) = forward {
    if caps.forward_keys() {
      check(
        "set_forward_keys replaces the keys",
        v.set_forward_keys(&["F5".to_string(), "Alt+Up".to_string()]),
      );
      check("set_forward_keys([]) clears them", v.set_forward_keys(&[]));
      check(
        "set_forward_keys refuses an invalid accelerator",
        !v.set_forward_keys(&["Ctrl+Nope".to_string()]),
      );
    } else {
      check(
        "set_forward_keys is refused where not reported",
        !v.set_forward_keys(&["F5".to_string()]),
      );
    }
    v.close();
  }
  if caps.forward_keys_before_menu() {
    let (_, sink) = recorder();
    let before = laufey::create_webview(
      w.id(),
      &WebViewOptions {
        forward_keys: Some(vec!["!CmdOrCtrl+W".into(), "F6".into()]),
        ..bad(&format!("{base}/b"))
      },
      sink,
    );
    check(
      &format!("create_webview accepts a '!' forwardKeys entry ({before:?})"),
      before.is_ok(),
    );
    if let Ok(v) = before {
      check(
        "set_forward_keys takes '!' entries and refuses a lone or doubled '!'",
        v.set_forward_keys(&["!F5".to_string(), "Alt+Up".to_string()])
          && !v.set_forward_keys(&["!".to_string()])
          && !v.set_forward_keys(&["!!F5".to_string()]),
      );
      v.close();
    }
  } else {
    na("forwardKeys before the app menu (not reported by this backend)");
  }
  check(
    "create_webview refuses an invalid forwardKeys entry",
    laufey::create_webview(
      w.id(),
      &WebViewOptions {
        forward_keys: Some(vec!["Ctrl+A+B".into()]),
        ..bad(&format!("{base}/b"))
      },
      |_| {},
    ) == Err(WebViewError::Invalid),
  );

  // Stacking among the window's views.
  {
    let (_, sink) = recorder();
    if let Ok(top) = laufey::create_webview(
      w.id(),
      &WebViewOptions {
        url: format!("{base}/b"),
        bounds: bounds(40.0, 40.0, 100.0, 100.0),
        partition: Some("ephemeral:e2e".into()),
        ..Default::default()
      },
      sink,
    ) {
      let z = |v: laufey::WebView| {
        v.state()
          .and_then(|s| {
            s.split("\"zOrder\":")
              .nth(1)
              .map(|t| t.trim_end_matches('}').to_string())
          })
          .and_then(|t| t.parse::<i32>().ok())
      };
      check(
        "a new web view starts above the window's others",
        z(top).unwrap_or(i32::MIN) > z(view).unwrap_or(i32::MAX),
      );
      if caps.z_order() {
        check("raise()", view.raise());
        check(
          "raise() puts a view above the others",
          z(view).unwrap_or(i32::MIN) > z(top).unwrap_or(i32::MAX),
        );
        check("lower()", view.lower());
        check(
          "lower() puts it below",
          z(view).unwrap_or(i32::MAX) < z(top).unwrap_or(i32::MIN),
        );
        check("set_z_order(7)", view.set_z_order(7) && z(view) == Some(7));
      } else {
        check(
          "stacking is refused where not reported",
          !view.raise() && !view.lower() && !view.set_z_order(1),
        );
      }
      top.close();
    }
  }

  // The per-window limit.
  let mut extra = Vec::new();
  let mut limited = false;
  for _ in 0..40 {
    match laufey::create_webview(
      w.id(),
      &WebViewOptions {
        url: format!("{base}/b"),
        bounds: bounds(0.0, 0.0, 1.0, 1.0),
        visible: Some(false),
        partition: Some("ephemeral:limit".into()),
        ..Default::default()
      },
      |_| {},
    ) {
      Ok(v) => extra.push(v),
      Err(WebViewError::Limit) => {
        limited = true;
        break;
      }
      Err(_) => break,
    }
  }
  check(
    "a window holds at most LAUFEY_WEBVIEW_MAX_PER_WINDOW web views",
    limited && extra.len() + 1 == 32,
  );
  for v in extra {
    v.close();
  }

  // Close: CLOSED exactly once, then every call is refused.
  check("close()", view.close());
  check(
    "CLOSED fires",
    saw(&events, WebViewEventKind::Closed, "{}", 10).await,
  );
  tokio::time::sleep(Duration::from_millis(300)).await;
  check(
    "CLOSED fires exactly once and last",
    count(&events, WebViewEventKind::Closed) == 1
      && events.lock().unwrap().last().map(|e| e.kind)
        == Some(WebViewEventKind::Closed),
  );
  check(
    "a closed web view refuses calls",
    !view.close()
      && view.state().is_none()
      && view.navigate(&format!("{base}/a")) == Err(WebViewError::Closed)
      && !view.set_visible(true),
  );

  // A window's views close with it.
  let w2 = Window::new(320, 240).title("native-e2e-webview-owner");
  w2.show();
  tokio::time::sleep(Duration::from_millis(500)).await;
  let (owned_events, owned_sink) = recorder();
  if let Ok(_owned) = laufey::create_webview(
    w2.id(),
    &WebViewOptions {
      url: format!("{base}/b"),
      bounds: bounds(0.0, 0.0, 100.0, 100.0),
      ..Default::default()
    },
    owned_sink,
  ) {
    tokio::time::sleep(Duration::from_millis(500)).await;
    w2.close();
    check(
      "closing a window closes its web views",
      saw(&owned_events, WebViewEventKind::Closed, "{}", 15).await,
    );
  } else {
    check("a second window's web view", false);
    w2.close();
  }
}

/// A page whose CSP refuses eval: evaluate still runs (in its isolated
/// world), reads the DOM and returns JSON.
async fn csp_evaluate(w: &Window, base: &str) {
  let (events, sink) = recorder();
  let Ok(view) = laufey::create_webview(
    w.id(),
    &WebViewOptions {
      url: format!("{base}/csp"),
      bounds: bounds(20.0, 30.0, 200.0, 120.0),
      partition: Some("ephemeral:e2e-csp".into()),
      ..Default::default()
    },
    sink,
  ) else {
    check("a web view for the CSP evaluate check", false);
    return;
  };
  check(
    "the CSP page loads",
    saw(&events, WebViewEventKind::Load, "\"complete\"", 20).await,
  );
  let title = evaluate(view, "document.title").await;
  check(
    &format!("evaluate runs under a CSP that refuses eval ({title:?})"),
    title.as_deref() == Ok("\"webview-csp\""),
  );
  check(
    "evaluate returns JSON under that CSP",
    evaluate(view, "({ n: 1 + 2, s: [true, null] })")
      .await
      .as_deref()
      == Ok("{\"n\":3,\"s\":[true,null]}")
      && evaluate(view, "undefined").await.as_deref() == Ok("null"),
  );
  check(
    "evaluate reports a throw under that CSP",
    evaluate(view, "throw new Error('csp-boom')")
      .await
      .is_err_and(|f| f.code == "error" && f.message.contains("csp-boom")),
  );
  check(
    "evaluate under that CSP still has no page bridge",
    evaluate(view, "typeof globalThis.Laufey").await.as_deref()
      == Ok("\"undefined\""),
  );
  // A promise is awaited where the engine's evaluate does (CEF, WebView2);
  // WebKit's own evaluate returns the completion value as it is.
  eprintln!(
    "[e2e] INFO evaluate of a promise under a CSP: {:?}",
    evaluate(view, "Promise.resolve(7)").await
  );
  view.close();
}

/// BLUR and hiding a focused view: FOCUS false with "reason" "blur" /
/// "hidden". Needs the view to take the focus (a window that can be key).
async fn focus_reasons(
  view: laufey::WebView,
  events: &Events,
  caps: laufey::WebViewCapabilities,
) {
  if !caps.blur() {
    check("blur() is refused where not reported", !view.blur());
    return;
  }
  check("blur() without the focus is a no-op", view.blur());
  let before = count(events, WebViewEventKind::FocusChange);
  if !view.focus()
    || !saw(events, WebViewEventKind::FocusChange, "\"focused\":true", 5).await
  {
    na("focus reasons (the view never took the keyboard focus here)");
    return;
  }
  check("blur()", view.blur());
  check(
    "blur() reports FOCUS false with reason \"blur\"",
    saw(
      events,
      WebViewEventKind::FocusChange,
      "\"reason\":\"blur\"",
      5,
    )
    .await,
  );
  // The view takes the focus back before it is hidden, or there is no focus
  // for hiding to take (on a CI runner another program can hold the
  // foreground by then).
  let mark = events.lock().unwrap().len();
  view.focus();
  let mut refocused = false;
  for _ in 0..100 {
    refocused = events.lock().unwrap()[mark..].iter().any(|e| {
      e.kind == WebViewEventKind::FocusChange
        && e.detail_json.contains("\"focused\":true")
    });
    if refocused {
      break;
    }
    tokio::time::sleep(Duration::from_millis(50)).await;
  }
  if !refocused {
    na("hiding a focused view (the view didn't take the focus back here)");
    return;
  }
  check(
    "set_visible(false) on a focused view",
    view.set_visible(false),
  );
  check(
    "hiding a focused view reports FOCUS false with reason \"hidden\"",
    saw(
      events,
      WebViewEventKind::FocusChange,
      "\"reason\":\"hidden\"",
      5,
    )
    .await,
  );
  view.set_visible(true);
  eprintln!(
    "[e2e] INFO focus events in the focus checks: {}",
    count(events, WebViewEventKind::FocusChange) - before
  );
}

/// macOS CEF: a click into a web view reaches its page and leaves the view's
/// overlay window key, and a key typed then reaches the page, never the
/// window's own page. Chromium 158 turned on MacActivateWidgetOnFocusRequest,
/// which gave the key window back to the laufey window as soon as the
/// overlay became key: AppKit then took the mouse-down as the click that
/// activates the overlay (the page saw no mousedown / mouseup) and the keys
/// went to the window (laufey_cef_network_quiet.h, CefHostDisabledFeatures).
/// Input goes through -[NSApplication sendEvent:] (no Post Event permission
/// needed) to the window the window server would pick at the point.
#[cfg(target_os = "macos")]
async fn input_reaches_view(
  w: &Window,
  base: &str,
  caps: laufey::WebViewCapabilities,
) {
  use crate::overlay_checks::mac;
  if caps.engine() != Some(laufey::WebViewEngine::Cef) || !caps.evaluate() {
    na("input into a web view (macOS CEF with evaluate only)");
    return;
  }
  let (events, sink) = recorder();
  let (bx, by, bw, bh) = (40.0, 50.0, 320.0, 120.0);
  let Ok(view) = laufey::create_webview(
    w.id(),
    &WebViewOptions {
      url: format!("{base}/input"),
      bounds: bounds(bx, by, bw, bh),
      partition: Some("ephemeral:e2e-input".into()),
      ..Default::default()
    },
    sink,
  ) else {
    check("input into a web view: create_webview", false);
    return;
  };
  if !saw(&events, WebViewEventKind::Load, "\"complete\"", 20).await {
    check("input into a web view: its page loads", false);
    view.close();
    return;
  }
  // The window in front and the app active, as a person clicking it.
  w.focus();
  for _ in 0..40 {
    if mac::app_active() {
      break;
    }
    tokio::time::sleep(Duration::from_millis(50)).await;
  }
  if !mac::app_active() {
    na("input into a web view (the app never became active here)");
    view.close();
    return;
  }
  tokio::time::sleep(Duration::from_millis(500)).await;
  let (ix, iy) = w.get_inner_position();
  let (sx, sy) = (ix as f64 + bx + bw / 2.0, iy as f64 + by + bh / 2.0);
  let clicked =
    laufey::spawn_on_ui_thread(move || mac::click_at_screen(sx, sy))
      .await
      .ok()
      .flatten();
  let Some(click) = clicked else {
    na("input into a web view (another app's window covers it)");
    view.close();
    return;
  };
  eprintln!("[e2e] INFO click into a web view: {click:?}");
  check(
    "macOS CEF: a web view is drawn in an overlay window of its own",
    click.child_window,
  );
  tokio::time::sleep(Duration::from_millis(500)).await;
  let key_later =
    laufey::spawn_on_ui_thread(move || mac::key_at_screen(sx, sy))
      .await
      .unwrap_or(false);
  check(
    "a click into a web view leaves its overlay window key (the laufey \
window never takes it back)",
    click.key_before_click && click.key_after_click && key_later,
  );
  let got = evaluate(view, "document.documentElement.dataset.got || ''")
    .await
    .unwrap_or_default();
  eprintln!("[e2e] INFO the web view's page counted {got}");
  check(
    "a click into a web view reaches its page (mousedown and mouseup)",
    got.contains("mousedown\\\":1") && got.contains("mouseup\\\":1"),
  );
  // The click focused the text field; type "k" (kVK_ANSI_K).
  let typed = laufey::spawn_on_ui_thread(|| mac::type_key(c"k", 40))
    .await
    .unwrap_or(false);
  tokio::time::sleep(Duration::from_millis(500)).await;
  let value = evaluate(view, "document.getElementById('t').value")
    .await
    .unwrap_or_default();
  eprintln!("[e2e] INFO the web view's text field holds {value}");
  check(
    "a key typed after a click into a web view reaches its page",
    typed && value == "\"k\"",
  );
  // Give the keyboard back to the window's page for the checks after this.
  view.blur();
  view.close();
}

#[cfg(not(target_os = "macos"))]
async fn input_reaches_view(
  _w: &Window,
  _base: &str,
  _caps: laufey::WebViewCapabilities,
) {
  na("input into a web view (a macOS CEF check)");
}

/// macOS WKWebView: a link clicked with Cmd held loads nothing in the view
/// and raises NEW_WINDOW "background-tab" ("foreground-tab" with Shift too),
/// under the default "allowPopups" ("same-view"). The click goes through
/// -[NSApplication sendEvent:] with the modifier flags set, as in
/// input_reaches_view.
#[cfg(target_os = "macos")]
async fn modifier_click_new_window(
  w: &Window,
  base: &str,
  caps: laufey::WebViewCapabilities,
) {
  use crate::overlay_checks::mac;
  const COMMAND: usize = 1 << 20;
  const SHIFT: usize = 1 << 17;
  if caps.engine() != Some(laufey::WebViewEngine::WkWebView) {
    na("a modifier click on a link in a web view (macOS WKWebView only)");
    return;
  }
  let (events, sink) = recorder();
  let (bx, by, bw, bh) = (40.0, 50.0, 320.0, 120.0);
  let Ok(view) = laufey::create_webview(
    w.id(),
    &WebViewOptions {
      url: format!("{base}/link"),
      bounds: bounds(bx, by, bw, bh),
      partition: Some("ephemeral:e2e-link".into()),
      ..Default::default()
    },
    sink,
  ) else {
    check("a modifier click on a link: create_webview", false);
    return;
  };
  if !saw(&events, WebViewEventKind::Load, "\"complete\"", 20).await {
    check("a modifier click on a link: its page loads", false);
    view.close();
    return;
  }
  w.focus();
  for _ in 0..40 {
    if mac::app_active() {
      break;
    }
    tokio::time::sleep(Duration::from_millis(50)).await;
  }
  if !mac::app_active() {
    na("a modifier click on a link (the app never became active here)");
    view.close();
    return;
  }
  tokio::time::sleep(Duration::from_millis(500)).await;
  let (ix, iy) = w.get_inner_position();
  let (sx, sy) = (ix as f64 + bx + bw / 2.0, iy as f64 + by + bh / 2.0);
  for (flags, keys, disposition) in [
    (COMMAND, "Cmd", "background-tab"),
    (COMMAND | SHIFT, "Cmd+Shift", "foreground-tab"),
  ] {
    let clicked = laufey::spawn_on_ui_thread(move || {
      mac::click_at_screen_with(sx, sy, flags)
    })
    .await
    .ok()
    .flatten();
    if clicked.is_none() {
      na("a modifier click on a link (another app's window covers it)");
      view.close();
      return;
    }
    let needle = format!("\"disposition\":\"{disposition}\"");
    check(
      &format!("a {keys}-click on a link raises NEW_WINDOW \"{disposition}\""),
      saw(&events, WebViewEventKind::NewWindow, &needle, 5).await,
    );
  }
  tokio::time::sleep(Duration::from_millis(500)).await;
  let loaded_b = events.lock().unwrap().iter().any(|e| {
    e.kind == WebViewEventKind::Load && e.detail_json.contains("/b\"")
  });
  check(
    "a link clicked with Cmd held loads nothing in the view",
    !loaded_b,
  );
  check(
    "a modifier click's NEW_WINDOW carries the link's URL",
    saw(&events, WebViewEventKind::NewWindow, "/b\"", 1).await,
  );
  view.close();
}

#[cfg(not(target_os = "macos"))]
async fn modifier_click_new_window(
  _w: &Window,
  _base: &str,
  _caps: laufey::WebViewCapabilities,
) {
  na("a modifier click on a link in a web view (a macOS WKWebView check)");
}

/// The number after `"key":` in a JSON object, or 0.
#[cfg(target_os = "macos")]
fn json_u32(detail: &str, key: &str) -> u32 {
  detail
    .split(&format!("\"{key}\":"))
    .nth(1)
    .and_then(|t| {
      t.split(|c: char| !c.is_ascii_digit())
        .next()
        .and_then(|n| n.parse().ok())
    })
    .unwrap_or(0)
}

/// macOS (WKWebView, CEF): under "allowPopups": "window" a click that runs
/// window.open('/b', 'p', 'width=420,height=300') opens a new window: the
/// opener's NEW_WINDOW "popup-window" names it and the popup's view, whose
/// events (its LOAD of /b) come through the opener's sink; the window has
/// the features' size; the popup's page has window.opener; webview_close on
/// the popup's view sends its CLOSED ({"openerId"}) through the same sink.
#[cfg(target_os = "macos")]
async fn popup_window_opens(
  w: &Window,
  base: &str,
  caps: laufey::WebViewCapabilities,
) {
  use crate::overlay_checks::mac;
  if !caps.popup_windows() {
    na("a popup in a window of its own (no LAUFEY_WEBVIEW_CAP_POPUP_WINDOWS)");
    return;
  }
  let (events, sink) = recorder();
  let (bx, by, bw, bh) = (40.0, 50.0, 320.0, 120.0);
  let Ok(view) = laufey::create_webview(
    w.id(),
    &WebViewOptions {
      url: format!("{base}/opener"),
      bounds: bounds(bx, by, bw, bh),
      partition: Some("ephemeral:e2e-popup".into()),
      allow_popups: Some("window".into()),
      ..Default::default()
    },
    sink,
  ) else {
    check("a popup window: create_webview", false);
    return;
  };
  if !saw(&events, WebViewEventKind::Load, "\"complete\"", 20).await {
    check("a popup window: the opener's page loads", false);
    view.close();
    return;
  }
  w.focus();
  for _ in 0..40 {
    if mac::app_active() {
      break;
    }
    tokio::time::sleep(Duration::from_millis(50)).await;
  }
  if !mac::app_active() {
    na("a popup window (the app never became active here)");
    view.close();
    return;
  }
  tokio::time::sleep(Duration::from_millis(500)).await;
  let (ix, iy) = w.get_inner_position();
  let (sx, sy) = (ix as f64 + bx + bw / 2.0, iy as f64 + by + bh / 2.0);
  let clicked =
    laufey::spawn_on_ui_thread(move || mac::click_at_screen(sx, sy))
      .await
      .ok()
      .flatten();
  if clicked.is_none() {
    na("a popup window (another app's window covers the view)");
    view.close();
    return;
  }
  let opened = saw(
    &events,
    WebViewEventKind::NewWindow,
    "\"disposition\":\"popup-window\"",
    10,
  )
  .await;
  check(
    "window.open() under \"window\" raises NEW_WINDOW \"popup-window\"",
    opened,
  );
  if !opened {
    view.close();
    return;
  }
  let detail = events
    .lock()
    .unwrap()
    .iter()
    .find(|e| {
      e.kind == WebViewEventKind::NewWindow
        && e.detail_json.contains("popup-window")
    })
    .map(|e| e.detail_json.clone())
    .unwrap_or_default();
  let (window_id, popup_id) = (
    json_u32(&detail, "windowId"),
    json_u32(&detail, "webviewId"),
  );
  check(
    "NEW_WINDOW \"popup-window\" names the window and the popup's view",
    window_id != 0 && popup_id != 0 && popup_id != view.id(),
  );
  // The popup's events come through the opener's sink, with its own id.
  let mut loaded = false;
  for _ in 0..200 {
    if events.lock().unwrap().iter().any(|e| {
      e.web_view_id == popup_id
        && e.kind == WebViewEventKind::Load
        && e.detail_json.contains("\"complete\"")
        && e.detail_json.contains("/b\"")
    }) {
      loaded = true;
      break;
    }
    tokio::time::sleep(Duration::from_millis(50)).await;
  }
  check(
    "the popup's view loads /b, reported through the opener",
    loaded,
  );
  let popup_window = Window::from_id(window_id);
  let (pw, ph) = popup_window.get_size();
  check(
    &format!("the popup's window has the features' size ({pw}x{ph})"),
    (pw - 420).abs() <= 2 && (ph - 300).abs() <= 2,
  );
  let popup = laufey::WebView::from_id(popup_id);
  if caps.evaluate() {
    check(
      "the popup's page keeps window.opener",
      evaluate(popup, "window.opener !== null").await.as_deref() == Ok("true"),
    );
  }
  // The opener loaded nothing itself.
  let opener_loaded_b = events.lock().unwrap().iter().any(|e| {
    e.web_view_id == view.id()
      && e.kind == WebViewEventKind::Load
      && e.detail_json.contains("/b\"")
  });
  check("the opener's own page stays where it was", !opener_loaded_b);
  check("webview_close closes the popup's view", popup.close());
  let mut closed = false;
  for _ in 0..100 {
    if events.lock().unwrap().iter().any(|e| {
      e.web_view_id == popup_id
        && e.kind == WebViewEventKind::Closed
        && e.detail_json.contains("\"openerId\"")
    }) {
      closed = true;
      break;
    }
    tokio::time::sleep(Duration::from_millis(50)).await;
  }
  check("the popup's CLOSED names its opener", closed);
  check(
    "the opener is still open after its popup closed",
    view.state().is_some(),
  );
  view.close();
}

#[cfg(not(target_os = "macos"))]
async fn popup_window_opens(
  _w: &Window,
  _base: &str,
  _caps: laufey::WebViewCapabilities,
) {
  na("a popup in a window of its own (a macOS check)");
}

/// LAUFEY_E2E_ONLY=devtools-off: with the app's DevTools off a web view's
/// open_devtools is NOT_ALLOWED (and nothing opens).
pub async fn devtools_off() {
  let caps = laufey::webview_capabilities();
  if !caps.devtools() {
    na("web view open_devtools (not supported by this backend)");
    return;
  }
  let Some(base) = serve() else {
    check("web view DevTools checks: a loopback server", false);
    return;
  };
  let w = Window::new(320, 240).title("native-e2e-webview-devtools-off");
  w.show();
  tokio::time::sleep(Duration::from_millis(500)).await;
  match laufey::create_webview(
    w.id(),
    &WebViewOptions {
      url: format!("{base}/a"),
      bounds: bounds(0.0, 0.0, 200.0, 150.0),
      partition: Some("ephemeral:e2e-devtools".into()),
      ..Default::default()
    },
    |_| {},
  ) {
    Ok(view) => {
      check(
        "a web view's open_devtools is NOT_ALLOWED under LAUFEY_INSPECTABLE=0",
        view.open_devtools() == Err(WebViewError::NotAllowed),
      );
      view.close();
    }
    Err(e) => {
      check(&format!("a web view for the DevTools check ({e:?})"), false)
    }
  }
  w.close();
}

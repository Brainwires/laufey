//! Clearing a web view partition's browsing data (API 65): part of the
//! window-api battery.
//!
//! A view in partition "e2e-clear" sets a cookie and a localStorage item;
//! webview_clear_data clears cookies, storage and cache; after a reload
//! each is gone, or the answer named its kind as unsupported (never a
//! silent success). Refusals (a bad partition, no kinds), a time-ranged
//! clear, an ephemeral partition and a persistent one with no view open, and
//! the default partition, answer as laufey.h says. A backend without the
//! capability must refuse the call as unsupported.

use std::time::{Duration, SystemTime};

use laufey::{
  ClearDataKinds, ClearDataOutcome, WebViewEventKind, WebViewFailure,
  WebViewOptions, Window,
};

use crate::webview_checks::{bounds, count, evaluate, recorder, saw, serve};
use crate::{check, na};

async fn clear(
  partition: Option<&str>,
  kinds: ClearDataKinds,
  since: Option<SystemTime>,
) -> Result<ClearDataOutcome, WebViewFailure> {
  let (tx, rx) = tokio::sync::oneshot::channel();
  laufey::webview_clear_data(partition, kinds, since, move |r| {
    let _ = tx.send(r);
  });
  match tokio::time::timeout(Duration::from_secs(30), rx).await {
    Ok(Ok(r)) => r,
    _ => Err(WebViewFailure {
      code: "timeout",
      message: "no answer".into(),
    }),
  }
}

pub async fn run(w: &Window) {
  let caps = laufey::webview_capabilities();
  if !caps.clear_data() {
    na("clearing web view data (not supported by this backend)");
    check(
      "webview_clear_data is refused as unsupported where not reported",
      clear(None, ClearDataKinds::ALL, None)
        .await
        .is_err_and(|f| f.code == "unsupported"),
    );
    return;
  }
  check(
    "webview_clear_data refuses a bad partition",
    clear(Some("../app"), ClearDataKinds::ALL, None)
      .await
      .is_err_and(|f| f.code == "invalid"),
  );
  check(
    "webview_clear_data refuses no kinds",
    clear(Some("e2e-clear"), ClearDataKinds::default(), None)
      .await
      .is_err_and(|f| f.code == "invalid"),
  );

  // Partitions with no view open: an ephemeral one holds nothing, a
  // persistent one is cleared where it is (on disk, or not there at all).
  let site =
    ClearDataKinds::COOKIES | ClearDataKinds::CACHE | ClearDataKinds::STORAGE;
  for partition in ["ephemeral:e2e-clear-none", "e2e-clear-unopened"] {
    let outcome = clear(Some(partition), ClearDataKinds::ALL, None).await;
    check(
      &format!(
        "a partition with no view open ({partition}) clears ({outcome:?})"
      ),
      outcome
        .as_ref()
        .is_ok_and(|o| o.unsupported.0 & site.0 == 0),
    );
  }
  let outcome = clear(None, ClearDataKinds::COOKIES, None).await;
  check(
    &format!("the default partition clears ({outcome:?})"),
    outcome.is_ok(),
  );

  if !caps.evaluate() {
    na("clearing a live partition's cookie and localStorage (no evaluate)");
    return;
  }
  let Some(base) = serve() else {
    check("clear-data checks: a loopback server", false);
    return;
  };
  let (events, sink) = recorder();
  let Ok(view) = laufey::create_webview(
    w.id(),
    &WebViewOptions {
      url: format!("{base}/a"),
      bounds: bounds(20.0, 30.0, 200.0, 120.0),
      partition: Some("e2e-clear".into()),
      ..Default::default()
    },
    sink,
  ) else {
    check("a web view in partition e2e-clear", false);
    return;
  };
  check(
    "the e2e-clear view loads",
    saw(&events, WebViewEventKind::Load, "\"complete\"", 20).await,
  );
  tokio::time::sleep(Duration::from_millis(300)).await;
  let set = evaluate(
    view,
    "document.cookie = 'laufey_clear=1; max-age=3600; path=/';\
     localStorage.setItem('laufey_clear', '1');\
     document.cookie.includes('laufey_clear=1') &&\
     localStorage.getItem('laufey_clear') === '1'",
  )
  .await;
  check(
    &format!("a cookie and a localStorage item are set ({set:?})"),
    set.as_deref() == Ok("true"),
  );

  let outcome = clear(Some("e2e-clear"), site, None).await;
  check(
    &format!("a live partition's data clears ({outcome:?})"),
    outcome.is_ok(),
  );
  let unsupported = outcome.map(|o| o.unsupported).unwrap_or_default();

  let loads = |events: &crate::webview_checks::Events| {
    events
      .lock()
      .unwrap()
      .iter()
      .filter(|e| {
        e.kind == WebViewEventKind::Load
          && e.detail_json.contains("\"complete\"")
      })
      .count()
  };
  let before = loads(&events);
  check("reload()", view.reload(false));
  let mut reloaded = false;
  for _ in 0..400 {
    if loads(&events) > before {
      reloaded = true;
      break;
    }
    tokio::time::sleep(Duration::from_millis(50)).await;
  }
  check("the view reloads after the clear", reloaded);
  tokio::time::sleep(Duration::from_millis(300)).await;
  let left = evaluate(
    view,
    "[document.cookie.includes('laufey_clear=1'),\
      localStorage.getItem('laufey_clear') !== null]",
  )
  .await;
  let (cookie_left, storage_left) = match left.as_deref() {
    Ok("[false,false]") => (false, false),
    Ok("[true,false]") => (true, false),
    Ok("[false,true]") => (false, true),
    _ => (true, true),
  };
  check(
    &format!(
      "the cookie is gone, or cookies were reported unsupported ({left:?}, \
       {unsupported:?})"
    ),
    !cookie_left || unsupported.contains(ClearDataKinds::COOKIES),
  );
  check(
    &format!(
      "the localStorage item is gone, or storage was reported unsupported \
       ({left:?}, {unsupported:?})"
    ),
    !storage_left || unsupported.contains(ClearDataKinds::STORAGE),
  );

  // A time range: cleared, or reported unsupported (CEF), never a failure.
  let hour_ago = SystemTime::now() - Duration::from_secs(3600);
  let outcome =
    clear(Some("e2e-clear"), ClearDataKinds::COOKIES, Some(hour_ago)).await;
  check(
    &format!("a time-ranged clear answers ({outcome:?})"),
    outcome.is_ok(),
  );

  check("close the e2e-clear view", view.close());
  check(
    "the e2e-clear view closes",
    saw(&events, WebViewEventKind::Closed, "{}", 10).await
      && count(&events, WebViewEventKind::Closed) == 1,
  );
  // Its partition, with no view open now.
  let outcome = clear(Some("e2e-clear"), site, None).await;
  check(
    &format!("a partition whose view closed clears ({outcome:?})"),
    outcome.is_ok(),
  );
}

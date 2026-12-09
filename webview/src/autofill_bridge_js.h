// Copyright 2026 Brainwires. All rights reserved. MIT license.
//
// The autofill hook's script (API 67; autofill_bridge_mac.mm,
// autofill_bridge_linux.cc). It runs in a script world of laufey's own
// (kAutofillWorld: a WKContentWorld, a WebKitGTK script world), in every
// frame, at document start, and the message handler it posts to is
// registered in that world only: page script runs in the page's world, where
// neither the handler nor this script's globals exist, so a page can neither
// forge an event nor read an offer or a fill. The bridges append the call:
// `(true);` where the engine names each message's frame (cross-origin frames
// run it too), `(false);` where it doesn't (the script returns at once in a
// frame with a cross-origin ancestor).
//
// What it does, all in its own world:
// - finds login forms: a group (a <form>, or the document for inputs outside
//   one) with a password field, or with a username field (autocomplete
//   username / email, or type=email) and a button near it; reports new or
//   changed ones as "form-found", debounced 250 ms after DOM changes. Ids
//   are its own ("m<n>" groups, "i<n>" fields), in a WeakMap, stable for the
//   element's life; no value is read for this;
// - reports a reported field's focus ("focus");
// - draws a key icon over the end of each offered field and, on its click,
//   a chooser of the offer's account labels (and "Suggest a strong password"
//   when the offer says generate), in a closed shadow root of an element of
//   its own; a click on the icon or an entry posts "key-icon" / "pick" with
//   userActivation: the event was trusted (event.isTrusted, which page
//   script can't forge) and, where the engine has navigator.userActivation,
//   the document has transient activation;
// - fills only from the reply to its own "key-icon" / "pick" whose
//   userActivation was true: the reply goes to this document only (WebKit
//   drops it once the document is gone), and each value goes into a field of
//   the event's form that is still in the document, with the native value
//   setter of this world's HTMLInputElement, then `input` and `change`
//   (bubbling), as typing would;
// - posts "submit" with the reported fields' values on a form's submit
//   event, or after a trusted click on a button of the form when, within
//   2 s, the form leaves the document or the page navigates (values read at
//   the click). Values are read nowhere else.
// Every DOM method used on a page node is this world's, captured at document
// start and called with Reflect.apply (a <form> or the document can shadow
// their own members by name).

#ifndef LAUFEY_AUTOFILL_BRIDGE_JS_H_
#define LAUFEY_AUTOFILL_BRIDGE_JS_H_

namespace laufey_autofill {

inline constexpr char kAutofillWorld[] = "laufey-autofill";
inline constexpr char kAutofillHandler[] = "laufeyAutofill";

// Two adjacent literals: MSVC refuses one past 16380 bytes.
inline constexpr char kAutofillJs[] =
    R"JS((function (crossOrigin) {
  'use strict';
  const handlers = window.webkit && window.webkit.messageHandlers;
  const handler = handlers && handlers.laufeyAutofill;
  if (!handler) return;
  const ORIGIN = String(self.origin);
  if (ORIGIN === 'null') return;
  // Every ancestor same-origin with this document? Reading a cross-origin
  // window's origin throws.
  let sameAncestors = true;
  try {
    for (let w = self; w !== w.parent; w = w.parent) {
      if (String(w.parent.origin) !== ORIGIN) { sameAncestors = false; break; }
    }
  } catch (e) { sameAncestors = false; }
  if (!sameAncestors && !crossOrigin) return;

  const apply = Reflect.apply;
  const desc = Object.getOwnPropertyDescriptor;
  const addEL = EventTarget.prototype.addEventListener;
  const dispatch = EventTarget.prototype.dispatchEvent;
  const qsa = Document.prototype.querySelectorAll;
  const createElement = Document.prototype.createElement;
  const createNS = Document.prototype.createElementNS;
  const docElement = desc(Document.prototype, 'documentElement').get;
  const connected = desc(Node.prototype, 'isConnected').get;
  const contains = Node.prototype.contains;
  const appendChild = Node.prototype.appendChild;
  const getAttr = Element.prototype.getAttribute;
  const closest = Element.prototype.closest;
  const querySel = Element.prototype.querySelector;
  const parentEl = desc(Node.prototype, 'parentElement').get;
  const rectOf = Element.prototype.getBoundingClientRect;
  const attachShadow = Element.prototype.attachShadow;
  const inputForm = desc(HTMLInputElement.prototype, 'form').get;
  const valueGet = desc(HTMLInputElement.prototype, 'value').get;
  const valueSet = desc(HTMLInputElement.prototype, 'value').set;
  const post = handler.postMessage.bind(handler);
  const stringify = JSON.stringify;
  const parse = JSON.parse;
  const doc = document;
  const encoder = new TextEncoder();
  const MAX_FORMS = 32, MAX_FIELDS = 64, MAX_VALUE = 4096;
  const on = (target, type, fn, opts) => apply(addEL, target, [type, fn, opts === undefined ? true : opts]);
  const isConn = (n) => !!n && apply(connected, n, []);
  const mk = (tag) => apply(createElement, doc, [tag]);
  const ref = typeof WeakRef === 'function'
    ? (n) => new WeakRef(n) : (n) => ({ deref: () => n });

  // --- Ids --------------------------------------------------------------
  const idOf = new WeakMap();
  const byId = new Map();
  let next = 0;
  function id(n, prefix) {
    let v = idOf.get(n);
    if (v === undefined) {
      v = prefix + (++next).toString(36);
      idOf.set(n, v);
      byId.set(v, ref(n));
    }
    return v;
  }
  function node(v) {
    const r = byId.get(v);
    const n = r && r.deref();
    if (!n) byId.delete(v);
    return n || null;
  }

  // --- The page -----------------------------------------------------------
  const SKIP = new Set(['hidden', 'submit', 'button', 'reset', 'image',
    'file', 'checkbox', 'radio', 'range', 'color', 'date', 'datetime-local',
    'month', 'week', 'time']);
  const fillable = (el) => el.localName === 'input' && !SKIP.has(el.type) && !el.disabled;
  const auto = (el) => String(apply(getAttr, el, ['autocomplete']) || '');
  const isUser = (el) => el.type === 'email' || /(^|\s)(username|email)(\s|$)/i.test(auto(el));
  const groupOf = (el) => apply(inputForm, el, []) || doc;
  const bytes = (s) => encoder.encode(s).length;
  function buttonNear(el) {
    for (let n = el, i = 0; n && i < 5; n = apply(parentEl, n, []), i++) {
      if (apply(querySel, n, ['button, input[type=submit], input[type=button], [role=button]'])) return true;
    }
    return false;
  }
  function describe(el) {
    const d = { id: id(el, 'i'), type: String(el.type), autocomplete: auto(el).slice(0, 85) };
    if (el.minLength >= 0) d.minLength = Math.min(el.minLength, 524288);
    if (el.maxLength >= 0) d.maxLength = Math.min(el.maxLength, 524288);
    const p = apply(getAttr, el, ['pattern']);
    if (p !== null) d.pattern = String(p).slice(0, 341);
    return d;
  }

  const groups = new Map();   // formId -> ref(group)
  const fieldsOf = new Map(); // formId -> [fieldId]
  const reported = new WeakMap(); // group -> what was reported
  function scan() {
    timer = 0;
    const byGroup = new Map();
    const inputs = apply(qsa, doc, ['input']);
    for (let i = 0; i < inputs.length && i < 2000; i++) {
      const el = inputs[i];
      if (!fillable(el)) continue;
      const g = groupOf(el);
      let list = byGroup.get(g);
      if (!list) byGroup.set(g, list = []);
      if (list.length < MAX_FIELDS) list.push(el);
    }
    const forms = [];
    for (const [g, list] of byGroup) {
      if (forms.length >= MAX_FORMS) break;
      let fields = list;
      if (!list.some((el) => el.type === 'password')) {
        fields = list.filter(isUser);
        if (!fields.length || !buttonNear(fields[0])) continue;
      }
      const formId = id(g, 'm');
      const d = fields.map(describe);
      groups.set(formId, ref(g));
      fieldsOf.set(formId, d.map((f) => f.id));
      const sig = stringify(d);
      if (reported.get(g) === sig) continue;
      reported.set(g, sig);
      forms.push({ formId, fields: d });
    }
    for (const [formId, r] of groups) {
      if (!isConn(r.deref())) { groups.delete(formId); fieldsOf.delete(formId); }
    }
    if (forms.length) {
      const ids = forms.map((f) => f.formId);
      send({ kind: 'form-found', forms }).then((a) => answer(a, ids, 'offer', false));
    }
    place();
  }
  let timer = 0;
  const schedule = () => { if (!timer) timer = setTimeout(scan, 250); };
  new MutationObserver(schedule).observe(doc, { childList: true, subtree: true,
    attributes: true, attributeFilter: ['type', 'autocomplete', 'form', 'disabled'] });
  on(self, 'DOMContentLoaded', schedule);
  schedule();

  function formIdOf(el) {
    const formId = idOf.get(groupOf(el));
    const f = formId && fieldsOf.get(formId);
    return f && f.includes(idOf.get(el)) ? formId : null;
  }

  // --- The handler --------------------------------------------------------
  function send(msg) {
    msg.origin = ORIGIN;
    msg.sameOriginWithAncestors = sameAncestors;
    let reply;
    try { reply = post(stringify(msg)); } catch (e) { return Promise.resolve(null); }
    return Promise.resolve(reply).then((v) => {
      if (typeof v !== 'string') return null;
      try { return parse(v); } catch (e) { return null; }
    }, () => null);
  }

  // Trusted input (event.isTrusted: never a page's synthetic event).
  let lastTrusted = 0;
  for (const t of ['pointerdown', 'mousedown', 'keydown', 'touchstart']) {
    on(self, t, (e) => { if (e.isTrusted) lastTrusted = Date.now(); });
  }
  const active = () => {
    const ua = navigator.userActivation;
    return ua ? ua.isActive === true : true;
  };
  const activated = (e) => !!e && e.isTrusted === true && active();
  const recently = () => Date.now() - lastTrusted < 1000 && active();

  const offers = new Map(); // fieldId -> { formId, accounts, generate }
  function answer(a, formIds, allowed, act) {
    if (!a || typeof a !== 'object' || String(self.origin) !== ORIGIN) return;
    if (a.kind === 'none') {
      for (const [f, o] of offers) if (formIds.includes(o.formId)) offers.delete(f);
      closeChooser();
      place();
    } else if (a.kind === 'offer' && allowed === 'offer' && Array.isArray(a.fields)) {
      const accounts = Array.isArray(a.accounts) ? a.accounts : [];
      for (const f of a.fields) {
        for (const formId of formIds) {
          const ids = fieldsOf.get(formId);
          if (ids && ids.includes(f)) offers.set(f, { formId, accounts, generate: a.generate === true });
        }
      }
      place();
    } else if (a.kind === 'fill' && allowed === 'fill' && act === true &&
               a.values && typeof a.values === 'object') {
      fill(formIds[0], a.values);
    }
  }
  function fill(formId, values) {
    const r = groups.get(formId);
    const g = r && r.deref();
    const ids = fieldsOf.get(formId);
    if (!g || !ids) return;
    for (const f of Object.keys(values)) {
      const el = node(f);
      const v = values[f];
      if (!el || typeof v !== 'string' || !ids.includes(f) || !isConn(el) ||
          groupOf(el) !== g || !fillable(el) || el.readOnly) continue;
      apply(valueSet, el, [v]);
      apply(dispatch, el, [new InputEvent('input', { bubbles: true, composed: true, inputType: 'insertReplacementText' })]);
      apply(dispatch, el, [new Event('change', { bubbles: true })]);
    }
  }
)JS"
    R"JS(
  on(self, 'focusin', (e) => {
    const el = e.target;
    if (!el || el.localName !== 'input' || !idOf.has(el)) return;
    const formId = formIdOf(el);
    if (!formId) return;
    send({ kind: 'focus', formId, fieldId: idOf.get(el) })
      .then((a) => answer(a, [formId], 'offer', false));
  });

  // --- Key icons and the chooser --------------------------------------------
  let host = null, root = null, chooser = null;
  const icons = new Map(); // fieldId -> button
  function css(el, s) { for (const k of Object.keys(s)) el.style.setProperty(k, s[k], 'important'); }
  function keySvg() {
    const NS = 'http://www.w3.org/2000/svg';
    const svg = apply(createNS, doc, [NS, 'svg']);
    svg.setAttribute('viewBox', '0 0 16 16');
    svg.setAttribute('width', '14');
    svg.setAttribute('height', '14');
    const path = apply(createNS, doc, [NS, 'path']);
    path.setAttribute('fill', 'currentColor');
    path.setAttribute('d', 'M10.5 1a4.5 4.5 0 0 0-4.27 5.92L1 12.15V15h3v-1.5h1.5V12H7l1.08-1.08A4.5 4.5 0 1 0 10.5 1zm1 2.5a1.5 1.5 0 1 1 0 3 1.5 1.5 0 0 1 0-3z');
    svg.appendChild(path);
    return svg;
  }
  function ensureHost() {
    if (!host) {
      host = mk('laufey-autofill');
      css(host, { all: 'initial', position: 'fixed', top: '0', left: '0', width: '0',
        height: '0', 'z-index': '2147483647', 'pointer-events': 'none', display: 'block' });
      root = apply(attachShadow, host, [{ mode: 'closed' }]);
    }
    const de = apply(docElement, doc, []);
    if (!isConn(host) && de) apply(appendChild, de, [host]);
  }
  function keyButton(f) {
    const b = mk('button');
    b.type = 'button';
    b.setAttribute('aria-label', 'Passwords');
    css(b, { all: 'initial', position: 'fixed', width: '20px', height: '20px',
      display: 'flex', 'align-items': 'center', 'justify-content': 'center',
      'border-radius': '4px', color: '#5f6368', background: 'transparent',
      cursor: 'pointer', 'pointer-events': 'auto' });
    b.appendChild(keySvg());
    b.addEventListener('mousedown', (e) => e.preventDefault());
    b.addEventListener('click', (e) => {
      e.preventDefault();
      e.stopPropagation();
      onKey(f, activated(e));
    });
    return b;
  }
  function place() {
    for (const [f, b] of icons) {
      const el = offers.has(f) ? node(f) : null;
      if (!el || !isConn(el)) { b.remove(); icons.delete(f); offers.delete(f); }
    }
    if (!offers.size) { if (host) host.remove(); closeChooser(); return; }
    ensureHost();
    for (const [f, o] of offers) {
      const el = node(f);
      if (!el || !isConn(el)) { offers.delete(f); continue; }
      let b = icons.get(f);
      if (!b) { b = keyButton(f); icons.set(f, b); root.appendChild(b); }
      const r = apply(rectOf, el, []);
      if (r.width < 40 || r.height < 14) { b.style.setProperty('display', 'none', 'important'); continue; }
      css(b, { display: 'flex', left: (r.right - 24) + 'px', top: (r.top + (r.height - 20) / 2) + 'px' });
    }
  }
  let frame = 0;
  const replace = () => { if (!frame) frame = requestAnimationFrame(() => { frame = 0; place(); }); };
  on(self, 'scroll', () => { closeChooser(); replace(); }, { capture: true, passive: true });
  on(self, 'resize', replace, { capture: true, passive: true });

  function closeChooser() { if (chooser) { chooser.remove(); chooser = null; } }
  function entry(label, formId, accountId) {
    const b = mk('button');
    b.type = 'button';
    b.textContent = label;
    css(b, { all: 'initial', display: 'block', width: '100%', 'box-sizing': 'border-box',
      padding: '6px 10px', font: 'inherit', color: 'inherit', cursor: 'pointer',
      'white-space': 'nowrap', overflow: 'hidden', 'text-overflow': 'ellipsis' });
    b.addEventListener('mouseenter', () => b.style.setProperty('background', 'rgba(127,127,127,.2)', 'important'));
    b.addEventListener('mouseleave', () => b.style.setProperty('background', 'transparent', 'important'));
    b.addEventListener('mousedown', (e) => e.preventDefault());
    b.addEventListener('click', (e) => {
      e.preventDefault();
      e.stopPropagation();
      const act = activated(e);
      closeChooser();
      send({ kind: 'pick', formId, accountId, userActivation: act })
        .then((a) => answer(a, [formId], 'fill', act));
    });
    return b;
  }
  function onKey(f, act) {
    const o = offers.get(f);
    if (!o) return;
    send({ kind: 'key-icon', formId: o.formId, fieldId: f, userActivation: act })
      .then((a) => answer(a, [o.formId], 'fill', act));
    closeChooser();
    const el = node(f);
    if (!el || (!o.accounts.length && !o.generate)) return;
    const r = apply(rectOf, el, []);
    chooser = mk('div');
    chooser.setAttribute('role', 'menu');
    const below = r.bottom + 2;
    css(chooser, { all: 'initial', position: 'fixed', display: 'block',
      left: Math.max(0, r.left) + 'px', top: below + 'px', 'min-width': '200px',
      'max-width': '320px', 'max-height': '240px', 'overflow-y': 'auto',
      background: 'Canvas', color: 'CanvasText', 'border-radius': '6px',
      border: '1px solid rgba(127,127,127,.5)', 'box-shadow': '0 4px 16px rgba(0,0,0,.25)',
      font: '13px system-ui, sans-serif', padding: '4px 0', 'pointer-events': 'auto' });
    for (const acc of o.accounts) {
      if (acc && typeof acc.label === 'string' && typeof acc.id === 'string') {
        chooser.appendChild(entry(acc.label, o.formId, acc.id));
      }
    }
    if (o.generate) chooser.appendChild(entry('Suggest a strong password', o.formId, 'generate'));
    root.appendChild(chooser);
  }
  on(self, 'mousedown', (e) => { if (chooser && e.target !== host) closeChooser(); });
  on(self, 'keydown', (e) => { if (chooser && e.key === 'Escape') closeChooser(); });

  // --- Submits ------------------------------------------------------------
  function values(formId) {
    const out = {};
    let n = 0;
    for (const f of fieldsOf.get(formId) || []) {
      const el = node(f);
      if (!el || n >= MAX_FIELDS) continue;
      const v = apply(valueGet, el, []);
      if (typeof v === 'string' && v && bytes(v) <= MAX_VALUE) { out[f] = v; n++; }
    }
    return out;
  }
  const submit = (formId, vals, act) => {
    if (Object.keys(vals).length) send({ kind: 'submit', formId, values: vals, userActivation: act });
  };
  let spa = null;
  function cancelSpa() { if (spa) { clearInterval(spa.timer); spa = null; } }
  function fire() { const s = spa; cancelSpa(); if (s) submit(s.formId, s.values, true); }
  on(self, 'submit', (e) => {
    const formId = idOf.get(e.target);
    if (!formId || !fieldsOf.has(formId)) return;
    if (spa && spa.formId === formId) cancelSpa();
    submit(formId, values(formId), e.isTrusted === true && recently());
  });
  // The SPA pattern: a trusted click on the form's button, then the form
  // leaves the document or the page navigates within 2 s.
  on(self, 'click', (e) => {
    if (!e.isTrusted || !active() || !e.target || e.target.nodeType !== 1) return;
    const btn = apply(closest, e.target, ['button, input[type=submit], input[type=button], [role=button]']);
    if (!btn) return;
    const own = btn.localName === 'button' || btn.localName === 'input' ? btn.form : null;
    for (const [formId, r] of groups) {
      const g = r.deref();
      if (!g) continue;
      const mine = g === doc ? !own : own === g && btn.type === 'submit';
      if (!mine || (g === doc && !apply(contains, doc, [btn]))) continue;
      cancelSpa();
      const vals = values(formId);
      if (!Object.keys(vals).length) return;
      const href = String(location.href);
      const started = Date.now();
      spa = { formId, values: vals, timer: setInterval(() => {
        const ids = fieldsOf.get(formId) || [];
        const gone = g === doc ? !ids.some((f) => isConn(node(f))) : !isConn(g);
        if (gone || String(location.href) !== href) fire();
        else if (Date.now() - started > 2000) cancelSpa();
      }, 100) };
      return;
    }
  });
  on(self, 'pagehide', fire);
}))JS";

}  // namespace laufey_autofill

#endif  // LAUFEY_AUTOFILL_BRIDGE_JS_H_

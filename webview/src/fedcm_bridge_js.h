// Copyright 2026 Brainwires. All rights reserved. MIT license.
//
// The two scripts of FedCM's browser role (fedcm_bridge_mac.mm on WKWebView,
// fedcm_bridge_linux.cc on WebKitGTK), both injected into the TOP frame only,
// at document start, before any page script runs:
//
// - kFedcmGlueJs runs in laufey's FedCM script world (kFedcmWorld), where
//   the message handler is registered: page script runs in the page's world
//   and can neither post to it nor reach the glue's globals. The glue
//   rebuilds every request ({"op","id","request"} only, as strings and a
//   number) and adds what the page must not be able to say: `self.origin`
//   and `navigator.userActivation.isActive`, both read in its own world at
//   the moment of the call. The backend still takes the origin from the
//   engine (laufey_fedcm.h's FedcmView::HandlePageMessage).
//
// - kFedcmShimJs runs in the page's world, only in a secure context. It
//   defines IdentityCredential and IdentityCredentialError, and makes
//   navigator.credentials.get({ identity }) a FedCM request; every other
//   get goes to the get that was there before, untouched. It talks to the
//   glue through a DOM element it never inserts into the document (the
//   WebAuthn bridge's channel, webauthn_bridge_js.h), exchanged at document
//   start when no page script can listen.
//
// Where navigator.credentials comes from:
// - the engine's own container (WKWebView): the shim wraps
//   CredentialsContainer.prototype.get;
// - none (WebKitGTK): the shim defines a replaceable one;
// - the WebAuthn bridge's (its shim defines a container that can't be
//   replaced): the two shims meet at document start, in either order, through
//   "laufey-webauthn-ready" / "laufey-fedcm-offer" on `document`; the
//   WebAuthn container's get then hands requests with `identity` and no
//   `publicKey` to this shim. Both listeners stay only until they are heard
//   once; an offer a page makes later can only handle that page's own calls.
//
// The wire (strings only cross the worlds): the shim sets the element's
// data-request to {"op":"get","id","request":"<JSON text>"} or
// {"op":"abort","id"} and fires "laufey-fedcm-request"; the glue posts it
// and puts a get's answer in data-response-<id>, firing
// "laufey-fedcm-response".

#ifndef LAUFEY_FEDCM_BRIDGE_JS_H_
#define LAUFEY_FEDCM_BRIDGE_JS_H_

namespace laufey_fedcm_js {

inline constexpr char kFedcmWorld[] = "laufey-fedcm";
inline constexpr char kFedcmHandler[] = "laufeyFedcm";

inline constexpr char kFedcmGlueJs[] = R"JS((function () {
  'use strict';
  if (!self.isSecureContext) return;
  const handlers = window.webkit && window.webkit.messageHandlers;
  const handler = handlers && handlers.laufeyFedcm;
  if (!handler) return;
  const post = handler.postMessage.bind(handler);
  const ORIGIN = String(self.origin);
  const parse = JSON.parse;
  const stringify = JSON.stringify;
  const activation = navigator.userActivation;
  const failed = '{"ok":false,"name":"NetworkError","message":"Error retrieving a token."}';
  let node = null;
  function answer(id, text) {
    node.setAttribute('data-response-' + id, text);
    node.dispatchEvent(new Event('laufey-fedcm-response'));
  }
  function onRequest() {
    const text = node.getAttribute('data-request');
    node.removeAttribute('data-request');
    if (text === null) return;
    let msg;
    try { msg = parse(text); } catch (e) { return; }
    if (!msg || typeof msg !== 'object' || typeof msg.id !== 'number') return;
    if (msg.op !== 'get' && msg.op !== 'abort') return;
    const id = msg.id;
    const out = {
      op: msg.op,
      id: id,
      origin: ORIGIN,
      userActivation: !!(activation && activation.isActive),
    };
    if (msg.op === 'get') out.request = String(msg.request);
    const reply = post(stringify(out));
    if (msg.op === 'abort') return;
    reply.then((v) => answer(id, String(v)), () => answer(id, failed));
  }
  function onShim(e) {
    const n = e.relatedTarget;
    if (node || !n || n.nodeType !== 1 || n.isConnected) return;
    node = n;
    document.removeEventListener('laufey-fedcm-shim', onShim, true);
    node.addEventListener('laufey-fedcm-request', onRequest);
  }
  document.addEventListener('laufey-fedcm-shim', onShim, true);
  document.dispatchEvent(new Event('laufey-fedcm-glue'));
})();
)JS";

inline constexpr char kFedcmShimJs[] = R"JS((function () {
  'use strict';
  if (!self.isSecureContext) return;
  // Builtins, captured before any page script runs.
  const apply = Reflect.apply;
  const defineProperty = Object.defineProperty;
  const getOwnPropertyDescriptor = Object.getOwnPropertyDescriptor;
  const getPrototypeOf = Object.getPrototypeOf;
  const create = Object.create;
  const freeze = Object.freeze;
  const Prom = Promise;
  const promiseThen = Promise.prototype.then;
  const WM = WeakMap;
  const wmGet = WeakMap.prototype.get;
  const wmSet = WeakMap.prototype.set;
  const wmHas = WeakMap.prototype.has;
  const MapC = Map;
  const mapGet = Map.prototype.get;
  const mapSet = Map.prototype.set;
  const mapDelete = Map.prototype.delete;
  const mapKeys = Map.prototype.keys;
  const parse = JSON.parse;
  const stringify = JSON.stringify;
  const URLC = URL;
  const urlHref = getOwnPropertyDescriptor(URL.prototype, 'href').get;
  const baseURI = getOwnPropertyDescriptor(Node.prototype, 'baseURI').get;
  const DOMEx = DOMException;
  const TE = TypeError;
  const Ev = Event;
  const MEv = MouseEvent;
  const CEv = CustomEvent;
  const StringC = String;
  const getAttribute = Element.prototype.getAttribute;
  const setAttribute = Element.prototype.setAttribute;
  const removeAttribute = Element.prototype.removeAttribute;
  const addEventListener = EventTarget.prototype.addEventListener;
  const removeEventListener = EventTarget.prototype.removeEventListener;
  const dispatchEvent = EventTarget.prototype.dispatchEvent;
  const doc = document;
  const nav = navigator;

  const node = doc.createElement('span');

  // --- The glue ---------------------------------------------------------------
  function hello() {
    apply(dispatchEvent, doc, [new MEv('laufey-fedcm-shim', { relatedTarget: node })]);
  }
  function onGlue() {
    apply(removeEventListener, doc, ['laufey-fedcm-glue', onGlue, true]);
    hello();
  }
  apply(addEventListener, doc, ['laufey-fedcm-glue', onGlue, true]);
  hello();

  const pending = new MapC();
  let nextId = 1;
  function send(msg) {
    apply(setAttribute, node, ['data-request', stringify(msg)]);
    apply(dispatchEvent, node, [new Ev('laufey-fedcm-request')]);
  }
  apply(addEventListener, node, ['laufey-fedcm-response', function () {
    const it = apply(mapKeys, pending, []);
    const ids = [];
    for (let r = it.next(); !r.done; r = it.next()) ids[ids.length] = r.value;
    for (let i = 0; i < ids.length; i++) {
      const name = 'data-response-' + ids[i];
      const text = apply(getAttribute, node, [name]);
      if (text === null) continue;
      apply(removeAttribute, node, [name]);
      const settle = apply(mapGet, pending, [ids[i]]);
      apply(mapDelete, pending, [ids[i]]);
      settle(text);
    }
  }]);

  // --- The interfaces ---------------------------------------------------------
  const internal = new WM();
  function slot(obj) {
    if (!apply(wmHas, internal, [obj])) throw new TE('Illegal invocation');
    return apply(wmGet, internal, [obj]);
  }
  function getter(proto, name, fn) {
    defineProperty(proto, name, { get: fn, enumerable: true, configurable: true });
  }

  const IdentityCredential = function IdentityCredential() { throw new TE('Illegal constructor'); };
  getter(IdentityCredential.prototype, 'id', function () { slot(this); return ''; });
  getter(IdentityCredential.prototype, 'type', function () { slot(this); return 'identity'; });
  getter(IdentityCredential.prototype, 'token', function () { return slot(this).token; });
  getter(IdentityCredential.prototype, 'isAutoSelected', function () { return slot(this).isAutoSelected; });
  getter(IdentityCredential.prototype, 'configURL', function () { return slot(this).configURL; });
  defineProperty(IdentityCredential, 'disconnect', {
    value: function disconnect() {
      return Prom.reject(new DOMEx('IdentityCredential.disconnect is not supported.', 'NotSupportedError'));
    },
    writable: true, enumerable: true, configurable: true,
  });

  class IdentityCredentialError extends DOMEx {
    constructor(message, options) {
      super(message === undefined ? '' : StringC(message), 'IdentityCredentialError');
      const o = options || {};
      apply(wmSet, internal, [this, {
        code: o.code === undefined ? '' : StringC(o.code),
        url: o.url === undefined ? '' : StringC(o.url),
      }]);
    }
    get code() { return slot(this).code; }
    get url() { return slot(this).url; }
  }

  function credentialFrom(c) {
    const credential = create(IdentityCredential.prototype);
    apply(wmSet, internal, [credential, {
      token: StringC(c.token), isAutoSelected: c.isAutoSelected === true,
      configURL: StringC(c.configURL) }]);
    return credential;
  }
  function failure(answer) {
    const name = StringC(answer.name || 'NetworkError');
    const message = StringC(answer.message || '');
    if (name === 'IdentityCredentialError') {
      return new IdentityCredentialError(message, { code: answer.code, url: answer.url });
    }
    return name === 'TypeError' ? new TE(message) : new DOMEx(message, name);
  }
  function abortReason(signal) {
    return signal.reason !== undefined ? signal.reason : new DOMEx('The operation was aborted.', 'AbortError');
  }

  // --- The request ------------------------------------------------------------
  // IdentityCredentialRequestOptions as the backend's document
  // (laufey_fedcm.h's ParseFedcmRequest), which validates it.
  function requestDoc(options) {
    const identity = options.identity;
    if (!identity || typeof identity !== 'object') throw new TE('identity must be an object');
    const list = identity.providers;
    if (!list || typeof list !== 'object' || typeof list.length !== 'number') {
      throw new TE('identity.providers must be a sequence');
    }
    const providers = [];
    const n = list.length > 2 ? 2 : list.length;  // more than one is refused anyway
    for (let i = 0; i < n; i++) {
      const p = list[i];
      if (!p || typeof p !== 'object') throw new TE('a provider must be an object');
      const out = {};
      if (p.configURL !== undefined) {
        let url;
        try { url = new URLC(StringC(p.configURL), apply(baseURI, doc, [])); } catch (e) {
          throw new TE('configURL is not a valid URL');
        }
        out.configURL = apply(urlHref, url, []);
      }
      if (p.clientId !== undefined) out.clientId = StringC(p.clientId);
      if (p.nonce !== undefined) out.nonce = StringC(p.nonce);
      if (p.loginHint !== undefined) out.loginHint = StringC(p.loginHint);
      if (p.domainHint !== undefined) out.domainHint = StringC(p.domainHint);
      if (p.params !== undefined) {
        const t = stringify(p.params);
        if (typeof t !== 'string') throw new TE('params must serialize to JSON');
        out.params = t;
      }
      providers[i] = out;
    }
    const out = { providers: providers };
    if (identity.mode !== undefined) out.mode = StringC(identity.mode);
    if (identity.context !== undefined) out.context = StringC(identity.context);
    if (options.mediation !== undefined) out.mediation = StringC(options.mediation);
    return out;
  }

  function identityGet(options) {
    return new Prom(function (resolve, reject) {
      const signal = options.signal;
      if (signal && signal.aborted) { reject(abortReason(signal)); return; }
      let request;
      try { request = stringify(requestDoc(options)); } catch (e) { reject(e); return; }
      const id = nextId++;
      let done = false;
      let onAbort = null;
      const answered = new Prom(function (settle) {
        apply(mapSet, pending, [id, settle]);
        send({ op: 'get', id: id, request: request });
      });
      if (signal) {
        onAbort = function () {
          if (done) return;
          done = true;
          send({ op: 'abort', id: id });
          reject(abortReason(signal));
        };
        apply(addEventListener, signal, ['abort', onAbort]);
      }
      apply(promiseThen, answered, [function (text) {
        if (signal) apply(removeEventListener, signal, ['abort', onAbort]);
        if (done) return;
        done = true;
        let answer;
        try { answer = parse(text); } catch (e) { answer = null; }
        if (answer && answer.ok === true && answer.credential) {
          resolve(credentialFrom(answer.credential));
        } else {
          reject(failure(answer || {}));
        }
      }]);
    });
  }
  function isIdentity(options) {
    return !!options && typeof options === 'object' && options.identity !== undefined &&
      options.identity !== null && options.publicKey === undefined;
  }
  function wrap(original) {
    return function get(options) {
      if (isIdentity(options)) return identityGet(options);
      if (original) return apply(original, this, arguments);
      return Prom.reject(new DOMEx('This credential type is not supported.', 'NotSupportedError'));
    };
  }

  // --- navigator.credentials ----------------------------------------------------
  // The WebAuthn bridge's container, in either order.
  function offer() {
    apply(dispatchEvent, doc, [new CEv('laufey-fedcm-offer', { detail: identityGet })]);
  }
  function onWebAuthn() {
    apply(removeEventListener, doc, ['laufey-webauthn-ready', onWebAuthn, true]);
    offer();
  }
  apply(addEventListener, doc, ['laufey-webauthn-ready', onWebAuthn, true]);
  offer();
  // The engine's container, or none. A container another script made
  // unreplaceable (the WebAuthn bridge's) is reached by the offer only.
  if (!getOwnPropertyDescriptor(nav, 'credentials')) {
    const current = nav.credentials;
    if (current) {
      const proto = getPrototypeOf(current);
      const d = proto && getOwnPropertyDescriptor(proto, 'get');
      if (d && d.configurable && typeof d.value === 'function') {
        defineProperty(proto, 'get', { value: wrap(d.value), writable: true, enumerable: d.enumerable, configurable: true });
      }
    } else {
      const unsupported = function () {
        return Prom.reject(new DOMEx('This credential type is not supported.', 'NotSupportedError'));
      };
      const container = {};
      defineProperty(container, 'get', { value: wrap(null), enumerable: true });
      defineProperty(container, 'create', { value: unsupported, enumerable: true });
      defineProperty(container, 'store', { value: unsupported, enumerable: true });
      defineProperty(container, 'preventSilentAccess', {
        value: function () { return Prom.resolve(undefined); }, enumerable: true });
      freeze(container);
      // Replaceable: the WebAuthn bridge's shim may define its own after this.
      try {
        defineProperty(nav, 'credentials', { value: container, writable: false, enumerable: true, configurable: true });
      } catch (e) {}
    }
  }

  function globalValue(name, value) {
    try {
      defineProperty(self, name, { value: value, writable: false, enumerable: false, configurable: false });
    } catch (e) {}
  }
  globalValue('IdentityCredential', IdentityCredential);
  globalValue('IdentityCredentialError', IdentityCredentialError);
})();
)JS";

}  // namespace laufey_fedcm_js

#endif  // LAUFEY_FEDCM_BRIDGE_JS_H_

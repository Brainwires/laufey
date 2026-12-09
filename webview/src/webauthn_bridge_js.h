// Copyright 2025 Divy Srivastava. All rights reserved. MIT license.
//
// The two scripts of the WebAuthn bridge (WebKitGTK: webauthn_bridge_linux.cc;
// WKWebView: webauthn_bridge_mac.mm, with a WKContentWorld as the bridge's
// world), both injected into the TOP frame only, at document start, before
// any page script runs:
//
// - kWebAuthnGlueJs runs in the bridge's own script world
//   (kWebAuthnWorld). The message handler is registered in that world only,
//   so nothing else can post to it: page script runs in the page's world,
//   and no other frame has this script. It adds `self.origin`, read in this
//   world (its own globals, which page script cannot reach), to every
//   request; the backend accepts a request only when that origin equals the
//   one the top frame committed.
//
// - kWebAuthnShimJs runs in the page's world, only in a secure context, and
//   defines navigator.credentials (create / get) and PublicKeyCredential
//   (non-writable, non-configurable). It talks to the glue through a DOM
//   element it creates and never inserts into the document: the page has no
//   reference to it, and events dispatched on a detached element reach only
//   its own listeners, so page script can neither read the requests and
//   answers nor forge them. The two scripts exchange the element once, at
//   document start (an event on `document` carrying it as relatedTarget,
//   from whichever runs second), when no page script can listen yet. The
//   shim captures every builtin it uses then; the page gets Promises.
//   A get with `identity` and no `publicKey` goes to FedCM's shim
//   (fedcm_bridge_js.h) when it offered itself at document start
//   ("laufey-webauthn-ready" / "laufey-fedcm-offer", either order).
//
// The wire: the shim sets the element's data-request attribute to
// {"op","id","mediation","publicKey"} (binary members base64url) and fires
// "laufey-webauthn-request"; the glue posts it with the origin and, for
// create / get / capabilities, puts the answer in data-response-<id> and
// fires "laufey-webauthn-response". Strings only cross the worlds.
//
// The shim is two adjacent literals: MSVC refuses a single one past 16380
// bytes (WebView2 includes this header too).

#ifndef LAUFEY_WEBAUTHN_BRIDGE_JS_H_
#define LAUFEY_WEBAUTHN_BRIDGE_JS_H_

namespace laufey_webauthn_gtk {

inline constexpr char kWebAuthnWorld[] = "laufey-webauthn";
inline constexpr char kWebAuthnHandler[] = "laufeyWebAuthn";

inline constexpr char kWebAuthnGlueJs[] = R"JS((function () {
  'use strict';
  if (!self.isSecureContext) return;
  const handlers = window.webkit && window.webkit.messageHandlers;
  const handler = handlers && handlers.laufeyWebAuthn;
  if (!handler) return;
  const post = handler.postMessage.bind(handler);
  const ORIGIN = String(self.origin);
  const parse = JSON.parse;
  const stringify = JSON.stringify;
  const failed = '{"ok":false,"name":"NotAllowedError","message":"the request failed"}';
  let node = null;
  function answer(id, text) {
    node.setAttribute('data-response-' + id, text);
    node.dispatchEvent(new Event('laufey-webauthn-response'));
  }
  function onRequest() {
    const text = node.getAttribute('data-request');
    node.removeAttribute('data-request');
    if (text === null) return;
    let msg;
    try { msg = parse(text); } catch (e) { return; }
    if (!msg || typeof msg !== 'object' || typeof msg.id !== 'number') return;
    msg.origin = ORIGIN;
    const id = msg.id;
    const reply = post(stringify(msg));
    if (msg.op === 'cancel') return;
    reply.then((v) => answer(id, String(v)), () => answer(id, failed));
  }
  function onShim(e) {
    const n = e.relatedTarget;
    if (node || !n || n.nodeType !== 1 || n.isConnected) return;
    node = n;
    document.removeEventListener('laufey-webauthn-shim', onShim, true);
    node.addEventListener('laufey-webauthn-request', onRequest);
  }
  document.addEventListener('laufey-webauthn-shim', onShim, true);
  document.dispatchEvent(new Event('laufey-webauthn-glue'));
})();
)JS";

inline constexpr char kWebAuthnShimJs[] =
    R"JS((function () {
  'use strict';
  if (!self.isSecureContext) return;
  // Builtins, captured before any page script runs.
  const apply = Reflect.apply;
  const defineProperty = Object.defineProperty;
  const freeze = Object.freeze;
  const create = Object.create;
  const keys = Object.keys;
  const isArray = Array.isArray;
  const Prom = Promise;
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
  const U8 = Uint8Array;
  const AB = ArrayBuffer;
  const isView = ArrayBuffer.isView;
  const abSlice = ArrayBuffer.prototype.slice;
  const DOMEx = DOMException;
  const TE = TypeError;
  const Ev = Event;
  const MEv = MouseEvent;
  const CEvDetail = Object.getOwnPropertyDescriptor(CustomEvent.prototype, 'detail').get;
  const StringC = String;
  const fromCharCode = String.fromCharCode;
  const charCodeAt = String.prototype.charCodeAt;
  const getAttribute = Element.prototype.getAttribute;
  const setAttribute = Element.prototype.setAttribute;
  const removeAttribute = Element.prototype.removeAttribute;
  const addEventListener = EventTarget.prototype.addEventListener;
  const removeEventListener = EventTarget.prototype.removeEventListener;
  const dispatchEvent = EventTarget.prototype.dispatchEvent;
  const doc = document;
  const nav = navigator;

  const node = doc.createElement('span');

  // --- The glue -------------------------------------------------------------
  function hello() {
    apply(dispatchEvent, doc, [new MEv('laufey-webauthn-shim', { relatedTarget: node })]);
  }
  function onGlue() {
    apply(removeEventListener, doc, ['laufey-webauthn-glue', onGlue, true]);
    hello();
  }
  apply(addEventListener, doc, ['laufey-webauthn-glue', onGlue, true]);
  hello();

  // --- FedCM's shim, if laufey installs one (fedcm_bridge_js.h) ---------------
  let identityGet = null;
  function onFedcmOffer(e) {
    const fn = apply(CEvDetail, e, []);
    if (identityGet || typeof fn !== 'function') return;
    identityGet = fn;
    apply(removeEventListener, doc, ['laufey-fedcm-offer', onFedcmOffer, true]);
  }
  apply(addEventListener, doc, ['laufey-fedcm-offer', onFedcmOffer, true]);
  apply(dispatchEvent, doc, [new Ev('laufey-webauthn-ready')]);

  const pending = new MapC();
  let nextId = 1;
  function send(msg) {
    apply(setAttribute, node, ['data-request', stringify(msg)]);
    apply(dispatchEvent, node, [new Ev('laufey-webauthn-request')]);
  }
  apply(addEventListener, node, ['laufey-webauthn-response', function () {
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
  function request(msg) {
    const id = nextId++;
    msg.id = id;
    return new Prom(function (resolve) {
      apply(mapSet, pending, [id, resolve]);
      send(msg);
    }).then(function (text) {
      try { return parse(text); } catch (e) { return { ok: false, name: 'NotAllowedError', message: 'the request failed' }; }
    });
  }

  // --- base64url --------------------------------------------------------------
  const ALPHA = 'ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_';
  const LOOKUP = create(null);
  for (let i = 0; i < 64; i++) LOOKUP[ALPHA[i]] = i;
  function bytesOf(source, what) {
    if (source instanceof AB) return new U8(source);
    if (isView(source)) return new U8(source.buffer, source.byteOffset, source.byteLength);
    throw new TE(what + ' is not a BufferSource');
  }
  function encode(source, what) {
    const b = bytesOf(source, what);
    let out = '';
    let i = 0;
    for (; i + 3 <= b.length; i += 3) {
      const v = (b[i] << 16) | (b[i + 1] << 8) | b[i + 2];
      out += ALPHA[(v >> 18) & 63] + ALPHA[(v >> 12) & 63] + ALPHA[(v >> 6) & 63] + ALPHA[v & 63];
    }
    if (b.length - i === 1) {
      const v = b[i] << 16;
      out += ALPHA[(v >> 18) & 63] + ALPHA[(v >> 12) & 63];
    } else if (b.length - i === 2) {
      const v = (b[i] << 16) | (b[i + 1] << 8);
      out += ALPHA[(v >> 18) & 63] + ALPHA[(v >> 12) & 63] + ALPHA[(v >> 6) & 63];
    }
    return out;
  }
  function decode(text) {
    const s = StringC(text);
    const out = new U8((s.length * 3) >> 2);
    let acc = 0, bits = 0, n = 0;
    for (let i = 0; i < s.length; i++) {
      const v = LOOKUP[s[i]];
      if (v === undefined) break;
      acc = (acc << 6) | v;
      bits += 6;
      if (bits >= 8) { bits -= 8; out[n++] = (acc >> bits) & 255; }
    }
    return apply(abSlice, out.buffer, [0, n]);
  }
  // Extensions and other open-ended members: BufferSources become base64url.
  function jsonable(value, depth) {
    if (depth > 16) throw new TE('options nest too deeply');
    if (value instanceof AB || isView(value)) return encode(value, 'a value');
    if (value === null || typeof value !== 'object') return value;
    if (isArray(value)) {
      const out = [];
      for (let i = 0; i < value.length; i++) out[i] = jsonable(value[i], depth + 1);
      return out;
    }
    const out = {};
    const k = keys(value);
    for (let i = 0; i < k.length; i++) out[k[i]] = jsonable(value[k[i]], depth + 1);
    return out;
  }
  function descriptors(list, what) {
    if (list === undefined || list === null) return undefined;
    const out = [];
    for (let i = 0; i < list.length; i++) {
      const d = list[i];
      out[i] = { type: StringC(d.type), id: encode(d.id, what + '.id') };
      if (d.transports !== undefined) {
        const t = [];
        for (let j = 0; j < d.transports.length; j++) t[j] = StringC(d.transports[j]);
        out[i].transports = t;
      }
    }
    return out;
  }
  function copy(from, names) {
    const out = {};
    for (let i = 0; i < names.length; i++) {
      if (from[names[i]] !== undefined) out[names[i]] = jsonable(from[names[i]], 0);
    }
    return out;
  }
  function creationJSON(o) {
    if (!o.rp || !o.user || o.challenge === undefined || !o.pubKeyCredParams) {
      throw new TE('rp, user, challenge and pubKeyCredParams are required');
    }
    const out = copy(o, ['timeout', 'attestation', 'attestationFormats', 'hints', 'extensions']);
    out.rp = copy(o.rp, ['id', 'name']);
    out.user = copy(o.user, ['name', 'displayName']);
    out.user.id = encode(o.user.id, 'user.id');
    out.challenge = encode(o.challenge, 'challenge');
    out.pubKeyCredParams = jsonable(o.pubKeyCredParams, 0);
    out.excludeCredentials = descriptors(o.excludeCredentials, 'excludeCredentials');
    if (o.authenticatorSelection) {
      out.authenticatorSelection = copy(o.authenticatorSelection,
        ['authenticatorAttachment', 'residentKey', 'requireResidentKey', 'userVerification']);
    }
    return out;
  }
  function requestJSON(o) {
    if (o.challenge === undefined) throw new TE('challenge is required');
    const out = copy(o, ['timeout', 'rpId', 'userVerification', 'hints', 'extensions']);
    out.challenge = encode(o.challenge, 'challenge');
    out.allowCredentials = descriptors(o.allowCredentials, 'allowCredentials');
    return out;
  }

)JS"
    R"JS(  // --- The interfaces -------------------------------------------------------------
  const internal = new WM();
  function slot(obj) {
    if (!apply(wmHas, internal, [obj])) throw new TE('Illegal invocation');
    return apply(wmGet, internal, [obj]);
  }
  function illegal() { throw new TE('Illegal constructor'); }
  function getter(proto, name, fn) {
    defineProperty(proto, name, { get: fn, enumerable: true, configurable: true });
  }
  function method(target, name, fn) {
    defineProperty(target, name, { value: fn, writable: true, enumerable: true, configurable: true });
  }

  const AuthenticatorResponse = function AuthenticatorResponse() { illegal(); };
  getter(AuthenticatorResponse.prototype, 'clientDataJSON', function () { return slot(this).clientDataJSON; });
  const AuthenticatorAttestationResponse = function AuthenticatorAttestationResponse() { illegal(); };
  AuthenticatorAttestationResponse.prototype = create(AuthenticatorResponse.prototype);
  getter(AuthenticatorAttestationResponse.prototype, 'attestationObject', function () { return slot(this).attestationObject; });
  method(AuthenticatorAttestationResponse.prototype, 'getTransports', function () { return slot(this).transports.slice(); });
  method(AuthenticatorAttestationResponse.prototype, 'getAuthenticatorData', function () { return slot(this).authenticatorData; });
  method(AuthenticatorAttestationResponse.prototype, 'getPublicKey', function () { return slot(this).publicKey; });
  method(AuthenticatorAttestationResponse.prototype, 'getPublicKeyAlgorithm', function () { return slot(this).publicKeyAlgorithm; });
  const AuthenticatorAssertionResponse = function AuthenticatorAssertionResponse() { illegal(); };
  AuthenticatorAssertionResponse.prototype = create(AuthenticatorResponse.prototype);
  getter(AuthenticatorAssertionResponse.prototype, 'authenticatorData', function () { return slot(this).authenticatorData; });
  getter(AuthenticatorAssertionResponse.prototype, 'signature', function () { return slot(this).signature; });
  getter(AuthenticatorAssertionResponse.prototype, 'userHandle', function () { return slot(this).userHandle; });

  const PublicKeyCredential = function PublicKeyCredential() { illegal(); };
  getter(PublicKeyCredential.prototype, 'id', function () { return slot(this).id; });
  getter(PublicKeyCredential.prototype, 'rawId', function () { return slot(this).rawId; });
  getter(PublicKeyCredential.prototype, 'type', function () { return 'public-key'; });
  getter(PublicKeyCredential.prototype, 'response', function () { return slot(this).response; });
  getter(PublicKeyCredential.prototype, 'authenticatorAttachment', function () { return slot(this).authenticatorAttachment; });
  method(PublicKeyCredential.prototype, 'getClientExtensionResults', function () { return parse(stringify(slot(this).extensions)); });
  method(PublicKeyCredential.prototype, 'toJSON', function () { return parse(slot(this).json); });

  function credentialFrom(answer, isCreate) {
    const c = answer.credential;
    const r = c.response;
    let response;
    const json = { id: c.id, rawId: c.rawId, type: 'public-key', authenticatorAttachment: c.authenticatorAttachment || null,
      response: r, clientExtensionResults: c.clientExtensionResults || {} };
    if (isCreate) {
      response = create(AuthenticatorAttestationResponse.prototype);
      apply(wmSet, internal, [response, {
        clientDataJSON: decode(r.clientDataJSON), attestationObject: decode(r.attestationObject),
        authenticatorData: decode(r.authenticatorData),
        publicKey: r.publicKey ? decode(r.publicKey) : null,
        publicKeyAlgorithm: r.publicKeyAlgorithm, transports: r.transports || [] }]);
    } else {
      response = create(AuthenticatorAssertionResponse.prototype);
      apply(wmSet, internal, [response, {
        clientDataJSON: decode(r.clientDataJSON), authenticatorData: decode(r.authenticatorData),
        signature: decode(r.signature), userHandle: r.userHandle ? decode(r.userHandle) : null }]);
    }
    const credential = create(PublicKeyCredential.prototype);
    apply(wmSet, internal, [credential, {
      id: StringC(c.id), rawId: decode(c.rawId), response: response,
      authenticatorAttachment: c.authenticatorAttachment || null,
      extensions: c.clientExtensionResults || {}, json: stringify(json) }]);
    return credential;
  }
  function failure(answer) {
    const name = StringC(answer.name || 'NotAllowedError');
    const message = StringC(answer.message || '');
    return name === 'TypeError' ? new TE(message) : new DOMEx(message, name);
  }
  function abortReason(signal) {
    return signal.reason !== undefined ? signal.reason : new DOMEx('The operation was aborted.', 'AbortError');
  }

  function ceremony(op, options) {
    return new Prom(function (resolve, reject) {
      if (!options || typeof options !== 'object' || !options.publicKey) {
        reject(new DOMEx('Only publicKey credentials are supported.', 'NotSupportedError'));
        return;
      }
      const signal = options.signal;
      if (signal && signal.aborted) { reject(abortReason(signal)); return; }
      let publicKey;
      try {
        publicKey = op === 'create' ? creationJSON(options.publicKey) : requestJSON(options.publicKey);
      } catch (e) { reject(e); return; }
      const msg = { op: op, publicKey: publicKey };
      if (options.mediation !== undefined) msg.mediation = StringC(options.mediation);
      let done = false;
      let onAbort = null;
      const p = request(msg);
      const id = msg.id;
      if (signal) {
        onAbort = function () {
          if (done) return;
          done = true;
          send({ op: 'cancel', id: id });
          reject(abortReason(signal));
        };
        apply(addEventListener, signal, ['abort', onAbort]);
      }
      p.then(function (answer) {
        if (signal) apply(removeEventListener, signal, ['abort', onAbort]);
        if (done) return;
        done = true;
        if (answer && answer.ok && answer.credential) {
          try { resolve(credentialFrom(answer, op === 'create')); } catch (e) {
            reject(new DOMEx('The answer is malformed.', 'NotAllowedError'));
          }
        } else {
          reject(failure(answer || {}));
        }
      });
    });
  }

  function capabilities() {
    return request({ op: 'capabilities' }).then(function (a) { return a && a.ok ? a : {}; });
  }
  function staticMethod(name, fn) {
    defineProperty(PublicKeyCredential, name, { value: fn, writable: false, enumerable: true, configurable: false });
  }
  staticMethod('isUserVerifyingPlatformAuthenticatorAvailable', function () {
    return capabilities().then(function (c) { return c.uvpaa === true; });
  });
  staticMethod('isConditionalMediationAvailable', function () {
    return capabilities().then(function (c) { return c.conditional === true; });
  });
  staticMethod('getClientCapabilities', function () {
    return capabilities().then(function (c) {
      return {
        conditionalCreate: c.conditional === true,
        conditionalGet: c.conditional === true,
        hybridTransport: false,
        passkeyPlatformAuthenticator: c.uvpaa === true,
        userVerifyingPlatformAuthenticator: c.uvpaa === true,
        relatedOrigins: false,
        signalAllAcceptedCredentials: false,
        signalCurrentUserDetails: false,
        signalUnknownCredential: false,
      };
    });
  });
  staticMethod('parseCreationOptionsFromJSON', function (o) {
    const out = copy(o, ['rp', 'timeout', 'attestation', 'attestationFormats', 'hints', 'extensions',
      'pubKeyCredParams', 'authenticatorSelection']);
    out.user = copy(o.user, ['name', 'displayName']);
    out.user.id = decode(o.user.id);
    out.challenge = decode(o.challenge);
    if (o.excludeCredentials) {
      out.excludeCredentials = [];
      for (let i = 0; i < o.excludeCredentials.length; i++) {
        const d = o.excludeCredentials[i];
        out.excludeCredentials[i] = { type: d.type, id: decode(d.id), transports: d.transports };
      }
    }
    return out;
  });
  staticMethod('parseRequestOptionsFromJSON', function (o) {
    const out = copy(o, ['timeout', 'rpId', 'userVerification', 'hints', 'extensions']);
    out.challenge = decode(o.challenge);
    if (o.allowCredentials) {
      out.allowCredentials = [];
      for (let i = 0; i < o.allowCredentials.length; i++) {
        const d = o.allowCredentials[i];
        out.allowCredentials[i] = { type: d.type, id: decode(d.id), transports: d.transports };
      }
    }
    return out;
  });

  const CredentialsContainer = function CredentialsContainer() { illegal(); };
  const container = create(CredentialsContainer.prototype);
  function containerMethod(name, fn) {
    defineProperty(container, name, { value: fn, writable: false, enumerable: true, configurable: false });
  }
  containerMethod('create', function (options) { return ceremony('create', options); });
  containerMethod('get', function (options) {
    if (identityGet && options && typeof options === 'object' && options.publicKey === undefined &&
        options.identity !== undefined && options.identity !== null) {
      return identityGet(options);
    }
    return ceremony('get', options);
  });
  containerMethod('store', function () {
    return Prom.reject(new DOMEx('Storing credentials is not supported.', 'NotSupportedError'));
  });
  containerMethod('preventSilentAccess', function () { return Prom.resolve(undefined); });
  freeze(container);

  function globalValue(name, value) {
    try {
      defineProperty(self, name, { value: value, writable: false, enumerable: false, configurable: false });
    } catch (e) {}
  }
  try {
    defineProperty(nav, 'credentials', { value: container, writable: false, enumerable: true, configurable: false });
  } catch (e) {}
  globalValue('PublicKeyCredential', PublicKeyCredential);
  globalValue('AuthenticatorResponse', AuthenticatorResponse);
  globalValue('AuthenticatorAttestationResponse', AuthenticatorAttestationResponse);
  globalValue('AuthenticatorAssertionResponse', AuthenticatorAssertionResponse);
  globalValue('CredentialsContainer', CredentialsContainer);
})();
)JS";

}  // namespace laufey_webauthn_gtk

#endif  // LAUFEY_WEBAUTHN_BRIDGE_JS_H_

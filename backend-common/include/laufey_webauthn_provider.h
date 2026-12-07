// Copyright 2025 Divy Srivastava. All rights reserved. MIT license.
//
// The app's WebAuthn provider (set_webauthn_provider /
// webauthn_provider_respond, API 63): one handler for the whole app, the
// ceremonies delivered to it and the answers routed back to the ceremony
// that asked. Engine-independent; the web view bridges (WebKitGTK today)
// build the events (laufey_webauthn_bridge.h) and act on the answers.
//
// Threading: Set / Start / Cancel / Respond are safe from any thread. The
// handler is called without the registry's lock held, on the thread that
// calls Start / Cancel (the bridge calls them on the UI thread). An answer
// runs its ceremony's `on_answer` on the thread that calls Respond, exactly
// once, unless the request was cancelled first (then never).

#ifndef LAUFEY_WEBAUTHN_PROVIDER_H_
#define LAUFEY_WEBAUTHN_PROVIDER_H_

#include <laufey.h>

#include <cstdint>
#include <functional>
#include <string>

namespace laufey_common {

// set_webauthn_provider: `handler` NULL removes the provider; the requests it
// hasn't answered are answered for it with
// {"type":"error","name":"NotAllowedError"}.
void SetWebAuthnProvider(laufey_webauthn_provider_fn handler, void* user_data,
                         uint32_t flags);

// Whether a provider is registered, and its LAUFEY_WEBAUTHN_PROVIDER_* flags
// (0 without one).
bool HasWebAuthnProvider();
uint32_t WebAuthnProviderFlags();

// Delivers a REQUEST event: `build_event(id)` makes its JSON for the id the
// registry assigns. `on_answer(response_json)` gets the provider's answer.
// Returns the id, or 0 when no provider is registered (nothing delivered).
uint64_t StartWebAuthnProviderRequest(
    const std::function<std::string(uint64_t id)>& build_event,
    std::function<void(const std::string& response_json)> on_answer);

// The ceremony ended without the answer (the page aborted, navigated, the
// view closed, the timeout): forgets `id` and delivers a CANCEL event
// ({"id":<id>}) if it was pending. A later answer is INVALID.
void CancelWebAuthnProviderRequest(uint64_t id);

// webauthn_provider_respond: LAUFEY_WEBVIEW_OK, or LAUFEY_WEBVIEW_INVALID for
// a NULL document, one that isn't a JSON object, or an id that isn't
// pending.
int32_t RespondWebAuthnProvider(uint64_t id, const char* response_json);

// Requests waiting for an answer (tests).
size_t PendingWebAuthnProviderRequestsForTesting();

}  // namespace laufey_common

#endif  // LAUFEY_WEBAUTHN_PROVIDER_H_

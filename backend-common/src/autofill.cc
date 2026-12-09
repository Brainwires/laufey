// Copyright 2026 Brainwires. All rights reserved. MIT license.
//
// The app's autofill hook: message parser, event and answer documents, and
// the registry. See laufey_autofill.h.

#include "laufey_autofill.h"

#include <cstdio>
#include <cstdlib>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "json_reader.h"
#include "laufey_notifications.h"  // JsonQuote

namespace laufey_common {

namespace {

using json::JsonReader;
using json::JsonValue;
using Type = json::JsonValue::Type;

// --- Checks
// -------------------------------------------------------------------

bool IsValidUtf8(const std::string& s) {
  size_t i = 0;
  while (i < s.size()) {
    unsigned char c = static_cast<unsigned char>(s[i]);
    size_t n;
    uint32_t cp;
    if (c < 0x80) {
      i++;
      continue;
    } else if ((c & 0xe0) == 0xc0) {
      n = 1;
      cp = c & 0x1f;
    } else if ((c & 0xf0) == 0xe0) {
      n = 2;
      cp = c & 0x0f;
    } else if ((c & 0xf8) == 0xf0) {
      n = 3;
      cp = c & 0x07;
    } else {
      return false;
    }
    if (i + n >= s.size())
      return false;
    for (size_t k = 1; k <= n; k++) {
      unsigned char cc = static_cast<unsigned char>(s[i + k]);
      if ((cc & 0xc0) != 0x80)
        return false;
      cp = (cp << 6) | (cc & 0x3f);
    }
    if ((n == 1 && cp < 0x80) || (n == 2 && cp < 0x800) ||
        (n == 3 && (cp < 0x10000 || cp > 0x10ffff)) ||
        (cp >= 0xd800 && cp <= 0xdfff))
      return false;
    i += n + 1;
  }
  return true;
}

// A hook-assigned id: 1..kAutofillMaxIdBytes of A-Z a-z 0-9 _ -.
bool IsAutofillId(const std::string& s) {
  if (s.empty() || s.size() > kAutofillMaxIdBytes)
    return false;
  for (char c : s) {
    bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == '_' || c == '-';
    if (!ok)
      return false;
  }
  return true;
}

// An input's type as the DOM normalizes it: lowercase letters and '-'.
bool IsInputType(const std::string& s) {
  if (s.empty() || s.size() > kAutofillMaxTypeBytes)
    return false;
  for (char c : s) {
    if (!((c >= 'a' && c <= 'z') || c == '-'))
      return false;
  }
  return true;
}

bool IsText(const JsonValue& v, size_t max_bytes, bool allow_empty) {
  return v.type == Type::kString && v.string.size() <= max_bytes &&
         (allow_empty || !v.string.empty()) && IsValidUtf8(v.string);
}

// Members of an object, each named at most once and only from `allowed`.
bool Members(const JsonValue& v, const std::set<std::string>& allowed,
             std::map<std::string, const JsonValue*>* out) {
  if (v.type != Type::kObject)
    return false;
  out->clear();
  for (const auto& [key, value] : v.object) {
    if (!allowed.count(key) || out->count(key))
      return false;
    (*out)[key] = &value;
  }
  return true;
}

const JsonValue* Get(const std::map<std::string, const JsonValue*>& m,
                     const char* key) {
  auto it = m.find(key);
  return it == m.end() ? nullptr : it->second;
}

std::string Bool(bool b) {
  return b ? "true" : "false";
}

bool KindOf(const std::string& name, AutofillKind* out) {
  static const std::pair<const char*, AutofillKind> kKinds[] = {
      {"form-found", AutofillKind::kFormFound},
      {"focus", AutofillKind::kFocus},
      {"key-icon", AutofillKind::kKeyIcon},
      {"pick", AutofillKind::kPick},
      {"submit", AutofillKind::kSubmit},
  };
  for (const auto& [n, k] : kKinds) {
    if (name == n) {
      *out = k;
      return true;
    }
  }
  return false;
}

// "fields" of a form-found form, appended to `out` as the event's array.
bool ParseFields(const JsonValue& v, std::set<std::string>* ids,
                 std::string* out, std::string* why) {
  if (v.type != Type::kArray || v.array.empty() ||
      v.array.size() > kAutofillMaxFields) {
    *why = "a form's fields are not an array of 1.." +
           std::to_string(kAutofillMaxFields);
    return false;
  }
  *out += "[";
  bool first = true;
  for (const JsonValue& f : v.array) {
    std::map<std::string, const JsonValue*> m;
    if (!Members(f,
                 {"id", "type", "autocomplete", "minLength", "maxLength",
                  "pattern"},
                 &m)) {
      *why = "a field is not an object of known members";
      return false;
    }
    const JsonValue* id = Get(m, "id");
    const JsonValue* type = Get(m, "type");
    const JsonValue* ac = Get(m, "autocomplete");
    if (!id || id->type != Type::kString || !IsAutofillId(id->string) ||
        !ids->insert(id->string).second) {
      *why = "a field id is missing, malformed or repeated";
      return false;
    }
    if (!type || type->type != Type::kString || !IsInputType(type->string)) {
      *why = "a field type is missing or malformed";
      return false;
    }
    if (!ac || !IsText(*ac, kAutofillMaxAutocompleteBytes, true)) {
      *why = "a field's autocomplete is missing or too long";
      return false;
    }
    if (!first)
      *out += ",";
    first = false;
    *out += "{\"id\":" + JsonQuote(id->string) +
            ",\"type\":" + JsonQuote(type->string) +
            ",\"autocomplete\":" + JsonQuote(ac->string);
    for (const char* key : {"minLength", "maxLength"}) {
      const JsonValue* n = Get(m, key);
      if (!n)
        continue;
      if (n->type != Type::kNumber || !n->is_integer || n->integer < 0 ||
          n->integer > kAutofillMaxLength) {
        *why = "a field's length limit is not an integer in range";
        return false;
      }
      *out += std::string(",\"") + key + "\":" + std::to_string(n->integer);
    }
    if (const JsonValue* p = Get(m, "pattern")) {
      if (!IsText(*p, kAutofillMaxPatternBytes, true)) {
        *why = "a field's pattern is not a string or too long";
        return false;
      }
      *out += ",\"pattern\":" + JsonQuote(p->string);
    }
    *out += "}";
  }
  *out += "]";
  return true;
}

bool ParseForms(const JsonValue* v, std::string* out, std::string* why) {
  if (!v || v->type != Type::kArray || v->array.empty() ||
      v->array.size() > kAutofillMaxForms) {
    *why = "forms is not an array of 1.." + std::to_string(kAutofillMaxForms);
    return false;
  }
  std::set<std::string> form_ids, field_ids;
  *out += ",\"forms\":[";
  bool first = true;
  for (const JsonValue& form : v->array) {
    std::map<std::string, const JsonValue*> m;
    if (!Members(form, {"formId", "fields"}, &m)) {
      *why = "a form is not an object of known members";
      return false;
    }
    const JsonValue* id = Get(m, "formId");
    const JsonValue* fields = Get(m, "fields");
    if (!id || id->type != Type::kString || !IsAutofillId(id->string) ||
        !form_ids.insert(id->string).second || !fields) {
      *why = "a form id is missing, malformed or repeated";
      return false;
    }
    if (!first)
      *out += ",";
    first = false;
    *out += "{\"formId\":" + JsonQuote(id->string) + ",\"fields\":";
    if (!ParseFields(*fields, &field_ids, out, why))
      return false;
    *out += "}";
  }
  *out += "]";
  return true;
}

// A values object (submit, fill): ids to strings.
bool ParseValues(const JsonValue* v, std::string* out, std::string* why) {
  if (!v || v->type != Type::kObject ||
      v->object.size() > kAutofillMaxFields) {
    *why = "values is not an object of at most " +
           std::to_string(kAutofillMaxFields) + " members";
    return false;
  }
  std::set<std::string> seen;
  *out += "{";
  bool first = true;
  for (const auto& [key, value] : v->object) {
    if (!IsAutofillId(key) || !seen.insert(key).second) {
      *why = "a values key is not a field id, or repeated";
      return false;
    }
    if (!IsText(value, kAutofillMaxValueBytes, true)) {
      *why = "a value is not a string, or too long";
      return false;
    }
    if (!first)
      *out += ",";
    first = false;
    *out += JsonQuote(key) + ":" + JsonQuote(value.string);
  }
  *out += "}";
  return true;
}

bool ParseIdMember(const std::map<std::string, const JsonValue*>& m,
                   const char* key, std::string* out, std::string* why) {
  const JsonValue* v = Get(m, key);
  if (!v || v->type != Type::kString || !IsAutofillId(v->string)) {
    *why = std::string(key) + " is missing or malformed";
    return false;
  }
  *out += std::string(",\"") + key + "\":" + JsonQuote(v->string);
  return true;
}

// --- The registry
// ---------------------------------------------------------------

struct Pending {
  uint64_t owner = 0;
  AutofillKind kind = AutofillKind::kFormFound;
  bool user_activation = false;
  AutofillDone done;
};

struct Registry {
  std::mutex mutex;
  laufey_autofill_fn handler = nullptr;
  void* user_data = nullptr;
  uint64_t next_id = 1;
  uint64_t next_owner = 1;
  std::map<uint64_t, Pending> pending;
};

Registry& R() {
  static Registry* r = new Registry();  // never freed: any thread, any time
  return *r;
}

void DropAll(std::vector<AutofillDone>* dropped) {
  for (auto& fn : *dropped) {
    if (fn)
      fn(nullptr);
  }
}

}  // namespace

const char* AutofillKindName(AutofillKind kind) {
  switch (kind) {
    case AutofillKind::kFormFound:
      return "form-found";
    case AutofillKind::kFocus:
      return "focus";
    case AutofillKind::kKeyIcon:
      return "key-icon";
    case AutofillKind::kPick:
      return "pick";
    case AutofillKind::kSubmit:
      return "submit";
  }
  return "?";
}

bool ParseAutofillMessage(const std::string& text, AutofillMessage* out,
                          std::string* why) {
  if (text.empty() || text.size() > kAutofillMaxMessageBytes) {
    *why = "the message is empty or too large";
    return false;
  }
  JsonValue root;
  std::string error;
  if (!JsonReader(text).ParseDocument(&root, &error) ||
      root.type != Type::kObject) {
    *why = "the message is not a JSON object";
    return false;
  }
  const JsonValue* kind_v = nullptr;
  for (const auto& [key, value] : root.object) {
    if (key == "kind")
      kind_v = &value;
  }
  AutofillMessage m;
  if (!kind_v || kind_v->type != Type::kString ||
      !KindOf(kind_v->string, &m.kind)) {
    *why = "the message's kind is missing or unknown";
    return false;
  }
  std::set<std::string> allowed = {"kind", "origin",
                                   "sameOriginWithAncestors"};
  switch (m.kind) {
    case AutofillKind::kFormFound:
      allowed.insert("forms");
      break;
    case AutofillKind::kFocus:
      allowed.insert({"formId", "fieldId"});
      break;
    case AutofillKind::kKeyIcon:
      allowed.insert({"formId", "fieldId", "userActivation"});
      break;
    case AutofillKind::kPick:
      allowed.insert({"formId", "accountId", "userActivation"});
      break;
    case AutofillKind::kSubmit:
      allowed.insert({"formId", "values", "userActivation"});
      break;
  }
  std::map<std::string, const JsonValue*> mm;
  if (!Members(root, allowed, &mm)) {
    *why = "the message has an unknown or repeated member";
    return false;
  }
  const JsonValue* origin = Get(mm, "origin");
  const JsonValue* same = Get(mm, "sameOriginWithAncestors");
  if (!origin || !IsText(*origin, 2048, false) || !same ||
      same->type != Type::kBool) {
    *why = "the message's origin or ancestors are missing";
    return false;
  }
  m.origin = origin->string;
  m.same_origin_with_ancestors = same->boolean;
  if (m.kind == AutofillKind::kKeyIcon || m.kind == AutofillKind::kPick ||
      m.kind == AutofillKind::kSubmit) {
    const JsonValue* ua = Get(mm, "userActivation");
    if (!ua || ua->type != Type::kBool) {
      *why = "userActivation is missing";
      return false;
    }
    m.user_activation = ua->boolean;
  }
  switch (m.kind) {
    case AutofillKind::kFormFound:
      if (!ParseForms(Get(mm, "forms"), &m.body, why))
        return false;
      break;
    case AutofillKind::kFocus:
    case AutofillKind::kKeyIcon:
      if (!ParseIdMember(mm, "formId", &m.body, why) ||
          !ParseIdMember(mm, "fieldId", &m.body, why))
        return false;
      break;
    case AutofillKind::kPick: {
      if (!ParseIdMember(mm, "formId", &m.body, why))
        return false;
      const JsonValue* account = Get(mm, "accountId");
      if (!account || !IsText(*account, kAutofillMaxAccountIdBytes, false)) {
        *why = "accountId is missing or malformed";
        return false;
      }
      m.body += ",\"accountId\":" + JsonQuote(account->string);
      break;
    }
    case AutofillKind::kSubmit:
      if (!ParseIdMember(mm, "formId", &m.body, why))
        return false;
      m.body += ",\"values\":";
      if (!ParseValues(Get(mm, "values"), &m.body, why))
        return false;
      break;
  }
  if (m.kind != AutofillKind::kFormFound && m.kind != AutofillKind::kFocus)
    m.body += ",\"userActivation\":" + Bool(m.user_activation);
  *out = std::move(m);
  return true;
}

std::string AutofillEventJson(uint64_t id, const AutofillSource& source,
                              const AutofillMessage& message) {
  std::string out = "{\"id\":" + std::to_string(id) +
                    ",\"kind\":" + JsonQuote(AutofillKindName(message.kind)) +
                    ",\"webviewId\":" + std::to_string(source.webview_id) +
                    ",\"windowId\":" + std::to_string(source.window_id) +
                    ",\"partition\":" +
                    (source.has_partition ? JsonQuote(source.partition)
                                          : std::string("null")) +
                    ",\"frame\":{\"origin\":" + JsonQuote(source.origin) +
                    ",\"topOrigin\":" + JsonQuote(source.top_origin) +
                    ",\"sameOriginWithAncestors\":" +
                    Bool(source.same_origin_with_ancestors) + "}";
  out += message.body;
  out += "}";
  return out;
}

AutofillAnswerCheck CheckAutofillAnswer(AutofillKind kind,
                                        bool user_activation,
                                        const std::string& answer,
                                        std::string* page_json,
                                        std::string* why) {
  JsonValue root;
  std::string error;
  if (answer.size() > kAutofillMaxMessageBytes ||
      !JsonReader(answer).ParseDocument(&root, &error) ||
      root.type != Type::kObject) {
    *why = "the answer is not a JSON object";
    return AutofillAnswerCheck::kInvalid;
  }
  std::string name;
  bool has_values = false;
  for (const auto& [key, value] : root.object) {
    if (key == "kind" && value.type == Type::kString)
      name = value.string;
    if (key == "values")
      has_values = true;
  }
  bool offerable =
      kind == AutofillKind::kFormFound || kind == AutofillKind::kFocus;
  bool fillable = kind == AutofillKind::kKeyIcon || kind == AutofillKind::kPick;
  if (kind == AutofillKind::kSubmit) {
    *why = "a submit takes no answer";
    return AutofillAnswerCheck::kInvalid;
  }
  std::map<std::string, const JsonValue*> m;
  if (name == "none") {
    if (!Members(root, {"kind"}, &m)) {
      *why = has_values ? "values travel only in a fill"
                        : "a none answer has only its kind";
      return has_values ? AutofillAnswerCheck::kRefused
                        : AutofillAnswerCheck::kInvalid;
    }
    *page_json = "{\"kind\":\"none\"}";
    return AutofillAnswerCheck::kOk;
  }
  if (name == "offer") {
    // Never values in an offer: refused before anything else is read.
    if (has_values) {
      *why = "values travel only in a fill";
      return AutofillAnswerCheck::kRefused;
    }
    if (!offerable) {
      *why = "an offer answers only form-found or focus";
      return AutofillAnswerCheck::kRefused;
    }
    if (!Members(root, {"kind", "fields", "accounts", "generate"}, &m)) {
      *why = "an offer has an unknown or repeated member";
      return AutofillAnswerCheck::kInvalid;
    }
    const JsonValue* fields = Get(m, "fields");
    const JsonValue* accounts = Get(m, "accounts");
    const JsonValue* generate = Get(m, "generate");
    if (!fields || fields->type != Type::kArray || fields->array.empty() ||
        fields->array.size() > kAutofillMaxFields) {
      *why = "an offer's fields are not an array of 1.." +
             std::to_string(kAutofillMaxFields) + " ids";
      return AutofillAnswerCheck::kInvalid;
    }
    std::string out = "{\"kind\":\"offer\",\"fields\":[";
    std::set<std::string> seen;
    for (size_t i = 0; i < fields->array.size(); i++) {
      const JsonValue& f = fields->array[i];
      if (f.type != Type::kString || !IsAutofillId(f.string) ||
          !seen.insert(f.string).second) {
        *why = "an offer's field id is malformed or repeated";
        return AutofillAnswerCheck::kInvalid;
      }
      out += (i ? "," : "") + JsonQuote(f.string);
    }
    out += "],\"accounts\":[";
    if (accounts && (accounts->type != Type::kArray ||
                     accounts->array.size() > kAutofillMaxAccounts)) {
      *why = "an offer's accounts are not an array of at most " +
             std::to_string(kAutofillMaxAccounts);
      return AutofillAnswerCheck::kInvalid;
    }
    if (accounts) {
      std::set<std::string> ids;
      for (size_t i = 0; i < accounts->array.size(); i++) {
        const JsonValue& account = accounts->array[i];
        if (account.type != Type::kObject) {
          *why = "an account is not an object";
          return AutofillAnswerCheck::kInvalid;
        }
        // Only what the chooser shows: an account with a password (or any
        // other member) in it is refused.
        for (const auto& [key, value] : account.object) {
          if (key != "id" && key != "label" && key != "site") {
            *why = "an account has members other than id, label and site";
            return AutofillAnswerCheck::kRefused;
          }
        }
        std::map<std::string, const JsonValue*> a;
        if (!Members(account, {"id", "label", "site"}, &a)) {
          *why = "an account repeats a member";
          return AutofillAnswerCheck::kInvalid;
        }
        const JsonValue* id = Get(a, "id");
        const JsonValue* label = Get(a, "label");
        const JsonValue* site = Get(a, "site");
        if (!id || !IsText(*id, kAutofillMaxAccountIdBytes, false) ||
            id->string == "generate" || !ids.insert(id->string).second ||
            !label || !IsText(*label, kAutofillMaxLabelBytes, false) ||
            (site && !IsText(*site, kAutofillMaxLabelBytes, true))) {
          *why = "an account's id, label or site is malformed";
          return AutofillAnswerCheck::kInvalid;
        }
        out += (i ? "," : "");
        out += "{\"id\":" + JsonQuote(id->string) +
               ",\"label\":" + JsonQuote(label->string);
        if (site)
          out += ",\"site\":" + JsonQuote(site->string);
        out += "}";
      }
    }
    if (generate && generate->type != Type::kBool) {
      *why = "an offer's generate is not a boolean";
      return AutofillAnswerCheck::kInvalid;
    }
    out += "],\"generate\":" + Bool(generate && generate->boolean) + "}";
    *page_json = std::move(out);
    return AutofillAnswerCheck::kOk;
  }
  if (name == "fill") {
    if (!fillable) {
      *why = "a fill answers only key-icon or pick";
      return AutofillAnswerCheck::kRefused;
    }
    if (!user_activation) {
      *why = "a fill needs the user's own click";
      return AutofillAnswerCheck::kRefused;
    }
    if (!Members(root, {"kind", "values"}, &m)) {
      *why = "a fill has an unknown or repeated member";
      return AutofillAnswerCheck::kInvalid;
    }
    const JsonValue* values = Get(m, "values");
    if (!values || values->type != Type::kObject || values->object.empty()) {
      *why = "a fill's values are missing or empty";
      return AutofillAnswerCheck::kInvalid;
    }
    std::string out = "{\"kind\":\"fill\",\"values\":";
    if (!ParseValues(values, &out, why))
      return AutofillAnswerCheck::kInvalid;
    out += "}";
    *page_json = std::move(out);
    return AutofillAnswerCheck::kOk;
  }
  *why = "the answer's kind is not offer, fill or none";
  return AutofillAnswerCheck::kInvalid;
}

void SetAutofillHandler(laufey_autofill_fn handler, void* user_data) {
  std::vector<AutofillDone> dropped;
  {
    std::lock_guard<std::mutex> lock(R().mutex);
    R().handler = handler;
    R().user_data = handler ? user_data : nullptr;
    if (!handler) {
      for (auto& [id, p] : R().pending)
        dropped.push_back(std::move(p.done));
      R().pending.clear();
    }
  }
  DropAll(&dropped);
}

bool HasAutofillHandler() {
  std::lock_guard<std::mutex> lock(R().mutex);
  return R().handler != nullptr;
}

uint64_t NewAutofillOwner() {
  std::lock_guard<std::mutex> lock(R().mutex);
  return R().next_owner++;
}

uint64_t DeliverAutofillEvent(uint64_t owner, const AutofillSource& source,
                              const AutofillMessage& message,
                              AutofillDone on_done) {
  laufey_autofill_fn handler;
  void* user_data;
  uint64_t id;
  std::vector<AutofillDone> dropped;
  bool waits = message.kind != AutofillKind::kSubmit;
  {
    std::lock_guard<std::mutex> lock(R().mutex);
    if (!R().handler)
      return 0;
    handler = R().handler;
    user_data = R().user_data;
    id = R().next_id++;
    if (waits) {
      // The owner's oldest waiting events make room.
      size_t mine = 0;
      for (const auto& [pid, p] : R().pending)
        mine += p.owner == owner;
      for (auto it = R().pending.begin();
           it != R().pending.end() && mine >= kAutofillMaxPendingPerOwner;) {
        if (it->second.owner == owner) {
          dropped.push_back(std::move(it->second.done));
          it = R().pending.erase(it);
          mine--;
        } else {
          ++it;
        }
      }
      Pending p;
      p.owner = owner;
      p.kind = message.kind;
      p.user_activation = message.user_activation;
      p.done = std::move(on_done);
      R().pending[id] = std::move(p);
    }
  }
  DropAll(&dropped);
  std::string event = AutofillEventJson(id, source, message);
  handler(user_data, event.c_str());
  if (!waits && on_done)
    on_done(nullptr);
  return id;
}

void WithdrawAutofillEvents(uint64_t owner) {
  std::vector<AutofillDone> dropped;
  {
    std::lock_guard<std::mutex> lock(R().mutex);
    for (auto it = R().pending.begin(); it != R().pending.end();) {
      if (it->second.owner == owner) {
        dropped.push_back(std::move(it->second.done));
        it = R().pending.erase(it);
      } else {
        ++it;
      }
    }
  }
  DropAll(&dropped);
}

int32_t RespondAutofill(uint64_t id, const char* answer_json) {
  if (!answer_json)
    return LAUFEY_WEBVIEW_INVALID;
  AutofillKind kind;
  bool user_activation;
  {
    std::lock_guard<std::mutex> lock(R().mutex);
    auto it = R().pending.find(id);
    if (it == R().pending.end()) {
      AutofillTrace("an answer for an event that isn't waiting");
      return LAUFEY_WEBVIEW_INVALID;
    }
    kind = it->second.kind;
    user_activation = it->second.user_activation;
  }
  std::string page, why;
  AutofillAnswerCheck check =
      CheckAutofillAnswer(kind, user_activation, answer_json, &page, &why);
  if (check != AutofillAnswerCheck::kOk) {
    AutofillTrace(why.c_str());
    return check == AutofillAnswerCheck::kRefused ? LAUFEY_WEBVIEW_NOT_ALLOWED
                                                  : LAUFEY_WEBVIEW_INVALID;
  }
  AutofillDone done;
  {
    std::lock_guard<std::mutex> lock(R().mutex);
    auto it = R().pending.find(id);
    // Answered or dropped while the answer was checked.
    if (it == R().pending.end())
      return LAUFEY_WEBVIEW_INVALID;
    done = std::move(it->second.done);
    R().pending.erase(it);
  }
  if (done)
    done(&page);
  return LAUFEY_WEBVIEW_OK;
}

void AutofillTrace(const char* what) {
  static const bool on = [] {
    const char* v = std::getenv("LAUFEY_TRACE_AUTOFILL");
    return v && *v && std::string(v) != "0";
  }();
  if (on && what) {
    std::fprintf(stderr, "laufey autofill: %s\n", what);
    std::fflush(stderr);
  }
}

size_t PendingAutofillEventsForTesting() {
  std::lock_guard<std::mutex> lock(R().mutex);
  return R().pending.size();
}

}  // namespace laufey_common

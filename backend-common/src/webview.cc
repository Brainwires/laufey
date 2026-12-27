// Copyright 2025 Divy Srivastava. All rights reserved. MIT license.
//
// Child web views (API 58): the shared rules (laufey_webview.h).

#include "laufey_webview.h"

#include <algorithm>
#include <atomic>
#include <climits>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <system_error>

#include "json_reader.h"
#include "laufey_downloads.h"
#include "laufey_external_links.h"

namespace laufey_common {

namespace {

using json::JsonReader;
using json::JsonValue;

const JsonValue* Field(const JsonValue& object, const char* key) {
  for (const auto& kv : object.object) {
    if (kv.first == key)
      return &kv.second;
  }
  return nullptr;
}

bool ReadNumber(const JsonValue& object, const char* key, double* out,
                std::string* error) {
  const JsonValue* v = Field(object, key);
  if (!v || v->type != JsonValue::Type::kNumber) {
    *error = std::string("\"") + key + "\" must be a number";
    return false;
  }
  *out = v->number;
  return true;
}

// An optional string field: absent leaves `out` alone.
bool ReadOptionalString(const JsonValue& object, const char* key,
                        std::string* out, bool* present, std::string* error) {
  const JsonValue* v = Field(object, key);
  *present = v != nullptr && v->type != JsonValue::Type::kNull;
  if (!*present)
    return true;
  if (v->type != JsonValue::Type::kString) {
    *error = std::string("\"") + key + "\" must be a string";
    return false;
  }
  *out = v->string;
  return true;
}

bool StartsWith(const std::string& s, const char* prefix) {
  return s.rfind(prefix, 0) == 0;
}

std::string Lower(std::string s) {
  for (char& c : s) {
    if (c >= 'A' && c <= 'Z')
      c = static_cast<char>(c - 'A' + 'a');
  }
  return s;
}

// A JSON string literal (also a valid JS string literal: U+2028 / U+2029
// are escaped too).
std::string JsonQuote(const std::string& s) {
  std::string out = "\"";
  for (size_t i = 0; i < s.size(); ++i) {
    unsigned char c = static_cast<unsigned char>(s[i]);
    switch (c) {
      case '"':
        out += "\\\"";
        break;
      case '\\':
        out += "\\\\";
        break;
      case '\n':
        out += "\\n";
        break;
      case '\r':
        out += "\\r";
        break;
      case '\t':
        out += "\\t";
        break;
      default:
        if (c < 0x20 || c == 0x7f) {
          char buf[8];
          std::snprintf(buf, sizeof(buf), "\\u%04x", c);
          out += buf;
        } else if (c == 0xe2 && i + 2 < s.size() &&
                   static_cast<unsigned char>(s[i + 1]) == 0x80 &&
                   (static_cast<unsigned char>(s[i + 2]) == 0xa8 ||
                    static_cast<unsigned char>(s[i + 2]) == 0xa9)) {
          out += static_cast<unsigned char>(s[i + 2]) == 0xa8 ? "\\u2028"
                                                              : "\\u2029";
          i += 2;
        } else {
          out += static_cast<char>(c);
        }
    }
  }
  return out + "\"";
}

uint64_t Fnv1a64(const std::string& s, uint64_t seed) {
  uint64_t h = seed;
  for (unsigned char c : s) {
    h ^= c;
    h *= 0x100000001b3ULL;
  }
  return h;
}

#ifdef __APPLE__
constexpr bool kForMac = true;
#else
constexpr bool kForMac = false;
#endif

// The mark of a "forwardKeys" entry that goes before the app menu.
constexpr char kBeforeMenuMark = '!';

// "forwardKeys" (an array of accelerator strings) into canonical forms.
bool ReadForwardKeys(const JsonValue& value, std::vector<std::string>* out,
                     std::string* error) {
  if (value.type != JsonValue::Type::kArray) {
    *error = "\"forwardKeys\" must be an array of strings";
    return false;
  }
  if (value.array.size() > kMaxWebViewForwardKeys) {
    *error = "\"forwardKeys\" must have at most " +
             std::to_string(kMaxWebViewForwardKeys) + " entries";
    return false;
  }
  std::vector<std::string> keys;
  for (const JsonValue& entry : value.array) {
    if (entry.type != JsonValue::Type::kString) {
      *error = "\"forwardKeys\" must be an array of strings";
      return false;
    }
    if (entry.string.size() > kMaxWebViewForwardKeyLength) {
      *error = "a \"forwardKeys\" entry must be at most " +
               std::to_string(kMaxWebViewForwardKeyLength) + " characters";
      return false;
    }
    // A leading '!' ("!CmdOrCtrl+W"): before the app menu's accelerators.
    // '!' is never a key of its own (keys are physical: "Shift+1").
    const bool before_menu =
        !entry.string.empty() && entry.string[0] == kBeforeMenuMark;
    Accelerator accel;
    std::string why;
    if (!ParseAccelerator(before_menu ? entry.string.substr(1) : entry.string,
                          kForMac, &accel, &why)) {
      *error = "\"forwardKeys\": " + why;
      return false;
    }
    std::string canonical =
        (before_menu ? std::string(1, kBeforeMenuMark) : std::string()) +
        CanonicalAccelerator(accel);
    if (std::find(keys.begin(), keys.end(), canonical) == keys.end())
      keys.push_back(std::move(canonical));
  }
  *out = std::move(keys);
  return true;
}

// A DOM `code` as an accelerator key (KeyKind / NamedKey).
bool KeyFromCode(const std::string& code, Accelerator* a) {
  if (code.size() == 4 && StartsWith(code, "Key") && code[3] >= 'A' &&
      code[3] <= 'Z') {
    a->kind = KeyKind::kLetter;
    a->ch = code[3];
    return true;
  }
  if (code.size() == 6 && StartsWith(code, "Digit") && code[5] >= '0' &&
      code[5] <= '9') {
    a->kind = KeyKind::kDigit;
    a->ch = code[5];
    return true;
  }
  if (code.size() == 7 && StartsWith(code, "Numpad") && code[6] >= '0' &&
      code[6] <= '9') {
    a->kind = KeyKind::kNumpad;
    a->number = code[6] - '0';
    a->named = NamedKey::kNone;
    return true;
  }
  if (code.size() >= 2 && code.size() <= 3 && code[0] == 'F' &&
      code[1] >= '1' && code[1] <= '9') {
    int n = code[1] - '0';
    if (code.size() == 3) {
      if (code[2] < '0' || code[2] > '9')
        return false;
      n = n * 10 + (code[2] - '0');
    }
    if (n > 24)
      return false;
    a->kind = KeyKind::kFunction;
    a->number = n;
    return true;
  }
  static const struct {
    const char* code;
    char ch;
  } kPunct[] = {
      {"Minus", '-'},        {"Equal", '='},      {"BracketLeft", '['},
      {"BracketRight", ']'}, {"Backslash", '\\'}, {"Semicolon", ';'},
      {"Quote", '\''},       {"Comma", ','},      {"Period", '.'},
      {"Slash", '/'},        {"Backquote", '`'}};
  for (const auto& p : kPunct) {
    if (code == p.code) {
      a->kind = KeyKind::kPunct;
      a->ch = p.ch;
      return true;
    }
  }
  static const struct {
    const char* code;
    KeyKind kind;
    NamedKey key;
  } kNamed[] = {
      {"Space", KeyKind::kNamed, NamedKey::kSpace},
      {"Tab", KeyKind::kNamed, NamedKey::kTab},
      {"Backspace", KeyKind::kNamed, NamedKey::kBackspace},
      {"Delete", KeyKind::kNamed, NamedKey::kDelete},
      {"Insert", KeyKind::kNamed, NamedKey::kInsert},
      {"Enter", KeyKind::kNamed, NamedKey::kEnter},
      {"NumpadEnter", KeyKind::kNamed, NamedKey::kEnter},
      {"Escape", KeyKind::kNamed, NamedKey::kEscape},
      {"ArrowUp", KeyKind::kNamed, NamedKey::kUp},
      {"ArrowDown", KeyKind::kNamed, NamedKey::kDown},
      {"ArrowLeft", KeyKind::kNamed, NamedKey::kLeft},
      {"ArrowRight", KeyKind::kNamed, NamedKey::kRight},
      {"Home", KeyKind::kNamed, NamedKey::kHome},
      {"End", KeyKind::kNamed, NamedKey::kEnd},
      {"PageUp", KeyKind::kNamed, NamedKey::kPageUp},
      {"PageDown", KeyKind::kNamed, NamedKey::kPageDown},
      {"PrintScreen", KeyKind::kNamed, NamedKey::kPrintScreen},
      {"MediaPlayPause", KeyKind::kNamed, NamedKey::kMediaPlayPause},
      {"MediaTrackNext", KeyKind::kNamed, NamedKey::kMediaNextTrack},
      {"MediaTrackPrevious", KeyKind::kNamed, NamedKey::kMediaPreviousTrack},
      {"MediaStop", KeyKind::kNamed, NamedKey::kMediaStop},
      {"AudioVolumeUp", KeyKind::kNamed, NamedKey::kVolumeUp},
      {"AudioVolumeDown", KeyKind::kNamed, NamedKey::kVolumeDown},
      {"AudioVolumeMute", KeyKind::kNamed, NamedKey::kVolumeMute},
      {"NumpadDecimal", KeyKind::kNumpad, NamedKey::kNumDecimal},
      {"NumpadAdd", KeyKind::kNumpad, NamedKey::kNumAdd},
      {"NumpadSubtract", KeyKind::kNumpad, NamedKey::kNumSubtract},
      {"NumpadMultiply", KeyKind::kNumpad, NamedKey::kNumMultiply},
      {"NumpadDivide", KeyKind::kNumpad, NamedKey::kNumDivide},
  };
  for (const auto& n : kNamed) {
    if (code == n.code) {
      a->kind = n.kind;
      a->named = n.key;
      return true;
    }
  }
  return false;
}

int HexNibble(char c) {
  if (c >= '0' && c <= '9')
    return c - '0';
  if (c >= 'a' && c <= 'f')
    return 10 + (c - 'a');
  if (c >= 'A' && c <= 'F')
    return 10 + (c - 'A');
  return -1;
}

}  // namespace

bool ParseWebViewColor(const std::string& input, WebViewColor* out) {
  if (!out)
    return false;
  if (Lower(input) == "transparent") {
    *out = {0, 0, 0, 0};
    return true;
  }
  if (input.empty() || input[0] != '#')
    return false;
  const size_t len = input.size();
  if (len != 4 && len != 7 && len != 9)
    return false;
  int nibbles[8] = {};
  for (size_t i = 1; i < len; ++i) {
    int v = HexNibble(input[i]);
    if (v < 0)
      return false;
    nibbles[i - 1] = v;
  }
  if (len == 4) {
    out->r = static_cast<uint8_t>((nibbles[0] << 4) | nibbles[0]);
    out->g = static_cast<uint8_t>((nibbles[1] << 4) | nibbles[1]);
    out->b = static_cast<uint8_t>((nibbles[2] << 4) | nibbles[2]);
    out->a = 255;
    return true;
  }
  out->r = static_cast<uint8_t>((nibbles[0] << 4) | nibbles[1]);
  out->g = static_cast<uint8_t>((nibbles[2] << 4) | nibbles[3]);
  out->b = static_cast<uint8_t>((nibbles[4] << 4) | nibbles[5]);
  out->a = len == 9 ? static_cast<uint8_t>((nibbles[6] << 4) | nibbles[7])
                    : static_cast<uint8_t>(255);
  return true;
}

bool IsValidWebViewBounds(double x, double y, double width, double height) {
  const double kMax = 1e6;
  for (double v : {x, y, width, height}) {
    if (!std::isfinite(v) || v < -kMax || v > kMax)
      return false;
  }
  return width >= 0 && height >= 0;
}

bool IsAllowedWebViewUrl(const std::string& url) {
  return IsAllowedExternalLinkUrl(url);
}

bool IsAllowedWebViewNavigation(const std::string& url) {
  if (IsAllowedWebViewUrl(url))
    return true;
  std::string lower = Lower(url);
  return lower == "about:blank" || lower == "about:srcdoc";
}

bool IsValidPartitionName(const std::string& name) {
  if (name.empty() || name.size() > 64)
    return false;
  auto alnum = [](char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9');
  };
  if (!alnum(name[0]))
    return false;
  for (char c : name) {
    if (!alnum(c) && c != '.' && c != '_' && c != ':' && c != '-')
      return false;
  }
  return true;
}

bool IsEphemeralPartition(const std::string& name) {
  return name == "ephemeral" || StartsWith(name, "ephemeral:");
}

std::string PartitionDirName(const std::string& name) {
  std::string out = name;
  for (char& c : out) {
    if (c == ':')
      c = '~';
  }
  return out;
}

std::array<uint8_t, 16> PartitionUuid(const std::string& name) {
  const std::string key = "laufey-webview-partition:" + name;
  uint64_t hi = Fnv1a64(key, 0xcbf29ce484222325ULL);
  uint64_t lo = Fnv1a64(key, 0x84222325cbf29ce4ULL ^ hi);
  std::array<uint8_t, 16> out{};
  for (int i = 0; i < 8; ++i) {
    out[i] = static_cast<uint8_t>(hi >> (56 - 8 * i));
    out[8 + i] = static_cast<uint8_t>(lo >> (56 - 8 * i));
  }
  out[6] = static_cast<uint8_t>((out[6] & 0x0f) | 0x50);  // version 5
  out[8] = static_cast<uint8_t>((out[8] & 0x3f) | 0x80);  // RFC 4122 variant
  return out;
}

std::string PartitionUuidString(const std::string& name) {
  std::array<uint8_t, 16> b = PartitionUuid(name);
  char buf[37];
  std::snprintf(buf, sizeof(buf),
                "%02X%02X%02X%02X-%02X%02X-%02X%02X-%02X%02X-%02X%02X%02X%02X"
                "%02X%02X",
                b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7], b[8], b[9],
                b[10], b[11], b[12], b[13], b[14], b[15]);
  return buf;
}

int32_t ParseWebViewOptions(const std::string& text, WebViewOptions* out,
                            std::string* error) {
  JsonValue root;
  std::string parse_error;
  JsonReader reader(text);
  if (!reader.ParseDocument(&root, &parse_error)) {
    *error = "the options are not JSON: " + parse_error;
    return LAUFEY_WEBVIEW_INVALID;
  }
  if (root.type != JsonValue::Type::kObject) {
    *error = "the options must be an object";
    return LAUFEY_WEBVIEW_INVALID;
  }
  WebViewOptions o;
  if (const JsonValue* url = Field(root, "url")) {
    if (url->type != JsonValue::Type::kString) {
      *error = "\"url\" must be a string";
      return LAUFEY_WEBVIEW_INVALID;
    }
    o.url = url->string;
  } else if (!Field(root, "fileUrl")) {
    *error = "\"url\" must be a string";
    return LAUFEY_WEBVIEW_INVALID;
  }
  if (!ReadNumber(root, "x", &o.bounds.x, error) ||
      !ReadNumber(root, "y", &o.bounds.y, error) ||
      !ReadNumber(root, "width", &o.bounds.width, error) ||
      !ReadNumber(root, "height", &o.bounds.height, error))
    return LAUFEY_WEBVIEW_INVALID;
  if (!IsValidWebViewBounds(o.bounds.x, o.bounds.y, o.bounds.width,
                            o.bounds.height)) {
    *error =
        "the bounds must be finite, within 1e6, with a width and height "
        "of 0 or more";
    return LAUFEY_WEBVIEW_INVALID;
  }

  bool present = false;
  if (!ReadOptionalString(root, "partition", &o.partition, &present, error))
    return LAUFEY_WEBVIEW_INVALID;
  if (!IsValidPartitionName(o.partition)) {
    *error =
        "\"partition\" must be 1 to 64 characters of A-Z a-z 0-9 . _ : -, "
        "starting with a letter or digit";
    return LAUFEY_WEBVIEW_INVALID;
  }

  if (const JsonValue* v = Field(root, "visible")) {
    if (v->type != JsonValue::Type::kBool) {
      *error = "\"visible\" must be a boolean";
      return LAUFEY_WEBVIEW_INVALID;
    }
    o.visible = v->boolean;
  }

  std::string value;
  if (!ReadOptionalString(root, "allowPopups", &value, &present, error))
    return LAUFEY_WEBVIEW_INVALID;
  if (present) {
    if (value == "same-view") {
      o.popups = WebViewPopups::kSameView;
    } else if (value == "browser") {
      o.popups = WebViewPopups::kBrowser;
    } else if (value == "deny") {
      o.popups = WebViewPopups::kDeny;
    } else if (value == "window") {
      o.popups = WebViewPopups::kWindow;
    } else {
      *error =
          "\"allowPopups\" must be \"deny\", \"same-view\", \"browser\" or "
          "\"window\"";
      return LAUFEY_WEBVIEW_INVALID;
    }
  }
  if (!ReadOptionalString(root, "downloads", &value, &present, error))
    return LAUFEY_WEBVIEW_INVALID;
  if (present) {
    if (value == "deny") {
      o.downloads = WebViewDownloads::kDeny;
    } else if (value == "ask") {
      o.downloads = WebViewDownloads::kAsk;
    } else if (value == "browser") {
      o.downloads = WebViewDownloads::kBrowser;
    } else if (value == "app") {
      o.downloads = WebViewDownloads::kApp;
    } else {
      *error =
          "\"downloads\" must be \"deny\", \"ask\", \"browser\" or \"app\"";
      return LAUFEY_WEBVIEW_INVALID;
    }
  }
  if (!ReadOptionalString(root, "permissions", &value, &present, error))
    return LAUFEY_WEBVIEW_INVALID;
  if (present) {
    if (value == "deny") {
      o.permissions = WebViewPermissions::kDeny;
    } else if (value == "ask") {
      o.permissions = WebViewPermissions::kAsk;
    } else if (value == "app") {
      o.permissions = WebViewPermissions::kApp;
    } else {
      *error = "\"permissions\" must be \"deny\", \"ask\" or \"app\"";
      return LAUFEY_WEBVIEW_INVALID;
    }
  }
  if (!ReadOptionalString(root, "contextMenu", &value, &present, error))
    return LAUFEY_WEBVIEW_INVALID;
  if (present) {
    if (value == "app") {
      o.app_context_menu = true;
    } else if (value != "native") {
      *error = "\"contextMenu\" must be \"native\" or \"app\"";
      return LAUFEY_WEBVIEW_INVALID;
    }
  }
  for (auto [key, field] :
       {std::pair<const char*, bool*>{"clipboardRead", &o.clipboard_read},
        {"clipboardWrite", &o.clipboard_write}}) {
    if (const JsonValue* v = Field(root, key)) {
      if (v->type != JsonValue::Type::kBool) {
        *error = std::string("\"") + key + "\" must be a boolean";
        return LAUFEY_WEBVIEW_INVALID;
      }
      *field = v->boolean;
    }
  }
  if (const JsonValue* v = Field(root, "forwardKeys")) {
    if (v->type != JsonValue::Type::kNull &&
        !ReadForwardKeys(*v, &o.forward_keys, error))
      return LAUFEY_WEBVIEW_INVALID;
  }
  if (!ReadOptionalString(root, "userAgent", &o.user_agent, &present, error))
    return LAUFEY_WEBVIEW_INVALID;
  if (present) {
    if (o.user_agent.size() > 1024) {
      *error = "\"userAgent\" must be at most 1024 characters";
      return LAUFEY_WEBVIEW_INVALID;
    }
    for (unsigned char c : o.user_agent) {
      if (c < 0x20 || c == 0x7f) {
        *error = "\"userAgent\" must not contain control characters";
        return LAUFEY_WEBVIEW_INVALID;
      }
    }
  }

  // API 69 optional fields.
  for (auto [key, has_field, field] :
       {std::tuple<const char*, bool*, bool*>{"inspectable", &o.has_inspectable,
                                              &o.inspectable},
        {"blockThirdPartyCookies", &o.has_block_third_party_cookies,
         &o.block_third_party_cookies},
        {"globalPrivacyControl", &o.has_global_privacy_control,
         &o.global_privacy_control}}) {
    if (const JsonValue* v = Field(root, key)) {
      if (v->type != JsonValue::Type::kNull) {
        if (v->type != JsonValue::Type::kBool) {
          *error = std::string("\"") + key + "\" must be a boolean";
          return LAUFEY_WEBVIEW_INVALID;
        }
        *has_field = true;
        *field = v->boolean;
      }
    }
  }
  // API 72 optional fields.
  if (const JsonValue* v = Field(root, "isolatedProcess")) {
    if (v->type != JsonValue::Type::kNull) {
      if (v->type != JsonValue::Type::kBool) {
        *error = "\"isolatedProcess\" must be a boolean";
        return LAUFEY_WEBVIEW_INVALID;
      }
      o.isolated_process = v->boolean;
    }
  }
  // API 73 optional fields.
  if (!ReadOptionalString(root, "autoplayPolicy", &value, &present, error))
    return LAUFEY_WEBVIEW_INVALID;
  if (present) {
    if (value == "allow") {
      o.autoplay_policy = AutoplayPolicy::Allow;
    } else if (value == "user-gesture") {
      o.autoplay_policy = AutoplayPolicy::UserGesture;
    } else if (value == "no-audio") {
      o.autoplay_policy = AutoplayPolicy::NoAudio;
    } else {
      *error =
          "\"autoplayPolicy\" must be \"allow\", \"user-gesture\" or "
          "\"no-audio\"";
      return LAUFEY_WEBVIEW_INVALID;
    }
    o.has_autoplay_policy = true;
  }
  if (!ReadOptionalString(root, "backgroundColor", &value, &present, error))
    return LAUFEY_WEBVIEW_INVALID;
  if (present) {
    if (!ParseWebViewColor(value, &o.background_color)) {
      *error =
          "\"backgroundColor\" must be \"transparent\" or #RGB, #RRGGBB, or "
          "#RRGGBBAA";
      return LAUFEY_WEBVIEW_INVALID;
    }
    o.has_background_color = true;
  }
  bool has_file_url = false;
  if (!ReadOptionalString(root, "fileUrl", &o.file_url, &has_file_url, error))
    return LAUFEY_WEBVIEW_INVALID;
  bool has_read_access = false;
  if (!ReadOptionalString(root, "readAccessUrl", &o.read_access_url,
                          &has_read_access, error))
    return LAUFEY_WEBVIEW_INVALID;
  if (has_file_url) {
    if (!has_read_access || o.read_access_url.empty()) {
      *error = "\"readAccessUrl\" is required with \"fileUrl\"";
      return LAUFEY_WEBVIEW_INVALID;
    }
    if (!IsAllowedWebViewFileUrl(o.file_url, o.read_access_url)) {
      *error =
          "\"fileUrl\" is not a valid file:// URL inside \"readAccessUrl\"";
      return LAUFEY_WEBVIEW_NOT_ALLOWED_URL;
    }
    if (o.url.empty())
      o.url = o.file_url;
  } else if (!IsAllowedWebViewUrl(o.url)) {
    *error = "only http(s) URLs with a host can be loaded";
    return LAUFEY_WEBVIEW_NOT_ALLOWED_URL;
  }
  *out = std::move(o);
  return LAUFEY_WEBVIEW_OK;
}

// --- JSON -------------------------------------------------------------------

namespace {
const char* Bool(bool b) {
  return b ? "true" : "false";
}

std::string Number(double v) {
  if (!std::isfinite(v))
    return "0";
  // Bounds are within 1e6 CSS pixels: 4 decimals is finer than any device
  // pixel, then trailing zeros go.
  char buf[64];
  std::snprintf(buf, sizeof(buf), "%.4f", v);
  std::string s = buf;
  // Under a comma-decimal locale (setlocale in a GTK process) snprintf writes
  // ','; JSON needs '.'.
  for (char& c : s) {
    if (c == ',')
      c = '.';
  }
  size_t dot = s.find('.');
  if (dot != std::string::npos) {
    while (!s.empty() && s.back() == '0')
      s.pop_back();
    if (!s.empty() && s.back() == '.')
      s.pop_back();
  }
  if (s == "-0")
    s = "0";
  return s;
}
}  // namespace

std::string WebViewTitleJson(const std::string& title) {
  return "{\"title\":" + JsonQuote(title) + "}";
}

std::string WebViewUrlJson(const std::string& url, bool can_go_back,
                           bool can_go_forward) {
  return "{\"url\":" + JsonQuote(url) + ",\"canGoBack\":" + Bool(can_go_back) +
         ",\"canGoForward\":" + Bool(can_go_forward) + "}";
}

std::string WebViewLoadJson(const char* state, const std::string& url,
                            const char* error_code,
                            const std::string& error_message) {
  std::string s = state ? state : "complete";
  std::string out = "{\"state\":" + JsonQuote(s) + ",\"url\":" + JsonQuote(url);
  if (s == "failed") {
    out += ",\"error\":{\"code\":" +
           JsonQuote(error_code ? error_code : "failed") +
           ",\"message\":" + JsonQuote(error_message) + "}";
  }
  return out + "}";
}

std::string WebViewConsoleJson(const char* level, const std::string& message,
                               const std::string& source, int line) {
  std::string l = level ? level : "log";
  if (l != "log" && l != "info" && l != "warn" && l != "error" && l != "debug")
    l = "log";
  std::string out =
      "{\"level\":" + JsonQuote(l) + ",\"message\":" + JsonQuote(message);
  if (!source.empty())
    out += ",\"source\":" + JsonQuote(source);
  if (line > 0)
    out += ",\"line\":" + std::to_string(line);
  return out + "}";
}

std::string WebViewFocusJson(bool focused, const char* reason) {
  std::string out = std::string("{\"focused\":") + Bool(focused);
  if (reason)
    out += ",\"reason\":" + JsonQuote(reason);
  return out + "}";
}

const char* WebViewLinkClickDisposition(bool primary_modifier, bool shift,
                                        bool middle_button) {
  if (!primary_modifier && !middle_button)
    return nullptr;
  return shift ? kWebViewNewWindowForegroundTab
               : kWebViewNewWindowBackgroundTab;
}

std::string WebViewNewWindowJson(const std::string& url,
                                 const char* disposition) {
  return "{\"url\":" + JsonQuote(url) + ",\"disposition\":" +
         JsonQuote(disposition ? disposition : kWebViewNewWindowTab) + "}";
}

std::string WebViewNewWindowJson(const std::string& url, bool popup) {
  return WebViewNewWindowJson(
      url, popup ? kWebViewNewWindowPopup : kWebViewNewWindowTab);
}

const char* WebViewChromiumLinkClickDisposition(
    WebViewChromiumDisposition chromium, bool user_gesture, bool primary,
    bool shift, bool middle) {
  if (!user_gesture)
    return nullptr;
  switch (chromium) {
    case WebViewChromiumDisposition::kBackgroundTab:
      // Chromium gives it only to a Ctrl / Cmd or middle click, so it is one
      // even where laufey missed the input (Ctrl+Enter on a focused link).
      return shift ? kWebViewNewWindowForegroundTab
                   : kWebViewNewWindowBackgroundTab;
    case WebViewChromiumDisposition::kForegroundTab:
      // A plain target=_blank click too: only the input tells them apart.
      return shift ? WebViewLinkClickDisposition(primary, shift, middle)
                   : nullptr;
    case WebViewChromiumDisposition::kOther:
      return nullptr;
  }
  return nullptr;
}

namespace {

int ClampPopupSize(bool given, double value, int fallback) {
  if (!given || !std::isfinite(value))
    return fallback;
  double rounded = std::round(value);
  if (rounded < kWebViewPopupMinSize)
    return kWebViewPopupMinSize;
  if (rounded > kWebViewPopupMaxSize)
    return kWebViewPopupMaxSize;
  return static_cast<int>(rounded);
}

int ClampPopupPosition(bool given, double value) {
  if (!given || !std::isfinite(value))
    return 0;
  double rounded = std::round(value);
  if (rounded < -kWebViewPopupMaxPosition)
    return -kWebViewPopupMaxPosition;
  if (rounded > kWebViewPopupMaxPosition)
    return kWebViewPopupMaxPosition;
  return static_cast<int>(rounded);
}

}  // namespace

WebViewPopupGeometry WebViewPopupWindowGeometry(const WebViewPopupFeatures& f) {
  WebViewPopupGeometry g;
  g.width = ClampPopupSize(f.has_width, f.width, kWebViewPopupDefaultWidth);
  g.height = ClampPopupSize(f.has_height, f.height, kWebViewPopupDefaultHeight);
  bool has_x = f.has_x && std::isfinite(f.x);
  bool has_y = f.has_y && std::isfinite(f.y);
  g.has_position = has_x || has_y;
  g.x = ClampPopupPosition(has_x, f.x);
  g.y = ClampPopupPosition(has_y, f.y);
  return g;
}

std::string WebViewPopupWindowJson(const std::string& url, uint32_t window_id,
                                   uint32_t webview_id) {
  return "{\"url\":" + JsonQuote(url) +
         ",\"disposition\":" + JsonQuote(kWebViewNewWindowPopupWindow) +
         ",\"windowId\":" + std::to_string(window_id) +
         ",\"webviewId\":" + std::to_string(webview_id) + "}";
}

std::string WebViewPopupClosedJson(uint32_t opener_id) {
  return "{\"openerId\":" + std::to_string(opener_id) + "}";
}

namespace {

std::mutex& PopupHostMutex() {
  static auto* mu = new std::mutex();
  return *mu;
}

WebViewPopupWindowHost& PopupHost() {
  static auto* host = new WebViewPopupWindowHost();
  return *host;
}

}  // namespace

void SetWebViewPopupWindowHost(WebViewPopupWindowHost host) {
  std::lock_guard<std::mutex> lock(PopupHostMutex());
  PopupHost() = std::move(host);
}

bool HasWebViewPopupWindowHost() {
  std::lock_guard<std::mutex> lock(PopupHostMutex());
  return static_cast<bool>(PopupHost().create_window);
}

uint32_t CreateWebViewPopupWindow(const WebViewPopupGeometry& geometry) {
  std::function<uint32_t(const WebViewPopupGeometry&)> create;
  {
    std::lock_guard<std::mutex> lock(PopupHostMutex());
    create = PopupHost().create_window;
  }
  return create ? create(geometry) : 0;
}

void CloseWebViewPopupWindow(uint32_t window_id) {
  std::function<void(uint32_t)> close;
  {
    std::lock_guard<std::mutex> lock(PopupHostMutex());
    close = PopupHost().close_window;
  }
  if (close && window_id)
    close(window_id);
}

void SetWebViewPopupWindowTitle(uint32_t window_id, const std::string& title) {
  std::function<void(uint32_t, const std::string&)> set_title;
  {
    std::lock_guard<std::mutex> lock(PopupHostMutex());
    set_title = PopupHost().set_title;
  }
  if (set_title && window_id)
    set_title(window_id, title);
}

void PlaceWebViewPopupWindow(uint32_t window_id,
                             const WebViewPopupGeometry& geometry) {
  std::function<void(uint32_t, const WebViewPopupGeometry&)> place;
  {
    std::lock_guard<std::mutex> lock(PopupHostMutex());
    place = PopupHost().place_window;
  }
  if (place && window_id)
    place(window_id, geometry);
}

std::string WebViewFindResultJson(int matches, int active_match) {
  if (matches < 0)
    matches = 0;
  if (active_match < 0 || matches == 0)
    active_match = 0;
  return "{\"matches\":" + std::to_string(matches) +
         ",\"activeMatch\":" + std::to_string(active_match) + "}";
}

uint32_t WebViewWebAuthnCapabilities(uint32_t passkey_caps, bool any_rp) {
  if (!any_rp)
    return 0;
  uint32_t caps = 0;
  if (passkey_caps & LAUFEY_PASSKEY_PLATFORM_AUTHENTICATOR)
    caps |= LAUFEY_WEBVIEW_CAP_WEBAUTHN_PLATFORM;
  if (passkey_caps & LAUFEY_PASSKEY_SECURITY_KEYS)
    caps |= LAUFEY_WEBVIEW_CAP_WEBAUTHN_SECURITY_KEY;
  return caps;
}

int32_t CheckWebViewOptionsSupported(const WebViewOptions& options,
                                     uint32_t capabilities,
                                     std::string* error) {
  if (options.downloads == WebViewDownloads::kApp &&
      !(capabilities & LAUFEY_WEBVIEW_CAP_DOWNLOAD_EVENTS)) {
    if (error)
      *error = "\"downloads\": \"app\" is not supported by this engine";
    return LAUFEY_WEBVIEW_INVALID;
  }
  if (options.permissions == WebViewPermissions::kApp &&
      !(capabilities & LAUFEY_WEBVIEW_CAP_PERMISSION_REQUESTS)) {
    if (error)
      *error = "\"permissions\": \"app\" is not supported by this engine";
    return LAUFEY_WEBVIEW_INVALID;
  }
  if (options.popups == WebViewPopups::kWindow &&
      !(capabilities & LAUFEY_WEBVIEW_CAP_POPUP_WINDOWS)) {
    if (error)
      *error = "\"allowPopups\": \"window\" is not supported by this engine";
    return LAUFEY_WEBVIEW_INVALID;
  }
  return LAUFEY_WEBVIEW_OK;
}

// --- Downloads the app decides (API 59) ------------------------------------

namespace {
std::atomic<uint32_t> g_next_download_id{1};
std::atomic<uint32_t> g_next_permission_id{1};

uint32_t NextId(std::atomic<uint32_t>* counter) {
  uint32_t id = counter->fetch_add(1, std::memory_order_relaxed);
  // 2^32 ids later the counter wraps: skip 0, which means "none".
  if (id == 0)
    id = counter->fetch_add(1, std::memory_order_relaxed);
  return id;
}

bool HasControlByte(const std::string& s) {
  for (unsigned char c : s) {
    if (c < 0x20 || c == 0x7f)
      return true;
  }
  return false;
}

// Valid UTF-8 with no bidirectional override (Utf8SequenceLength's rule).
bool IsPlainUtf8(const std::string& s) {
  for (size_t i = 0; i < s.size();) {
    size_t n = downloads_internal::Utf8SequenceLength(s, i);
    if (n == 0)
      return false;
    i += n;
  }
  return true;
}

bool IsAsciiAlpha(char c) {
  return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
}
}  // namespace

uint32_t NextWebViewDownloadId() {
  return NextId(&g_next_download_id);
}

uint32_t NextWebViewPermissionId() {
  return NextId(&g_next_permission_id);
}

std::string WebViewDownloadJson(const WebViewDownloadFields& f) {
  std::string state = f.state ? f.state : kWebViewDownloadRequested;
  std::string out =
      "{\"id\":" + std::to_string(f.id) + ",\"state\":" + JsonQuote(state) +
      ",\"url\":" + JsonQuote(f.url) +
      ",\"filename\":" + JsonQuote(SanitizeDownloadFileName(f.filename));
  if (!f.mime_type.empty())
    out += ",\"mimeType\":" + JsonQuote(f.mime_type);
  if (f.total_bytes >= 0)
    out += ",\"totalBytes\":" + std::to_string(f.total_bytes);
  out += ",\"receivedBytes\":" +
         std::to_string(f.received_bytes < 0 ? 0 : f.received_bytes);
  if (!f.path.empty())
    out += ",\"path\":" + JsonQuote(f.path);
  if (f.paused)
    out += ",\"paused\":true";
  bool interrupted = state == kWebViewDownloadInterrupted;
  if (f.can_resume >= 0 &&
      (interrupted || state == kWebViewDownloadProgressing))
    out += std::string(",\"canResume\":") + Bool(f.can_resume > 0);
  if (interrupted) {
    out += ",\"reason\":" +
           JsonQuote(f.reason ? f.reason : kWebViewDownloadReasonFailed);
  }
  return out + "}";
}

int32_t WebViewDownloadAccepts(WebViewDownloadPhase phase, int32_t action,
                               bool can_pause) {
  switch (action) {
    case LAUFEY_WEBVIEW_DOWNLOAD_SAVE:
    case LAUFEY_WEBVIEW_DOWNLOAD_SAVE_AS:
      return phase == WebViewDownloadPhase::kRequested ? LAUFEY_WEBVIEW_OK
                                                       : LAUFEY_WEBVIEW_INVALID;
    case LAUFEY_WEBVIEW_DOWNLOAD_CANCEL:
      return phase == WebViewDownloadPhase::kDone ? LAUFEY_WEBVIEW_INVALID
                                                  : LAUFEY_WEBVIEW_OK;
    case LAUFEY_WEBVIEW_DOWNLOAD_PAUSE:
      if (!can_pause)
        return LAUFEY_WEBVIEW_UNSUPPORTED;
      return phase == WebViewDownloadPhase::kProgressing
                 ? LAUFEY_WEBVIEW_OK
                 : LAUFEY_WEBVIEW_INVALID;
    case LAUFEY_WEBVIEW_DOWNLOAD_RESUME:
      if (!can_pause)
        return LAUFEY_WEBVIEW_UNSUPPORTED;
      return phase == WebViewDownloadPhase::kPaused ||
                     phase == WebViewDownloadPhase::kInterrupted
                 ? LAUFEY_WEBVIEW_OK
                 : LAUFEY_WEBVIEW_INVALID;
    default:
      return LAUFEY_WEBVIEW_INVALID;
  }
}

bool IsWellFormedWebViewDownloadPath(const std::string& path, bool windows,
                                     std::string* error) {
  auto fail = [error](const char* why) {
    if (error)
      *error = why;
    return false;
  };
  if (path.empty())
    return fail("the path is empty");
  if (path.size() > 4096)
    return fail("the path is longer than 4096 bytes");
  if (HasControlByte(path) || !IsPlainUtf8(path))
    return fail("the path has control characters or is not UTF-8");
  char last = path.back();
  if (last == '/' || (windows && last == '\\'))
    return fail("the path names a directory");
  if (windows) {
    bool drive = path.size() >= 3 && IsAsciiAlpha(path[0]) && path[1] == ':' &&
                 (path[2] == '\\' || path[2] == '/');
    bool unc = path.size() >= 5 && (path[0] == '\\' || path[0] == '/') &&
               (path[1] == '\\' || path[1] == '/') && path[2] != '\\' &&
               path[2] != '/';
    if (!drive && !unc)
      return fail("the path is not absolute");
  } else if (path[0] != '/') {
    return fail("the path is not absolute");
  }
  // The file name itself: not "." or "..".
  size_t slash = path.find_last_of(windows ? "/\\" : "/");
  std::string name = slash == std::string::npos ? path : path.substr(slash + 1);
  if (name == "." || name == "..")
    return fail("the path names a directory");
  return true;
}

std::string NormalizeWebViewDownloadPath(const std::string& path) {
  static const char kVerbatimUnc[] = "\\\\?\\UNC\\";
  static const char kVerbatim[] = "\\\\?\\";
  if (path.rfind(kVerbatimUnc, 0) == 0)
    return "\\\\" + path.substr(sizeof(kVerbatimUnc) - 1);
  if (path.rfind(kVerbatim, 0) == 0)
    return path.substr(sizeof(kVerbatim) - 1);
  return path;
}

bool IsValidWebViewDownloadPath(const std::string& path, std::string* error) {
#ifdef _WIN32
  const bool windows = true;
#else
  const bool windows = false;
#endif
  if (!IsWellFormedWebViewDownloadPath(path, windows, error))
    return false;
  auto fail = [error](const char* why) {
    if (error)
      *error = why;
    return false;
  };
  std::error_code ec;
#ifdef _WIN32
  std::filesystem::path p(downloads_internal::Utf8ToWide(path));
#else
  std::filesystem::path p(path);
#endif
  std::filesystem::path parent = p.parent_path();
  if (parent.empty() || !std::filesystem::is_directory(parent, ec) || ec)
    return fail("the path's directory does not exist");
  ec.clear();
  std::filesystem::file_status st = std::filesystem::symlink_status(p, ec);
  if (!ec && std::filesystem::exists(st)) {
    if (std::filesystem::is_symlink(st))
      return fail("the path is a symbolic link");
    if (!std::filesystem::is_regular_file(st))
      return fail("the path is not a regular file");
  }
  return true;
}

bool WebViewProgressThrottle::Ready(int64_t now_ms) {
  if (sent_ && now_ms - last_ms_ < kWebViewDownloadProgressIntervalMs &&
      now_ms >= last_ms_)
    return false;
  sent_ = true;
  last_ms_ = now_ms;
  return true;
}

void WebViewDownloadPoll::Touch(int64_t now_ms) {
  armed_ = true;
  until_ms_ = now_ms + kWebViewDownloadPollGraceMs;
}

void WebViewDownloadPoll::Stop() {
  armed_ = false;
}

bool WebViewDownloadPoll::Due(int64_t now_ms) {
  if (!armed_)
    return false;
  if (now_ms > until_ms_) {
    armed_ = false;
    return false;
  }
  return true;
}

bool WebViewDownloadPollReports(WebViewDownloadPhase phase,
                                WebViewEngineDownloadState state,
                                bool user_paused, bool pause_in_flight) {
  using P = WebViewDownloadPhase;
  if (phase == P::kRequested || phase == P::kChoosing || phase == P::kDone)
    return false;
  switch (state) {
    case WebViewEngineDownloadState::kCompleted:
      return true;
    case WebViewEngineDownloadState::kInterrupted:
      return !user_paused && phase == P::kProgressing && !pause_in_flight;
    case WebViewEngineDownloadState::kInProgress:
      return false;
  }
  return false;
}

// --- Permission requests the app answers (API 59) ----------------------------

std::string WebViewPermissionRequestJson(const WebViewPermissionFields& f) {
  std::string out =
      "{\"id\":" + std::to_string(f.id) +
      ",\"state\":\"requested\",\"origin\":" + JsonQuote(f.origin) +
      ",\"permissions\":[";
  for (size_t i = 0; i < f.permissions.size(); ++i) {
    if (i)
      out += ",";
    out += JsonQuote(f.permissions[i]);
  }
  out += "]";
  if (f.frame_is_main >= 0) {
    out += std::string(",\"frame\":{\"isMain\":") + Bool(f.frame_is_main > 0);
    if (!f.frame_origin.empty())
      out += ",\"origin\":" + JsonQuote(f.frame_origin);
    out += "}";
  }
  return out + "}";
}

std::string WebViewPermissionCancelledJson(uint32_t id) {
  return "{\"id\":" + std::to_string(id) + ",\"state\":\"cancelled\"}";
}

std::string WebViewOriginOf(const std::string& url) {
  size_t colon = url.find(':');
  if (colon == std::string::npos || colon == 0)
    return std::string();
  std::string scheme = Lower(url.substr(0, colon));
  for (char c : scheme) {
    if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '+' ||
          c == '-' || c == '.'))
      return std::string();
  }
  if (url.compare(colon, 3, "://") != 0)
    return std::string();
  size_t start = colon + 3;
  size_t end = url.find_first_of("/?#", start);
  std::string authority = url.substr(
      start, end == std::string::npos ? std::string::npos : end - start);
  size_t at = authority.rfind('@');
  if (at != std::string::npos)
    authority = authority.substr(at + 1);
  if (authority.empty() || HasControlByte(authority))
    return std::string();
  std::string host = authority;
  std::string port;
  // A bracketed IPv6 literal keeps its colons.
  size_t bracket = authority.rfind(']');
  size_t port_colon = authority.rfind(':');
  if (port_colon != std::string::npos &&
      (bracket == std::string::npos || port_colon > bracket)) {
    host = authority.substr(0, port_colon);
    port = authority.substr(port_colon + 1);
  }
  if (host.empty())
    return std::string();
  for (char c : port) {
    if (c < '0' || c > '9')
      return std::string();
  }
  while (port.size() > 1 && port[0] == '0')
    port.erase(0, 1);
  if ((scheme == "http" && port == "80") ||
      (scheme == "https" && port == "443") ||
      (scheme == "ws" && port == "80") || (scheme == "wss" && port == "443"))
    port.clear();
  std::string out = scheme + "://" + Lower(host);
  if (!port.empty())
    out += ":" + port;
  return out;
}

std::string WebViewContextMenuJson(const WebViewContextMenuFields& f) {
  std::string out = "{\"x\":" + Number(f.x) + ",\"y\":" + Number(f.y);
  if (!f.link_url.empty())
    out += ",\"linkUrl\":" + JsonQuote(f.link_url);
  if (!f.image_url.empty())
    out += ",\"imageUrl\":" + JsonQuote(f.image_url);
  if (!f.selection_text.empty())
    out += ",\"selectionText\":" + JsonQuote(f.selection_text);
  out += std::string(",\"isEditable\":") + Bool(f.is_editable);
  if (f.media_type)
    out += ",\"mediaType\":" + JsonQuote(f.media_type);
  return out + "}";
}

int32_t ParseWebViewForwardKeys(const std::string& text,
                                std::vector<std::string>* out,
                                std::string* error) {
  JsonValue root;
  std::string parse_error;
  JsonReader reader(text);
  if (!reader.ParseDocument(&root, &parse_error)) {
    *error = "the keys are not JSON: " + parse_error;
    return LAUFEY_WEBVIEW_INVALID;
  }
  return ReadForwardKeys(root, out, error) ? LAUFEY_WEBVIEW_OK
                                           : LAUFEY_WEBVIEW_INVALID;
}

std::string WebViewKeyJson(const WebViewKeyFields& f) {
  return "{\"type\":" + JsonQuote(f.type ? f.type : "keydown") +
         ",\"key\":" + JsonQuote(f.key) + ",\"code\":" + JsonQuote(f.code) +
         ",\"altKey\":" + Bool(f.alt_key) + ",\"ctrlKey\":" + Bool(f.ctrl_key) +
         ",\"metaKey\":" + Bool(f.meta_key) +
         ",\"shiftKey\":" + Bool(f.shift_key) +
         ",\"repeat\":" + Bool(f.repeat) +
         ",\"forwarded\":" + Bool(f.forwarded) + "}";
}

bool WebViewKeyAccelerator(const std::string& code, bool alt, bool ctrl,
                           bool meta, bool shift, Accelerator* out) {
  Accelerator a;
  if (!KeyFromCode(code, &a))
    return false;
  a.mods = (ctrl ? kModCtrl : 0u) | (alt ? kModAlt : 0u) |
           (shift ? kModShift : 0u) | (meta ? kModSuper : 0u);
  *out = a;
  return true;
}

namespace {

// Whether `forward_keys` holds that keydown: any entry, or (`before_menu`)
// only one marked '!'.
bool KeyIn(const std::vector<std::string>& forward_keys,
           const std::string& code, bool alt, bool ctrl, bool meta, bool shift,
           bool before_menu) {
  if (forward_keys.empty())
    return false;
  Accelerator a;
  if (!WebViewKeyAccelerator(code, alt, ctrl, meta, shift, &a))
    return false;
  const std::string canonical = CanonicalAccelerator(a);
  const std::string marked = std::string(1, kBeforeMenuMark) + canonical;
  for (const std::string& k : forward_keys) {
    if (k == marked || (!before_menu && k == canonical))
      return true;
  }
  return false;
}

}  // namespace

bool WebViewKeyMatches(const std::vector<std::string>& forward_keys,
                       const std::string& code, bool alt, bool ctrl, bool meta,
                       bool shift) {
  return KeyIn(forward_keys, code, alt, ctrl, meta, shift, false);
}

bool WebViewKeyMatchesBeforeMenu(const std::vector<std::string>& forward_keys,
                                 const std::string& code, bool alt, bool ctrl,
                                 bool meta, bool shift) {
  return KeyIn(forward_keys, code, alt, ctrl, meta, shift, true);
}

void WebViewHeldKeys::Press(const std::string& code, const std::string& key) {
  if (code.empty())
    return;
  for (const auto& k : keys_) {
    if (k.first == code)
      return;
  }
  keys_.emplace_back(code, key);
}

bool WebViewHeldKeys::Release(const std::string& code, std::string* key) {
  for (auto it = keys_.begin(); it != keys_.end(); ++it) {
    if (it->first == code) {
      if (key)
        *key = it->second;
      keys_.erase(it);
      return true;
    }
  }
  return false;
}

std::vector<WebViewKeyFields> WebViewHeldKeys::ReleaseAll() {
  std::vector<WebViewKeyFields> out;
  for (const auto& k : keys_) {
    WebViewKeyFields f;
    f.type = "keyup";
    f.code = k.first;
    f.key = k.second;
    f.forwarded = true;
    out.push_back(std::move(f));
  }
  keys_.clear();
  return out;
}

bool IsValidWebViewZoom(double factor) {
  return std::isfinite(factor) && factor >= 0.25 && factor <= 5;
}

std::string WebViewStateJson(const WebViewStateFields& s) {
  return "{\"url\":" + JsonQuote(s.url) + ",\"title\":" + JsonQuote(s.title) +
         ",\"load\":" + JsonQuote(s.load ? s.load : "complete") +
         ",\"canGoBack\":" + Bool(s.can_go_back) +
         ",\"canGoForward\":" + Bool(s.can_go_forward) +
         ",\"visible\":" + Bool(s.visible) +
         ",\"bounds\":{\"x\":" + Number(s.bounds.x) +
         ",\"y\":" + Number(s.bounds.y) +
         ",\"width\":" + Number(s.bounds.width) +
         ",\"height\":" + Number(s.bounds.height) +
         "},\"zOrder\":" + std::to_string(s.z_order) + "}";
}

// --- Evaluate ---------------------------------------------------------------

const char kWebViewSerializeFunction[] =
    "(value) => {"
    " const bad = (what) => { throw new TypeError('not_serializable: ' + "
    "what); };"
    " const out = JSON.stringify(value === undefined ? null : value,"
    " function (key, v) {"
    "  const t = typeof v;"
    "  if (t === 'function') bad('a function');"
    "  if (t === 'symbol') bad('a symbol');"
    "  if (t === 'bigint') bad('a bigint');"
    "  if (v !== null && t === 'object') {"
    "   if (typeof Node === 'function' && v instanceof Node) bad('a DOM "
    "node');"
    "   if (typeof Window === 'function' && v instanceof Window) bad('a "
    "window');"
    "  }"
    "  return v;"
    " });"
    " return out === undefined ? 'null' : out;"
    "}";

std::string WebViewEvalScript(const std::string& script) {
  std::string body;
  body += "const __laufeySerialize = ";
  body += kWebViewSerializeFunction;
  body +=
      ";\n"
      "const __laufeyMessage = (e) => (e !== null && typeof e === 'object' && "
      "'message' in e) ? String(e.name || 'Error') + ': ' + String(e.message) "
      ": String(e);\n"
      "try {\n"
      "  (0, eval)('0');\n"
      "} catch (e) {\n"
      "  return JSON.stringify({ ok: false, kind: 'eval_blocked', message: "
      "__laufeyMessage(e) });\n"
      "}\n"
      "let __laufeyValue;\n"
      "try {\n"
      "  __laufeyValue = await (0, eval)(";
  body += JsonQuote(script);
  body +=
      ");\n"
      "} catch (e) {\n"
      "  return JSON.stringify({ ok: false, kind: 'error', message: "
      "__laufeyMessage(e) });\n"
      "}\n"
      "try {\n"
      "  return JSON.stringify({ ok: true, json: "
      "__laufeySerialize(__laufeyValue) });\n"
      "} catch (e) {\n"
      "  return JSON.stringify({ ok: false, kind: 'not_serializable', "
      "message: String(e && e.message || e).replace(/^not_serializable: /, "
      "'') });\n"
      "}\n";
  return body;
}

int32_t ParseWebViewEvalEnvelope(const std::string& envelope,
                                 std::string* text) {
  JsonValue root;
  std::string error;
  JsonReader reader(envelope);
  if (!reader.ParseDocument(&root, &error) ||
      root.type != JsonValue::Type::kObject) {
    *text = "the script's result could not be read";
    return LAUFEY_WEBVIEW_FAILED;
  }
  const JsonValue* ok = Field(root, "ok");
  if (!ok || ok->type != JsonValue::Type::kBool) {
    *text = "the script's result could not be read";
    return LAUFEY_WEBVIEW_FAILED;
  }
  if (ok->boolean) {
    const JsonValue* j = Field(root, "json");
    if (!j || j->type != JsonValue::Type::kString) {
      *text = "the script's result could not be read";
      return LAUFEY_WEBVIEW_FAILED;
    }
    *text = j->string;
    return LAUFEY_WEBVIEW_OK;
  }
  const JsonValue* kind = Field(root, "kind");
  const JsonValue* message = Field(root, "message");
  *text = message && message->type == JsonValue::Type::kString
              ? message->string
              : std::string("the script failed");
  if (kind && kind->type == JsonValue::Type::kString &&
      kind->string == "not_serializable")
    return LAUFEY_WEBVIEW_NOT_SERIALIZABLE;
  if (kind && kind->type == JsonValue::Type::kString &&
      kind->string == "eval_blocked")
    return kWebViewEvalBlocked;
  return LAUFEY_WEBVIEW_SCRIPT_ERROR;
}

// --- Registry ---------------------------------------------------------------

WebViewSinks& WebViewSinks::Instance() {
  static WebViewSinks* instance = new WebViewSinks();
  return *instance;
}

uint32_t WebViewSinks::Add(uint32_t window_id, laufey_webview_event_fn fn,
                           void* user_data) {
  std::lock_guard<std::recursive_mutex> lock(mu_);
  return AddLocked(window_id, fn, user_data);
}

uint32_t WebViewSinks::AddLocked(uint32_t window_id, laufey_webview_event_fn fn,
                                 void* user_data) {
  size_t count = 0;
  int32_t top = 0;
  for (const auto& kv : sinks_) {
    if (kv.second.window_id == window_id) {
      if (count == 0 || kv.second.z_order > top)
        top = kv.second.z_order;
      ++count;
    }
  }
  if (count >= LAUFEY_WEBVIEW_MAX_PER_WINDOW)
    return 0;
  uint32_t id = next_id_++;
  if (next_id_ == 0)
    next_id_ = 1;
  sinks_[id] = Sink{window_id, fn, user_data, count == 0 ? 0 : top + 1};
  return id;
}

uint32_t WebViewSinks::PopupOwnerLocked(uint32_t opener_id) {
  auto it = sinks_.find(opener_id);
  if (it == sinks_.end())
    return 0;
  uint32_t owner = it->second.owner ? it->second.owner : opener_id;
  if (!sinks_.count(owner))
    return 0;  // the owner closed: nothing could report the popup
  size_t popups = 0;
  for (const auto& kv : sinks_) {
    if (kv.second.owner == owner)
      ++popups;
  }
  return popups < kMaxWebViewPopupWindows ? owner : 0;
}

bool WebViewSinks::CanAddPopup(uint32_t opener_id) {
  std::lock_guard<std::recursive_mutex> lock(mu_);
  return PopupOwnerLocked(opener_id) != 0;
}

uint32_t WebViewSinks::AddPopup(uint32_t window_id, uint32_t opener_id) {
  std::lock_guard<std::recursive_mutex> lock(mu_);
  uint32_t owner = PopupOwnerLocked(opener_id);
  if (!owner)
    return 0;
  Sink o = sinks_[owner];
  uint32_t id = AddLocked(window_id, o.fn, o.user_data);
  if (!id)
    return 0;
  sinks_[id].owner = owner;
  sinks_[id].opener = opener_id;
  return id;
}

bool WebViewSinks::IsPopup(uint32_t webview_id) {
  std::lock_guard<std::recursive_mutex> lock(mu_);
  auto it = sinks_.find(webview_id);
  return it != sinks_.end() && it->second.owner != 0;
}

size_t WebViewSinks::PopupCount(uint32_t owner_id) {
  std::lock_guard<std::recursive_mutex> lock(mu_);
  size_t n = 0;
  for (const auto& kv : sinks_) {
    if (owner_id != 0 && kv.second.owner == owner_id)
      ++n;
  }
  return n;
}

bool WebViewSinks::Has(uint32_t webview_id) {
  std::lock_guard<std::recursive_mutex> lock(mu_);
  return sinks_.count(webview_id) != 0;
}

uint32_t WebViewSinks::WindowOf(uint32_t webview_id) {
  std::lock_guard<std::recursive_mutex> lock(mu_);
  auto it = sinks_.find(webview_id);
  return it == sinks_.end() ? 0 : it->second.window_id;
}

size_t WebViewSinks::CountForWindow(uint32_t window_id) {
  return ViewsOfWindow(window_id).size();
}

std::vector<uint32_t> WebViewSinks::ViewsOfWindow(uint32_t window_id) {
  std::lock_guard<std::recursive_mutex> lock(mu_);
  std::vector<uint32_t> out;
  for (const auto& kv : sinks_) {
    if (kv.second.window_id == window_id)
      out.push_back(kv.first);
  }
  return out;
}

void WebViewSinks::Emit(uint32_t webview_id, int32_t kind,
                        const std::string& detail) {
  if (kind == LAUFEY_WEBVIEW_EVENT_CLOSED) {
    Close(webview_id);
    return;
  }
  std::lock_guard<std::recursive_mutex> lock(mu_);
  auto it = sinks_.find(webview_id);
  if (it == sinks_.end() || !it->second.fn)
    return;
  // A popup's events go through its owner's sink only while the owner is
  // open (its user_data may be gone after its CLOSED).
  if (it->second.owner && !sinks_.count(it->second.owner))
    return;
  it->second.fn(it->second.user_data, webview_id, kind, detail.c_str());
}

bool WebViewSinks::Close(uint32_t webview_id) {
  std::lock_guard<std::recursive_mutex> lock(mu_);
  auto it = sinks_.find(webview_id);
  if (it == sinks_.end())
    return false;
  Sink sink = it->second;
  sinks_.erase(it);
  if (!sink.fn)
    return true;
  if (sink.owner) {
    // A popup's CLOSED, through its owner's sink while the owner is open; it
    // names its opener, so the embedder keeps the sink's user_data.
    if (sinks_.count(sink.owner))
      sink.fn(sink.user_data, webview_id, LAUFEY_WEBVIEW_EVENT_CLOSED,
              WebViewPopupClosedJson(sink.opener).c_str());
    return true;
  }
  sink.fn(sink.user_data, webview_id, LAUFEY_WEBVIEW_EVENT_CLOSED, "{}");
  return true;
}

void WebViewSinks::Abandon(uint32_t webview_id) {
  std::lock_guard<std::recursive_mutex> lock(mu_);
  sinks_.erase(webview_id);
}

bool WebViewSinks::SetZOrder(uint32_t webview_id, int32_t z_order) {
  std::lock_guard<std::recursive_mutex> lock(mu_);
  auto it = sinks_.find(webview_id);
  if (it == sinks_.end())
    return false;
  it->second.z_order = z_order;
  return true;
}

bool WebViewSinks::Raise(uint32_t webview_id) {
  std::lock_guard<std::recursive_mutex> lock(mu_);
  auto it = sinks_.find(webview_id);
  if (it == sinks_.end())
    return false;
  int64_t top = it->second.z_order;
  for (const auto& kv : sinks_) {
    if (kv.first != webview_id && kv.second.window_id == it->second.window_id &&
        kv.second.z_order + int64_t{1} > top)
      top = kv.second.z_order + int64_t{1};
  }
  it->second.z_order = static_cast<int32_t>(top > INT32_MAX ? INT32_MAX : top);
  return true;
}

bool WebViewSinks::Lower(uint32_t webview_id) {
  std::lock_guard<std::recursive_mutex> lock(mu_);
  auto it = sinks_.find(webview_id);
  if (it == sinks_.end())
    return false;
  int64_t bottom = it->second.z_order;
  for (const auto& kv : sinks_) {
    if (kv.first != webview_id && kv.second.window_id == it->second.window_id &&
        kv.second.z_order - int64_t{1} < bottom)
      bottom = kv.second.z_order - int64_t{1};
  }
  it->second.z_order =
      static_cast<int32_t>(bottom < INT32_MIN ? INT32_MIN : bottom);
  return true;
}

int32_t WebViewSinks::ZOrderOf(uint32_t webview_id) {
  std::lock_guard<std::recursive_mutex> lock(mu_);
  auto it = sinks_.find(webview_id);
  return it == sinks_.end() ? 0 : it->second.z_order;
}

std::vector<uint32_t> WebViewSinks::StackOrder(uint32_t window_id) {
  std::vector<std::pair<int32_t, uint32_t>> views;
  {
    std::lock_guard<std::recursive_mutex> lock(mu_);
    for (const auto& kv : sinks_) {
      if (kv.second.window_id == window_id)
        views.emplace_back(kv.second.z_order, kv.first);
    }
  }
  // Ids grow with creation, so (z, id) is z order then creation order.
  std::sort(views.begin(), views.end());
  std::vector<uint32_t> out;
  for (const auto& v : views)
    out.push_back(v.second);
  return out;
}

void WebViewSinks::ResetForTest() {
  std::lock_guard<std::recursive_mutex> lock(mu_);
  sinks_.clear();
  next_id_ = 1;
}

// --- API 69: file:// loading, privacy, PDF, TLS/cert, process lifecycle -----

namespace {

int HexDigit(char c) {
  if (c >= '0' && c <= '9')
    return c - '0';
  if (c >= 'a' && c <= 'f')
    return 10 + (c - 'a');
  if (c >= 'A' && c <= 'F')
    return 10 + (c - 'A');
  return -1;
}

// Extracts and percent-decodes the path portion of a local `file:///` (or
// `file://localhost/`) URL, stripping query/fragment and rejecting control
// characters, NUL bytes, backslashes, or `..` path segments.
bool NormalizeFileUrlPath(const std::string& url, std::string* out_path) {
  if (url.size() < 8)
    return false;
  for (unsigned char c : url) {
    if (c < 0x20 || c == 0x7f)
      return false;
  }
  std::string lower_prefix = Lower(url.substr(0, 7));
  if (lower_prefix != "file://")
    return false;
  std::string rest = url.substr(7);
  // Strip fragment / query before path checks.
  size_t cut = rest.find_first_of("?#");
  if (cut != std::string::npos)
    rest.resize(cut);
  // Only local host (empty or "localhost").
  if (StartsWith(Lower(rest), "localhost/")) {
    rest = rest.substr(9);
  } else if (rest.empty() || rest[0] != '/') {
    return false;
  }
  // Percent-decode while rejecting encoded NUL or backslash.
  std::string decoded;
  decoded.reserve(rest.size());
  for (size_t i = 0; i < rest.size(); ++i) {
    if (rest[i] == '%' && i + 2 < rest.size()) {
      int hi = HexDigit(rest[i + 1]);
      int lo = HexDigit(rest[i + 2]);
      if (hi < 0 || lo < 0)
        return false;
      unsigned char ch = static_cast<unsigned char>((hi << 4) | lo);
      if (ch == 0 || ch == '\\' || ch < 0x20 || ch == 0x7f)
        return false;
      decoded.push_back(static_cast<char>(ch));
      i += 2;
    } else {
      if (rest[i] == '\\')
        return false;
      decoded.push_back(rest[i]);
    }
  }
  // Normalize Windows drive letter `/C:/...` to lowercase drive letter.
  if (decoded.size() >= 3 && decoded[0] == '/' &&
      ((decoded[1] >= 'A' && decoded[1] <= 'Z') ||
       (decoded[1] >= 'a' && decoded[1] <= 'z')) &&
      decoded[2] == ':') {
    if (decoded[1] >= 'A' && decoded[1] <= 'Z')
      decoded[1] = static_cast<char>(decoded[1] - 'A' + 'a');
  }
  // Reject `.` / `..` segments and collapse duplicate slashes.
  std::string clean;
  clean.reserve(decoded.size());
  size_t pos = 0;
  while (pos < decoded.size()) {
    while (pos < decoded.size() && decoded[pos] == '/')
      ++pos;
    if (pos >= decoded.size())
      break;
    size_t end = decoded.find('/', pos);
    if (end == std::string::npos)
      end = decoded.size();
    std::string seg = decoded.substr(pos, end - pos);
    if (seg == "." || seg == "..")
      return false;
    clean.push_back('/');
    clean += seg;
    pos = end;
  }
  if (clean.empty())
    return false;
  *out_path = std::move(clean);
  return true;
}

std::string JsonStringArray(const std::vector<std::string>& items) {
  std::string out = "[";
  for (size_t i = 0; i < items.size(); ++i) {
    if (i > 0)
      out.push_back(',');
    out += JsonQuote(items[i]);
  }
  out.push_back(']');
  return out;
}

}  // namespace

bool IsAllowedWebViewFileUrl(const std::string& file_url,
                             const std::string& read_access_url) {
  std::string file_path;
  std::string root_path;
  if (!NormalizeFileUrlPath(file_url, &file_path) ||
      !NormalizeFileUrlPath(read_access_url, &root_path)) {
    return false;
  }
  if (file_path == root_path)
    return true;
  if (file_path.size() > root_path.size() &&
      file_path.compare(0, root_path.size(), root_path) == 0 &&
      file_path[root_path.size()] == '/') {
    return true;
  }
  return false;
}

bool IsAllowedWebViewNavigationWithFileRoot(
    const std::string& url, const std::string& read_access_url) {
  if (IsAllowedWebViewNavigation(url))
    return true;
  if (!read_access_url.empty() && IsAllowedWebViewFileUrl(url, read_access_url))
    return true;
  return false;
}

int32_t ParseWebViewPrivacyPolicy(const std::string& text,
                                  WebViewPrivacyPolicy* out,
                                  std::string* error) {
  JsonValue root;
  std::string parse_error;
  JsonReader reader(text);
  if (!reader.ParseDocument(&root, &parse_error) ||
      root.type != JsonValue::Type::kObject) {
    *error = "privacy policy must be a JSON object";
    return LAUFEY_WEBVIEW_INVALID;
  }
  WebViewPrivacyPolicy p;
  if (const JsonValue* v = Field(root, "blockThirdPartyCookies")) {
    if (v->type != JsonValue::Type::kNull) {
      if (v->type != JsonValue::Type::kBool) {
        *error = "\"blockThirdPartyCookies\" must be a boolean";
        return LAUFEY_WEBVIEW_INVALID;
      }
      p.has_block_third_party_cookies = true;
      p.block_third_party_cookies = v->boolean;
    }
  }
  if (const JsonValue* v = Field(root, "globalPrivacyControl")) {
    if (v->type != JsonValue::Type::kNull) {
      if (v->type != JsonValue::Type::kBool) {
        *error = "\"globalPrivacyControl\" must be a boolean";
        return LAUFEY_WEBVIEW_INVALID;
      }
      p.has_global_privacy_control = true;
      p.global_privacy_control = v->boolean;
    }
  }
  *out = p;
  return LAUFEY_WEBVIEW_OK;
}

int32_t ParseWebViewPdfOptions(const std::string& text, WebViewPdfOptions* out,
                               std::string* error) {
  WebViewPdfOptions o;
  if (text.empty()) {
    *out = o;
    return LAUFEY_WEBVIEW_OK;
  }
  JsonValue root;
  std::string parse_error;
  JsonReader reader(text);
  if (!reader.ParseDocument(&root, &parse_error) ||
      root.type != JsonValue::Type::kObject) {
    *error = "PDF options must be a JSON object";
    return LAUFEY_WEBVIEW_INVALID;
  }
  if (const JsonValue* v = Field(root, "landscape")) {
    if (v->type != JsonValue::Type::kNull) {
      if (v->type != JsonValue::Type::kBool) {
        *error = "\"landscape\" must be a boolean";
        return LAUFEY_WEBVIEW_INVALID;
      }
      o.landscape = v->boolean;
    }
  }
  if (const JsonValue* v = Field(root, "printBackground")) {
    if (v->type != JsonValue::Type::kNull) {
      if (v->type != JsonValue::Type::kBool) {
        *error = "\"printBackground\" must be a boolean";
        return LAUFEY_WEBVIEW_INVALID;
      }
      o.print_background = v->boolean;
    }
  }
  struct NumOpt {
    const char* name;
    double* dst;
    double lo;
    double hi;
  };
  const NumOpt nums[] = {
      {"scale", &o.scale, 0.1, 2.0},
      {"paperWidthIn", &o.paper_width_in, 1.0, 100.0},
      {"paperHeightIn", &o.paper_height_in, 1.0, 100.0},
      {"marginTopIn", &o.margin_top_in, 0.0, 20.0},
      {"marginBottomIn", &o.margin_bottom_in, 0.0, 20.0},
      {"marginLeftIn", &o.margin_left_in, 0.0, 20.0},
      {"marginRightIn", &o.margin_right_in, 0.0, 20.0},
  };
  for (const auto& n : nums) {
    if (const JsonValue* v = Field(root, n.name)) {
      if (v->type != JsonValue::Type::kNull) {
        if (v->type != JsonValue::Type::kNumber || !std::isfinite(v->number) ||
            v->number < n.lo || v->number > n.hi) {
          *error = std::string("\"") + n.name + "\" is out of range";
          return LAUFEY_WEBVIEW_INVALID;
        }
        *n.dst = v->number;
      }
    }
  }
  bool present = false;
  if (!ReadOptionalString(root, "pageRanges", &o.page_ranges, &present, error))
    return LAUFEY_WEBVIEW_INVALID;
  *out = std::move(o);
  return LAUFEY_WEBVIEW_OK;
}

std::string WebViewBase64Encode(const uint8_t* data, size_t len) {
  static constexpr char kTable[] =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string out;
  out.reserve(((len + 2) / 3) * 4);
  for (size_t i = 0; i < len; i += 3) {
    uint32_t b0 = data[i];
    uint32_t b1 = (i + 1 < len) ? data[i + 1] : 0;
    uint32_t b2 = (i + 2 < len) ? data[i + 2] : 0;
    uint32_t n = (b0 << 16) | (b1 << 8) | b2;
    out.push_back(kTable[(n >> 18) & 0x3f]);
    out.push_back(kTable[(n >> 12) & 0x3f]);
    out.push_back((i + 1 < len) ? kTable[(n >> 6) & 0x3f] : '=');
    out.push_back((i + 2 < len) ? kTable[n & 0x3f] : '=');
  }
  return out;
}

std::string WebViewProcessTerminatedJson(const char* reason, bool has_exit_code,
                                         int32_t exit_code) {
  std::string out = std::string("{\"reason\":") +
                    JsonQuote(reason && *reason ? reason : "unknown");
  if (has_exit_code)
    out += ",\"exitCode\":" + std::to_string(exit_code);
  out.push_back('}');
  return out;
}

std::string WebViewResponsiveJson(bool responsive) {
  return std::string("{\"responsive\":") + Bool(responsive) + "}";
}

std::string WebViewSecurityInfoJson(
    const char* state, const std::string& protocol, const std::string& cipher,
    const std::vector<std::string>& errors,
    const std::vector<std::string>& chain_der_b64) {
  std::string out = std::string("{\"state\":") +
                    JsonQuote(state && *state ? state : "neutral");
  if (!protocol.empty())
    out += ",\"protocol\":" + JsonQuote(protocol);
  if (!cipher.empty())
    out += ",\"cipher\":" + JsonQuote(cipher);
  if (!errors.empty())
    out += ",\"errors\":" + JsonStringArray(errors);
  if (!chain_der_b64.empty())
    out += ",\"chainDerB64\":" + JsonStringArray(chain_der_b64);
  out.push_back('}');
  return out;
}

std::string WebViewCertErrorJson(
    uint64_t id, const char* state, const std::string& url,
    const std::string& host, bool is_main_frame,
    const std::vector<std::string>& errors,
    const std::vector<std::string>& chain_der_b64) {
  std::string out = "{\"id\":" + std::to_string(id) + ",\"state\":" +
                    JsonQuote(state && *state ? state : "requested");
  if (!url.empty())
    out += ",\"url\":" + JsonQuote(url);
  if (!host.empty())
    out += ",\"host\":" + JsonQuote(host);
  if (state && std::string(state) == "requested") {
    out += std::string(",\"isMainFrame\":") + Bool(is_main_frame);
    if (!errors.empty())
      out += ",\"errors\":" + JsonStringArray(errors);
    if (!chain_der_b64.empty())
      out += ",\"chainDerB64\":" + JsonStringArray(chain_der_b64);
  }
  out.push_back('}');
  return out;
}

std::string WebViewProcessInfoJson(bool has_pid, uint32_t pid,
                                   bool has_memory_bytes, uint64_t memory_bytes,
                                   bool has_cpu_percent, double cpu_percent) {
  std::string out = "{";
  bool first = true;
  if (has_pid) {
    out += "\"pid\":" + std::to_string(pid);
    first = false;
  }
  if (has_memory_bytes) {
    if (!first)
      out.push_back(',');
    out += "\"memoryBytes\":" + std::to_string(memory_bytes);
    first = false;
  }
  if (has_cpu_percent && std::isfinite(cpu_percent)) {
    if (!first)
      out.push_back(',');
    double clamped = cpu_percent < 0.0 ? 0.0 : cpu_percent;
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%.1f", clamped);
    std::string s = buf;
    for (char& c : s) {
      if (c == ',')
        c = '.';
    }
    out += "\"cpuPercent\":" + s;
  }
  out.push_back('}');
  return out;
}

// --- API 72: capture_ex, cookies, Now Playing & media commands --------------

int32_t ParseWebViewCaptureOptions(const std::string& json,
                                   WebViewCaptureOptions* out,
                                   std::string* error) {
  WebViewCaptureOptions o;
  if (json.empty() || json == "{}") {
    *out = o;
    return LAUFEY_WEBVIEW_OK;
  }
  JsonValue root;
  std::string parse_err;
  JsonReader reader(json);
  if (!reader.ParseDocument(&root, &parse_err) ||
      root.type != JsonValue::Type::kObject) {
    *error =
        parse_err.empty() ? "capture options must be a JSON object" : parse_err;
    return LAUFEY_WEBVIEW_INVALID;
  }
  bool present = false;
  std::string fmt;
  if (!ReadOptionalString(root, "format", &fmt, &present, error))
    return LAUFEY_WEBVIEW_INVALID;
  if (present) {
    std::string low = Lower(fmt);
    if (low == "png") {
      o.format = LAUFEY_WEBVIEW_CAPTURE_PNG;
    } else if (low == "jpeg" || low == "jpg") {
      o.format = LAUFEY_WEBVIEW_CAPTURE_JPEG;
    } else {
      *error = "\"format\" must be \"png\" or \"jpeg\"";
      return LAUFEY_WEBVIEW_INVALID;
    }
  }
  if (const JsonValue* v = Field(root, "quality")) {
    if (v->type != JsonValue::Type::kNull) {
      if (v->type != JsonValue::Type::kNumber || !std::isfinite(v->number)) {
        *error = "\"quality\" must be a number";
        return LAUFEY_WEBVIEW_INVALID;
      }
      int q = static_cast<int>(std::lround(v->number));
      o.quality = std::clamp(q, 0, 100);
    }
  }
  if (const JsonValue* v = Field(root, "scale")) {
    if (v->type != JsonValue::Type::kNull) {
      if (v->type != JsonValue::Type::kNumber || !std::isfinite(v->number) ||
          v->number < 0.0 || v->number > 4.0) {
        *error = "\"scale\" must be a finite number between 0 and 4";
        return LAUFEY_WEBVIEW_INVALID;
      }
      o.scale = v->number;
    }
  }
  if (const JsonValue* v = Field(root, "fullPage")) {
    if (v->type != JsonValue::Type::kNull) {
      if (v->type != JsonValue::Type::kBool) {
        *error = "\"fullPage\" must be a boolean";
        return LAUFEY_WEBVIEW_INVALID;
      }
      o.full_page = v->boolean;
    }
  }
  if (const JsonValue* v = Field(root, "clip")) {
    if (v->type != JsonValue::Type::kNull) {
      if (v->type != JsonValue::Type::kObject) {
        *error = "\"clip\" must be an object with x, y, width, height";
        return LAUFEY_WEBVIEW_INVALID;
      }
      double x = 0, y = 0, w = 0, h = 0;
      if (!ReadNumber(*v, "x", &x, error) || !ReadNumber(*v, "y", &y, error) ||
          !ReadNumber(*v, "width", &w, error) ||
          !ReadNumber(*v, "height", &h, error)) {
        return LAUFEY_WEBVIEW_INVALID;
      }
      if (!std::isfinite(x) || !std::isfinite(y) || !std::isfinite(w) ||
          !std::isfinite(h) || x < 0.0 || y < 0.0 || w <= 0.0 || h <= 0.0 ||
          w > 16384.0 || h > 16384.0 || x > 1e6 || y > 1e6) {
        *error =
            "\"clip\" must have non-negative x/y and positive width/height "
            "<= 16384";
        return LAUFEY_WEBVIEW_INVALID;
      }
      o.has_clip = true;
      o.clip = {x, y, w, h};
    }
  }
  *out = o;
  return LAUFEY_WEBVIEW_OK;
}

namespace {
std::string NormalizeCookieDomain(const std::string& d) {
  std::string s = Lower(d);
  while (!s.empty() && s.front() == '.')
    s.erase(s.begin());
  while (!s.empty() && s.back() == '.')
    s.pop_back();
  return s;
}
}  // namespace

bool CookieDomainEquals(const std::string& a, const std::string& b) {
  std::string na = NormalizeCookieDomain(a);
  std::string nb = NormalizeCookieDomain(b);
  return !na.empty() && na == nb;
}

bool CookieDomainMatches(const std::string& cookie_domain,
                         const std::string& filter_domain) {
  if (filter_domain.empty())
    return true;
  std::string f = NormalizeCookieDomain(filter_domain);
  if (f.empty())
    return true;
  std::string c = NormalizeCookieDomain(cookie_domain);
  if (c.empty())
    return false;
  if (c == f)
    return true;
  // Cookie on a subdomain of `filter_domain` (e.g. filter="github.com" matches
  // cookie="api.github.com").
  if (c.size() > f.size() && c[c.size() - f.size() - 1] == '.' &&
      c.compare(c.size() - f.size(), f.size(), f) == 0) {
    return true;
  }
  // Domain-wide parent cookie that applies to `filter_domain` (e.g.
  // cookie=".github.com" matches filter="api.github.com").
  if (!cookie_domain.empty() && cookie_domain.front() == '.' &&
      f.size() > c.size() && f[f.size() - c.size() - 1] == '.' &&
      f.compare(f.size() - c.size(), c.size(), c) == 0) {
    return true;
  }
  return false;
}

std::string WebViewCookieListJson(
    const std::vector<WebViewCookieFields>& cookies) {
  std::string out = "[";
  for (size_t i = 0; i < cookies.size(); ++i) {
    if (i > 0)
      out.push_back(',');
    const auto& c = cookies[i];
    out += "{\"name\":" + JsonQuote(c.name) +
           ",\"value\":" + JsonQuote(c.value) +
           ",\"domain\":" + JsonQuote(c.domain) +
           ",\"path\":" + JsonQuote(c.path.empty() ? "/" : c.path);
    if (c.has_expires && std::isfinite(c.expires)) {
      out += ",\"expires\":" + Number(c.expires);
    }
    out += std::string(",\"httpOnly\":") + Bool(c.http_only) +
           ",\"secure\":" + Bool(c.secure);
    if (!c.same_site.empty()) {
      out += ",\"sameSite\":" + JsonQuote(c.same_site);
    }
    out += std::string(",\"session\":") + Bool(c.session) + "}";
  }
  out.push_back(']');
  return out;
}

int32_t ParseWebViewDeleteCookie(const std::string& json,
                                 WebViewDeleteCookieRequest* out,
                                 std::string* error) {
  JsonValue root;
  std::string parse_err;
  JsonReader reader(json);
  if (!reader.ParseDocument(&root, &parse_err) ||
      root.type != JsonValue::Type::kObject) {
    *error = parse_err.empty() ? "cookie descriptor must be a JSON object"
                               : parse_err;
    return LAUFEY_WEBVIEW_INVALID;
  }
  WebViewDeleteCookieRequest r;
  bool present = false;
  if (!ReadOptionalString(root, "name", &r.name, &present, error) || !present ||
      r.name.empty()) {
    if (error->empty())
      *error = "\"name\" must be a non-empty string";
    return LAUFEY_WEBVIEW_INVALID;
  }
  present = false;
  if (!ReadOptionalString(root, "domain", &r.domain, &present, error) ||
      !present || r.domain.empty()) {
    if (error->empty())
      *error = "\"domain\" must be a non-empty string";
    return LAUFEY_WEBVIEW_INVALID;
  }
  present = false;
  if (!ReadOptionalString(root, "path", &r.path, &present, error))
    return LAUFEY_WEBVIEW_INVALID;
  *out = std::move(r);
  return LAUFEY_WEBVIEW_OK;
}

int32_t ParseWebViewNowPlaying(const std::string& json,
                               WebViewNowPlayingFields* out,
                               std::string* error) {
  WebViewNowPlayingFields f;
  if (json.empty() || json == "null") {
    f.active = false;
    *out = std::move(f);
    return LAUFEY_WEBVIEW_OK;
  }
  JsonValue root;
  std::string parse_err;
  JsonReader reader(json);
  if (!reader.ParseDocument(&root, &parse_err) ||
      root.type != JsonValue::Type::kObject) {
    *error = parse_err.empty() ? "nowPlaying metadata must be a JSON object"
                               : parse_err;
    return LAUFEY_WEBVIEW_INVALID;
  }
  if (const JsonValue* v = Field(root, "active")) {
    if (v->type != JsonValue::Type::kNull) {
      if (v->type != JsonValue::Type::kBool) {
        *error = "\"active\" must be a boolean";
        return LAUFEY_WEBVIEW_INVALID;
      }
      f.active = v->boolean;
    }
  }
  if (!ReadOptionalString(root, "title", &f.title, &f.has_title, error) ||
      !ReadOptionalString(root, "artist", &f.artist, &f.has_artist, error) ||
      !ReadOptionalString(root, "album", &f.album, &f.has_album, error) ||
      !ReadOptionalString(root, "artwork", &f.artwork, &f.has_artwork, error)) {
    return LAUFEY_WEBVIEW_INVALID;
  }
  for (auto [key, has_b, b] :
       {std::tuple<const char*, bool*, bool*>{"playing", &f.has_playing,
                                              &f.playing},
        {"canNext", &f.has_can_next, &f.can_next},
        {"canPrevious", &f.has_can_previous, &f.can_previous}}) {
    if (const JsonValue* v = Field(root, key)) {
      if (v->type != JsonValue::Type::kNull) {
        if (v->type != JsonValue::Type::kBool) {
          *error = std::string("\"") + key + "\" must be a boolean";
          return LAUFEY_WEBVIEW_INVALID;
        }
        *has_b = true;
        *b = v->boolean;
      }
    }
  }
  for (auto [key, has_d, d] :
       {std::tuple<const char*, bool*, double*>{"durationSec", &f.has_duration,
                                                &f.duration_sec},
        {"positionSec", &f.has_position, &f.position_sec}}) {
    if (const JsonValue* v = Field(root, key)) {
      if (v->type != JsonValue::Type::kNull) {
        if (v->type != JsonValue::Type::kNumber || !std::isfinite(v->number) ||
            v->number < 0.0) {
          *error = std::string("\"") + key + "\" must be a non-negative number";
          return LAUFEY_WEBVIEW_INVALID;
        }
        *has_d = true;
        *d = v->number;
      }
    }
  }
  *out = std::move(f);
  return LAUFEY_WEBVIEW_OK;
}

std::string WebViewMediaCommandJson(const char* command, bool has_position,
                                    double position_sec) {
  std::string out = std::string("{\"command\":") +
                    JsonQuote(command && *command ? command : "toggle");
  if (has_position && std::isfinite(position_sec)) {
    out +=
        ",\"positionSec\":" + Number(position_sec < 0.0 ? 0.0 : position_sec);
  }
  out.push_back('}');
  return out;
}

std::string WebViewSuspendedJson(bool suspended) {
  return std::string("{\"suspended\":") + Bool(suspended) + "}";
}

std::string WebViewMediaStateJson(const WebViewMediaStateFields& f) {
  std::string out = std::string("{\"playing\":") + Bool(f.playing) +
                    ",\"audible\":" + Bool(f.audible) +
                    ",\"muted\":" + Bool(f.muted) + ",\"pip\":" + Bool(f.pip);
  if (!f.title.empty())
    out += ",\"title\":" + JsonQuote(f.title);
  if (!f.artist.empty())
    out += ",\"artist\":" + JsonQuote(f.artist);
  if (!f.artwork.empty())
    out += ",\"artwork\":" + JsonQuote(f.artwork);
  out.push_back('}');
  return out;
}

std::string WebViewCdpEventJson(const std::string& method,
                                const std::string& params_json) {
  std::string out = "{\"method\":" + JsonQuote(method) + ",\"params\":";
  out += params_json.empty() ? "{}" : params_json;
  out.push_back('}');
  return out;
}

std::string WebViewExtensionInfoJson(const WebViewExtensionInfoFields& f) {
  std::string out = "{\"id\":" + JsonQuote(f.id) +
                    ",\"name\":" + JsonQuote(f.name) +
                    ",\"version\":" + JsonQuote(f.version) +
                    ",\"enabled\":" + Bool(f.enabled) +
                    ",\"partition\":" + JsonQuote(f.partition);
  if (!f.path.empty())
    out += ",\"path\":" + JsonQuote(f.path);
  out += std::string(",\"hasPopup\":") + Bool(f.has_popup);
  out.push_back('}');
  return out;
}

std::string WebViewExtensionListJson(
    const std::vector<WebViewExtensionInfoFields>& items) {
  std::string out = "[";
  for (size_t i = 0; i < items.size(); ++i) {
    if (i > 0)
      out.push_back(',');
    out += WebViewExtensionInfoJson(items[i]);
  }
  out.push_back(']');
  return out;
}

std::string WebViewExtensionActionEventJson(const std::string& partition,
                                            const std::string& extension_id,
                                            const std::string& badge_text,
                                            const std::string& title,
                                            bool enabled) {
  std::string out =
      "{\"kind\":\"action-updated\",\"partition\":" + JsonQuote(partition) +
      ",\"extensionId\":" + JsonQuote(extension_id) +
      ",\"enabled\":" + Bool(enabled);
  if (!badge_text.empty())
    out += ",\"badgeText\":" + JsonQuote(badge_text);
  if (!title.empty())
    out += ",\"title\":" + JsonQuote(title);
  out.push_back('}');
  return out;
}

std::string WebViewExtensionPermissionEventJson(
    uint64_t request_id, const std::string& partition,
    const std::string& extension_id,
    const std::vector<std::string>& permissions,
    const std::vector<std::string>& origins) {
  std::string out = "{\"kind\":\"permission-request\",\"requestId\":" +
                    std::to_string(request_id) +
                    ",\"partition\":" + JsonQuote(partition) +
                    ",\"extensionId\":" + JsonQuote(extension_id) +
                    ",\"permissions\":" + JsonStringArray(permissions) +
                    ",\"origins\":" + JsonStringArray(origins) + "}";
  return out;
}

const char kWebViewGpcScript[] =
    "(function(){"
    "try{"
    "Object.defineProperty(Navigator.prototype,'globalPrivacyControl',{"
    "get:function(){return true;},configurable:true,enumerable:true"
    "});"
    "}catch(_){}"
    "})();";

const char kWebViewBlock3pCookiesRuleJson[] =
    "[{\"trigger\":{\"url-filter\":\".*\",\"load-type\":[\"third-party\"]},"
    "\"action\":{\"type\":\"block-cookies\"}}]";

}  // namespace laufey_common

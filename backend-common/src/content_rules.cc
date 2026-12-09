// Copyright 2026 Brainwires. All rights reserved. MIT license.
//
// Content blocking (API 66); see laufey_content_rules.h and
// docs/webviews.md ("Content blocking").

#include "laufey_content_rules.h"

#include <algorithm>
#include <cstring>
#include <set>
#include <thread>
#include <utility>

#include "json_reader.h"
#include "laufey_webview.h"

namespace laufey_common {

namespace {

using json::JsonReader;
using json::JsonValue;

char Lower(char c) {
  return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
}

uint8_t OtherCase(uint8_t c) {
  if (c >= 'a' && c <= 'z')
    return static_cast<uint8_t>(c - 'a' + 'A');
  if (c >= 'A' && c <= 'Z')
    return static_cast<uint8_t>(c - 'A' + 'a');
  return c;
}

bool IsAlnum(char c) {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
         (c >= '0' && c <= '9');
}

std::string LowerAscii(const std::string& s) {
  std::string out = s;
  for (char& c : out)
    c = Lower(c);
  return out;
}

// --- url-filter parsing ------------------------------------------------------

// The AST of a url-filter: a sequence of quantified atoms.
struct PatternItem;
struct PatternSeq {
  std::vector<PatternItem> items;
};
struct PatternItem {
  enum class Kind { kChar, kSet, kAny, kGroup };
  Kind kind = Kind::kChar;
  uint8_t c = 0;     // kChar
  uint32_t set = 0;  // kSet: index into the sets
  PatternSeq group;  // kGroup
  char quant = 0;    // 0, '*', '+', '?'
};

constexpr int kMaxGroupDepth = 32;

class PatternParser {
 public:
  PatternParser(const std::string& p, bool case_sensitive,
                std::vector<std::vector<uint64_t>>* sets)
      : p_(p), case_sensitive_(case_sensitive), sets_(sets) {}

  bool Parse(PatternSeq* out, bool* anchored_start, bool* anchored_end,
             std::string* error) {
    if (p_.empty())
      return Fail("is empty", error);
    for (char ch : p_) {
      unsigned char c = static_cast<unsigned char>(ch);
      if (c < 0x20 || c > 0x7e)
        return Fail("must be printable ASCII", error);
    }
    size_t end = p_.size();
    if (p_[0] == '^') {
      *anchored_start = true;
      pos_ = 1;
    }
    // A trailing '$' not escaped ("\$" is a literal '$').
    if (end > pos_ && p_[end - 1] == '$') {
      size_t backslashes = 0;
      for (size_t i = end - 1; i > pos_ && p_[i - 1] == '\\'; --i)
        ++backslashes;
      if (backslashes % 2 == 0) {
        *anchored_end = true;
        --end;
      }
    }
    end_ = end;
    if (!ParseSeq(out, 0, error))
      return false;
    if (pos_ != end_)
      return Fail("has an unmatched ')'", error);
    return true;
  }

 private:
  bool Fail(const std::string& what, std::string* error) {
    if (error->empty())
      *error = what;
    return false;
  }

  bool ParseSeq(PatternSeq* seq, int depth, std::string* error) {
    while (pos_ < end_) {
      char c = p_[pos_];
      if (c == ')') {
        if (depth == 0)
          return Fail("has an unmatched ')'", error);
        return true;
      }
      if (c == '|')
        return Fail("uses '|' (alternatives are not supported)", error);
      if (c == '^')
        return Fail("uses '^' after the start", error);
      if (c == '$')
        return Fail("uses '$' before the end", error);
      if (c == '{' || c == '}')
        return Fail(
            "uses '{' or '}' (counted repetition is not supported; escape a "
            "literal brace)",
            error);
      if (c == '*' || c == '+' || c == '?')
        return Fail("has a quantifier with nothing to repeat", error);
      PatternItem item;
      if (c == '(') {
        ++pos_;
        if (pos_ < end_ && p_[pos_] == '?') {
          if (pos_ + 1 < end_ && p_[pos_ + 1] == ':')
            pos_ += 2;  // a non-capturing group is a group
          else
            return Fail("uses a lookaround or special group", error);
        }
        if (depth + 1 > kMaxGroupDepth)
          return Fail("nests groups too deep", error);
        item.kind = PatternItem::Kind::kGroup;
        if (!ParseSeq(&item.group, depth + 1, error))
          return false;
        if (pos_ >= end_ || p_[pos_] != ')')
          return Fail("has an unclosed '('", error);
        ++pos_;
      } else if (c == '[') {
        if (!ParseSet(&item, error))
          return false;
      } else if (c == '.') {
        item.kind = PatternItem::Kind::kAny;
        ++pos_;
      } else if (c == '\\') {
        uint8_t lit = 0;
        if (!ParseEscape(&lit, error))
          return false;
        item.kind = PatternItem::Kind::kChar;
        item.c = lit;
      } else {
        item.kind = PatternItem::Kind::kChar;
        item.c = static_cast<uint8_t>(c);
        ++pos_;
      }
      if (pos_ < end_ &&
          (p_[pos_] == '*' || p_[pos_] == '+' || p_[pos_] == '?')) {
        item.quant = p_[pos_++];
        if (pos_ < end_ &&
            (p_[pos_] == '*' || p_[pos_] == '+' || p_[pos_] == '?'))
          return Fail(
              "has two quantifiers in a row (non-greedy quantifiers are not "
              "supported)",
              error);
      }
      seq->items.push_back(std::move(item));
    }
    return true;
  }

  // '\' followed by a non-alphanumeric character: that character.
  bool ParseEscape(uint8_t* out, std::string* error) {
    ++pos_;  // '\'
    if (pos_ >= end_)
      return Fail("ends with '\\'", error);
    char c = p_[pos_];
    if (IsAlnum(c))
      return Fail(std::string("uses \"\\") + c +
                      "\" (only a non-alphanumeric character may be escaped)",
                  error);
    *out = static_cast<uint8_t>(c);
    ++pos_;
    return true;
  }

  bool ParseSet(PatternItem* item, std::string* error) {
    ++pos_;  // '['
    std::vector<uint64_t> bits(4, 0);
    bool negate = false;
    if (pos_ < end_ && p_[pos_] == '^') {
      negate = true;
      ++pos_;
    }
    bool any = false;
    auto add = [&](uint8_t c) {
      bits[c >> 6] |= uint64_t{1} << (c & 63);
      if (!case_sensitive_) {
        uint8_t o = OtherCase(c);
        bits[o >> 6] |= uint64_t{1} << (o & 63);
      }
    };
    for (;;) {
      if (pos_ >= end_)
        return Fail("has an unclosed '['", error);
      char c = p_[pos_];
      if (c == ']') {
        ++pos_;
        break;
      }
      uint8_t lo = 0;
      if (c == '\\') {
        if (!ParseEscape(&lo, error))
          return false;
      } else if (c == '[') {
        return Fail("nests '[' in a character set (escape it)", error);
      } else {
        lo = static_cast<uint8_t>(c);
        ++pos_;
      }
      uint8_t hi = lo;
      // A range "a-z" (a '-' first or last is itself).
      if (pos_ + 1 < end_ && p_[pos_] == '-' && p_[pos_ + 1] != ']') {
        ++pos_;
        char h = p_[pos_];
        if (h == '\\') {
          if (!ParseEscape(&hi, error))
            return false;
        } else if (h == '[') {
          return Fail("nests '[' in a character set (escape it)", error);
        } else {
          hi = static_cast<uint8_t>(h);
          ++pos_;
        }
        if (hi < lo)
          return Fail("has a character range out of order", error);
      }
      for (unsigned v = lo; v <= hi; ++v)
        add(static_cast<uint8_t>(v));
      any = true;
    }
    if (!any)
      return Fail("has an empty character set", error);
    if (negate) {
      for (uint64_t& w : bits)
        w = ~w;
    }
    item->kind = PatternItem::Kind::kSet;
    item->set = static_cast<uint32_t>(sets_->size());
    sets_->push_back(std::move(bits));
    return true;
  }

  const std::string& p_;
  bool case_sensitive_;
  std::vector<std::vector<uint64_t>>* sets_;
  size_t pos_ = 0;
  size_t end_ = 0;
};

using Inst = ContentUrlFilter::Inst;

class PatternCompiler {
 public:
  explicit PatternCompiler(bool case_sensitive, std::vector<Inst>* prog)
      : case_sensitive_(case_sensitive), prog_(prog) {}

  void Seq(const PatternSeq& seq) {
    for (const PatternItem& item : seq.items)
      Item(item);
  }

 private:
  uint32_t Emit(Inst inst) {
    prog_->push_back(inst);
    return static_cast<uint32_t>(prog_->size() - 1);
  }

  void Atom(const PatternItem& item) {
    Inst inst;
    switch (item.kind) {
      case PatternItem::Kind::kChar:
        inst.op = Inst::kChar;
        inst.c1 = item.c;
        inst.c2 = case_sensitive_ ? item.c : OtherCase(item.c);
        Emit(inst);
        break;
      case PatternItem::Kind::kSet:
        inst.op = Inst::kSet;
        inst.x = item.set;
        Emit(inst);
        break;
      case PatternItem::Kind::kAny:
        inst.op = Inst::kAny;
        Emit(inst);
        break;
      case PatternItem::Kind::kGroup:
        Seq(item.group);
        break;
    }
  }

  void Item(const PatternItem& item) {
    switch (item.quant) {
      case '?': {
        uint32_t split = Emit({Inst::kSplit, 0, 0, 0, 0});
        Atom(item);
        (*prog_)[split].x = split + 1;
        (*prog_)[split].y = static_cast<uint32_t>(prog_->size());
        break;
      }
      case '*': {
        uint32_t split = Emit({Inst::kSplit, 0, 0, 0, 0});
        Atom(item);
        Inst jmp;
        jmp.op = Inst::kJmp;
        jmp.x = split;
        Emit(jmp);
        (*prog_)[split].x = split + 1;
        (*prog_)[split].y = static_cast<uint32_t>(prog_->size());
        break;
      }
      case '+': {
        uint32_t start = static_cast<uint32_t>(prog_->size());
        Atom(item);
        Inst split;
        split.op = Inst::kSplit;
        split.x = start;
        split.y = static_cast<uint32_t>(prog_->size() + 1);
        Emit(split);
        break;
      }
      default:
        Atom(item);
        break;
    }
  }

  bool case_sensitive_;
  std::vector<Inst>* prog_;
};

// The literal runs every match of `seq` contains (unquantified groups
// looked into), lower case, appended to `runs`; `current` is the run being
// built.
void LiteralRuns(const PatternSeq& seq, std::string* current,
                 std::vector<std::string>* runs) {
  auto end_run = [&] {
    if (!current->empty())
      runs->push_back(*current);
    current->clear();
  };
  for (const PatternItem& item : seq.items) {
    if (item.kind == PatternItem::Kind::kGroup && item.quant == 0) {
      LiteralRuns(item.group, current, runs);
      continue;
    }
    if (item.kind != PatternItem::Kind::kChar ||
        (item.quant != 0 && item.quant != '+')) {
      end_run();
      continue;
    }
    current->push_back(Lower(static_cast<char>(item.c)));
    if (item.quant == '+') {
      // "ab+c": "ab" and then "bc" are in every match.
      end_run();
      current->push_back(Lower(static_cast<char>(item.c)));
    }
  }
}

}  // namespace

bool ContentUrlFilter::Compile(const std::string& pattern, bool case_sensitive,
                               std::string* error) {
  prog_.clear();
  sets_.clear();
  literal_.clear();
  anchored_start_ = anchored_end_ = matches_everything_ = false;
  if (pattern.size() > kMaxContentUrlFilterLength) {
    *error = "is longer than " + std::to_string(kMaxContentUrlFilterLength) +
             " bytes";
    return false;
  }
  PatternSeq seq;
  PatternParser parser(pattern, case_sensitive, &sets_);
  if (!parser.Parse(&seq, &anchored_start_, &anchored_end_, error))
    return false;
  matches_everything_ = seq.items.size() == 1 &&
                        seq.items[0].kind == PatternItem::Kind::kAny &&
                        seq.items[0].quant == '*';
  if (seq.items.empty() && !anchored_start_ && !anchored_end_)
    matches_everything_ = true;
  PatternCompiler compiler(case_sensitive, &prog_);
  compiler.Seq(seq);
  Inst match;
  match.op = Inst::kMatch;
  prog_.push_back(match);
  std::vector<std::string> runs;
  std::string current;
  LiteralRuns(seq, &current, &runs);
  if (!current.empty())
    runs.push_back(current);
  for (const std::string& run : runs) {
    if (run.size() > literal_.size())
      literal_ = run;
  }
  return true;
}

namespace {

// Per-thread scratch for the NFA simulation.
struct NfaScratch {
  std::vector<uint32_t> mark;  // the generation each instruction was added
  std::vector<uint32_t> clist;
  std::vector<uint32_t> nlist;
  std::vector<uint32_t> stack;
  uint32_t generation = 0;
};

NfaScratch& Scratch() {
  static thread_local NfaScratch scratch;
  return scratch;
}

}  // namespace

bool ContentUrlFilter::Matches(const std::string& url) const {
  if (matches_everything_)
    return true;
  if (prog_.empty())
    return false;
  const size_t n = std::min(url.size(), kMaxContentMatchedUrlBytes);
  const bool truncated = url.size() > n;
  NfaScratch& s = Scratch();
  if (s.mark.size() < prog_.size())
    s.mark.assign(prog_.size(), 0);
  s.clist.clear();
  s.nlist.clear();
  bool matched = false;
  // Adds `pc`'s epsilon closure to `list` (each instruction once per step).
  auto add = [&](std::vector<uint32_t>* list, uint32_t pc, size_t at) {
    s.stack.clear();
    s.stack.push_back(pc);
    while (!s.stack.empty()) {
      uint32_t i = s.stack.back();
      s.stack.pop_back();
      if (s.mark[i] == s.generation)
        continue;
      s.mark[i] = s.generation;
      const Inst& inst = prog_[i];
      switch (inst.op) {
        case Inst::kJmp:
          s.stack.push_back(inst.x);
          break;
        case Inst::kSplit:
          s.stack.push_back(inst.y);
          s.stack.push_back(inst.x);
          break;
        case Inst::kMatch:
          if (!anchored_end_ || (at == n && !truncated))
            matched = true;
          break;
        default:
          list->push_back(i);
          break;
      }
    }
  };
  auto next_generation = [&] {
    if (++s.generation == 0) {  // wrapped: forget every mark
      std::fill(s.mark.begin(), s.mark.end(), 0);
      s.generation = 1;
    }
  };
  next_generation();
  add(&s.clist, 0, 0);
  for (size_t i = 0;; ++i) {
    if (matched)
      return true;
    if (i == n)
      return false;
    if (s.clist.empty() && anchored_start_)
      return false;
    uint8_t c = static_cast<uint8_t>(url[i]);
    next_generation();
    s.nlist.clear();
    for (uint32_t pc : s.clist) {
      const Inst& inst = prog_[pc];
      bool ok = false;
      switch (inst.op) {
        case Inst::kChar:
          ok = c == inst.c1 || c == inst.c2;
          break;
        case Inst::kSet:
          ok = (sets_[inst.x][c >> 6] >> (c & 63)) & 1;
          break;
        case Inst::kAny:
          ok = true;
          break;
        default:
          break;
      }
      if (ok)
        add(&s.nlist, pc + 1, i + 1);
    }
    // Unanchored: a match may also start at the next position.
    if (!anchored_start_)
      add(&s.nlist, 0, i + 1);
    std::swap(s.clist, s.nlist);
  }
}

// --- Identifiers, resource types --------------------------------------------

bool IsValidContentRuleListIdentifier(const std::string& identifier) {
  return IsValidPartitionName(identifier);
}

uint32_t ContentResourceTypeBit(const std::string& name) {
  static const std::pair<const char*, uint32_t> kTypes[] = {
      {"document", kContentDocument},
      {"image", kContentImage},
      {"style-sheet", kContentStyleSheet},
      {"script", kContentScript},
      {"font", kContentFont},
      {"raw", kContentRaw},
      {"svg-document", kContentSvgDocument},
      {"media", kContentMedia},
      {"popup", kContentPopup},
      {"ping", kContentPing},
      {"fetch", kContentFetch},
      {"websocket", kContentWebSocket},
      {"other", kContentOther},
  };
  for (const auto& t : kTypes) {
    if (name == t.first)
      return t.second;
  }
  return 0;
}

// --- URLs
// ----------------------------------------------------------------------

namespace {

// The authority of an absolute "scheme://authority/..." URL: its start and
// end offsets; false when there is none.
bool AuthorityOf(const std::string& url, size_t* begin, size_t* end) {
  size_t sep = url.find("://");
  if (sep == std::string::npos || sep == 0)
    return false;
  for (size_t i = 0; i < sep; ++i) {
    char c = url[i];
    if (!IsAlnum(c) && c != '+' && c != '-' && c != '.')
      return false;
  }
  *begin = sep + 3;
  *end = url.find_first_of("/?#", *begin);
  if (*end == std::string::npos)
    *end = url.size();
  return true;
}

bool IsIpAddress(const std::string& host) {
  if (host.find(':') != std::string::npos)
    return true;  // IPv6
  if (host.empty())
    return false;
  for (char c : host) {
    if (!(c >= '0' && c <= '9') && c != '.')
      return false;
  }
  return true;
}

std::string RegistrableDomain(std::string host) {
  while (!host.empty() && host.back() == '.')
    host.pop_back();
  if (host.empty() || IsIpAddress(host))
    return host;
  std::vector<size_t> dots;
  for (size_t i = 0; i < host.size(); ++i) {
    if (host[i] == '.')
      dots.push_back(i);
  }
  if (dots.size() < 2)
    return host;
  size_t last = dots[dots.size() - 1];
  size_t second = dots[dots.size() - 2];
  size_t tld_len = host.size() - last - 1;
  size_t sld_len = last - second - 1;
  if (tld_len == 2 && sld_len <= 3 && dots.size() >= 3)
    return host.substr(dots[dots.size() - 3] + 1);
  if (tld_len == 2 && sld_len <= 3)
    return host;  // "bbc.co.uk"-shaped with nothing before: the whole host
  return host.substr(second + 1);
}

// Whether `host` (lower case) is `entry` (an if-domain entry; a leading '*'
// takes its subdomains too).
bool DomainMatches(const std::string& host, const std::string& entry) {
  if (!entry.empty() && entry[0] == '*') {
    size_t n = entry.size() - 1;
    if (host.size() == n)
      return host.compare(0, n, entry, 1, n) == 0;
    return host.size() > n && host[host.size() - n - 1] == '.' &&
           host.compare(host.size() - n, n, entry, 1, n) == 0;
  }
  return host == entry;
}

}  // namespace

std::string ContentUrlHost(const std::string& url) {
  size_t begin = 0;
  size_t end = 0;
  if (!AuthorityOf(url, &begin, &end))
    return std::string();
  std::string authority = url.substr(begin, end - begin);
  size_t at = authority.rfind('@');
  if (at != std::string::npos)
    authority = authority.substr(at + 1);
  std::string host;
  if (!authority.empty() && authority[0] == '[') {
    size_t close = authority.find(']');
    if (close == std::string::npos)
      return std::string();
    host = authority.substr(1, close - 1);
  } else {
    host = authority.substr(0, authority.find(':'));
  }
  return LowerAscii(host);
}

bool IsThirdPartyContentRequest(const std::string& url,
                                const std::string& top_url) {
  return RegistrableDomain(ContentUrlHost(url)) !=
         RegistrableDomain(ContentUrlHost(top_url));
}

std::string ContentMakeHttpsUrl(const std::string& url) {
  size_t begin = 0;
  size_t end = 0;
  if (!AuthorityOf(url, &begin, &end))
    return std::string();
  std::string scheme = LowerAscii(url.substr(0, begin - 3));
  std::string secure;
  if (scheme == "http")
    secure = "https";
  else if (scheme == "ws")
    secure = "wss";
  else
    return std::string();
  std::string authority = url.substr(begin, end - begin);
  // An explicit port 80 goes (443 is the secure scheme's default).
  size_t host_start = authority.rfind('@');
  host_start = host_start == std::string::npos ? 0 : host_start + 1;
  size_t port_colon = std::string::npos;
  if (host_start < authority.size() && authority[host_start] == '[') {
    size_t close = authority.find(']', host_start);
    if (close != std::string::npos && close + 1 < authority.size() &&
        authority[close + 1] == ':')
      port_colon = close + 1;
  } else {
    port_colon = authority.find(':', host_start);
  }
  if (port_colon != std::string::npos &&
      authority.compare(port_colon, std::string::npos, ":80") == 0)
    authority.erase(port_colon);
  return secure + "://" + authority + url.substr(end);
}

namespace {

// `s` as a JavaScript string literal that is safe in any script context
// (no "</script>", no U+2028 / U+2029 line breaks).
std::string JsStringLiteral(const std::string& s) {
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
      case '<':
        out += "\\u003c";
        break;
      case '>':
        out += "\\u003e";
        break;
      case '&':
        out += "\\u0026";
        break;
      default:
        if (c < 0x20) {
          static const char kHex[] = "0123456789abcdef";
          out += "\\u00";
          out += kHex[c >> 4];
          out += kHex[c & 15];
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
        break;
    }
  }
  out += "\"";
  return out;
}

}  // namespace

std::string ContentStyleScript(const std::vector<std::string>& selectors) {
  if (selectors.empty())
    return std::string();
  std::string css;
  for (const std::string& selector : selectors)
    css += selector + "{display:none!important}\n";
  return "(function(c){var d=document;function a(){var r=d.documentElement;"
         "if(!r)return false;var s=d.createElement('style');"
         "s.setAttribute('data-laufey-content-rules','');s.textContent=c;"
         "(d.head||r).appendChild(s);return true;}"
         "if(!a()){var o=new MutationObserver(function(){if(a())"
         "o.disconnect();});o.observe(d,{childList:true});}})(" +
         JsStringLiteral(css) + ");";
}

// --- Parsing a rule list ----------------------------------------------------

namespace {

using Rule = ContentRuleList::Rule;

bool IsValidUtf8(const std::string& s) {
  size_t i = 0;
  while (i < s.size()) {
    unsigned char c = static_cast<unsigned char>(s[i]);
    size_t n = 0;
    if (c < 0x80)
      n = 0;
    else if ((c & 0xe0) == 0xc0 && c >= 0xc2)
      n = 1;
    else if ((c & 0xf0) == 0xe0)
      n = 2;
    else if ((c & 0xf8) == 0xf0 && c <= 0xf4)
      n = 3;
    else
      return false;
    if (s.size() - i - 1 < n)
      return false;
    for (size_t k = 1; k <= n; ++k) {
      if ((static_cast<unsigned char>(s[i + k]) & 0xc0) != 0x80)
        return false;
    }
    i += n + 1;
  }
  return true;
}

// A lower-case ASCII host name ("a-z 0-9 . -"), optionally after one '*'.
bool IsValidDomainEntry(const std::string& entry) {
  size_t start = (!entry.empty() && entry[0] == '*') ? 1 : 0;
  if (entry.size() <= start || entry.size() > 253 + start)
    return false;
  for (size_t i = start; i < entry.size(); ++i) {
    char c = entry[i];
    if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' ||
          c == '-'))
      return false;
  }
  return true;
}

bool ReadStringArray(const JsonValue& value, const std::string& name,
                     std::vector<std::string>* out, std::string* error) {
  if (value.type != JsonValue::Type::kArray || value.array.empty()) {
    *error = "\"" + name + "\" must be a non-empty array of strings";
    return false;
  }
  if (value.array.size() > kMaxContentTriggerEntries) {
    *error = "\"" + name + "\" has more than " +
             std::to_string(kMaxContentTriggerEntries) + " entries";
    return false;
  }
  for (const JsonValue& entry : value.array) {
    if (entry.type != JsonValue::Type::kString) {
      *error = "\"" + name + "\" must be a non-empty array of strings";
      return false;
    }
    out->push_back(entry.string);
  }
  return true;
}

bool ParseTrigger(const JsonValue& trigger, Rule* rule, bool keep,
                  std::string* error) {
  if (trigger.type != JsonValue::Type::kObject) {
    *error = "\"trigger\" must be an object";
    return false;
  }
  const JsonValue* url_filter = nullptr;
  bool case_sensitive = false;
  const JsonValue* scope_value = nullptr;
  std::string scope_name;
  std::set<std::string> seen;
  for (const auto& [key, value] : trigger.object) {
    if (!seen.insert(key).second) {
      *error = "\"trigger\" has \"" + key + "\" twice";
      return false;
    }
    if (key == "url-filter") {
      url_filter = &value;
    } else if (key == "url-filter-is-case-sensitive") {
      if (value.type != JsonValue::Type::kBool) {
        *error = "\"url-filter-is-case-sensitive\" must be a boolean";
        return false;
      }
      case_sensitive = value.boolean;
    } else if (key == "if-domain" || key == "unless-domain" ||
               key == "if-top-url" || key == "unless-top-url") {
      if (scope_value) {
        *error = "\"" + scope_name + "\" and \"" + key +
                 "\" can't be in the same trigger";
        return false;
      }
      scope_value = &value;
      scope_name = key;
    } else if (key == "resource-type") {
      std::vector<std::string> names;
      if (!ReadStringArray(value, key, &names, error))
        return false;
      rule->resource_types = 0;
      for (const std::string& name : names) {
        uint32_t bit = ContentResourceTypeBit(name);
        if (!bit) {
          *error = "\"resource-type\" has an unknown type \"" + name + "\"";
          return false;
        }
        rule->resource_types |= bit;
      }
    } else if (key == "load-type") {
      std::vector<std::string> names;
      if (!ReadStringArray(value, key, &names, error))
        return false;
      rule->first_party = rule->third_party = false;
      for (const std::string& name : names) {
        if (name == "first-party") {
          rule->first_party = true;
        } else if (name == "third-party") {
          rule->third_party = true;
        } else {
          *error = "\"load-type\" has an unknown value \"" + name + "\"";
          return false;
        }
      }
    } else if (key == "load-context" || key == "if-frame-url" ||
               key == "unless-frame-url" || key == "request-method") {
      *error = "\"" + key + "\" is not supported by laufey";
      return false;
    } else {
      *error = "\"trigger\" has an unknown field \"" + key + "\"";
      return false;
    }
  }
  if (!url_filter || url_filter->type != JsonValue::Type::kString) {
    *error = "\"url-filter\" must be a string";
    return false;
  }
  std::string why;
  if (!rule->url_filter.Compile(url_filter->string, case_sensitive, &why)) {
    *error = "\"url-filter\" " + why;
    return false;
  }
  if (scope_value) {
    std::vector<std::string> entries;
    if (!ReadStringArray(*scope_value, scope_name, &entries, error))
      return false;
    if (scope_name == "if-domain" || scope_name == "unless-domain") {
      rule->scope = scope_name == "if-domain" ? Rule::Scope::kIfDomain
                                              : Rule::Scope::kUnlessDomain;
      for (const std::string& entry : entries) {
        if (!IsValidDomainEntry(entry)) {
          *error = "\"" + scope_name + "\" has \"" + entry +
                   "\", not a lower-case ASCII domain (a leading '*' takes "
                   "its subdomains)";
          return false;
        }
      }
      if (keep)
        rule->domains = std::move(entries);
    } else {
      rule->scope = scope_name == "if-top-url" ? Rule::Scope::kIfTopUrl
                                               : Rule::Scope::kUnlessTopUrl;
      for (const std::string& entry : entries) {
        ContentUrlFilter filter;
        if (!filter.Compile(entry, case_sensitive, &why)) {
          *error = "\"" + scope_name + "\" has a pattern that " + why;
          return false;
        }
        if (keep)
          rule->top_urls.push_back(std::move(filter));
      }
    }
  }
  return true;
}

bool ParseAction(const JsonValue& action, Rule* rule, std::string* error) {
  if (action.type != JsonValue::Type::kObject) {
    *error = "\"action\" must be an object";
    return false;
  }
  const JsonValue* type = nullptr;
  const JsonValue* selector = nullptr;
  std::set<std::string> seen;
  for (const auto& [key, value] : action.object) {
    if (!seen.insert(key).second) {
      *error = "\"action\" has \"" + key + "\" twice";
      return false;
    }
    if (key == "type") {
      type = &value;
    } else if (key == "selector") {
      selector = &value;
    } else {
      *error = "\"action\" has an unknown field \"" + key + "\"";
      return false;
    }
  }
  if (!type || type->type != JsonValue::Type::kString) {
    *error = "\"action\" needs a \"type\" string";
    return false;
  }
  const std::string& t = type->string;
  if (t == "block") {
    rule->action = LAUFEY_CONTENT_RULE_BLOCK;
  } else if (t == "block-cookies") {
    rule->action = LAUFEY_CONTENT_RULE_BLOCK_COOKIES;
  } else if (t == "css-display-none") {
    rule->action = LAUFEY_CONTENT_RULE_CSS_DISPLAY_NONE;
  } else if (t == "ignore-previous-rules") {
    rule->action = LAUFEY_CONTENT_RULE_IGNORE_PREVIOUS_RULES;
  } else if (t == "make-https") {
    rule->action = LAUFEY_CONTENT_RULE_MAKE_HTTPS;
  } else if (t == "notify" || t == "redirect" || t == "modify-headers") {
    *error = "the action \"" + t + "\" is not supported by laufey";
    return false;
  } else {
    *error = "the action type \"" + t + "\" is unknown";
    return false;
  }
  if (rule->action == LAUFEY_CONTENT_RULE_CSS_DISPLAY_NONE) {
    if (!selector || selector->type != JsonValue::Type::kString ||
        selector->string.empty()) {
      *error = "css-display-none needs a non-empty \"selector\" string";
      return false;
    }
    const std::string& s = selector->string;
    if (s.size() > kMaxContentSelectorLength) {
      *error = "\"selector\" is longer than " +
               std::to_string(kMaxContentSelectorLength) + " bytes";
      return false;
    }
    for (char c : s) {
      if (c == '{' || c == '}' || static_cast<unsigned char>(c) < 0x20) {
        *error = "\"selector\" has '{', '}' or a control character";
        return false;
      }
    }
    if (s.find("/*") != std::string::npos || !IsValidUtf8(s)) {
      *error = "\"selector\" has a comment or is not UTF-8";
      return false;
    }
    rule->selector = s;
  } else if (selector) {
    *error = "\"selector\" is only for css-display-none";
    return false;
  }
  return true;
}

uint32_t Gram(const char* p) {
  uint32_t g = 0;
  std::memcpy(&g, p, 4);
  return g;
}

}  // namespace

std::shared_ptr<const ContentRuleList> ContentRuleList::Parse(
    const std::string& json, Error* error, bool keep_matchers) {
  error->index = -1;
  error->message.clear();
  if (json.size() > kMaxContentRulesJsonBytes) {
    error->message = "the rule list is larger than " +
                     std::to_string(kMaxContentRulesJsonBytes) + " bytes";
    return nullptr;
  }
  JsonValue root;
  std::string why;
  if (!JsonReader(json).ParseDocument(&root, &why)) {
    error->message = "the rule list is not JSON: " + why;
    return nullptr;
  }
  if (root.type != JsonValue::Type::kArray) {
    error->message = "the rule list must be a JSON array of rules";
    return nullptr;
  }
  if (root.array.size() > kMaxContentRules) {
    error->message = "the rule list has more than " +
                     std::to_string(kMaxContentRules) + " rules";
    return nullptr;
  }
  std::shared_ptr<ContentRuleList> list(new ContentRuleList());
  list->count_ = root.array.size();
  if (keep_matchers)
    list->rules_.reserve(root.array.size());
  for (size_t i = 0; i < root.array.size(); ++i) {
    // Each rule's JSON is dropped once read (a long list's DOM is large).
    JsonValue value = std::move(root.array[i]);
    auto fail = [&](const std::string& what) {
      error->index = static_cast<int64_t>(i);
      error->message = "rule " + std::to_string(i) + ": " + what;
      return nullptr;
    };
    if (value.type != JsonValue::Type::kObject)
      return fail("must be an object with \"trigger\" and \"action\"");
    const JsonValue* trigger = nullptr;
    const JsonValue* action = nullptr;
    for (const auto& [key, field] : value.object) {
      if (key == "trigger" && !trigger)
        trigger = &field;
      else if (key == "action" && !action)
        action = &field;
      else
        return fail("has an unknown or repeated field \"" + key + "\"");
    }
    if (!trigger || !action)
      return fail("must be an object with \"trigger\" and \"action\"");
    Rule rule;
    if (!ParseTrigger(*trigger, &rule, keep_matchers, &why) ||
        !ParseAction(*action, &rule, &why))
      return fail(why);
    list->actions_ |= rule.action;
    if (keep_matchers)
      list->rules_.push_back(std::move(rule));
  }
  // The prefilter: each rule under a gram of its required literal.
  for (size_t i = 0; i < list->rules_.size(); ++i) {
    const std::string& literal = list->rules_[i].url_filter.RequiredLiteral();
    if (list->rules_[i].url_filter.MatchesEverything() || literal.size() < 4) {
      list->unindexed_.push_back(static_cast<uint32_t>(i));
      continue;
    }
    // The gram in the middle of the literal (often less common than its
    // start, "http" / "://").
    size_t at = (literal.size() - 4) / 2;
    list->by_gram_[Gram(literal.data() + at)].push_back(
        static_cast<uint32_t>(i));
  }
  return list;
}

namespace {

bool TriggerMatches(const Rule& rule, const ContentRequest& request,
                    const std::string& lower_url, bool want_selectors) {
  bool css = rule.action == LAUFEY_CONTENT_RULE_CSS_DISPLAY_NONE;
  if (css && !want_selectors)
    return false;
  if (!css && !(rule.resource_types & request.resource_types))
    return false;
  const std::string& literal = rule.url_filter.RequiredLiteral();
  if (!literal.empty() && lower_url.find(literal) == std::string::npos)
    return false;
  if (!rule.url_filter.Matches(request.url))
    return false;
  if (!(rule.first_party && rule.third_party)) {
    bool third = IsThirdPartyContentRequest(request.url, request.top_url);
    if (third ? !rule.third_party : !rule.first_party)
      return false;
  }
  switch (rule.scope) {
    case Rule::Scope::kAny:
      return true;
    case Rule::Scope::kIfDomain:
    case Rule::Scope::kUnlessDomain: {
      std::string host = ContentUrlHost(request.top_url);
      bool any = false;
      for (const std::string& entry : rule.domains) {
        if (DomainMatches(host, entry)) {
          any = true;
          break;
        }
      }
      return rule.scope == Rule::Scope::kIfDomain ? any : !any;
    }
    case Rule::Scope::kIfTopUrl:
    case Rule::Scope::kUnlessTopUrl: {
      bool any = false;
      for (const ContentUrlFilter& filter : rule.top_urls) {
        if (filter.Matches(request.top_url)) {
          any = true;
          break;
        }
      }
      return rule.scope == Rule::Scope::kIfTopUrl ? any : !any;
    }
  }
  return false;
}

}  // namespace

void ContentRuleList::Evaluate(const ContentRequest& request,
                               bool want_selectors,
                               ContentVerdict* verdict) const {
  if (rules_.empty())
    return;
  std::string lower_url =
      LowerAscii(request.url.substr(0, kMaxContentMatchedUrlBytes));
  std::vector<uint32_t> candidates = unindexed_;
  if (!by_gram_.empty() && lower_url.size() >= 4) {
    for (size_t i = 0; i + 4 <= lower_url.size(); ++i) {
      auto it = by_gram_.find(Gram(lower_url.data() + i));
      if (it != by_gram_.end())
        candidates.insert(candidates.end(), it->second.begin(),
                          it->second.end());
    }
    std::sort(candidates.begin(), candidates.end());
    candidates.erase(std::unique(candidates.begin(), candidates.end()),
                     candidates.end());
  }
  // Safari's order: a matching ignore-previous-rules drops what the rules
  // before it in this list did.
  std::vector<uint32_t> fired;
  for (uint32_t index : candidates) {
    const Rule& rule = rules_[index];
    if (!TriggerMatches(rule, request, lower_url, want_selectors))
      continue;
    if (rule.action == LAUFEY_CONTENT_RULE_IGNORE_PREVIOUS_RULES)
      fired.clear();
    else
      fired.push_back(index);
  }
  for (uint32_t index : fired) {
    const Rule& rule = rules_[index];
    switch (rule.action) {
      case LAUFEY_CONTENT_RULE_BLOCK:
        verdict->block = true;
        break;
      case LAUFEY_CONTENT_RULE_BLOCK_COOKIES:
        verdict->block_cookies = true;
        break;
      case LAUFEY_CONTENT_RULE_MAKE_HTTPS:
        verdict->make_https = true;
        break;
      case LAUFEY_CONTENT_RULE_CSS_DISPLAY_NONE:
        verdict->selectors.push_back(rule.selector);
        break;
      default:
        break;
    }
  }
}

ContentVerdict EvaluateContentRules(
    const std::vector<std::shared_ptr<const ContentRuleList>>& lists,
    const ContentRequest& request, bool want_selectors) {
  ContentVerdict verdict;
  for (const auto& list : lists) {
    if (list)
      list->Evaluate(request, want_selectors, &verdict);
  }
  return verdict;
}

// --- Allowed sites
// -------------------------------------------------------------

int32_t ParseContentAllowedSites(const char* const* hosts, size_t count,
                                 std::vector<std::string>* out,
                                 std::string* error) {
  out->clear();
  if (!hosts) {
    if (count == 0)
      return LAUFEY_WEBVIEW_OK;
    *error = "the hosts are missing";
    return LAUFEY_WEBVIEW_INVALID;
  }
  if (count > kMaxContentAllowedSites) {
    *error = "at most " + std::to_string(kMaxContentAllowedSites) +
             " sites are allowed per web view";
    return LAUFEY_WEBVIEW_INVALID;
  }
  for (size_t i = 0; i < count; ++i) {
    std::string host = hosts[i] ? LowerAscii(hosts[i]) : std::string();
    // "*.x" and ".x" name the same site as "x".
    if (host.rfind("*.", 0) == 0)
      host.erase(0, 2);
    else if (!host.empty() && host[0] == '.')
      host.erase(0, 1);
    while (!host.empty() && host.back() == '.')
      host.pop_back();
    if (!IsValidDomainEntry(host) || host[0] == '*') {
      *error = "host " + std::to_string(i) +
               " is not an ASCII domain (use its punycode form)";
      return LAUFEY_WEBVIEW_INVALID;
    }
    if (std::find(out->begin(), out->end(), host) == out->end())
      out->push_back(std::move(host));
  }
  return LAUFEY_WEBVIEW_OK;
}

bool ContentSiteAllowed(const std::vector<std::string>& sites,
                        const std::string& top_url) {
  if (sites.empty())
    return false;
  std::string host = ContentUrlHost(top_url);
  while (!host.empty() && host.back() == '.')
    host.pop_back();
  if (host.empty())
    return false;
  for (const std::string& site : sites) {
    if (DomainMatches(host, "*" + site))
      return true;
  }
  return false;
}

std::string ContentRulesWithAllowedSites(
    const std::string& json, const std::vector<std::string>& sites) {
  if (sites.empty())
    return json;
  size_t close = json.find_last_of(']');
  size_t open = json.find('[');
  if (close == std::string::npos || open == std::string::npos || open > close)
    return json;  // never a list laufey accepted
  bool empty = json.find_first_not_of(" \t\r\n", open + 1) == close;
  std::string rule = "{\"trigger\":{\"url-filter\":\".*\",\"if-domain\":[";
  for (size_t i = 0; i < sites.size(); ++i)
    rule += (i ? ",\"*" : "\"*") + sites[i] + "\"";
  rule += "]},\"action\":{\"type\":\"ignore-previous-rules\"}}";
  return json.substr(0, close) + (empty ? "" : ",") + rule + json.substr(close);
}

std::string ContentAllowedSitesKey(const std::vector<std::string>& sites) {
  if (sites.empty())
    return std::string();
  std::vector<std::string> sorted = sites;
  std::sort(sorted.begin(), sorted.end());
  // FNV-1a 64 over the sorted names (a cache key, not a secret).
  uint64_t h = 1469598103934665603ull;
  for (const std::string& site : sorted) {
    for (char c : site) {
      h ^= static_cast<unsigned char>(c);
      h *= 1099511628211ull;
    }
    h ^= 0xff;
    h *= 1099511628211ull;
  }
  static const char kHex[] = "0123456789abcdef";
  std::string key;
  for (int i = 15; i >= 0; --i)
    key += kHex[(h >> (i * 4)) & 15];
  return key;
}

// --- The registry ------------------------------------------------------------

ContentRules& ContentRules::Instance() {
  static auto* rules = new ContentRules();
  return *rules;
}

bool ContentRules::Put(const std::string& identifier,
                       std::shared_ptr<const ContentRuleList> list) {
  std::lock_guard<std::mutex> lock(mu_);
  if (!lists_.count(identifier) && lists_.size() >= kMaxContentRuleLists)
    return false;
  lists_[identifier] = std::move(list);
  return true;
}

bool ContentRules::Remove(const std::string& identifier) {
  std::lock_guard<std::mutex> lock(mu_);
  if (!lists_.erase(identifier))
    return false;
  auto drop = [&](std::vector<std::string>* ids) {
    ids->erase(std::remove(ids->begin(), ids->end(), identifier), ids->end());
  };
  for (auto& [name, ids] : partitions_)
    drop(&ids);
  for (auto& [id, view] : views_)
    drop(&view.identifiers);
  return true;
}

bool ContentRules::Has(const std::string& identifier) {
  std::lock_guard<std::mutex> lock(mu_);
  return lists_.count(identifier) != 0;
}

std::shared_ptr<const ContentRuleList> ContentRules::Get(
    const std::string& identifier) {
  std::lock_guard<std::mutex> lock(mu_);
  auto it = lists_.find(identifier);
  return it == lists_.end() ? nullptr : it->second;
}

void ContentRules::NoteView(uint32_t view_id, const std::string& partition,
                            uint32_t opener_id) {
  std::lock_guard<std::mutex> lock(mu_);
  // Forget the views that closed (ids are never reused).
  for (auto it = views_.begin(); it != views_.end();) {
    if (it->first != opener_id && !WebViewSinks::Instance().Has(it->first))
      it = views_.erase(it);
    else
      ++it;
  }
  View view;
  view.partition = partition;
  auto opener = views_.find(opener_id);
  if (opener_id && opener != views_.end()) {
    if (opener->second.own) {
      view.own = true;
      view.identifiers = opener->second.identifiers;
    }
    view.allowed_sites = opener->second.allowed_sites;
  }
  views_[view_id] = std::move(view);
}

bool ContentRules::AllInstalledLocked(
    const std::vector<std::string>& identifiers, std::string* error) {
  for (const std::string& id : identifiers) {
    if (!lists_.count(id)) {
      *error = "no rule list is installed as \"" + id + "\"";
      return false;
    }
  }
  return true;
}

int32_t ContentRules::SetView(uint32_t view_id, bool follow_partition,
                              const std::vector<std::string>& identifiers,
                              std::string* error) {
  std::lock_guard<std::mutex> lock(mu_);
  auto it = views_.find(view_id);
  if (it == views_.end() || !WebViewSinks::Instance().Has(view_id)) {
    *error = "the web view is unknown or closed";
    return LAUFEY_WEBVIEW_CLOSED;
  }
  if (!follow_partition && !AllInstalledLocked(identifiers, error))
    return LAUFEY_WEBVIEW_INVALID;
  it->second.own = !follow_partition;
  it->second.identifiers =
      follow_partition ? std::vector<std::string>() : identifiers;
  return LAUFEY_WEBVIEW_OK;
}

int32_t ContentRules::SetPartition(const std::string& partition,
                                   const std::vector<std::string>& identifiers,
                                   std::string* error) {
  std::lock_guard<std::mutex> lock(mu_);
  if (!AllInstalledLocked(identifiers, error))
    return LAUFEY_WEBVIEW_INVALID;
  if (identifiers.empty())
    partitions_.erase(partition);
  else
    partitions_[partition] = identifiers;
  return LAUFEY_WEBVIEW_OK;
}

std::vector<std::string> ContentRules::IdentifiersLocked(uint32_t view_id) {
  auto it = views_.find(view_id);
  if (it == views_.end())
    return {};
  if (it->second.own)
    return it->second.identifiers;
  auto p = partitions_.find(it->second.partition);
  return p == partitions_.end() ? std::vector<std::string>() : p->second;
}

std::vector<std::string> ContentRules::IdentifiersFor(uint32_t view_id) {
  std::lock_guard<std::mutex> lock(mu_);
  return IdentifiersLocked(view_id);
}

std::vector<std::shared_ptr<const ContentRuleList>> ContentRules::ListsFor(
    uint32_t view_id) {
  std::lock_guard<std::mutex> lock(mu_);
  std::vector<std::shared_ptr<const ContentRuleList>> out;
  for (const std::string& id : IdentifiersLocked(view_id)) {
    auto it = lists_.find(id);
    if (it != lists_.end())
      out.push_back(it->second);
  }
  return out;
}

bool ContentRules::AnyFor(uint32_t view_id) {
  std::lock_guard<std::mutex> lock(mu_);
  return !IdentifiersLocked(view_id).empty();
}

int32_t ContentRules::SetAllowedSites(uint32_t view_id,
                                      std::vector<std::string> sites,
                                      std::string* error) {
  std::lock_guard<std::mutex> lock(mu_);
  auto it = views_.find(view_id);
  if (it == views_.end() || !WebViewSinks::Instance().Has(view_id)) {
    *error = "the web view is unknown or closed";
    return LAUFEY_WEBVIEW_CLOSED;
  }
  it->second.allowed_sites = std::move(sites);
  return LAUFEY_WEBVIEW_OK;
}

std::vector<std::string> ContentRules::AllowedSitesFor(uint32_t view_id) {
  std::lock_guard<std::mutex> lock(mu_);
  auto it = views_.find(view_id);
  return it == views_.end() ? std::vector<std::string>()
                            : it->second.allowed_sites;
}

ContentVerdict ContentRules::EvaluateForView(uint32_t view_id,
                                             const ContentRequest& request,
                                             bool want_selectors) {
  std::vector<std::shared_ptr<const ContentRuleList>> lists;
  {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = views_.find(view_id);
    if (it == views_.end() ||
        ContentSiteAllowed(it->second.allowed_sites, request.top_url))
      return ContentVerdict();
    for (const std::string& id : IdentifiersLocked(view_id)) {
      auto l = lists_.find(id);
      if (l != lists_.end())
        lists.push_back(l->second);
    }
  }
  // The lists are immutable: evaluated with no lock held.
  return EvaluateContentRules(lists, request, want_selectors);
}

void ContentRules::NoteBlocked(uint32_t view_id) {
  std::lock_guard<std::mutex> lock(mu_);
  auto it = views_.find(view_id);
  if (it != views_.end())
    ++it->second.blocked;
}

void ContentRules::ResetBlocked(uint32_t view_id) {
  std::lock_guard<std::mutex> lock(mu_);
  auto it = views_.find(view_id);
  if (it != views_.end())
    it->second.blocked = 0;
}

int64_t ContentRules::BlockedCount(uint32_t view_id) {
  std::lock_guard<std::mutex> lock(mu_);
  auto it = views_.find(view_id);
  if (it == views_.end() || !WebViewSinks::Instance().Has(view_id))
    return -1;
  return it->second.blocked;
}

void ContentRules::ResetForTest() {
  std::lock_guard<std::mutex> lock(mu_);
  lists_.clear();
  partitions_.clear();
  views_.clear();
}

// --- Entry point arguments -------------------------------------------------

int32_t ParseContentRulesAddArgs(const char* identifier, const char* json,
                                 std::string* identifier_out,
                                 std::string* json_out, std::string* error) {
  if (!identifier || !IsValidContentRuleListIdentifier(identifier)) {
    *error =
        "the identifier must be 1 to 64 characters of A-Z a-z 0-9 . _ : -, "
        "starting with a letter or digit";
    return LAUFEY_WEBVIEW_INVALID;
  }
  if (!json) {
    *error = "the rule list is missing";
    return LAUFEY_WEBVIEW_INVALID;
  }
  // Bounded: never read past the limit looking for the end.
  size_t len = 0;
  while (len <= kMaxContentRulesJsonBytes && json[len])
    ++len;
  if (len > kMaxContentRulesJsonBytes) {
    *error = "the rule list is larger than " +
             std::to_string(kMaxContentRulesJsonBytes) + " bytes";
    return LAUFEY_WEBVIEW_INVALID;
  }
  *identifier_out = identifier;
  json_out->assign(json, len);
  return LAUFEY_WEBVIEW_OK;
}

int32_t ParseContentRulesIdentifiers(const char* const* identifiers,
                                     size_t count, bool* follow_partition,
                                     std::vector<std::string>* out,
                                     std::string* error) {
  out->clear();
  if (follow_partition)
    *follow_partition = false;
  if (!identifiers) {
    if (count == 0 && follow_partition) {
      *follow_partition = true;
      return LAUFEY_WEBVIEW_OK;
    }
    if (count == 0)
      return LAUFEY_WEBVIEW_OK;
    *error = "the identifiers are missing";
    return LAUFEY_WEBVIEW_INVALID;
  }
  if (count > kMaxContentRuleListsApplied) {
    *error = "at most " + std::to_string(kMaxContentRuleListsApplied) +
             " rule lists apply at once";
    return LAUFEY_WEBVIEW_INVALID;
  }
  for (size_t i = 0; i < count; ++i) {
    if (!identifiers[i] || !IsValidContentRuleListIdentifier(identifiers[i])) {
      *error = "identifier " + std::to_string(i) + " is not a valid one";
      return LAUFEY_WEBVIEW_INVALID;
    }
    std::string id = identifiers[i];
    if (std::find(out->begin(), out->end(), id) != out->end()) {
      *error = "\"" + id + "\" is listed twice";
      return LAUFEY_WEBVIEW_INVALID;
    }
    out->push_back(std::move(id));
  }
  return LAUFEY_WEBVIEW_OK;
}

// --- Answers
// -------------------------------------------------------------------

std::shared_ptr<ContentRulesAnswer> ContentRulesAnswer::Create(
    laufey_webview_content_rules_fn done, void* user_data) {
  return std::make_shared<ContentRulesAnswer>(done, user_data);
}

void ContentRulesAnswer::Answer(int32_t status, int64_t rule_index,
                                uint32_t unenforced, const std::string& error) {
  if (answered_.exchange(true))
    return;
  if (!done_)
    return;
  if (status == LAUFEY_WEBVIEW_OK) {
    done_(user_data_, status, -1, unenforced, nullptr);
    return;
  }
  std::string message = error.empty() ? "the engine failed" : error;
  done_(user_data_, status, rule_index, 0, message.c_str());
}

bool FinishContentRulesAdd(const std::string& identifier,
                           std::shared_ptr<const ContentRuleList> list,
                           uint32_t engine_actions,
                           const std::shared_ptr<ContentRulesAnswer>& answer,
                           const std::function<void()>& apply) {
  uint32_t unenforced = list ? list->Actions() & ~engine_actions : 0;
  if (!ContentRules::Instance().Put(identifier, std::move(list))) {
    answer->Fail(LAUFEY_WEBVIEW_LIMIT,
                 "at most " + std::to_string(kMaxContentRuleLists) +
                     " rule lists are installed at once");
    return false;
  }
  if (apply)
    apply();
  answer->Ok(unenforced);
  return true;
}

void CompileContentRuleListAsync(std::string json, bool keep_matchers,
                                 std::shared_ptr<ContentRulesAnswer> answer,
                                 ContentRulesInstall install) {
  std::thread([json = std::move(json), keep_matchers,
               answer = std::move(answer), install = std::move(install)] {
    ContentRuleList::Error error;
    std::shared_ptr<const ContentRuleList> list =
        ContentRuleList::Parse(json, &error, keep_matchers);
    if (!list) {
      answer->Answer(LAUFEY_WEBVIEW_INVALID, error.index, 0, error.message);
      return;
    }
    install(std::move(list), answer);
  }).detach();
}

}  // namespace laufey_common

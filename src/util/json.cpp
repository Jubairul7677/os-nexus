#include "util/json.hpp"

#include <charconv>
#include <cmath>
#include <cstdio>
#include <stdexcept>

namespace nexus {

Json Json::strings(const std::vector<std::string>& items) {
  Array out(items.begin(), items.end());
  return Json(std::move(out));
}

const Json& Json::operator[](std::string_view key) const {
  static const Json null;
  if (auto* object = std::get_if<Object>(&value_))
    for (auto& [k, v] : *object)
      if (k == key) return v;
  return null;
}

std::string Json::str(std::string fallback) const {
  auto* s = std::get_if<std::string>(&value_);
  return s ? *s : fallback;
}

double Json::num(double fallback) const {
  auto* d = std::get_if<double>(&value_);
  return d ? *d : fallback;
}

int64_t Json::integer(int64_t fallback) const {
  auto* d = std::get_if<double>(&value_);
  // Out-of-range double -> int conversion is undefined behaviour, so check first.
  return d && std::abs(*d) < 9e15 ? static_cast<int64_t>(*d) : fallback;
}

bool Json::boolean(bool fallback) const {
  auto* b = std::get_if<bool>(&value_);
  return b ? *b : fallback;
}

const Json::Array& Json::items() const {
  static const Array empty;
  auto* a = std::get_if<Array>(&value_);
  return a ? *a : empty;
}

std::vector<std::string> Json::string_list() const {
  std::vector<std::string> out;
  for (auto& item : items()) out.push_back(item.str());
  return out;
}

Json& Json::set(std::string key, Json value) {
  if (is_null()) value_ = Object{};
  auto& object = std::get<Object>(value_);
  for (auto& [k, v] : object)
    if (k == key) {
      v = std::move(value);
      return *this;
    }
  object.emplace_back(std::move(key), std::move(value));
  return *this;
}

Json& Json::push(Json value) {
  if (is_null()) value_ = Array{};
  std::get<Array>(value_).push_back(std::move(value));
  return *this;
}

namespace {

void write_string(std::string& out, std::string_view s) {
  out += '"';
  for (char c : s) {
    switch (c) {
      case '"': out += "\\\""; break;
      case '\\': out += "\\\\"; break;
      case '\n': out += "\\n"; break;
      case '\r': out += "\\r"; break;
      case '\t': out += "\\t"; break;
      default:
        if (static_cast<unsigned char>(c) < 0x20) {
          char buf[8];
          std::snprintf(buf, sizeof buf, "\\u%04x", c);
          out += buf;
        } else {
          out += c;
        }
    }
  }
  out += '"';
}

class Parser {
 public:
  explicit Parser(std::string_view text) : text_(text) {}

  Json parse_document() {
    Json value = parse_value(0);
    skip_space();
    if (at_ != text_.size()) fail("unexpected text after the value");
    return value;
  }

 private:
  static constexpr int kMaxDepth = 32;  // stops "[[[[..." from exhausting the stack

  [[noreturn]] void fail(const std::string& why) const {
    throw std::runtime_error("bad JSON at offset " + std::to_string(at_) + ": " + why);
  }
  void skip_space() {
    while (at_ < text_.size() && std::string_view(" \t\r\n").find(text_[at_]) != std::string_view::npos) ++at_;
  }
  char peek() const { return at_ < text_.size() ? text_[at_] : '\0'; }
  bool take(char c) {
    skip_space();
    if (peek() != c) return false;
    ++at_;
    return true;
  }
  void expect(char c) {
    if (!take(c)) fail(std::string("expected '") + c + "'");
  }
  bool take_word(std::string_view word) {
    if (text_.substr(at_, word.size()) != word) return false;
    at_ += word.size();
    return true;
  }

  Json parse_value(int depth) {
    if (depth > kMaxDepth) fail("nested too deeply");
    skip_space();
    if (take('{')) {
      Json::Object object;
      if (take('}')) return Json(std::move(object));
      do {
        skip_space();
        std::string key = parse_string();
        expect(':');
        object.emplace_back(std::move(key), parse_value(depth + 1));
      } while (take(','));
      expect('}');
      return Json(std::move(object));
    }
    if (take('[')) {
      Json::Array array;
      if (take(']')) return Json(std::move(array));
      do array.push_back(parse_value(depth + 1));
      while (take(','));
      expect(']');
      return Json(std::move(array));
    }
    if (peek() == '"') return Json(parse_string());
    if (take_word("true")) return Json(true);
    if (take_word("false")) return Json(false);
    if (take_word("null")) return Json();
    double number = 0;
    auto [end, ec] = std::from_chars(text_.data() + at_, text_.data() + text_.size(), number);
    if (ec != std::errc{} || !std::isfinite(number)) fail("expected a value");
    at_ = static_cast<size_t>(end - text_.data());
    return Json(number);
  }

  std::string parse_string() {
    if (peek() != '"') fail("expected a string");
    ++at_;
    std::string out;
    while (at_ < text_.size()) {
      char c = text_[at_++];
      if (c == '"') return out;
      if (c != '\\') {
        out += c;
        continue;
      }
      if (at_ >= text_.size()) break;
      switch (char e = text_[at_++]) {
        case 'n': out += '\n'; break;
        case 't': out += '\t'; break;
        case 'r': out += '\r'; break;
        case 'b': out += '\b'; break;
        case 'f': out += '\f'; break;
        case 'u': append_utf8(out, parse_code_point()); break;
        case '"': case '\\': case '/': out += e; break;
        default: fail("unknown escape");
      }
    }
    fail("unterminated string");
  }

  unsigned parse_hex4() {
    unsigned code = 0;
    if (at_ + 4 > text_.size()) fail("short \\u escape");
    auto [end, ec] = std::from_chars(text_.data() + at_, text_.data() + at_ + 4, code, 16);
    if (ec != std::errc{} || end != text_.data() + at_ + 4) fail("bad \\u escape");
    at_ += 4;
    return code;
  }

  // Characters beyond U+FFFF, such as emoji, are written as two escapes, \uD83D\uDE00.
  unsigned parse_code_point() {
    unsigned code = parse_hex4();
    if (code < 0xD800 || code > 0xDFFF) return code;
    if (code < 0xDC00 && take_word("\\u")) {
      unsigned low = parse_hex4();
      if (low >= 0xDC00 && low <= 0xDFFF) return 0x10000 + ((code - 0xD800) << 10) + (low - 0xDC00);
    }
    return 0xFFFD;  // half a pair means nothing: use the replacement character
  }

  static void append_utf8(std::string& out, unsigned code) {
    if (code < 0x80) {
      out += static_cast<char>(code);
    } else if (code < 0x800) {
      out += static_cast<char>(0xC0 | code >> 6);
      out += static_cast<char>(0x80 | (code & 0x3F));
    } else if (code >= 0x10000) {
      out += static_cast<char>(0xF0 | code >> 18);
      out += static_cast<char>(0x80 | (code >> 12 & 0x3F));
      out += static_cast<char>(0x80 | (code >> 6 & 0x3F));
      out += static_cast<char>(0x80 | (code & 0x3F));
    } else {
      out += static_cast<char>(0xE0 | code >> 12);
      out += static_cast<char>(0x80 | (code >> 6 & 0x3F));
      out += static_cast<char>(0x80 | (code & 0x3F));
    }
  }

  std::string_view text_;
  size_t at_ = 0;
};

}  // namespace

void Json::write(std::string& out) const {
  if (is_null()) {
    out += "null";
  } else if (auto* b = std::get_if<bool>(&value_)) {
    out += *b ? "true" : "false";
  } else if (auto* d = std::get_if<double>(&value_)) {
    char buf[32];
    if (std::isfinite(*d) && *d == std::floor(*d) && std::abs(*d) < 9e15)
      std::snprintf(buf, sizeof buf, "%.0f", *d);
    else
      std::snprintf(buf, sizeof buf, std::isfinite(*d) ? "%.6g" : "null", *d);
    out += buf;
  } else if (auto* s = std::get_if<std::string>(&value_)) {
    write_string(out, *s);
  } else if (auto* a = std::get_if<Array>(&value_)) {
    out += '[';
    for (size_t i = 0; i < a->size(); ++i) {
      if (i) out += ',';
      (*a)[i].write(out);
    }
    out += ']';
  } else if (auto* o = std::get_if<Object>(&value_)) {
    out += '{';
    for (size_t i = 0; i < o->size(); ++i) {
      if (i) out += ',';
      write_string(out, (*o)[i].first);
      out += ':';
      (*o)[i].second.write(out);
    }
    out += '}';
  }
}

std::string Json::dump() const {
  std::string out;
  write(out);
  return out;
}

Json Json::parse(std::string_view text) { return Parser(text).parse_document(); }

}  // namespace nexus

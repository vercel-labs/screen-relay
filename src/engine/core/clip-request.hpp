#pragma once

#include "core/image-crop.hpp"
#include <charconv>
#include <cstdint>
#include <cstdlib>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace relay {
/** A parsed `POST /clips` body. A window request leaves `rect` empty until the server resolves it. */
struct ClipRequest {
  CropRect rect;
  uint32_t window = 0;  // 0 when the body names a rectangle
  int duration_ms = 10000;
  std::string codec = "h264";
  int bitrate_bps = 20000000;
};

namespace detail {
/** One parsed JSON value, limited to what a clip request can contain. */
struct JsonValue {
  enum class Type { null, boolean, number, string, object, array };
  Type type = Type::null;
  bool boolean = false;
  bool integer = false;
  int64_t number = 0;
  double real = 0;
  std::string text;
  std::map<std::string, JsonValue> object;
  std::vector<JsonValue> array;
};

/** A strict recursive-descent JSON parser that rejects malformed input and trailing bytes. */
class JsonParser {
 public:
  explicit JsonParser(const std::string& text) : text_(text) {}

  bool parse(JsonValue& value, std::string& error) {
    skipSpace();
    if (!parseValue(value, 0)) {
      error = error_.empty() ? "malformed JSON" : error_;
      return false;
    }
    skipSpace();
    if (at_ != text_.size()) {
      error = "trailing characters after the JSON value";
      return false;
    }
    return true;
  }

 private:
  static constexpr int max_depth = 32;

  bool fail(const char* message) {
    if (error_.empty()) error_ = message;
    return false;
  }

  bool digit() const { return at_ < text_.size() && text_[at_] >= '0' && text_[at_] <= '9'; }

  void skipSpace() {
    while (at_ < text_.size() && (text_[at_] == ' ' || text_[at_] == '\t' || text_[at_] == '\r' ||
                                  text_[at_] == '\n'))
      ++at_;
  }

  bool parseValue(JsonValue& value, int depth) {
    if (depth > max_depth) return fail("the JSON value is nested too deeply");
    if (at_ >= text_.size()) return fail("the JSON value ended unexpectedly");
    switch (text_[at_]) {
      case '{': return parseObject(value, depth);
      case '[': return parseArray(value, depth);
      case '"':
        value.type = JsonValue::Type::string;
        return parseString(value.text);
      case 't':
        value.type = JsonValue::Type::boolean;
        value.boolean = true;
        return parseLiteral("true");
      case 'f':
        value.type = JsonValue::Type::boolean;
        value.boolean = false;
        return parseLiteral("false");
      case 'n':
        value.type = JsonValue::Type::null;
        return parseLiteral("null");
      default:
        if (text_[at_] == '-' || (text_[at_] >= '0' && text_[at_] <= '9')) return parseNumber(value);
        return fail("unexpected character in the JSON value");
    }
  }

  bool parseLiteral(const char* literal) {
    const std::string expected(literal);
    if (text_.compare(at_, expected.size(), expected) != 0) return fail("invalid JSON literal");
    at_ += expected.size();
    return true;
  }

  bool parseObject(JsonValue& value, int depth) {
    value.type = JsonValue::Type::object;
    ++at_;
    skipSpace();
    if (at_ < text_.size() && text_[at_] == '}') {
      ++at_;
      return true;
    }
    for (;;) {
      skipSpace();
      if (at_ >= text_.size() || text_[at_] != '"') return fail("an object key must be a string");
      std::string key;
      if (!parseString(key)) return false;
      skipSpace();
      if (at_ >= text_.size() || text_[at_] != ':') return fail("an object key must be followed by ':'");
      ++at_;
      skipSpace();
      JsonValue item;
      if (!parseValue(item, depth + 1)) return false;
      if (!value.object.emplace(std::move(key), std::move(item)).second) return fail("duplicate object key");
      skipSpace();
      if (at_ >= text_.size()) return fail("the JSON object is not closed");
      if (text_[at_] == ',') {
        ++at_;
        continue;
      }
      if (text_[at_] == '}') {
        ++at_;
        return true;
      }
      return fail("an object entry must end with ',' or '}'");
    }
  }

  bool parseArray(JsonValue& value, int depth) {
    value.type = JsonValue::Type::array;
    ++at_;
    skipSpace();
    if (at_ < text_.size() && text_[at_] == ']') {
      ++at_;
      return true;
    }
    for (;;) {
      skipSpace();
      JsonValue item;
      if (!parseValue(item, depth + 1)) return false;
      value.array.push_back(std::move(item));
      skipSpace();
      if (at_ >= text_.size()) return fail("the JSON array is not closed");
      if (text_[at_] == ',') {
        ++at_;
        continue;
      }
      if (text_[at_] == ']') {
        ++at_;
        return true;
      }
      return fail("an array entry must end with ',' or ']'");
    }
  }

  bool parseString(std::string& out) {
    if (at_ >= text_.size() || text_[at_] != '"') return fail("expected a JSON string");
    ++at_;
    out.clear();
    while (at_ < text_.size()) {
      const unsigned char c = static_cast<unsigned char>(text_[at_++]);
      if (c == '"') return true;
      if (c < 0x20) return fail("a JSON string cannot contain a control character");
      if (c != '\\') {
        out += char(c);
        continue;
      }
      if (at_ >= text_.size()) return fail("the JSON string ends inside an escape");
      const char escape = text_[at_++];
      switch (escape) {
        case '"': out += '"'; break;
        case '\\': out += '\\'; break;
        case '/': out += '/'; break;
        case 'b': out += '\b'; break;
        case 'f': out += '\f'; break;
        case 'n': out += '\n'; break;
        case 'r': out += '\r'; break;
        case 't': out += '\t'; break;
        case 'u': {
          uint32_t code = 0;
          if (!hex4(code)) return false;
          if (code >= 0xD800 && code <= 0xDBFF) {
            if (at_ + 1 >= text_.size() || text_[at_] != '\\' || text_[at_ + 1] != 'u')
              return fail("a JSON string has an unpaired surrogate");
            at_ += 2;
            uint32_t low = 0;
            if (!hex4(low)) return false;
            if (low < 0xDC00 || low > 0xDFFF) return fail("a JSON string has an unpaired surrogate");
            code = 0x10000 + ((code - 0xD800) << 10) + (low - 0xDC00);
          } else if (code >= 0xDC00 && code <= 0xDFFF) {
            return fail("a JSON string has an unpaired surrogate");
          }
          appendUtf8(out, code);
          break;
        }
        default: return fail("a JSON string has an invalid escape");
      }
    }
    return fail("the JSON string is not closed");
  }

  bool hex4(uint32_t& value) {
    if (at_ + 4 > text_.size()) return fail("a JSON string has a truncated \\u escape");
    value = 0;
    for (int index = 0; index < 4; ++index) {
      const char c = text_[at_++];
      value <<= 4;
      if (c >= '0' && c <= '9') value |= uint32_t(c - '0');
      else if (c >= 'a' && c <= 'f') value |= uint32_t(c - 'a' + 10);
      else if (c >= 'A' && c <= 'F') value |= uint32_t(c - 'A' + 10);
      else return fail("a JSON string has an invalid \\u escape");
    }
    return true;
  }

  static void appendUtf8(std::string& out, uint32_t code) {
    if (code <= 0x7F) {
      out += char(code);
    } else if (code <= 0x7FF) {
      out += char(0xC0 | (code >> 6));
      out += char(0x80 | (code & 0x3F));
    } else if (code <= 0xFFFF) {
      out += char(0xE0 | (code >> 12));
      out += char(0x80 | ((code >> 6) & 0x3F));
      out += char(0x80 | (code & 0x3F));
    } else {
      out += char(0xF0 | (code >> 18));
      out += char(0x80 | ((code >> 12) & 0x3F));
      out += char(0x80 | ((code >> 6) & 0x3F));
      out += char(0x80 | (code & 0x3F));
    }
  }

  bool parseNumber(JsonValue& value) {
    const size_t start = at_;
    if (text_[at_] == '-') ++at_;
    if (at_ >= text_.size()) return fail("invalid JSON number");
    if (text_[at_] == '0') {
      ++at_;
    } else if (text_[at_] >= '1' && text_[at_] <= '9') {
      while (digit()) ++at_;
    } else {
      return fail("invalid JSON number");
    }
    bool integral = true;
    if (at_ < text_.size() && text_[at_] == '.') {
      integral = false;
      ++at_;
      if (!digit()) return fail("invalid JSON number");
      while (digit()) ++at_;
    }
    if (at_ < text_.size() && (text_[at_] == 'e' || text_[at_] == 'E')) {
      integral = false;
      ++at_;
      if (at_ < text_.size() && (text_[at_] == '+' || text_[at_] == '-')) ++at_;
      if (!digit()) return fail("invalid JSON number");
      while (digit()) ++at_;
    }
    const std::string literal = text_.substr(start, at_ - start);
    value.type = JsonValue::Type::number;
    if (integral) {
      int64_t parsed = 0;
      const auto result = std::from_chars(literal.data(), literal.data() + literal.size(), parsed);
      if (result.ec == std::errc{} && result.ptr == literal.data() + literal.size()) {
        value.integer = true;
        value.number = parsed;
      }
    }
    value.real = value.integer ? double(value.number) : std::strtod(literal.c_str(), nullptr);
    return true;
  }

  const std::string& text_;
  size_t at_ = 0;
  std::string error_;
};

/** A member of a parsed object, or null when the key is absent. */
inline const JsonValue* jsonField(const JsonValue& object, const char* name) {
  const auto found = object.object.find(name);
  return found == object.object.end() ? nullptr : &found->second;
}

/** Reads an integer number into `value`; floats, strings, and out-of-range integers fail. */
inline bool jsonInteger(const JsonValue& value, int64_t& out) {
  if (value.type != JsonValue::Type::number || !value.integer) return false;
  out = value.number;
  return true;
}
}  // namespace detail

/**
 * Parses a clip request. Defaults are 10 s, h264, 20 Mbit/s. A request names either `rect`
 * (`x`, `y`, `w`, `h` in frame pixels) or `window`. Durations are 100 ms to 120 s, bitrates 250 kbit/s to
 * 100 Mbit/s, and codecs are h264 or hevc.
 */
inline bool parseClipRequest(const std::string& body, ClipRequest& request, std::string& error) {
  detail::JsonValue root;
  detail::JsonParser parser(body);
  if (!parser.parse(root, error)) return false;
  if (root.type != detail::JsonValue::Type::object) {
    error = "the request body must be a JSON object";
    return false;
  }
  ClipRequest parsed;
  if (const auto* codec = detail::jsonField(root, "codec")) {
    if (codec->type != detail::JsonValue::Type::string) {
      error = "codec must be a string";
      return false;
    }
    parsed.codec = codec->text;
    if (parsed.codec != "h264" && parsed.codec != "hevc") {
      error = "codec must be h264 or hevc";
      return false;
    }
  }
  if (const auto* duration = detail::jsonField(root, "duration_ms")) {
    int64_t value = 0;
    if (!detail::jsonInteger(*duration, value) || value < INT32_MIN || value > INT32_MAX) {
      error = "duration_ms must be an integer";
      return false;
    }
    parsed.duration_ms = int(value);
    if (parsed.duration_ms < 100 || parsed.duration_ms > 120000) {
      error = "duration_ms must be between 100 and 120000";
      return false;
    }
  }
  if (const auto* bitrate = detail::jsonField(root, "bitrate_bps")) {
    int64_t value = 0;
    if (!detail::jsonInteger(*bitrate, value) || value < INT32_MIN || value > INT32_MAX) {
      error = "bitrate_bps must be an integer";
      return false;
    }
    parsed.bitrate_bps = int(value);
    if (parsed.bitrate_bps < 250000 || parsed.bitrate_bps > 100000000) {
      error = "bitrate_bps must be between 250000 and 100000000";
      return false;
    }
  }
  const auto* window = detail::jsonField(root, "window");
  if (window) {
    int64_t value = 0;
    if (!detail::jsonInteger(*window, value) || value <= 0 || value > int64_t(UINT32_MAX)) {
      error = "window must be a positive 32-bit window id";
      return false;
    }
    parsed.window = uint32_t(value);
  }
  const auto* rect = detail::jsonField(root, "rect");
  if (rect && rect->type != detail::JsonValue::Type::object) {
    error = "rect must be a JSON object";
    return false;
  }
  if (window && rect) {
    error = "choose a window or a rect, not both";
    return false;
  }
  if (parsed.window) {
    request = parsed;
    return true;
  }
  const auto* x = rect ? detail::jsonField(*rect, "x") : nullptr;
  const auto* y = rect ? detail::jsonField(*rect, "y") : nullptr;
  const auto* w = rect ? detail::jsonField(*rect, "w") : nullptr;
  const auto* h = rect ? detail::jsonField(*rect, "h") : nullptr;
  if (!x || !y || !w || !h) {
    error = "rect needs x, y, w and h";
    return false;
  }
  int64_t left = 0, top = 0, width = 0, height = 0;
  if (!detail::jsonInteger(*x, left) || !detail::jsonInteger(*y, top) || !detail::jsonInteger(*w, width) ||
      !detail::jsonInteger(*h, height) || left < 0 || top < 0 || left > INT32_MAX || top > INT32_MAX ||
      width < 0 || height < 0 || width > INT32_MAX || height > INT32_MAX) {
    error = "rect x, y, w and h must be non-negative integers";
    return false;
  }
  parsed.rect = {int(left), int(top), int(width), int(height)};
  if (parsed.rect.empty()) {
    error = "rect must be a positive size";
    return false;
  }
  request = parsed;
  return true;
}
}  // namespace relay

#ifndef SPOTIAMP_JSON_MIN_H_
#define SPOTIAMP_JSON_MIN_H_

#include <string>
#include <vector>
#include <cstdlib>
#include <cstring>

struct JsonVal {
  enum Type { kNull, kBool, kNumber, kString, kArray, kObject };
  Type type;
  bool bool_val;
  double num_val;
  std::string str_val;
  std::vector<JsonVal> arr_val;
  std::vector<std::pair<std::string, JsonVal> > obj_val;

  JsonVal() : type(kNull), bool_val(false), num_val(0.0) {}

  bool is_null() const { return type == kNull; }
  bool is_object() const { return type == kObject; }
  bool is_array() const { return type == kArray; }
  bool is_string() const { return type == kString; }

  const JsonVal *get(const char *key) const {
    if (type != kObject) return NULL;
    for (size_t i = 0; i < obj_val.size(); ++i) {
      if (obj_val[i].first == key) return &obj_val[i].second;
    }
    return NULL;
  }

  std::string get_str(const char *key, const char *def = "") const {
    const JsonVal *v = get(key);
    return (v && v->type == kString) ? v->str_val : std::string(def);
  }

  int get_int(const char *key, int def = 0) const {
    const JsonVal *v = get(key);
    return (v && v->type == kNumber) ? (int)v->num_val : def;
  }

  bool get_bool(const char *key, bool def = false) const {
    const JsonVal *v = get(key);
    return (v && v->type == kBool) ? v->bool_val : def;
  }

  const JsonVal *get_arr(const char *key) const {
    const JsonVal *v = get(key);
    return (v && v->type == kArray) ? v : NULL;
  }

  const JsonVal *get_obj(const char *key) const {
    const JsonVal *v = get(key);
    return (v && v->type == kObject) ? v : NULL;
  }
};

namespace json_min {

inline void AppendUtf8(std::string &out, unsigned int cp) {
  if (cp <= 0x7F) {
    out.push_back((char)cp);
  } else if (cp <= 0x7FF) {
    out.push_back((char)(0xC0 | (cp >> 6)));
    out.push_back((char)(0x80 | (cp & 0x3F)));
  } else if (cp <= 0xFFFF) {
    out.push_back((char)(0xE0 | (cp >> 12)));
    out.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
    out.push_back((char)(0x80 | (cp & 0x3F)));
  } else {
    out.push_back((char)(0xF0 | (cp >> 18)));
    out.push_back((char)(0x80 | ((cp >> 12) & 0x3F)));
    out.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
    out.push_back((char)(0x80 | (cp & 0x3F)));
  }
}

inline int HexDigit(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

class Parser {
public:
  Parser(const char *s, size_t n) : p_(s), end_(s + n) {}

  bool Parse(JsonVal &out) {
    SkipWs();
    if (!ParseValue(out, 0)) return false;
    SkipWs();
    return true;
  }

private:
  const char *p_;
  const char *end_;

  void SkipWs() {
    while (p_ < end_ && (*p_ == ' ' || *p_ == '\t' || *p_ == '\r' || *p_ == '\n'))
      ++p_;
  }

  bool ParseHex4(unsigned int &out) {
    if (end_ - p_ < 4) return false;
    out = 0;
    for (int i = 0; i < 4; ++i) {
      int d = HexDigit(p_[i]);
      if (d < 0) return false;
      out = (out << 4) | (unsigned int)d;
    }
    p_ += 4;
    return true;
  }

  bool ParseString(std::string &out) {
    if (p_ >= end_ || *p_ != '"') return false;
    ++p_;
    out.clear();
    while (p_ < end_) {
      char c = *p_++;
      if (c == '"') return true;
      if (c == '\\') {
        if (p_ >= end_) return false;
        char e = *p_++;
        switch (e) {
        case '"': out.push_back('"'); break;
        case '\\': out.push_back('\\'); break;
        case '/': out.push_back('/'); break;
        case 'b': out.push_back('\b'); break;
        case 'f': out.push_back('\f'); break;
        case 'n': out.push_back('\n'); break;
        case 'r': out.push_back('\r'); break;
        case 't': out.push_back('\t'); break;
        case 'u': {
          unsigned int cp = 0;
          if (!ParseHex4(cp)) return false;
          if (cp >= 0xD800 && cp <= 0xDBFF && end_ - p_ >= 6 && p_[0] == '\\' && p_[1] == 'u') {
            p_ += 2;
            unsigned int lo = 0;
            if (ParseHex4(lo) && lo >= 0xDC00 && lo <= 0xDFFF) {
              cp = 0x10000 + (((cp - 0xD800) << 10) | (lo - 0xDC00));
            }
          }
          AppendUtf8(out, cp);
          break;
        }
        default:
          out.push_back(e);
          break;
        }
      } else {
        out.push_back(c);
      }
    }
    return false;
  }

  bool ParseValue(JsonVal &out, int depth) {
    if (depth > 64) return false;
    SkipWs();
    if (p_ >= end_) return false;
    char c = *p_;
    if (c == '{') {
      ++p_;
      out.type = JsonVal::kObject;
      SkipWs();
      if (p_ < end_ && *p_ == '}') { ++p_; return true; }
      for (;;) {
        SkipWs();
        std::string key;
        if (!ParseString(key)) return false;
        SkipWs();
        if (p_ >= end_ || *p_ != ':') return false;
        ++p_;
        JsonVal val;
        if (!ParseValue(val, depth + 1)) return false;
        out.obj_val.push_back(std::make_pair(key, val));
        SkipWs();
        if (p_ >= end_) return false;
        if (*p_ == ',') { ++p_; continue; }
        if (*p_ == '}') { ++p_; return true; }
        return false;
      }
    } else if (c == '[') {
      ++p_;
      out.type = JsonVal::kArray;
      SkipWs();
      if (p_ < end_ && *p_ == ']') { ++p_; return true; }
      for (;;) {
        JsonVal val;
        if (!ParseValue(val, depth + 1)) return false;
        out.arr_val.push_back(val);
        SkipWs();
        if (p_ >= end_) return false;
        if (*p_ == ',') { ++p_; continue; }
        if (*p_ == ']') { ++p_; return true; }
        return false;
      }
    } else if (c == '"') {
      out.type = JsonVal::kString;
      return ParseString(out.str_val);
    } else if (c == 't' && end_ - p_ >= 4 && memcmp(p_, "true", 4) == 0) {
      p_ += 4; out.type = JsonVal::kBool; out.bool_val = true; return true;
    } else if (c == 'f' && end_ - p_ >= 5 && memcmp(p_, "false", 5) == 0) {
      p_ += 5; out.type = JsonVal::kBool; out.bool_val = false; return true;
    } else if (c == 'n' && end_ - p_ >= 4 && memcmp(p_, "null", 4) == 0) {
      p_ += 4; out.type = JsonVal::kNull; return true;
    } else if (c == '-' || (c >= '0' && c <= '9')) {
      char *ep = NULL;
      out.num_val = strtod(p_, &ep);
      if (ep == p_) return false;
      p_ = ep;
      out.type = JsonVal::kNumber;
      return true;
    }
    return false;
  }
};

inline bool Parse(const std::string &s, JsonVal &out) {
  Parser parser(s.data(), s.size());
  return parser.Parse(out);
}

inline std::string Escape(const std::string &s) {
  std::string out;
  out.reserve(s.size() + 4);
  for (size_t i = 0; i < s.size(); ++i) {
    unsigned char c = (unsigned char)s[i];
    if (c == '"') out += "\\\"";
    else if (c == '\\') out += "\\\\";
    else if (c == '\n') out += "\\n";
    else if (c == '\r') out += "\\r";
    else if (c == '\t') out += "\\t";
    else if (c < 0x20) {
      char buf[8];
      snprintf(buf, sizeof(buf), "\\u%04x", c);
      out += buf;
    } else {
      out.push_back((char)c);
    }
  }
  return out;
}

}  // namespace json_min

#endif  // SPOTIAMP_JSON_MIN_H_

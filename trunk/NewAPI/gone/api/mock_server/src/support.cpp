#include "support.h"
#include <charconv>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <limits>
#include <openssl/evp.h>
#include <stdexcept>
#include <unistd.h>
namespace mock_server {
Json object() { return Json(mock::JsonType::Object); }
Json array() { return Json(mock::JsonType::Array); }
Json number(int64_t n) { return Json(n); }
std::string dump(const Json &j) {
  if (j.is_null())
    return "null";
  if (j.is_bool())
    return j.as_bool() ? "true" : "false";
  if (j.is_int())
    return std::to_string(j.as_int());
  if (j.is_string()) {
    std::string out = "\"";
    for (unsigned char c : j.as_string()) {
      if (c == '"' || c == '\\') {
        out += '\\';
        out += char(c);
      } else if (c < 32) {
        const char *hex = "0123456789abcdef";
        out += "\\u00";
        out += hex[c >> 4];
        out += hex[c & 15];
      } else
        out += char(c);
    }
    return out + '"';
  }
  if (j.is_array()) {
    std::string out = "[";
    for (size_t i = 0; i < j.size(); ++i) {
      if (i)
        out += ',';
      out += dump(j[i]);
    }
    return out + ']';
  }
  if (j.is_object()) {
    std::string out = "{";
    bool first = true;
    for (auto &k : j.keys()) {
      if (!first)
        out += ',';
      first = false;
      out += dump(Json(k)) + ':' + dump(j[k]);
    }
    return out + '}';
  }
  throw std::runtime_error("floating point JSON output unsupported");
}
std::string text(const Json &j, const std::string &k, const std::string &d) {
  return j.has(k) ? j[k].as_string() : d;
}
int64_t integer(const Json &j, const std::string &k, int64_t d) {
  if (!j.has(k))
    return d;
  if (!j[k].is_int())
    throw std::runtime_error("integer required: " + k);
  return j[k].as_int();
}
bool boolean(const Json &j, const std::string &k, bool d) {
  if (!j.has(k))
    return d;
  if (!j[k].is_bool())
    throw std::runtime_error("boolean required: " + k);
  return j[k].as_bool();
}
void only_keys(const Json &j, std::initializer_list<const char *> names) {
  if (!j.is_object())
    throw std::runtime_error("object required");
  for (const auto &k : j.keys()) {
    bool found = false;
    for (auto name : names)
      if (k == name)
        found = true;
    if (!found)
      throw std::runtime_error("unknown field: " + k);
  }
}
namespace {
void space(const std::string &s, size_t &p) {
  while (p < s.size() &&
         (s[p] == ' ' || s[p] == '\n' || s[p] == '\r' || s[p] == '\t'))
    ++p;
}
void require(bool b, const char *s) {
  if (!b)
    throw std::runtime_error(s);
}
unsigned hex4(const std::string &s, size_t &p) {
  require(s.size() - p >= 4, "short unicode escape");
  unsigned v = 0;
  for (int i = 0; i < 4; ++i) {
    unsigned char c = s[p++];
    unsigned x = c >= '0' && c <= '9'   ? c - '0'
                 : c >= 'a' && c <= 'f' ? c - 'a' + 10
                 : c >= 'A' && c <= 'F' ? c - 'A' + 10
                                        : 99;
    require(x < 16, "bad unicode escape");
    v = (v << 4) | x;
  }
  return v;
}
void utf8(std::string &o, unsigned c) {
  if (c < 128)
    o += char(c);
  else if (c < 2048) {
    o += char(192 | (c >> 6));
    o += char(128 | (c & 63));
  } else if (c < 65536) {
    o += char(224 | (c >> 12));
    o += char(128 | ((c >> 6) & 63));
    o += char(128 | (c & 63));
  } else {
    o += char(240 | (c >> 18));
    o += char(128 | ((c >> 12) & 63));
    o += char(128 | ((c >> 6) & 63));
    o += char(128 | (c & 63));
  }
}
std::string string_value(const std::string &s, size_t &p) {
  require(p < s.size() && s[p++] == '"', "string required");
  std::string out;
  while (p < s.size()) {
    unsigned char c = s[p++];
    if (c == '"')
      return out;
    require(c >= 32, "control byte in string");
    if (c != '\\') {
      out += char(c);
      continue;
    }
    require(p < s.size(), "short escape");
    c = s[p++];
    switch (c) {
    case '"':
    case '\\':
    case '/':
      out += char(c);
      break;
    case 'b':
      out += '\b';
      break;
    case 'f':
      out += '\f';
      break;
    case 'n':
      out += '\n';
      break;
    case 'r':
      out += '\r';
      break;
    case 't':
      out += '\t';
      break;
    case 'u': {
      unsigned x = hex4(s, p);
      if (x >= 0xd800 && x <= 0xdbff) {
        require(s.size() - p >= 2 && s[p] == '\\' && s[p + 1] == 'u',
                "missing low surrogate");
        p += 2;
        unsigned y = hex4(s, p);
        require(y >= 0xdc00 && y <= 0xdfff, "invalid surrogate");
        x = 65536 + ((x - 0xd800) << 10) + (y - 0xdc00);
      } else
        require(x < 0xdc00 || x > 0xdfff, "orphan surrogate");
      utf8(out, x);
      break;
    }
    default:
      throw std::runtime_error("unknown escape");
    }
  }
  throw std::runtime_error("unterminated string");
}
Json value(const std::string &s, size_t &p, size_t depth) {
  require(depth <= 64, "JSON nesting limit");
  space(s, p);
  require(p < s.size(), "missing JSON value");
  char c = s[p];
  if (c == '"')
    return Json(string_value(s, p));
  if (c == '{' || c == '[') {
    bool obj = c == '{';
    ++p;
    Json j = obj ? object() : array();
    space(s, p);
    if (p < s.size() && s[p] == (obj ? '}' : ']')) {
      ++p;
      return j;
    }
    for (;;) {
      space(s, p);
      std::string key;
      if (obj) {
        key = string_value(s, p);
        require(!j.has(key), "duplicate JSON key");
        space(s, p);
        require(p < s.size() && s[p++] == ':', "missing colon");
      }
      Json x = value(s, p, depth + 1);
      if (obj)
        j.set(key, x);
      else
        j.push_back(x);
      space(s, p);
      require(p < s.size(), "unterminated container");
      char sep = s[p++];
      if (sep == (obj ? '}' : ']'))
        return j;
      require(sep == ',', "missing comma");
    }
  }
  for (const char *word : {"true", "false", "null"}) {
    size_t n = std::strlen(word);
    if (s.compare(p, n, word) == 0) {
      p += n;
      if (word[0] == 'n')
        return Json();
      return Json(word[0] == 't');
    }
  }
  size_t start = p;
  if (s[p] == '-')
    ++p;
  require(p < s.size() && s[p] >= '0' && s[p] <= '9', "integer required");
  if (s[p] == '0')
    ++p;
  else
    while (p < s.size() && s[p] >= '0' && s[p] <= '9')
      ++p;
  require(p == s.size() || (s[p] != '.' && s[p] != 'e' && s[p] != 'E'),
          "floating point is not supported; use scaled integers");
  int64_t n = 0;
  auto result = std::from_chars(s.data() + start, s.data() + p, n);
  require(result.ec == std::errc() && result.ptr == s.data() + p,
          "integer overflow");
  return number(n);
}
} // namespace
Json parse_json(const std::string &s) {
  size_t p = 0;
  Json j = value(s, p, 0);
  space(s, p);
  if (p != s.size())
    throw std::runtime_error("trailing JSON input");
  return j;
}
Json read_json(const std::string &path, size_t max) {
  std::ifstream f(path, std::ios::binary);
  if (!f)
    throw std::runtime_error("cannot open " + path);
  std::string s;
  char buf[8192];
  while (f) {
    f.read(buf, sizeof(buf));
    auto n = f.gcount();
    if (s.size() + size_t(n) > max)
      throw std::runtime_error("configuration limit");
    s.append(buf, size_t(n));
  }
  return parse_json(s);
}
const Json &lookup(const Json &j, const std::string &path) {
  const Json *v = &j;
  size_t p = 0;
  while (p < path.size()) {
    size_t e = path.find('.', p);
    if (e == std::string::npos)
      e = path.size();
    std::string key = path.substr(p, e - p);
    if (v->is_array()) {
      size_t i = 0;
      auto x = std::from_chars(key.data(), key.data() + key.size(), i);
      if (x.ec != std::errc() || x.ptr != key.data() + key.size())
        throw std::runtime_error("bad array path");
      v = &(*v)[i];
    } else
      v = &(*v)[key];
    p = e + 1;
  }
  return *v;
}
Json evaluate(const Json &j, const Json &ctx) {
  if (j.is_object() && j.has("from")) {
    only_keys(j, {"from"});
    return lookup(ctx, text(j, "from"));
  }
  if (j.is_object() && j.has("op")) {
    only_keys(j, {"op", "args"});
    std::string op = text(j, "op");
    const Json &a = j["args"];
    if (!a.is_array())
      throw std::runtime_error("args must be array");
    if (op == "and" || op == "or") {
      bool b = op == "and";
      for (size_t i = 0; i < a.size(); ++i) {
        bool x = evaluate(a[i], ctx).as_bool();
        b = op == "and" ? (b && x) : (b || x);
      }
      return Json(b);
    }
    if (a.size() != 2)
      throw std::runtime_error("binary expression needs two arguments");
    Json x = evaluate(a[0], ctx), y = evaluate(a[1], ctx);
    if (op == "eq" || op == "ne") {
      bool eq = dump(x) == dump(y);
      return Json(op == "eq" ? eq : !eq);
    }
    if (!x.is_int() || !y.is_int())
      throw std::runtime_error("integer expression operands required");
    int64_t l = x.as_int(), r = y.as_int(), n = 0;
    if (op == "add") {
      if (__builtin_add_overflow(l, r, &n))
        throw std::runtime_error("addition overflow");
      return number(n);
    }
    if (op == "sub") {
      if (__builtin_sub_overflow(l, r, &n))
        throw std::runtime_error("subtraction overflow");
      return number(n);
    }
    if (op == "lt")
      return Json(l < r);
    if (op == "le")
      return Json(l <= r);
    if (op == "gt")
      return Json(l > r);
    if (op == "ge")
      return Json(l >= r);
    throw std::runtime_error("unknown expression operation: " + op);
  }
  if (j.is_object()) {
    Json o = object();
    for (auto &k : j.keys())
      o.set(k, evaluate(j[k], ctx));
    return o;
  }
  if (j.is_array()) {
    Json o = array();
    for (size_t i = 0; i < j.size(); ++i)
      o.push_back(evaluate(j[i], ctx));
    return o;
  }
  return j;
}
bool matches(const Json &condition, const Json &ctx) {
  if (condition.is_bool())
    return condition.as_bool();
  if (!condition.is_object())
    throw std::runtime_error("match must be object");
  if (condition.has("op"))
    return evaluate(condition, ctx).as_bool();
  for (auto &key : condition.keys()) {
    try {
      if (dump(lookup(ctx, key)) != dump(evaluate(condition[key], ctx)))
        return false;
    } catch (const std::out_of_range &) {
      return false;
    } catch (const std::runtime_error &e) {
      if (std::string(e.what()).find("key not found") != std::string::npos)
        return false;
      throw;
    }
  }
  return true;
}
Millis now_ms() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             Clock::now().time_since_epoch())
      .count();
}
void nonblocking(int fd) {
  int f = fcntl(fd, F_GETFL);
  if (f < 0 || fcntl(fd, F_SETFL, f | O_NONBLOCK) < 0)
    throw std::runtime_error("fcntl failed");
}
Json event_meta(const Event &e) {
  Json j = object();
  j.set("kind", Json(e.kind));
  j.set("group", Json(e.group));
  j.set("endpoint", Json(e.endpoint));
  j.set("role", Json(e.role));
  j.set("protocol", Json(e.protocol));
  j.set("client", Json(e.client));
  j.set("message", number(e.message));
  j.set("connection", number(e.connection.id));
  j.set("generation", number(e.connection.generation));
  return j;
}

std::string hash_file(const std::string &path) {
  std::ifstream input(path, std::ios::binary);
  if (!input)
    throw std::runtime_error("cannot hash " + path);
  std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> ctx(EVP_MD_CTX_new(),
                                                              EVP_MD_CTX_free);
  if (!ctx || EVP_DigestInit_ex(ctx.get(), EVP_sha256(), nullptr) != 1)
    throw std::runtime_error("SHA256 initialization failed");
  char buffer[65536];
  uint64_t size = 0;
  while (input) {
    input.read(buffer, sizeof(buffer));
    auto n = input.gcount();
    size += uint64_t(n);
    if (size > (1ull << 30))
      throw std::runtime_error("fingerprint input exceeds 1 GiB");
    if (n && EVP_DigestUpdate(ctx.get(), buffer, size_t(n)) != 1)
      throw std::runtime_error("SHA256 update failed");
  }
  if (!input.eof())
    throw std::runtime_error("fingerprint read failed");
  unsigned char hash[EVP_MAX_MD_SIZE];
  unsigned n = 0;
  if (EVP_DigestFinal_ex(ctx.get(), hash, &n) != 1 || n != 32)
    throw std::runtime_error("SHA256 finalization failed");
  const char *hex = "0123456789abcdef";
  std::string out;
  for (unsigned i = 0; i < n; ++i) {
    out += hex[hash[i] >> 4];
    out += hex[hash[i] & 15];
  }
  return out;
}

} // namespace mock_server

// Shared implementation of strict field conversion; generated visitors describe
// existing wire types.
#include <charconv>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <type_traits>
namespace mock_server {
template <class T> Json field_json(const T &v);
template <size_t N> Json field_json(const std::array<char, N> &v);
template <size_t N> Json field_json(const char (&v)[N]);
template <class T> Json field_json(const std::vector<T> &v);
template <class T> void field_set(T &v, const Json &j, char pad);
template <size_t N>
void field_set(std::array<char, N> &v, const Json &j, char pad);
template <size_t N> void field_set(char (&v)[N], const Json &j, char pad);
template <class T> void field_set(std::vector<T> &v, const Json &j, char pad);
inline std::string trimmed(const char *v, size_t n) {
  while (n && (v[n - 1] == ' ' || v[n - 1] == '\0'))
    --n;
  return std::string(v, n);
}
template <class T> Json field_json(const T &v) {
  if constexpr (std::is_same_v<T, std::string>)
    return Json(v);
  else if constexpr (std::is_same_v<T, char>)
    return Json(std::string(1, v));
  else if constexpr (std::is_integral_v<T>) {
    if constexpr (std::is_unsigned_v<T>) {
      if (uint64_t(v) > uint64_t(INT64_MAX)) {
        Json j = object();
        j.set("u64", Json(std::to_string(v)));
        return j;
      }
    }
    return number(int64_t(v));
  } else {
    Json j = object();
    visit_fields(v, [&](const char *name, const auto &x) {
      j.set(name, field_json(x));
    });
    return j;
  }
}
template <size_t N> Json field_json(const std::array<char, N> &v) {
  return Json(trimmed(v.data(), N));
}
template <size_t N> Json field_json(const char (&v)[N]) {
  return Json(trimmed(v, N));
}
template <class T> Json field_json(const std::vector<T> &v) {
  Json j = array();
  for (auto &x : v)
    j.push_back(field_json(x));
  return j;
}
template <class T> void field_set(T &v, const Json &j, char pad) {
  if constexpr (std::is_same_v<T, std::string>)
    v = j.as_string();
  else if constexpr (std::is_same_v<T, char>) {
    if (j.is_string()) {
      auto s = j.as_string();
      if (s.size() != 1)
        throw std::runtime_error("char field needs one byte");
      v = s[0];
    } else {
      if (!j.is_int() || j.as_int() < 0 || j.as_int() > 127)
        throw std::runtime_error("char out of range");
      v = char(j.as_int());
    }
  } else if constexpr (std::is_integral_v<T>) {
    if constexpr (std::is_unsigned_v<T>) {
      uint64_t n = 0;
      if (j.is_object() && j.has("u64")) {
        only_keys(j, {"u64"});
        auto s = j["u64"].as_string();
        auto r = std::from_chars(s.data(), s.data() + s.size(), n);
        if (r.ec != std::errc() || r.ptr != s.data() + s.size())
          throw std::runtime_error("invalid u64");
      } else {
        if (!j.is_int() || j.as_int() < 0)
          throw std::runtime_error("unsigned integer required");
        n = uint64_t(j.as_int());
      }
      if (n > std::numeric_limits<T>::max())
        throw std::runtime_error("wire integer overflow");
      v = T(n);
    } else {
      if (!j.is_int() || j.as_int() < std::numeric_limits<T>::min() ||
          j.as_int() > std::numeric_limits<T>::max())
        throw std::runtime_error("wire integer out of range");
      v = T(j.as_int());
    }
  } else {
    if (!j.is_object())
      throw std::runtime_error("wire object required");
    std::set<std::string> names;
    visit_fields(v, [&](const char *name, auto &x) {
      names.insert(name);
      if (j.has(name))
        field_set(x, j[name], pad);
    });
    for (auto &name : j.keys())
      if (!names.count(name))
        throw std::runtime_error("unknown wire field: " + name);
  }
}
template <size_t N>
void field_set(std::array<char, N> &v, const Json &j, char pad) {
  auto s = j.as_string();
  if (s.size() > N)
    throw std::runtime_error("wire string too long");
  v.fill(pad);
  std::memcpy(v.data(), s.data(), s.size());
}
template <size_t N> void field_set(char (&v)[N], const Json &j, char pad) {
  auto s = j.as_string();
  if (s.size() > N)
    throw std::runtime_error("wire string too long");
  std::memset(v, pad, N);
  std::memcpy(v, s.data(), s.size());
}
template <class T> void field_set(std::vector<T> &v, const Json &j, char pad) {
  if (!j.is_array() || j.size() > 16384)
    throw std::runtime_error("wire array limit/type");
  v.resize(j.size());
  for (size_t i = 0; i < j.size(); ++i)
    field_set(v[i], j[i], pad);
}
} // namespace mock_server

/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_PATH_H
#define XPP_PATH_H

#include <cstddef>
#include <cstring>
#include <utility>

#include <xpp/c_string.h>
#include <xpp/option.h>
#include <xpp/os_string.h>
#include <xpp/span.h>
#include <xpp/string.h>
#include <xpp/vec.h>

namespace xpp {

namespace _ {

/// A single parse of the platform-specific path prefix and root separator.
struct PathLayout {
#ifdef _WIN32
  enum class PrefixKind {
    None,
    Drive,
    UNC,
    Verbatim,
    VerbatimUNC,
    VerbatimDrive,
    Device
  };
  PrefixKind prefix_kind;
  size_t     prefix_len;
  bool       root_len;
  bool       is_verbatim;
  bool       has_prefix() const noexcept {
    return prefix_kind != PrefixKind::None;
  }
  bool is_drive() const noexcept {
    return prefix_kind == PrefixKind::Drive;
  }
  bool implicit_root() const noexcept {
    return has_prefix() && !is_drive();
  }
  bool has_root() const noexcept {
    return root_len || implicit_root();
  }
  bool sep(OsChar value) const noexcept {
    return is_verbatim ? value == L'\\' : (value == L'\\' || value == L'/');
  }
#else
  size_t prefix_len;
  bool   root_len;
  bool   has_root() const noexcept {
    return root_len;
  }
  bool sep(OsChar value) const noexcept {
    return value == '/';
  }
#endif

  size_t floor() const noexcept {
    return prefix_len + (root_len ? 1 : 0);
  }
};

#ifdef _WIN32
inline size_t path_component_end(Span<const OsChar> units, size_t begin, bool verbatim) {
  while (begin < units.size()) {
    if (verbatim ? units[begin] == L'\\' : (units[begin] == L'\\' || units[begin] == L'/')) break;
    ++begin;
  }
  return begin;
}

inline PathLayout path_prefix(Span<const OsChar> units) {
  PathLayout layout{PathLayout::PrefixKind::None, 0, false, false};
  if (units.size() >= 2 && (units[0] == L'\\' || units[0] == L'/') &&
      (units[1] == L'\\' || units[1] == L'/')) {
    if (units.size() >= 4 && units[2] == L'?' && units[3] == L'\\') {
      layout.is_verbatim = true;
      if (units.size() >= 8 && units[4] == L'U' && units[5] == L'N' && units[6] == L'C' &&
          units[7] == L'\\') {
        size_t at = path_component_end(units, 8, true);
        if (at > 8 && at < units.size()) {
          const size_t share = path_component_end(units, at + 1, true);
          if (share > at + 1) at = share;
        }
        layout.prefix_kind = PathLayout::PrefixKind::VerbatimUNC;
        layout.prefix_len  = at;
        return layout;
      }
      if (units.size() >= 6 &&
          ((units[4] >= L'A' && units[4] <= L'Z') || (units[4] >= L'a' && units[4] <= L'z')) &&
          units[5] == L':' && (units.size() == 6 || units[6] == L'\\' || units[6] == L'/')) {
        layout.prefix_kind = PathLayout::PrefixKind::VerbatimDrive;
        layout.prefix_len  = 6;
        return layout;
      }
      layout.prefix_kind = PathLayout::PrefixKind::Verbatim;
      layout.prefix_len  = path_component_end(units, 4, true);
      return layout;
    }
    if (units.size() >= 4 && units[2] == L'.' && units[3] == L'\\') {
      layout.prefix_kind = PathLayout::PrefixKind::Device;
      layout.prefix_len  = path_component_end(units, 4, false);
      return layout;
    }
    const size_t server = path_component_end(units, 2, false);
    if (server > 2 && server < units.size()) {
      const size_t share = path_component_end(units, server + 1, false);
      if (share > server + 1) {
        layout.prefix_kind = PathLayout::PrefixKind::UNC;
        layout.prefix_len  = share;
        return layout;
      }
    }
    return layout;
  }
  if (units.size() >= 2 &&
      ((units[0] >= L'A' && units[0] <= L'Z') || (units[0] >= L'a' && units[0] <= L'z')) &&
      units[1] == L':') {
    layout.prefix_kind = PathLayout::PrefixKind::Drive;
    layout.prefix_len  = 2;
  }
  return layout;
}
#else
inline PathLayout path_prefix(Span<const OsChar> units) {
  (void)units;
  return PathLayout{0, false};
}
#endif

inline PathLayout path_layout(Span<const OsChar> units) {
  PathLayout layout   = path_prefix(units);
  const bool physical = layout.prefix_len < units.size() && layout.sep(units[layout.prefix_len]);
  layout.root_len     = physical;
  return layout;
}

inline bool path_back(Span<const OsChar> units, const PathLayout &layout, size_t &end) {
  while (end > layout.floor() && layout.sep(units[end - 1]))
    --end;
  return end > layout.floor();
}

struct PathTail {
  size_t begin;
  size_t end;
};

inline Option<PathTail> path_tail(Span<const OsChar> units, const PathLayout &layout, size_t end) {
  const size_t floor = layout.floor();
  for (;;) {
    if (!path_back(units, layout, end)) return none;
    size_t begin = end;
    while (begin > floor && !layout.sep(units[begin - 1]))
      --begin;
    const size_t size = end - begin;
    if (size == 1 && units[begin] == '.') {
      if (begin == floor && !layout.has_root()) return some(PathTail{begin, end});
      end = begin;
      continue;
    }
    return some(PathTail{begin, end});
  }
}

inline size_t path_dot(Span<const OsChar> units) {
  for (size_t at = units.size(); at > 1; --at) {
    if (units[at - 1] == '.') return at - 1;
  }
  return units.size();
}

struct PathJoinLayout {
  size_t keep          = 0;
  size_t separator_len = 0;
};

inline PathJoinLayout path_join_layout(Span<const OsChar> left, const PathLayout &a,
                                       const PathLayout &b) {
  PathJoinLayout result;
#ifdef _WIN32
  if (b.has_prefix()) {
    result.keep = 0;
    return result;
  }
  if (b.has_root()) {
    result.keep = a.prefix_len;
    return result;
  }
  result.keep = left.size();
  if (a.is_drive() && a.prefix_len == left.size()) {
    result.separator_len = 0;
  } else if (!left.empty() && !a.sep(left[left.size() - 1])) {
    result.separator_len = 1;
  } else {
    result.separator_len = 0;
  }
  return result;
#else
  (void)a;
  const bool rooted    = b.has_root();
  result.keep          = rooted ? 0 : left.size();
  result.separator_len = !left.empty() && !rooted && left[left.size() - 1] != '/' ? 1 : 0;
  return result;
#endif
}

inline OsString path_join(OsStr left, OsStr right) {
  const Span<const OsChar> base  = left.as_native();
  const Span<const OsChar> added = right.as_native();
  const PathLayout         a     = path_layout(base);
  const PathLayout         b     = path_layout(added);
  const PathJoinLayout     join  = path_join_layout(base, a, b);

  XPP_ASSERT(join.keep <= base.size(), "join: invalid keep length");
  XPP_ASSERT(join.separator_len <= 1, "join: invalid separator length");
  XPP_ASSERT(join.keep <= SIZE_MAX - join.separator_len &&
               join.keep + join.separator_len <= SIZE_MAX - added.size(),
             "join: path length overflow");
  const size_t total = join.keep + join.separator_len + added.size();

  Vec<OsChar> out(total);
  out.extend_from_slice(base.first(join.keep));
  if (join.separator_len) {
#ifdef _WIN32
    out.push(L'\\');
#else
    out.push('/');
#endif
  }
  out.extend_from_slice(added);
  return OsString(std::move(out));
}

} // namespace _

class Path;
class PathBuf;

/// Borrowed native path. The underlying units are never normalized.
class Path {
public:
  Path() = default;
  Path(OsStr text) : m_os(text) {}
  Path(const OsChar *text) : m_os(text) {}
  Path(const OsChar *data, size_t len) : m_os(data, len) {}

  OsStr as_os_str() const noexcept {
    return m_os;
  }
  Span<const OsChar> as_native() const noexcept {
    return m_os.as_native();
  }
  size_t len() const noexcept {
    return m_os.len();
  }
  bool empty() const noexcept {
    return m_os.empty();
  }

  Option<CString> to_c_string() const {
#ifdef _WIN32
    if (m_os.contains_nul()) return none;
    auto text = m_os.to_string();
    if (!text) return none;
    return CString::from_string(text.unwrap()).ok();
#else
    const auto units = as_native();
    auto       text  = CString::from_bytes(units.data(), units.size());
    if (!text) return none;
    return some(std::move(*text));
#endif
  }

  String to_string_lossy() const {
    return m_os.to_string_lossy();
  }
  Option<String> to_string() const {
    return m_os.to_string();
  }

  bool is_absolute() const noexcept {
#ifdef _WIN32
    const auto layout = _::path_layout(as_native());
    return layout.has_root() && layout.has_prefix();
#else
    return _::path_layout(as_native()).has_root();
#endif
  }
  bool is_relative() const noexcept {
    return !is_absolute();
  }
  bool has_root() const noexcept {
    return _::path_layout(as_native()).has_root();
  }
  bool contains_nul() const noexcept {
    return as_os_str().contains_nul();
  }

  Option<Path> parent() const noexcept {
    const Span<const OsChar> units  = as_native();
    const _::PathLayout      layout = _::path_layout(units);
    const auto               last   = _::path_tail(units, layout, units.size());
    if (!last) return none;
    const auto   prev = _::path_tail(units, layout, last.unwrap().begin);
    const size_t end  = prev ? prev.unwrap().end : layout.floor();
    return some(Path(OsStr(units.first(end))));
  }

  Option<OsStr> file_name() const noexcept {
    const Span<const OsChar> units  = as_native();
    const _::PathLayout      layout = _::path_layout(units);
    const auto               tail   = _::path_tail(units, layout, units.size());
    if (!tail) return none;
    const auto  &value = tail.unwrap();
    const size_t size  = value.end - value.begin;
    if (size == 1 && units[value.begin] == '.') return none;
    if (size == 2 && units[value.begin] == '.' && units[value.begin + 1] == '.') return none;
    return some(OsStr(units.subspan(value.begin, value.end - value.begin)));
  }

  Option<OsStr> file_stem() const noexcept {
    auto name = file_name();
    if (!name) return none;
    const auto   units = name.unwrap().as_native();
    const size_t dot   = _::path_dot(units);
    if (dot == units.size()) return name;
    return some(OsStr(units.first(dot)));
  }

  Option<OsStr> extension() const noexcept {
    auto name = file_name();
    if (!name) return none;
    const auto   units = name.unwrap().as_native();
    const size_t dot   = _::path_dot(units);
    if (dot == units.size()) return none;
    return some(OsStr(units.subspan(dot + 1)));
  }

  PathBuf to_path_buf() const;
  PathBuf join(Path path) const;

  bool operator==(Path other) const noexcept {
    return m_os == other.m_os;
  }
  bool operator!=(Path other) const noexcept {
    return !(*this == other);
  }

private:
  OsStr m_os;
};

/// Owned native path. Borrowed views are lvalue-only.
class PathBuf {
public:
  PathBuf() = default;
  PathBuf(OsString text) : m_os(std::move(text)) {}
  explicit PathBuf(const OsChar *text) : m_os(text) {}
  PathBuf(const OsChar *data, size_t len) : m_os(data, len) {}
  explicit PathBuf(Path path) : m_os(path.as_os_str()) {}

  static PathBuf from_string(const String &text) {
    return PathBuf(OsString::from_string(text));
  }

  Path as_path() const & noexcept {
    return Path(m_os.as_os_str());
  }
  Path as_path() const && = delete;
  operator Path() const & noexcept {
    return as_path();
  }
  operator Path() const && = delete;

  OsStr as_os_str() const & noexcept {
    return m_os.as_os_str();
  }
  OsStr as_os_str() const && = delete;

  size_t len() const noexcept {
    return m_os.len();
  }
  bool empty() const noexcept {
    return m_os.empty();
  }
  bool is_absolute() const noexcept {
    return as_path().is_absolute();
  }
  bool is_relative() const noexcept {
    return as_path().is_relative();
  }
  bool has_root() const noexcept {
    return as_path().has_root();
  }
  bool contains_nul() const noexcept {
    return as_os_str().contains_nul();
  }

  Option<Path> parent() const & noexcept {
    return as_path().parent();
  }
  Option<Path>  parent() const  && = delete;
  Option<OsStr> file_name() const & noexcept {
    return as_path().file_name();
  }
  Option<OsStr> file_name() const && = delete;
  Option<OsStr> file_stem() const & noexcept {
    return as_path().file_stem();
  }
  Option<OsStr> file_stem() const && = delete;
  Option<OsStr> extension() const & noexcept {
    return as_path().extension();
  }
  Option<OsStr> extension() const && = delete;

  PathBuf to_path_buf() const {
    return *this;
  }
  PathBuf         join(Path path) const;
  Option<CString> to_c_string() const {
    return as_path().to_c_string();
  }
  Option<String> to_string() const {
    return as_os_str().to_string();
  }
  String to_string_lossy() const {
    return as_path().to_string_lossy();
  }

  void push(Path path);

  OsString into_os_string() && noexcept {
    return std::move(m_os);
  }

private:
  OsString m_os;
};

inline PathBuf Path::to_path_buf() const {
  return PathBuf(m_os.to_owned());
}

inline PathBuf Path::join(Path path) const {
  return PathBuf(_::path_join(m_os, path.as_os_str()));
}

inline PathBuf PathBuf::join(Path path) const {
  return as_path().join(path);
}

inline void PathBuf::push(Path path) {
  m_os = _::path_join(m_os.as_os_str(), path.as_os_str());
}

} // namespace xpp

#endif // XPP_PATH_H

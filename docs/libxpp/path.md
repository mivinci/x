# Native strings and paths

Include `<xpp/path.h>` for `xpp::Path` and `xpp::PathBuf`. A path stores the operating system's native units without normalization. It can contain bytes that are not UTF-8 or Windows UTF-16 units that are not valid Unicode.

| Type | Represents | Ownership |
| --- | --- | --- |
| [`String`](string.md) / [`Str`](string.md) | Valid UTF-8 text that may contain an embedded NUL | `String` owns, `Str` borrows |
| `CString` / `CStr` | NUL-terminated bytes with no interior NUL | `CString` owns, `CStr` borrows |
| `OsString` / `OsStr` | Unix raw bytes or Windows `wchar_t` units that may contain interior NULs and invalid Unicode | `OsString` owns, `OsStr` borrows |
| `PathBuf` / `Path` | Native path units with path-component logic | `PathBuf` owns, `Path` borrows |

Use `String` for structured UTF-8 text, `CString` only at a C boundary, `OsString` for other native OS names, and `PathBuf` or `Path` for filesystem names. `Str`, `CStr`, `OsStr`, `Path`, filenames and extensions are borrowed views. Keep the source alive and unchanged while using a view. Moving an owner transfers its storage. A previous view must not outlive the consumed storage.

`OsStr::to_string()`, `OsString::to_string()`, `Path::to_string()` and `PathBuf::to_string()` return `Option<String>` and fail on non-UTF-8 bytes or unpaired Windows surrogates. `to_string_lossy()` returns an owned `String` for display. It replaces each invalid byte, or each invalid Windows unit, with one U+FFFD. Display text cannot reconstruct the original path.

`Path::to_c_string()` returns `Option<CString>`. On Unix it copies the original bytes without UTF-8 validation. On Windows it converts valid UTF-16 to UTF-8. It returns `None` for an interior NUL and, on Windows, for unpaired surrogates or other input that cannot be represented as UTF-8. The native owners themselves are not guaranteed to be NUL-terminated. A `CString` returned by `to_c_string()` is terminated and provides `c_str()` for a C API.

`CString` copies bytes and appends a terminator. See [C boundary rules](#c-boundary-rules) for validation failures and length semantics.

## Path operations

`Path` is an immutable borrowed view. Its accessors return borrowed views or new `PathBuf` values.

| Operation | Result |
| --- | --- |
| `as_os_str()`, `as_native()` | Borrowed native units |
| `to_c_string()` | `Option<CString>` for a C API boundary |
| `to_string()` | `Option<String>` for strict UTF-8 conversion |
| `to_string_lossy()` | Owned display `String` with U+FFFD replacements |
| `is_absolute()`, `is_relative()`, `has_root()` | Path syntax queries |
| `parent()` | `Option<Path>` |
| `file_name()`, `file_stem()`, `extension()` | `Option<OsStr>` |
| `join(path)` | A new `PathBuf` |
| `to_path_buf()` | An owned copy |

`PathBuf` owns its units. `as_path()` and `as_os_str()` borrow an lvalue, `push(path)` appends with platform separator rules and `PathBuf::from_string(text)` converts UTF-8 into native path units. Both borrow operations are deleted on rvalues. Keep the owner in a named variable before using a borrowed view. `to_c_string()` is available on both types and copies a new `CString`.

Use `Path` for parameters and temporary views, and `PathBuf` for stored values or paths assembled at runtime. Joining an absolute right-hand path replaces the left-hand path. Path syntax does not perform filesystem canonicalization. The OS operation resolves `..`, symlinks and case rules.

## Examples

This C++11 program builds a path through `PathBuf::from_string`, checks a component, and prints its UTF-8 form.

```cpp
#include <cstdio>

#include <xpp/path.h>
#include <xpp/string.h>

int main() {
  auto text = xpp::String::from_utf8("data/雪.txt");
  if (!text) return 2;
  auto path = xpp::PathBuf::from_string(text.unwrap());
  auto leaf = xpp::PathBuf::from_string(xpp::String::from_utf8("雪.txt").unwrap());
  auto view = path.as_path();
  auto parent = view.parent();
  auto name = view.file_name();
  if (!parent || !name || name.unwrap() != leaf.as_os_str()) return 3;

  auto display = view.to_string_lossy();
  std::fwrite(display.as_bytes().data(), 1, display.len(), stdout);
  std::putchar('\n');
  return 0;
}
```

For a path that must cross a C boundary, copy it into a `CString` and check the result. `PathBuf::to_c_string()` fails when it cannot represent the path. It never silently rounds through a Windows code page or truncates at a NUL.

```cpp
#include <xpp/c_string.h>
#include <xpp/path.h>
#include <xpp/string.h>

int main() {
  auto text = xpp::String::from_utf8("data/雪.txt");
  if (!text) return 1;
  auto path = xpp::PathBuf::from_string(text.unwrap());
  auto narrow = path.to_c_string();
  if (!narrow) return 2;
  auto view = xpp::CStr::from_bytes_with_nul(narrow.unwrap().as_bytes_with_nul());
  return view && view->as_bytes() == text->as_bytes() ? 0 : 3;
}
```

Inside a task, pass `Path` or `PathBuf` to the asynchronous [filesystem](fs.md) functions. They copy the native path during submission. The caller need not keep it alive until the operation completes. An interior NUL is rejected with `io::ErrorKind::InvalidInput`. On Windows the filesystem layer submits wide native units, including characters outside the active ANSI code page. The example uses a [caller-driven runtime](promise/executor.md#start-a-runtime) in both C++11 and C++20.

```cpp
#include <xpp/fs/file.h>
#include <xpp/path.h>
#include <xpp/runtime.h>
#include <xpp/string.h>

int main() {
  auto text = xpp::String::from_utf8("CMakeLists.txt");
  if (!text) return 2;
  auto path = xpp::PathBuf::from_string(text.unwrap());
  auto runtime = xpp::Runtime::builder().build();
  if (!runtime) return 1;
  auto result = runtime->block_on([&path] {
    return xpp::fs::exists(path.as_path());
  });
  if (!result) return 3;
  return result.unwrap() ? 0 : 1;
}
```

The TLS and HTTP builders convert or copy a borrowed `Path` during the builder call. `ClientBuilder::tls` records conversion failures and `build()` returns `http::Error::Kind::Protocol`. Pass validated paths to `TlsConfig::server`, `with_cert`, `with_key` and `with_ca`. A conversion failure there is fatal by default and throws `std::invalid_argument` with [xpp exceptions enabled](promise/error.md#choose-an-exception-mode). On Windows OpenSSL consumes UTF-8 paths. Windows mbedTLS accepts only paths that strictly round-trip through the process ANSI code page.

## C boundary rules

`CStr` and `CString` are for APIs that require a terminal NUL. `CStr::from_bytes_with_nul` validates a length-delimited buffer and reports `NulError::Kind::MissingTerminator` at `size` or `NulError::Kind::InteriorNul` at the first NUL offset. `CString::from_bytes` copies arbitrary payload bytes without UTF-8 validation and rejects an interior NUL at its byte offset. `CString::from_str` and `from_string` accept already-valid UTF-8 and reject an embedded NUL at its byte offset. A failed conversion returns no `CString`.

`OsString`/`OsStr` may contain interior NULs and are not NUL-terminated C strings. `Path`/`PathBuf` may contain them too. `Path::to_c_string()` returns `None`. Native filesystem calls return `io::ErrorKind::InvalidInput` before submission. TLS/HTTP builders report conversion failure. A native Windows path uses `wchar_t` UTF-16 units, including isolated surrogates. Strict Unicode conversion returns `None` and preserves the original units. A `CString` is a byte/NUL boundary type and does not own general native paths.

A narrow C `const char *` path ends at its first NUL by definition. Bytes after that NUL are never observed, so the filesystem wrapper cannot reject them. Pass `Path` or `PathBuf` when a path with an embedded NUL must fail before submission.

On Windows, prefer `wmain` so `xpp::PathBuf` can preserve full native UTF-16 units. The [CLI parser](cli.md) carries wide words as WTF-8 and passes narrow `argv` bytes through unchanged. `PathBuf` and `OsString` decode UTF-8/WTF-8. `String` accepts strict UTF-8 only.

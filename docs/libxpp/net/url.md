# URL

## Introduction

`xpp::net::Url` owns a parsed copy of the input and releases it with `xUrlFree`. Parsing returns `Result<Url, UrlParseError>`. Each text accessor returns an independent, NUL-terminated `xpp::CString` that preserves the original bytes.

```cpp
#include <utility>

#include <xpp/c_string.h>
#include <xpp/net/url.h>
#include <xpp/panic.h>
#include <xpp/string.h>

int main() {
    auto text = xpp::String::from_utf8("https://example.com:8080/path?q=1").unwrap();
    auto r = xpp::net::Url::parse(text);
    if (r.is_err()) return 1;
    auto u = std::move(r).unwrap();
    XPP_ASSERT(u.scheme() == xpp::CString("https"), "unexpected scheme");
    XPP_ASSERT(u.host() == xpp::CString("example.com"), "unexpected host");
    XPP_ASSERT(u.port_num() == 8080, "unexpected port");
    XPP_ASSERT(u.path() == xpp::CString("/path"), "unexpected path");
    XPP_ASSERT(u.query() == xpp::CString("q=1"), "unexpected query");
}
```

## API Reference

### Url

| Method | Returns | Description |
| -------- | --------- | ------------- |
| `parse(const char *)` | `Result<Url, UrlParseError>` | Read up to the first NUL |
| `parse(xpp::Span<const char>)` | `Result<Url, UrlParseError>` | Parse raw bytes, excluding the terminator |
| `parse(xpp::Str)` | `Result<Url, UrlParseError>` | Parse the entire borrowed UTF-8 view |
| `parse(const xpp::String &)` | `Result<Url, UrlParseError>` | Parse the entire UTF-8 string |
| `scheme()` | `xpp::CString` | e.g. "https" |
| `userinfo()` | `xpp::CString` | e.g. "user:pass" |
| `host()` | `xpp::CString` | e.g. "example.com" |
| `port()` | `xpp::CString` | Explicit port text, empty if omitted |
| `port_num()` | `uint16_t` | Explicit or scheme default (http=80, https=443) |
| `path()` | `xpp::CString` | e.g. "/api" |
| `query()` | `xpp::CString` | e.g. "q=1" |
| `fragment()` | `xpp::CString` | e.g. "section1" |
| `raw() const &` | `const xUrl &` | Borrow the native fields from an lvalue |

### UrlParseError

| Variant | Meaning |
| --------- | --------- |
| `Empty` | Input was NULL or empty |
| `InvalidFormat` | Not a valid URL (missing scheme, host, or malformed) |

## How it works

`Url::parse()` rejects embedded NUL bytes in `Str`, `String` and `Span<const char>` with `InvalidFormat`. The input only needs to live through the call. The fields in `raw()` borrow slices of the parser's copy. Read each slice using its length. The borrow ends when you move, replace or destroy the `Url`.

Raw input can contain invalid UTF-8. To borrow a UTF-8 view, store the returned `CString` and call `to_str()` on it. The result is `Option<Str>`, with `none` for invalid UTF-8. Keep the `CString` alive while using the view or its `c_str()` pointer.

## Usage Examples

### Parse and inspect

```cpp
auto r = xpp::net::Url::parse("http://localhost:3000/api");
if (r.is_ok()) {
    auto u = std::move(r).unwrap();
    auto host = u.host();
    auto text = host.to_str();
    XPP_ASSERT(text.is_some(), "expected a UTF-8 hostname");
    XPP_ASSERT(host == xpp::CString("localhost"), "unexpected host");
    XPP_ASSERT(u.port() == xpp::CString("3000"), "unexpected port text");
    XPP_ASSERT(u.port_num() == 3000, "unexpected port");
    XPP_ASSERT(u.path() == xpp::CString("/api"), "unexpected path");
}
```

### Default port

`port_num()` returns the explicit port if present, otherwise the scheme default:

```cpp
XPP_ASSERT(xpp::net::Url::parse("http://localhost/api").unwrap().port_num() == 80,
           "unexpected HTTP default port");
XPP_ASSERT(xpp::net::Url::parse("https://localhost/api").unwrap().port_num() == 443,
           "unexpected HTTPS default port");
```

### Error handling

```cpp
auto r = xpp::net::Url::parse("not a url");
if (r.is_err()) {
    auto e = r.unwrap_err();  // UrlParseError::InvalidFormat
    printf("parse failed: %s\n", xpp::net::url_error_message(e));
}
```

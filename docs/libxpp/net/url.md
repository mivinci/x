# URL

## Introduction

`xpp::net::Url` is an RAII wrapper around libx's `xUrl`. Parsing returns `Result<Url, UrlParseError>` — explicit error handling, no exceptions.

```cpp
#include <cassert>
#include <utility>
#include <xpp/net/url.h>
#include <xpp/string.h>

int main() {
    auto text = xpp::String::from_utf8("https://example.com:8080/path?q=1").unwrap();
    auto r = xpp::net::Url::parse(text);
    if (r.is_err()) return 1;
    auto u = std::move(r).unwrap();
    assert(u.scheme() == "https");
    assert(u.host() == "example.com");
    assert(u.port_num() == 8080);
    assert(u.path() == "/path");
    assert(u.query() == "q=1");
}
```

## API Reference

### Url

| Method | Returns | Description |
| -------- | --------- | ------------- |
| `parse(raw)` | `Result<Url, UrlParseError>` | Parse a URL string |
| `parse(const xpp::String &)` | `Result<Url, UrlParseError>` | Parse the entire UTF-8 string |
| `parse(std::string)` | `Result<Url, UrlParseError>` | Parse from std::string |
| `scheme()` | `std::string` | e.g. "https" |
| `host()` | `std::string` | e.g. "example.com" |
| `port_num()` | `uint16_t` | Explicit or scheme default (http=80, https=443) |
| `path()` | `std::string` | e.g. "/api" |
| `query()` | `std::string` | e.g. "q=1" |
| `fragment()` | `std::string` | e.g. "section1" |
| `userinfo()` | `std::string` | e.g. "user:pass" |
| `raw()` | `const xUrl&` | Underlying libx handle |

### UrlParseError

| Variant | Meaning |
| --------- | --------- |
| `Empty` | Input was NULL or empty |
| `InvalidFormat` | Not a valid URL (missing scheme, host, or malformed) |

## How it works

`Url::parse()` rejects embedded NUL bytes in `xpp::String` and `std::string` with `InvalidFormat`. The C parser copies the input. The fields available through `raw()` borrow this copy until the owner releases it with `xUrlFree`. Component accessors such as `host()` and `path()` return independent strings.

The wrapper maps parser failures to `UrlParseError::InvalidFormat`. An empty input has its own `Empty` variant.

## Usage Examples

### Parse and inspect

```cpp
auto r = xpp::net::Url::parse("http://localhost:3000/api");
if (r.is_ok()) {
    auto u = std::move(r).unwrap();
    assert(u.scheme() == "http");
    assert(u.host() == "localhost");
    assert(u.port_num() == 3000);
    assert(u.path() == "/api");
}
```

### Default port

`port_num()` returns the explicit port if present, otherwise the scheme default:

```cpp
assert(xpp::net::Url::parse("http://localhost/api").unwrap().port_num() == 80);
assert(xpp::net::Url::parse("https://localhost/api").unwrap().port_num() == 443);
```

### Error handling

```cpp
auto r = xpp::net::Url::parse("not a url");
if (r.is_err()) {
    auto e = r.unwrap_err();  // UrlParseError::InvalidFormat
    printf("parse failed: %s\n", xpp::net::url_error_message(e));
}
```

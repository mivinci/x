# JSON Backend

[← serde](./)

## Introduction

`xpp::serde::json::Serializer` and `json::Deserializer` wrap `libx/x/json/`,
providing a DOM-based JSON backend for the serde framework. The Serializer
builds an `xJson` tree with `xJsonNew*` (malloc-backed) and dumps it via
`xJsonStringify`. The Deserializer parses with `xJsonParseCopy` (arena-backed,
safe) and walks the DOM.

Link target: any TU including `json.h` must link `xjson`.

## Usage

### Serialize

Define `Person` once at file scope. The examples below use this declaration.

```cpp
#include <xpp/serde/json.h>
#include <xpp/serde/macros.h>

struct Person {
  xpp::String name;
  int32_t age;
};
XPP_SERDE(Person, (name), (age))

xpp::Result<xpp::String, xpp::serde::Error> encode() {
  Person p{xpp::String::from_utf8("Alice").unwrap(), 30};
  return xpp::serde::json::to_string(p);
}
```

To inspect the serializer or reuse it for another value, call `serialize` directly.

```cpp
xpp::Result<xpp::String, xpp::serde::Error> encode_person(const Person &p) {
  xpp::serde::json::Serializer ser;
  auto result = xpp::serde::serialize(p, ser);
  if (result.is_err()) return xpp::err(std::move(result).unwrap_err());
  return xpp::ok(ser.to_string());
}
```

`Serializer::to_string()` stringifies the internal `xJson` tree to a
compact JSON string. Call it after `serialize()` returns `Ok`.
`Serializer::reset()` clears the internal state for reuse.

### Deserialize

```cpp
xpp::Result<Person, xpp::serde::Error> decode(const char *json) {
  auto input = xpp::serde::json::Deserializer::from_string(json);
  if (input.is_err()) return xpp::err(std::move(input).unwrap_err());
  return xpp::serde::deserialize<Person>(input.unwrap());
}
```

For example, `decode(R"({"name":"Bob","age":25})")` returns a person named Bob.

Entry points

| Method | Input |
|---|---|
| `Deserializer::from_string(const xpp::String&)` | Owned `String` |
| `Deserializer::from_string(const char*)` | C string literal |

Both parse a copy into an arena — the input does not need to outlive the
`Deserializer`.

## Encoding

JSON is self-describing — field names are encoded as object keys, and
`Option<T>` uses `null` for `None`. No special discriminator bytes are
needed for `Some`; `serialize_some` is a plain forward to
`serde::serialize`.

### Primitives

| C++ type | JSON |
|---|---|
| `bool` | `true` / `false` |
| `int32_t` / `int64_t` | number |
| `uint32_t` / `uint64_t` | number (use values through `INT64_MAX` for round trips) |
| `float` / `double` | number (NaN/Inf rejected on serialize) |
| `xpp::String` | `"..."` |

### Composite types

| C++ type | JSON |
|---|---|
| `Option<T>` (None) | `null` |
| `Option<T>` (Some) | value as-is (no wrapper) |
| `Vec<T>` | `[...]` |
| `struct` (via `XPP_SERDE`) | `{"field": ...}` |
| `Enum` (external) | `{"tagString": {payload}}` |
| `Enum` (adjacent) | `{"tag": "tagString", "content": {payload}}` |

Example — a struct with `Option` and `Vec`:

```cpp
struct Group {
  xpp::String           name;
  xpp::Option<int32_t>  priority;
  xpp::Vec<xpp::String> tags;
};
XPP_SERDE(Group, (name), (priority), (tags))
```

A group named `infra` with an empty priority and two tags encodes as

```json
{"name":"infra","priority":null,"tags":["a","b"]}
```

### Tagged variants

| Strategy | JSON shape |
|---|---|
| External | `{"circle": {"r": 1.0}}` |
| Adjacent | `{"tag": "circle", "content": {"r": 1.0}}` |

See the [serde README](./#tagged-variants-enums) for the macro
declarations.

## Unknown Fields

The JSON deserializer **skips unknown fields by default** — if the JSON
object contains keys that the `Deserialize<T>` visitor doesn't recognize,
they are ignored via `next_value_ignored()`. This makes the format
forward-compatible: adding a field to the JSON (e.g. from a newer server)
does not break older clients.

If you need strict mode (reject unknown fields), hand-write the
`Deserialize<T>` specialization and return `Err` from the `else` branch
instead of calling `next_value_ignored()`.

## Error Handling

All errors surface as `Result<T, Error>`. Common JSON-specific failures:

| Scenario | ErrorKind | Example |
|---|---|---|
| Malformed JSON at parse time | `Unexpected` | `from_string("{bad}")` |
| Type mismatch | `InvalidValue` | expecting `i32`, got `"hello"` |
| Required field missing | `MissingField` | `{"name":"X"}` into a struct requiring `age` |
| Unknown variant tag | `UnknownField` | `{"triangle":{...}}` when only `circle`/`square` declared |
| NaN/Inf in `f64` | `InvalidValue` | `serialize(1.0/0.0, ser)` |

Call `from_string` again to create a fresh deserializer for the next input.

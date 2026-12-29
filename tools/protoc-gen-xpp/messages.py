# Copyright 2026 The libx++ Authors. All rights reserved.
# Use of this source code is governed by a MIT license that can be
# found in the LICENSE file.

"""Generate proto3 value types and their xpp::serde::protobuf::Codec specializations."""

import re

from google.protobuf.descriptor_pb2 import FieldDescriptorProto as Field


# C++ type, wire type, representation. Message and enum names come from protoc.
TYPES = {
    Field.TYPE_INT32: ("::std::int32_t", 0, "Varint"),
    Field.TYPE_INT64: ("::std::int64_t", 0, "Varint"),
    Field.TYPE_UINT32: ("::std::uint32_t", 0, "Varint"),
    Field.TYPE_UINT64: ("::std::uint64_t", 0, "Varint"),
    Field.TYPE_BOOL: ("bool", 0, "Varint"),
    Field.TYPE_ENUM: (None, 0, "Varint"),
    Field.TYPE_SINT32: ("::std::int32_t", 0, "ZigZag"),
    Field.TYPE_SINT64: ("::std::int64_t", 0, "ZigZag"),
    Field.TYPE_FIXED32: ("::std::uint32_t", 5, "Fixed"),
    Field.TYPE_FIXED64: ("::std::uint64_t", 1, "Fixed"),
    Field.TYPE_SFIXED32: ("::std::int32_t", 5, "Fixed"),
    Field.TYPE_SFIXED64: ("::std::int64_t", 1, "Fixed"),
    Field.TYPE_FLOAT: ("float", 5, "Fixed"),
    Field.TYPE_DOUBLE: ("double", 1, "Fixed"),
    Field.TYPE_BYTES: ("::xpp::Bytes", 2, "Delimited"),
    Field.TYPE_STRING: ("::xpp::String", 2, "Delimited"),
    Field.TYPE_MESSAGE: (None, 2, "Delimited"),
}

KEYWORDS = set("""
    alignas alignof and and_eq asm auto bitand bitor bool break case catch char char8_t
    char16_t char32_t class compl concept const consteval constexpr constinit const_cast
    continue co_await co_return co_yield decltype default delete do double dynamic_cast
    else enum explicit export extern false float for friend goto if inline int long
    mutable namespace new noexcept not not_eq nullptr operator or or_eq private protected
    public register reinterpret_cast requires return short signed sizeof static static_assert
    static_cast struct switch template this thread_local throw true try typedef typeid
    typename union unsigned using virtual void volatile wchar_t while xor xor_eq
""".split())

# Common macros pulled in by the C++ headers, even in a standalone translation unit.
MACROS = {"errno", "EOF", "NULL", "NAN", "INFINITY"}


def header_name(path):
    stem, dot, ext = path.rpartition(".")
    return (stem if dot and ext in ("proto", "protodevel") else path) + ".xpp.h"


def header_guard(path):
    # Encode the complete output path, preserving case and all separators.
    return "XPP_GENERATED_" + path.encode("utf-8").hex().upper()


def cpp_type(name):
    """A fully qualified descriptor name, including any enclosing message types."""
    return name.replace(".", "::")


def snake_case(name):
    name = re.sub(r"([A-Z]+)([A-Z][a-z])", r"\1_\2", name)
    name = re.sub(r"([a-z0-9])([A-Z])", r"\1_\2", name).lower()
    return name + "_" if name in KEYWORDS or name in MACROS else name


def check_name(name):
    if name in KEYWORDS or name in MACROS or name.startswith("_") or "__" in name:
        raise ValueError(f"reserved C++ identifier '{name}'")


def value_type(field, local):
    return TYPES[field.type][0] or local.get(field.type_name, cpp_type(field.type_name))


def field_type(field, local, entry):
    base = value_type(field, local)
    if entry:
        return base
    if field.label == Field.LABEL_REPEATED:
        return f"::xpp::Vec<{base}>"
    if field.proto3_optional or field.type == Field.TYPE_MESSAGE:
        return f"::xpp::Option<{base}>"
    return base


def oneof_fields(msg):
    """Index alternatives in declaration order, independently of wire tag order."""
    groups = {}
    for field in msg.field:
        if field.HasField("oneof_index") and not field.proto3_optional:
            group = msg.oneof_decl[field.oneof_index].name
            groups.setdefault(group, []).append(field)
    return {field.number: (group, index, fields)
            for group, fields in groups.items() for index, field in enumerate(fields)}


def declarations(file, symbols):
    """Order definitions before by-value uses, including Option and Vec elements."""
    if file.syntax != "proto3":
        raise ValueError("only proto3 schemas are supported")
    for ns in file.package.split("."):
        check_name(ns)
    prefix = "." + file.package + "." if file.package else "."
    local = {}
    enums = []
    messages = {}

    def reserve(symbol):
        check_name(symbol)
        typ = cpp_type(prefix + symbol)
        if typ in symbols:
            raise ValueError(f"conflicting C++ type '{typ}' already defined in {symbols[typ]}")
        symbols[typ] = file.name
        return typ

    def register(parent, declaration):
        name = parent + declaration.name
        symbol = name.replace(".", "_")
        check_name(declaration.name)
        local[prefix + name] = reserve(symbol)
        return name, symbol

    def collect(parent, scope, items):
        if scope.extension:
            option = parent + scope.extension[0].name
            raise ValueError(f"{option}: extensions and custom options are unsupported")
        for enum in scope.enum_type:
            _, symbol = register(parent, enum)
            enums.append((symbol, enum))
        for msg in items:
            name, symbol = register(parent, msg)
            messages[prefix + name] = (symbol, msg)
            collect(name + ".", msg, msg.nested_type)

    collect("", file, file.message_type)
    for service in file.service:
        reserve(service.name)
        reserve(service.name + "Client")
    ordered = []
    visiting = set()
    done = set()

    def visit(name):
        if name in visiting:
            raise ValueError(f"recursive message '{name}' is unsupported")
        if name in done:
            return
        visiting.add(name)
        symbol, msg = messages[name]
        for field in msg.field:
            if field.type not in TYPES:
                raise ValueError(f"{name}.{field.name}: unsupported field type")
            if field.type_name in messages:
                visit(field.type_name)
        ordered.append((name, symbol, msg))
        visiting.remove(name)
        done.add(name)

    for name in messages:
        visit(name)
    return local, enums, ordered


def message_lines(name, symbol, msg, local, maps, choices):
    yield f"struct {symbol} {{"
    members = {symbol}
    for nested in [*msg.nested_type, *msg.enum_type]:
        if nested.name in members:
            raise ValueError(f"{name}: duplicate C++ member '{nested.name}'")
        members.add(nested.name)
        yield f"  using {nested.name} = {local[name + '.' + nested.name]};"

    args = []
    initializers = []
    for field in msg.field:
        if field.number in choices:
            source, index, fields = choices[field.number]
            if index:
                continue
            types = [value_type(item, local) for item in fields]
            if len(types) == 1:
                types.append("::xpp::serde::protobuf::_::NoAlternative")
            typ = f"::xpp::Option<::xpp::Enum<{', '.join(types)}>>"
            cases = ", ".join(f"{i} = {item.name}" for i, item in enumerate(fields))
            yield f"  // InPlaceIndex: {cases}."
        else:
            source = field.name
            typ = field_type(field, local, msg.options.map_entry)
            if field.type_name in maps:
                yield "  // Entries encode in vector order. The last entry for each key wins."
        member = snake_case(source)
        check_name(member)
        if member in members:
            raise ValueError(f"{name}.{source}: duplicate C++ member '{member}'")
        members.add(member)
        yield f"  {typ} {member}{{}};"
        args.append(f"{typ} arg_{member}")
        initializers.append(f"{member}(::std::move(arg_{member}))")

    if args:
        yield ""
        yield f"  {symbol}() = default;"
        explicit = "explicit " if len(args) == 1 else ""
        yield f"  {explicit}{symbol}(" + ",\n      ".join(args) + ")"
        yield "      : " + ",\n        ".join(initializers) + " {}"
    yield "};"
    yield ""


def codec_lines(typ, msg, maps, choices):
    writes = []
    reads = []
    finish = []
    for field in sorted(msg.field, key=lambda f: f.number):
        _, wire, kind = TYPES[field.type]
        key = (field.number << 3) | wire
        if field.number in choices:
            group, index, _ = choices[field.number]
            member = "value." + snake_case(group)
            writes.append(f"out.oneof<{index}>({key}u, {member}, _::{kind}{{}})")
            reads.append(f"    case {key}u: return in.oneof<{index}>({member}, _::{kind}{{}});")
            if field.type == Field.TYPE_MESSAGE:
                finish.append(f"_::finish_maps<{index}>({member})")
            continue

        member = "value." + snake_case(field.name)
        if field.type_name in maps:
            writes.append(f"out.field({key}u, {member}, _::Delimited{{}})")
            reads.append(f"    case {key}u: return in.map({member});")
            finish.append(f"_::finish_map({member})")
            continue
        if field.type == Field.TYPE_MESSAGE:
            finish.append(f"_::finish_maps({member})")

        packed_key = (field.number << 3) | 2
        repeated_number = field.label == Field.LABEL_REPEATED and wire != 2
        packed = repeated_number and (not field.options.HasField("packed") or field.options.packed)
        method = "present" if msg.options.map_entry else "field"
        if packed:
            method = "packed"
        writes.append(f"out.{method}({packed_key if packed else key}u, {member}, _::{kind}{{}})")
        reads.append(f"    case {key}u: return in.field({member}, _::{kind}{{}});")
        if repeated_number:
            reads.append(f"    case {packed_key}u: return in.packed({member}, _::{kind}{{}});")

    yield f"template <> struct Codec<{typ}> {{"
    if writes:
        yield f"  static bool write(_::Writer &out, const {typ} &value) {{"
        # The runtime prepends fields, so emit them in descending tag order.
        yield "    return " + " &&\n           ".join(reversed(writes)) + ";"
        yield "  }"
        yield f"  static bool read(_::Reader &in, ::std::uint32_t key, {typ} &value) {{"
        yield "    switch (key) {"
        yield from reads
        unknown = "unknown_entry" if msg.options.map_entry else "skip"
        yield f"    default: return in.{unknown}(key);"
        yield "    }"
        yield "  }"
    else:
        yield f"  static bool write(_::Writer &, const {typ} &) {{ return true; }}"
        yield f"  static bool read(_::Reader &in, ::std::uint32_t key, {typ} &) {{"
        yield "    return in.skip(key);"
        yield "  }"
    yield "};"
    yield ""
    if finish:
        yield f"template <> struct _::MapFields<{typ}> {{"
        yield f"  static bool finish({typ} &value) {{"
        yield "    return " + " &&\n           ".join(finish) + ";"
        yield "  }"
        yield "};"
        yield ""


def generate(file, schema):
    """Return one complete message header, including directly imported bindings."""
    local, enums, ordered = schema
    maps = {name for name, _, msg in ordered if msg.options.map_entry}
    choices = {name: oneof_fields(msg) for name, _, msg in ordered}
    guard = header_guard(header_name(file.name))
    lines = [
        "// Generated by protoc-gen-xpp. Do not edit.",
        "// Fields and enum values that collide with common C macros have a trailing underscore.",
        f"#ifndef {guard}",
        f"#define {guard}",
        "",
        "#include <cstdint>",
        "#include <utility>",
        "",
        "#include <xpp/serde/protobuf.h>",
    ]
    for dependency in file.dependency:
        lines.append(f"#include <{header_name(dependency)}>")
    lines.append("")
    namespaces = file.package.split(".") if file.package else []
    for ns in namespaces:
        lines.append(f"namespace {ns} {{")
    # A nested type can refer to its enclosing message without a cycle.
    # Only its alias needs to be visible before the full definition.
    for _, symbol, msg in ordered:
        for nested in msg.nested_type:
            lines.append(f"struct {symbol}_{nested.name};")
    for symbol, enum in enums:
        lines.append(f"enum class {symbol} : ::std::int32_t {{")
        used = set()
        for value in enum.value:
            item = value.name + "_" if value.name in MACROS else value.name
            check_name(item)
            if item in used:
                raise ValueError(f"{symbol}: duplicate C++ enumerator '{item}'")
            used.add(item)
            lines.append(f"  {item} = {value.number},")
        lines.extend(["};", ""])
    for name, symbol, msg in ordered:
        lines.extend(message_lines(name, symbol, msg, local, maps, choices[name]))
    for ns in reversed(namespaces):
        lines.append(f"}} // namespace {ns}")
    lines.extend(["", "namespace xpp {", "namespace serde {", "namespace protobuf {", ""])
    for name, _, msg in ordered:
        lines.extend(codec_lines(local[name], msg, maps, choices[name]))
    lines.extend(["} // namespace protobuf", "} // namespace serde", "} // namespace xpp",
                  "", f"#endif // {guard}", ""])
    return "\n".join(lines)

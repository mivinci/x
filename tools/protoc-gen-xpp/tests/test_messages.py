# Copyright 2026 The libx++ Authors. All rights reserved.
# Use of this source code is governed by a MIT license that can be
# found in the LICENSE file.

"""Run with protoc on PATH and a C++11 compiler in CXX (default c++)."""

import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest


SCHEMAS = Path(__file__).resolve().parent
PLUGIN = SCHEMAS.parent / "protoc-gen-xpp"
REPO = SCHEMAS.parents[2]


class MessagesTest(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)

    def schema(self, path, body):
        file = self.root / path
        file.parent.mkdir(parents=True, exist_ok=True)
        file.write_text('syntax = "proto3"; ' + body)

    def check_cpp(self, source):
        result = subprocess.run(
            [os.environ.get("CXX", "c++"), "-std=c++11", "-fno-exceptions", "-pedantic-errors",
             f"-I{self.root}", f"-I{REPO}/libxpp", f"-I{REPO}/libx",
             "-fsyntax-only", "-x", "c++", "-"],
            input=source, capture_output=True, text=True,
        )
        self.assertEqual(result.returncode, 0, result.stderr)

    def generate(self, *files, success=True):
        result = subprocess.run(
            ["protoc", f"-I{self.root}", f"-I{SCHEMAS}", f"--plugin=protoc-gen-xpp={PLUGIN}",
             f"--xpp_out={self.root}", *files],
            capture_output=True, text=True,
        )
        self.assertEqual(result.returncode == 0, success, result.stderr)
        return result.stderr

    def test_imports_and_services(self):
        self.generate("messages.proto")
        self.assertFalse((self.root / "types.xpp.h").exists())
        header = (self.root / "messages.xpp.h").read_text()
        self.assertIn("#include <types.xpp.h>", header)
        self.assertIn("Codec<::example::v1::Record>", header)
        self.assertIn("::xpp::Option<::example::types::Scalars> item", header)
        self.assertIn("::xpp::Vec<::example::types::Scalars> history", header)
        self.assertIn("::xpp::Option<bool> ready", header)
        self.assertIn("::xpp::Option<::std::int64_t> class_", header)
        self.assertIn("using Metadata =", header)
        self.assertIn("out.packed(34u, value.changes", header)
        self.assertIn("out.field(41u, value.sizes", header)
        self.assertIn("case 42u:", header)
        self.generate("types.proto", "messages.proto")
        self.assertEqual((self.root / "messages.xpp.h").read_text(), header)
        types = (self.root / "types.xpp.h").read_text()
        self.assertIn("::xpp::String user_id", types)
        self.assertIn("enum class State", types)

    def test_package_free_and_forward_references(self):
        self.schema(
            "model/echo.proto",
            "message Request { Reply next = 1; } message Reply { bytes opaqueData = 2; }",
        )
        self.generate("model/echo.proto")
        header = (self.root / "model/echo.xpp.h").read_text()
        self.assertLess(header.index("struct Reply {"), header.index("struct Request {"))
        self.assertIn("::xpp::Bytes opaque_data", header)
        self.assertIn("Codec<::Request>", header)

    def test_import_root_and_distinct_guards(self):
        self.schema("common.proto", "package shared; message Info {}")
        self.schema("api/common.proto", "package api; message Local {} service LocalAPI {}")
        self.schema("api_common.proto", "package other; message Item {} service OtherAPI {}")
        self.schema("api/main.proto", 'package api; import "common.proto"; '
                    'message Event { shared.Info info = 1; } service Events {}')
        self.generate("common.proto", "api/common.proto", "api_common.proto", "api/main.proto")
        self.assertIn("#include <api/main.xpp.h>", (self.root / "api/main.grpc.h").read_text())
        self.check_cpp("""
            #include <api/main.grpc.h>
            #include <api/common.grpc.h>
            #include <api_common.grpc.h>
            api::Event event;
            api::Local local_message;
            other::Item other_message;
            api::LocalAPI local;
            other::OtherAPI other_api;
        """)

        # Separate invocations also work on case-insensitive filesystems.
        guards = set()
        for stem in ("case", "Case"):
            self.schema(stem + ".proto", "message M {} service S {}")
            self.generate(stem + ".proto")
            for suffix in (".xpp.h", ".grpc.h"):
                lines = (self.root / (stem + suffix)).read_text().splitlines()
                guards.add(next(line for line in lines if line.startswith("#ifndef ")))
        self.assertEqual(len(guards), 4)

    def test_binding_names(self):
        methods = ["Connect", "Method", "Policy", "Router", "MaxMessageSize", "Origin", "Handler"]
        message = ".Handler.Origin.Method"
        rpcs = "".join(f"rpc {name}({message}) returns ({message});" for name in methods)
        self.schema("names.proto", """
            package Handler.Origin;
            enum Status { NULL = 0; EOF = 1; }
            message Method { int32 errno = 1; Status status = 2; bool handler = 3; }
        """ + f"service Handler {{ {rpcs} }}")
        self.generate("names.proto")
        header = (self.root / "names.grpc.h").read_text()
        for name in methods:
            self.assertEqual(header.count(f'"/Handler.Origin.Handler/{name}"'), 2)
        self.check_cpp("""
            #include <names.grpc.h>
            namespace api = Handler::Origin;
            void use(api::HandlerClient &client) {
              api::Method input(0, api::Status::NULL_, false);
              input.errno_ = 1;
              input.status = api::Status::EOF_;
              input.handler = true;
              client.connect_(input);
              api::HandlerClient::connect("http://localhost");
              auto echo = [](api::Method m) { return m; };
              api::Handler service;
              service.connect_(echo).method_(echo).policy_(echo).router_(echo)
                  .max_message_size_(echo).origin(echo).handler(echo);
              service.router();
            }
        """)

    def test_type_collisions_across_imports(self):
        self.schema("model.proto", "package p; message StoreClient {} message Book {message Id {}}")
        for symbol, body in [
            ("StoreClient", "service Store {rpc Get(StoreClient) returns(StoreClient);}"),
            ("Book_Id", "message Book_Id {Book.Id id = 1;}"),
        ]:
            with self.subTest(symbol=symbol):
                self.schema("api.proto", 'package p; import "model.proto"; ' + body)
                error = self.generate("api.proto", success=False)
                self.assertIn(symbol, error)
                self.assertIn("model.proto", error)
                self.assertIn("api.proto", error)
                self.assertFalse((self.root / "api.xpp.h").exists())

    def test_imported_custom_option_diagnostic(self):
        self.schema("options.proto", 'import "google/protobuf/descriptor.proto"; '
                    'extend google.protobuf.FieldOptions { string note = 51337; }')
        self.schema("api.proto", 'import "options.proto"; message M { string s = 1 [(note)="x"]; }')
        error = self.generate("api.proto", success=False)
        self.assertIn("options.proto", error)
        self.assertIn("custom options", error)
        self.assertIn("note", error)
        self.assertFalse((self.root / "api.xpp.h").exists())

    def test_collections_interop(self):
        schemas = ["types.proto", "collections.proto"]
        self.generate(*schemas)
        subprocess.run(["protoc", f"-I{SCHEMAS}", f"--python_out={self.root}", *schemas],
                       check=True)
        sys.path.insert(0, str(self.root))
        try:
            from collections_pb2 import Collections
        finally:
            sys.path.pop(0)

        # Link the two C sources used by the assertion handler without requiring
        # a preconfigured build or pulling in an HTTP or TLS backend.
        objects = []
        for source in ("log", "backtrace"):
            obj = self.root / (source + ".o")
            subprocess.run([os.environ.get("CC", "cc"), "-std=c99", f"-I{REPO}/libx", "-c",
                            REPO / f"libx/x/base/{source}.c", "-o", obj], check=True)
            objects.append(obj)
        caller = self.root / "collections_test"
        subprocess.run([os.environ.get("CXX", "c++"), "-std=c++11", "-fno-exceptions",
                        "-pedantic-errors", f"-I{self.root}", f"-I{REPO}/libxpp", f"-I{REPO}/libx",
                        SCHEMAS / "collections_test.cpp", *objects, "-o", caller], check=True)

        encoded = subprocess.check_output([caller, "encode"])
        expected = Collections(delta=0, enabled=False, counts={"a": 2}, flags={False: b""})
        expected.items[-2].SetInParent()
        expected.states[2**64 - 1] = -1
        self.assertEqual(Collections.FromString(encoded), expected)

        def roundtrip(wire, exact=False):
            expected = Collections.FromString(wire)
            expected.DiscardUnknownFields()
            actual = subprocess.check_output([caller], input=wire)
            self.assertEqual(Collections.FromString(actual), expected)
            # Map ordering can differ. Equal sizes also catch duplicated keys
            # that a second protobuf parse would otherwise silently discard.
            self.assertEqual(len(actual), expected.ByteSize())
            if exact:
                self.assertEqual(actual, expected.SerializeToString())
            return actual

        for payload in [
            "", "4800", "2800", "3200", "58006000", "48012800",  # Explicit defaults.
            "3a0208013a021002", "3a02080142021002", "3a02080148003a021002",
            "0a00", "0a020a00", "0a021001", "1200", "12081202080112021002",
            "120608021202080112020802",  # A later entry replaces the entire message.
            "0a021805", "0a020801",  # Unknown entry fields, including mismatched wire types.
            "720e0a0508011201610a050801120162",  # Duplicate key inside a repeated Bucket.
            "7a10120e0a0508011201610a050801120162",  # The same inside a map value.
        ]:
            with self.subTest(payload=payload):
                roundtrip(bytes.fromhex(payload), exact=True)

        a = Collections(counts={"a": 1}).SerializeToString()
        b = Collections(counts={"b": 2}).SerializeToString()
        last = Collections(counts={"a": 3}).SerializeToString()
        self.assertEqual(roundtrip(a + b + last), b + last)

        first = Collections(counts={"a": 1, "b": 2})
        first.items[-5].userID = "a\0b"
        first.states[0] = 1234
        first.flags[True] = b"\0\xff"
        first.bucket.labels[1] = "one"
        first.current.labels[1] = "one"
        first.history.add().labels[1] = "one"
        first.buckets["x"].labels[1] = "one"
        roundtrip(first.SerializeToString() * 2)
        roundtrip(Collections(delta=-123).SerializeToString())
        # Each fragment merges into one singular submessage. Exercise both
        # the large index buffer and repeated keys across fragment boundaries.
        parts = []
        for i in range(4096):
            item = Collections()
            item.current.labels[(i * 73) % 2048] = str(i)
            parts.append(item.SerializeToString())
        roundtrip(b"".join(parts))
        for payload in ["0a010a", "1203120208", "3201ff", "3a0108"]:
            result = subprocess.run([caller], input=bytes.fromhex(payload))
            self.assertEqual(result.returncode, 2)

    def test_diagnostics(self):
        unsupported = [
            ("recursive", "message A { B b = 1; } message B { repeated A a = 1; }"),
            ("recursive", "message M { map<string, M> children = 1; }"),
            ("recursive", "message Node { oneof data { Node child = 1; } }"),
            ("reserved", "message namespace {}"),
            ("Order_History", "message Order {message History {}} service Order_History {}"),
            ("conflicting C++ method", "message M {} service S {rpc GetURL(M) returns (M);"
                                       "rpc GetUrl(M) returns (M);}"),
        ]
        for diagnostic, schema in unsupported:
            with self.subTest(schema=schema):
                self.schema("bad.proto", schema)
                error = self.generate("types.proto", "bad.proto", success=False)
                self.assertIn("bad.proto", error)
                self.assertIn(diagnostic, error)
                self.assertNotIn("Traceback", error)
                self.assertFalse((self.root / "types.xpp.h").exists())
                self.assertFalse((self.root / "bad.xpp.h").exists())

    def test_proto2_diagnostic(self):
        (self.root / "old.proto").write_text('syntax = "proto2"; message Old {}')
        self.assertIn("proto3", self.generate("old.proto", success=False))


if __name__ == "__main__":
    unittest.main()

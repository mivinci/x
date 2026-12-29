// Copyright 2026 The libx++ Authors. All rights reserved.
// Use of this source code is governed by a MIT license that can be
// found in the LICENSE file.

fn main() -> std::io::Result<()> {
    println!("cargo:rerun-if-changed=../echo.proto");
    println!("cargo:rerun-if-env-changed=PROTOC");
    tonic_prost_build::configure()
        .build_client(false)
        .bytes(".echo.Packet.data")
        .compile_protos(&["../echo.proto"], &[".."])
}

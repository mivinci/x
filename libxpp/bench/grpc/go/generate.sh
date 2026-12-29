#!/bin/sh
# Copyright 2026 The libx++ Authors. All rights reserved.
# Use of this source code is governed by a MIT license that can be
# found in the LICENSE file.

set -eu
cd "$(dirname "$0")"
mkdir -p echo
protoc -I.. --go_out=paths=source_relative:echo \
  --go-grpc_out=paths=source_relative:echo ../echo.proto

/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XQUIC_TEST_CERT_H
#define XQUIC_TEST_CERT_H

#include <unistd.h>

#include <cstdio>
#include <cstdlib>

namespace quic_test {

struct Certificate {
  char dir[64]  = "/tmp/xquic-cert-XXXXXX";
  char cert[96] = {};
  char key[96]  = {};

  Certificate()                               = default;
  Certificate(const Certificate &)            = delete;
  Certificate &operator=(const Certificate &) = delete;

  bool create() {
    if (!mkdtemp(dir)) return false;
    std::snprintf(cert, sizeof(cert), "%s/cert.pem", dir);
    std::snprintf(key, sizeof(key), "%s/key.pem", dir);
    char command[768];
    std::snprintf(command, sizeof(command),
                  "openssl req -x509 -newkey rsa:2048 -nodes -days 1 -subj /CN=localhost "
                  "-addext subjectAltName=DNS:localhost,IP:127.0.0.1,IP:::1 "
                  "-keyout %s -out %s 2>/dev/null",
                  key, cert);
    return std::system(command) == 0;
  }

  ~Certificate() {
    if (cert[0]) unlink(cert);
    if (key[0]) unlink(key);
    if (dir[0]) rmdir(dir);
  }
};

} // namespace quic_test

#endif /* XQUIC_TEST_CERT_H */

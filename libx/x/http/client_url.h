/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XHTTP_CLIENT_URL_H
#define XHTTP_CLIENT_URL_H

#include <stdint.h>

#include <x/base/base.h>

XDEF_STRUCT(xHttpUrl_) {
  char    *host;      /* Lowercase, unbracketed. Owns the backing allocation. */
  char    *authority; /* Includes brackets and any non-default port. */
  char    *effective; /* Absolute form, with path pointing into its suffix. */
  char    *path;      /* Origin form with query, without fragment. */
  uint16_t port;
  int      secure;
};

XCAPI_LOCAL(int) xHttpUrlParse(xHttpUrl_ *out, const char *url);
XCAPI_LOCAL(int) xHttpUrlParseForward(xHttpUrl_ *out, const char *url);
XCAPI_LOCAL(int)
xHttpUrlResolve(xHttpUrl_ *out, const xHttpUrl_ *base, const char *location, size_t len);
XCAPI_LOCAL(void) xHttpUrlFree(xHttpUrl_ *url);

#endif /* XHTTP_CLIENT_URL_H */

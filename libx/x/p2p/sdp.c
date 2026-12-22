/*
 * Copyright 2025 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * sdp.c - SDP encoding / decoding for ICE (RFC 4566)
 */

#include "sdp.h"

#include <arpa/inet.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct sdp_token {
  const char *start;
  size_t      len;
} sdp_token;

static bool sdp_next_token(const char **cursor, sdp_token *token) {
  const char *p = *cursor;
  while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') {
    p++;
  }
  if (*p == '\0') {
    *cursor = p;
    return false;
  }

  token->start = p;
  while (*p && *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n') {
    p++;
  }
  token->len = (size_t)(p - token->start);
  *cursor    = p;
  return true;
}

static bool sdp_token_equals(const sdp_token *token, const char *value) {
  size_t len = strlen(value);
  return token->len == len && memcmp(token->start, value, len) == 0;
}

static bool sdp_token_case_equals(const sdp_token *token, const char *value) {
  size_t len = strlen(value);
  if (token->len != len) return false;

  for (size_t i = 0; i < len; i++) {
    unsigned char a = (unsigned char)token->start[i];
    unsigned char b = (unsigned char)value[i];
    if (a >= 'a' && a <= 'z') a = (unsigned char)(a - 'a' + 'A');
    if (b >= 'a' && b <= 'z') b = (unsigned char)(b - 'a' + 'A');
    if (a != b) return false;
  }
  return true;
}

static bool sdp_copy_token(char *dst, size_t dst_size, const sdp_token *token) {
  if (!dst || dst_size == 0 || !token || token->len == 0 || token->len >= dst_size) {
    return false;
  }
  memcpy(dst, token->start, token->len);
  dst[token->len] = '\0';
  return true;
}

static bool sdp_parse_u64_n(const char *value, size_t len, uint64_t *out) {
  uint64_t parsed = 0;
  if (!value || !out || len == 0) return false;

  for (size_t i = 0; i < len; i++) {
    unsigned char c = (unsigned char)value[i];
    if (c < '0' || c > '9') return false;
    uint64_t digit = (uint64_t)(c - '0');
    if (parsed > (UINT64_MAX - digit) / 10) return false;
    parsed = parsed * 10 + digit;
  }

  *out = parsed;
  return true;
}

static bool sdp_parse_u64(const char *value, uint64_t *out) {
  if (!value) return false;
  return sdp_parse_u64_n(value, strlen(value), out);
}

/* ───────────────────── Candidate Line ───────────────────── */

int xIceSdpEncodeCandidate(const xIceCandidate *cand, char *out, size_t cap) {
  if (!cand || !out) return -1;

  char addr_str[INET6_ADDRSTRLEN];
  if (!xSockaddrIP((const struct sockaddr *)&cand->addr, addr_str, sizeof(addr_str))) {
    return -1;
  }
  uint16_t    port     = xSockaddrPort((const struct sockaddr *)&cand->addr);
  const char *type_str = xIceCandidateTypeStr(cand->type);

  int written;
  if (cand->type == xIceCandidateType_Srflx || cand->type == xIceCandidateType_Prflx ||
      cand->type == xIceCandidateType_Relay) {
    char     raddr_str[INET6_ADDRSTRLEN];
    uint16_t rport = 0;
    if (cand->rel_addr.ss_family != 0) {
      if (!xSockaddrIP((const struct sockaddr *)&cand->rel_addr, raddr_str, sizeof(raddr_str))) {
        return -1;
      }
      rport = xSockaddrPort((const struct sockaddr *)&cand->rel_addr);
    } else {
      const char *unspecified = cand->addr.ss_family == AF_INET6 ? "::" : "0.0.0.0";
      snprintf(raddr_str, sizeof(raddr_str), "%s", unspecified);
    }
    written = snprintf(out, cap, "a=candidate:%s %d UDP %u %s %u typ %s raddr %s rport %u\r\n",
                       cand->foundation, cand->component_id, cand->priority, addr_str, port,
                       type_str, raddr_str, rport);
  } else {
    written = snprintf(out, cap, "a=candidate:%s %d UDP %u %s %u typ %s\r\n", cand->foundation,
                       cand->component_id, cand->priority, addr_str, port, type_str);
  }

  if (written < 0 || (size_t)written >= cap) return -1;
  return written;
}

xErrno xIceSdpDecodeCandidate(const char *line, xIceCandidate *cand) {
  if (!line || !cand) return xErrno_InvalidArg;

  memset(cand, 0, sizeof(*cand));

  /* Skip "a=candidate:" prefix if present */
  const char *p = line;
  while (*p == ' ' || *p == '\t') {
    p++;
  }
  if (strncmp(p, "a=candidate:", 12) == 0) {
    p += 12;
  } else if (strncmp(p, "candidate:", 10) == 0) {
    p += 10;
  }

  sdp_token foundation;
  sdp_token component;
  sdp_token transport;
  sdp_token priority;
  sdp_token address;
  sdp_token port;
  sdp_token typ;
  sdp_token type;
  if (!sdp_next_token(&p, &foundation) || !sdp_next_token(&p, &component) ||
      !sdp_next_token(&p, &transport) || !sdp_next_token(&p, &priority) ||
      !sdp_next_token(&p, &address) || !sdp_next_token(&p, &port) || !sdp_next_token(&p, &typ) ||
      !sdp_next_token(&p, &type)) {
    return xErrno_InvalidArg;
  }

  if (!sdp_copy_token(cand->foundation, sizeof(cand->foundation), &foundation)) {
    return xErrno_InvalidArg;
  }

  uint64_t value = 0;
  if (!sdp_parse_u64_n(component.start, component.len, &value) || value < 1 || value > 256) {
    return xErrno_InvalidArg;
  }
  cand->component_id = (int)value;

  if (!sdp_token_case_equals(&transport, "UDP")) {
    return xErrno_InvalidArg;
  }
  cand->transport = 0;

  if (!sdp_parse_u64_n(priority.start, priority.len, &value) || value > UINT32_MAX) {
    return xErrno_InvalidArg;
  }
  cand->priority = (uint32_t)value;

  char addr_str[INET6_ADDRSTRLEN];
  if (!sdp_copy_token(addr_str, sizeof(addr_str), &address)) {
    return xErrno_InvalidArg;
  }
  struct sockaddr_in  *a4 = (struct sockaddr_in *)&cand->addr;
  struct sockaddr_in6 *a6 = (struct sockaddr_in6 *)&cand->addr;
  if (inet_pton(AF_INET, addr_str, &a4->sin_addr) == 1) {
    a4->sin_family = AF_INET;
  } else if (inet_pton(AF_INET6, addr_str, &a6->sin6_addr) == 1) {
    a6->sin6_family = AF_INET6;
  } else {
    return xErrno_InvalidArg;
  }

  if (!sdp_parse_u64_n(port.start, port.len, &value) || value > UINT16_MAX) {
    return xErrno_InvalidArg;
  }
  if (cand->addr.ss_family == AF_INET) {
    a4->sin_port = htons((uint16_t)value);
  } else {
    a6->sin6_port = htons((uint16_t)value);
  }

  if (!sdp_token_equals(&typ, "typ")) {
    return xErrno_InvalidArg;
  }
  char type_str[16] = {0};
  if (!sdp_copy_token(type_str, sizeof(type_str), &type) ||
      xIceCandidateTypeFromStr(type_str, &cand->type) != xErrno_Ok) {
    return xErrno_InvalidArg;
  }

  bool      has_raddr = false;
  bool      has_rport = false;
  uint16_t  rport     = 0;
  sdp_token name;
  while (sdp_next_token(&p, &name)) {
    sdp_token extension_value;
    if (!sdp_next_token(&p, &extension_value)) {
      return xErrno_InvalidArg;
    }

    if (sdp_token_equals(&name, "raddr")) {
      char raddr_str[INET6_ADDRSTRLEN];
      if (!sdp_copy_token(raddr_str, sizeof(raddr_str), &extension_value)) {
        return xErrno_InvalidArg;
      }

      struct sockaddr_storage related;
      memset(&related, 0, sizeof(related));
      struct sockaddr_in  *r4 = (struct sockaddr_in *)&related;
      struct sockaddr_in6 *r6 = (struct sockaddr_in6 *)&related;
      if (inet_pton(AF_INET, raddr_str, &r4->sin_addr) == 1) {
        r4->sin_family = AF_INET;
        cand->rel_addr = related;
        has_raddr      = true;
      } else if (inet_pton(AF_INET6, raddr_str, &r6->sin6_addr) == 1) {
        r6->sin6_family = AF_INET6;
        cand->rel_addr  = related;
        has_raddr       = true;
      } else {
        return xErrno_InvalidArg;
      }
    } else if (sdp_token_equals(&name, "rport")) {
      if (!sdp_parse_u64_n(extension_value.start, extension_value.len, &value) ||
          value > UINT16_MAX) {
        return xErrno_InvalidArg;
      }
      rport     = (uint16_t)value;
      has_rport = true;
    }
  }

  if (has_rport) {
    if (!has_raddr) return xErrno_InvalidArg;
    if (cand->rel_addr.ss_family == AF_INET) {
      ((struct sockaddr_in *)&cand->rel_addr)->sin_port = htons(rport);
    } else {
      ((struct sockaddr_in6 *)&cand->rel_addr)->sin6_port = htons(rport);
    }
  }

  return xErrno_Ok;
}

static bool sdp_is_application_media(const char *line) {
  if (strncmp(line, "m=", 2) != 0) return false;
  const char *media = line + 2;
  if (strncmp(media, "application", 11) != 0) return false;
  return media[11] == '\0' || media[11] == ' ' || media[11] == '\t';
}

static bool sdp_has_option_token(const char *value, const char *token) {
  size_t      token_len = strlen(token);
  const char *p         = value;

  while (*p) {
    while (*p == ' ' || *p == '\t') {
      p++;
    }
    const char *start = p;
    while (*p && *p != ' ' && *p != '\t') {
      p++;
    }
    if ((size_t)(p - start) == token_len && strncmp(start, token, token_len) == 0) {
      return true;
    }
  }
  return false;
}

static bool sdp_copy_value(char *dst, size_t dst_size, const char *value) {
  if (!dst || !value || dst_size == 0) return false;
  size_t len = strlen(value);
  if (len >= dst_size) return false;
  memcpy(dst, value, len + 1);
  return true;
}

/* ───────────────────── Full SDP ───────────────────── */

int xIceSdpEncode(const char *ufrag, const char *pwd, const xIceCandidate *candidates,
                  int cand_count, bool trickle, char *out, size_t out_cap) {
  if (!ufrag || !pwd || !out) return -1;

  int pos = 0;
  int n;

  /* Session-level lines */
  n = snprintf(out + pos, out_cap - pos,
               "v=0\r\n"
               "o=- 0 0 IN IP4 0.0.0.0\r\n"
               "s=-\r\n"
               "t=0 0\r\n"
               "m=application 9 UDP/ICE 0\r\n"
               "c=IN IP4 0.0.0.0\r\n"
               "a=ice-ufrag:%s\r\n"
               "a=ice-pwd:%s\r\n",
               ufrag, pwd);
  if (n < 0 || pos + n >= (int)out_cap) return -1;
  pos += n;

  if (trickle) {
    n = snprintf(out + pos, out_cap - pos, "a=ice-options:trickle\r\n");
    if (n < 0 || pos + n >= (int)out_cap) return -1;
    pos += n;
  }

  /* Candidate lines */
  for (int i = 0; i < cand_count; i++) {
    n = xIceSdpEncodeCandidate(&candidates[i], out + pos, out_cap - pos);
    if (n < 0) return -1;
    pos += n;
  }

  return pos;
}

/* ───────────────────── WebRTC SDP Encoding ───────────────────── */

static const char *setup_to_str(xIceSdpSetup setup) {
  switch (setup) {
  case xIceSdpSetup_Active:
    return "active";
  case xIceSdpSetup_Passive:
    return "passive";
  case xIceSdpSetup_Actpass:
    return "actpass";
  default:
    return "actpass";
  }
}

int xIceSdpEncodeWebRTC(const char *ufrag, const char *pwd, const xIceCandidate *candidates,
                        int cand_count, bool trickle, const char *fingerprint, xIceSdpSetup setup,
                        const char *mid, uint16_t sctp_port, char *out, size_t out_cap) {
  if (!ufrag || !pwd || !fingerprint || !mid || !out) return -1;

  int pos = 0;
  int n;

  /* Session-level lines */
  n = snprintf(out + pos, out_cap - pos,
               "v=0\r\n"
               "o=- 0 0 IN IP4 0.0.0.0\r\n"
               "s=-\r\n"
               "t=0 0\r\n"
               "a=group:BUNDLE %s\r\n",
               mid);
  if (n < 0 || pos + n >= (int)out_cap) return -1;
  pos += n;

  /* Media-level lines */
  n = snprintf(out + pos, out_cap - pos,
               "m=application 9 UDP/DTLS/SCTP webrtc-datachannel\r\n"
               "c=IN IP4 0.0.0.0\r\n"
               "a=mid:%s\r\n"
               "a=ice-ufrag:%s\r\n"
               "a=ice-pwd:%s\r\n"
               "a=fingerprint:%s\r\n"
               "a=setup:%s\r\n"
               "a=sctp-port:%u\r\n"
               "a=max-message-size:65536\r\n"
               "%s",
               mid, ufrag, pwd, fingerprint, setup_to_str(setup), sctp_port,
               trickle ? "a=ice-options:trickle\r\n" : "");
  if (n < 0 || pos + n >= (int)out_cap) return -1;
  pos += n;

  /* Candidate lines */
  for (int i = 0; i < cand_count; i++) {
    n = xIceSdpEncodeCandidate(&candidates[i], out + pos, out_cap - pos);
    if (n < 0) return -1;
    pos += n;
  }

  return pos;
}

/* ───────────────────── SDP Decoding ───────────────────── */

xErrno xIceSdpDecode(const char *sdp_str, size_t sdp_len, xIceSdp *out) {
  if (!sdp_str || !out || sdp_len == SIZE_MAX) return xErrno_InvalidArg;

  memset(out, 0, sizeof(*out));
  if (memchr(sdp_str, '\0', sdp_len) != NULL) return xErrno_InvalidArg;

  /* Work with a null-terminated copy */
  char *buf = (char *)malloc(sdp_len + 1);
  if (!buf) return xErrno_NoMemory;
  memcpy(buf, sdp_str, sdp_len);
  buf[sdp_len] = '\0';

  bool got_ufrag            = false;
  bool got_pwd              = false;
  bool got_setup            = false;
  bool bad_media_setup      = false;
  bool got_sctp_port        = false;
  bool has_max_message_size = false;
  bool saw_media            = false;
  bool target_media         = false;
  bool have_target_media    = false;

  size_t pos = 0;
  while (pos < sdp_len) {
    size_t start = pos;
    while (pos < sdp_len && buf[pos] != '\n') {
      pos++;
    }
    size_t end = pos;
    if (pos < sdp_len && buf[pos] == '\n') pos++;
    while (end > start && (buf[end - 1] == '\r' || buf[end - 1] == ' ' || buf[end - 1] == '\t')) {
      end--;
    }
    buf[end] = '\0';

    const char *line = buf + start;
    if (line[0] == '\0') continue;

    if (strncmp(line, "m=", 2) == 0) {
      saw_media = true;
      if (!have_target_media && sdp_is_application_media(line)) {
        have_target_media = true;
        target_media      = true;
        if (strstr(line, "UDP/DTLS/SCTP") || strstr(line, "webrtc-datachannel")) {
          out->is_webrtc = true;
        }
      } else {
        target_media = false;
      }
      continue;
    }

    if (saw_media && !target_media) continue;

    if (strncmp(line, "a=ice-ufrag:", 12) == 0) {
      const char *value = line + 12;
      if (*value && sdp_copy_value(out->ice_ufrag, sizeof(out->ice_ufrag), value)) {
        got_ufrag = true;
      } else if (*value) {
        free(buf);
        return xErrno_InvalidArg;
      }
    } else if (strncmp(line, "a=ice-pwd:", 10) == 0) {
      const char *value = line + 10;
      if (*value && sdp_copy_value(out->ice_pwd, sizeof(out->ice_pwd), value)) {
        got_pwd = true;
      } else if (*value) {
        free(buf);
        return xErrno_InvalidArg;
      }
    } else if (strncmp(line, "a=ice-options:", 14) == 0) {
      if (sdp_has_option_token(line + 14, "trickle")) out->trickle = true;
    } else if (strcmp(line, "a=end-of-candidates") == 0) {
      out->end_of_candidates = true;
    } else if (strncmp(line, "a=candidate:", 12) == 0) {
      if (out->candidate_count < XICE_MAX_CANDIDATES) {
        xIceCandidate cand;
        if (xIceSdpDecodeCandidate(line, &cand) == xErrno_Ok) {
          out->candidates[out->candidate_count++] = cand;
        }
      }
    } else if (strncmp(line, "a=fingerprint:", 14) == 0) {
      if (!sdp_copy_value(out->fingerprint, sizeof(out->fingerprint), line + 14)) {
        free(buf);
        return xErrno_InvalidArg;
      }
    } else if (strncmp(line, "a=setup:", 8) == 0) {
      const char *value = line + 8;
      if (strcmp(value, "active") == 0) {
        out->setup = xIceSdpSetup_Active;
        got_setup  = true;
        if (target_media) bad_media_setup = false;
      } else if (strcmp(value, "passive") == 0) {
        out->setup = xIceSdpSetup_Passive;
        got_setup  = true;
        if (target_media) bad_media_setup = false;
      } else if (strcmp(value, "actpass") == 0) {
        out->setup = xIceSdpSetup_Actpass;
        got_setup  = true;
        if (target_media) bad_media_setup = false;
      } else {
        if (target_media) bad_media_setup = true;
      }
    } else if (target_media && strncmp(line, "a=mid:", 6) == 0) {
      if (!sdp_copy_value(out->mid, sizeof(out->mid), line + 6)) {
        free(buf);
        return xErrno_InvalidArg;
      }
    } else if (target_media && strncmp(line, "a=sctp-port:", 12) == 0) {
      uint64_t port = 0;
      if (!sdp_parse_u64(line + 12, &port) || port > 65535) {
        free(buf);
        return xErrno_InvalidArg;
      }
      out->sctp_port = (uint16_t)port;
      got_sctp_port  = true;
    } else if (target_media && strncmp(line, "a=max-message-size:", 19) == 0) {
      uint64_t limit = 0;
      if (!sdp_parse_u64(line + 19, &limit)) {
        free(buf);
        return xErrno_InvalidArg;
      }
      out->max_message_size = limit;
      has_max_message_size  = true;
    }
  }

  free(buf);

  if (!got_ufrag || !got_pwd) {
    return xErrno_InvalidArg;
  }

  if (!has_max_message_size) {
    out->max_message_size = 65536;
  }

  /* WebRTC data-channel SDP requires DTLS/SCTP parameters. */
  if (out->is_webrtc && (out->fingerprint[0] == '\0' || !got_setup || bad_media_setup ||
                         !got_sctp_port || out->sctp_port == 0)) {
    return xErrno_InvalidArg;
  }

  return xErrno_Ok;
}

/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include "sdp_private.h"

#include <inttypes.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ice/candidate_private.h"

typedef struct {
  const char *data;
  size_t      len;
} SdpToken;

typedef struct {
  const char *data;
  size_t      size;
} SdpLine;

typedef struct {
  char  *data;
  size_t size;
  size_t capacity;
  xErrno error;
} SdpBuffer;

static unsigned char sdpUpper(unsigned char c) {
  return c >= 'a' && c <= 'z' ? (unsigned char)(c - 'a' + 'A') : c;
}

static bool sdpAsciiSpace(unsigned char c) {
  return c == ' ' || c == '\t';
}

static bool sdpIsHex(unsigned char c) {
  return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

static bool sdpTokenNext(const char *data, size_t size, size_t *cursor, SdpToken *out) {
  size_t pos = *cursor;
  while (pos < size && sdpAsciiSpace((unsigned char)data[pos]))
    ++pos;
  if (pos == size) {
    *cursor = pos;
    return false;
  }
  size_t start = pos;
  while (pos < size && !sdpAsciiSpace((unsigned char)data[pos]))
    ++pos;
  out->data = data + start;
  out->len  = pos - start;
  *cursor   = pos;
  return true;
}

static bool sdpSliceEquals(const char *data, size_t len, const char *value) {
  size_t expected = strlen(value);
  return len == expected && memcmp(data, value, len) == 0;
}

static bool sdpSliceCaseEquals(const char *data, size_t len, const char *value) {
  size_t expected = strlen(value);
  if (len != expected) return false;
  for (size_t i = 0; i < len; ++i)
    if (sdpUpper((unsigned char)data[i]) != sdpUpper((unsigned char)value[i])) return false;
  return true;
}

static bool sdpTokenEquals(const SdpToken *token, const char *value) {
  return sdpSliceEquals(token->data, token->len, value);
}

static bool sdpTokenCaseEquals(const SdpToken *token, const char *value) {
  return sdpSliceCaseEquals(token->data, token->len, value);
}

static bool sdpParseUnsigned(const char *data, size_t len, uint64_t *out) {
  if (!data || !len || !out) return false;
  uint64_t value = 0;
  for (size_t i = 0; i < len; ++i) {
    unsigned char c = (unsigned char)data[i];
    if (c < '0' || c > '9') return false;
    uint64_t digit = (uint64_t)(c - '0');
    if (value > (UINT64_MAX - digit) / 10) return false;
    value = value * 10 + digit;
  }
  *out = value;
  return true;
}

static bool sdpParseUnsignedToken(const SdpToken *token, uint64_t *out) {
  return token && sdpParseUnsigned(token->data, token->len, out);
}

static bool sdpIsIceChar(unsigned char c) {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '+' ||
         c == '/';
}

static bool sdpIceStringValid(const char *value, size_t minimum, size_t maximum) {
  for (size_t i = 0; i <= maximum; ++i) {
    if (!value[i]) return i >= minimum;
    if (!sdpIsIceChar((unsigned char)value[i])) return false;
  }
  return false;
}

static bool sdpTlsIdValid(const char *value) {
  for (size_t i = 0; i <= XRTC_SDP_TLS_ID_MAX; ++i) {
    unsigned char c = (unsigned char)value[i];
    if (!c) return i >= XRTC_SDP_TLS_ID_MIN;
    if (!sdpIsIceChar(c) && c != '-' && c != '_') return false;
  }
  return false;
}

static bool sdpMidStringValid(const char *value) {
  if (!value) return false;
  size_t size = 0;
  while (size <= XRTC_SDP_MID_MAX && value[size]) {
    unsigned char c = (unsigned char)value[size];
    if (c < 0x21 || c > 0x7e) return false;
    ++size;
  }
  return size > 0 && size <= XRTC_SDP_MID_MAX && value[size] == '\0';
}

static bool sdpLooksLikeHostname(const char *data, size_t size) {
  if (!data || !size || size > 253 || memchr(data, ':', size)) return false;
  bool   alpha       = false;
  bool   label_start = true;
  size_t label       = 0;
  for (size_t i = 0; i < size; ++i) {
    unsigned char c = (unsigned char)data[i];
    if (c == '.') {
      if (!label || data[i - 1] == '-') return false;
      label       = 0;
      label_start = true;
      continue;
    }
    if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')) alpha = true;
    if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-'))
      return false;
    if (c == '-' && label_start) return false;
    label_start = false;
    if (++label > 63) return false;
  }
  return alpha && data[size - 1] != '-';
}

static bool sdpCopyText(char *out, size_t capacity, const char *data, size_t size) {
  if (!out || !capacity || !data || size + 1 > capacity) return false;
  memcpy(out, data, size);
  out[size] = '\0';
  return true;
}

static bool sdpParseIPv4(const char *data, size_t size, uint8_t out[4]) {
  if (!data || !size || !out) return false;
  size_t pos = 0;
  for (size_t part = 0; part < 4; ++part) {
    if (pos >= size) return false;
    unsigned value  = 0;
    size_t   digits = 0;
    while (pos < size && data[pos] != '.') {
      unsigned char c = (unsigned char)data[pos++];
      if (c < '0' || c > '9' || ++digits > 3) return false;
      if (digits > 1 && data[pos - digits] == '0') return false;
      value = value * 10 + (unsigned)(c - '0');
      if (value > 255) return false;
    }
    if (!digits) return false;
    out[part] = (uint8_t)value;
    if (part != 3 && (pos >= size || data[pos] != '.')) return false;
    if (part != 3) ++pos;
  }
  return pos == size;
}

static bool sdpParseIPv6(const char *data, size_t size, uint8_t out[16]) {
  if (!data || !size || !out) return false;
  uint16_t words[8] = {0};
  size_t   count    = 0;
  size_t   gap      = SIZE_MAX;
  size_t   cursor   = 0;
  if (data[0] == ':') {
    if (size < 2 || data[1] != ':') return false;
    gap    = 0;
    cursor = 2;
  }
  while (cursor < size) {
    // A dotted IPv4 tail occupies the final two 16-bit words.
    if (!memchr(data + cursor, ':', size - cursor) && memchr(data + cursor, '.', size - cursor)) {
      uint8_t ip[4];
      if (count > 6 || !sdpParseIPv4(data + cursor, size - cursor, ip)) return false;
      words[count++] = (uint16_t)((ip[0] << 8) | ip[1]);
      words[count++] = (uint16_t)((ip[2] << 8) | ip[3]);
      break;
    }
    uint16_t word   = 0;
    size_t   digits = 0;
    while (cursor < size && data[cursor] != ':') {
      unsigned char c = (unsigned char)data[cursor++];
      if (!sdpIsHex(c) || ++digits > 4) return false;
      unsigned v = c <= '9' ? (unsigned)(c - '0') : (unsigned)((c | 32) - 'a' + 10);
      word       = (uint16_t)((word << 4) | v);
    }
    if (!digits || count >= 8) return false;
    words[count++] = word;
    if (cursor == size) break;
    ++cursor;
    if (cursor == size) return false;
    if (data[cursor] == ':') {
      if (gap != SIZE_MAX) return false;
      gap = count;
      ++cursor;
    }
  }
  if (gap != SIZE_MAX) {
    if (count >= 8) return false;
    size_t trailing = count - gap;
    for (size_t i = 0; i < trailing; ++i)
      words[7 - i] = words[count - 1 - i];
    for (size_t i = 0; i < 8 - count; ++i)
      words[gap + i] = 0;
  } else if (count != 8) {
    return false;
  }
  for (size_t i = 0; i < 8; ++i) {
    out[i * 2]     = (uint8_t)(words[i] >> 8);
    out[i * 2 + 1] = (uint8_t)words[i];
  }
  return true;
}

static bool sdpParseAddress(const char *data, size_t size, xRtcAddress *out) {
  if (!data || !size || !out || size >= 64) return false;
  *out                     = (xRtcAddress){0};
  const char *scope        = memchr(data, '%', size);
  size_t      address_size = scope ? (size_t)(scope - data) : size;
  if (scope) {
    uint64_t value      = 0;
    size_t   scope_size = size - address_size - 1;
    if (!scope_size || memchr(scope + 1, '%', scope_size) ||
        !sdpParseUnsigned(scope + 1, scope_size, &value) || !value || value > UINT32_MAX)
      return false;
    out->scope = (uint32_t)value;
  }
  if (memchr(data, ':', address_size)) {
    if (!sdpParseIPv6(data, address_size, out->ip)) return false;
    out->family = 6;
  } else {
    if (scope || !sdpParseIPv4(data, address_size, out->ip)) return false;
    out->family = 4;
  }
  return true;
}

static bool sdpValidPrivacyAddress(const xRtcAddress *address) {
  if (address->port != 0 && address->port != 9) return false;
  if (address->family == 4)
    return address->scope == 0 && address->ip[0] == 0 && address->ip[1] == 0 &&
           address->ip[2] == 0 && address->ip[3] == 0;
  if (address->family != 6 || address->scope) return false;
  static const uint8_t unspecified[16] = {0};
  return memcmp(address->ip, unspecified, 16) == 0;
}

static const char *sdpCandidateTypeName(xRtcIceCandidateType type) {
  switch (type) {
  case xRtcIceCandidateType_Host:
    return "host";
  case xRtcIceCandidateType_ServerReflexive:
    return "srflx";
  case xRtcIceCandidateType_PeerReflexive:
    return "prflx";
  case xRtcIceCandidateType_Relay:
    return "relay";
  default:
    return NULL;
  }
}

static bool sdpParseCandidateType(const SdpToken *token, xRtcIceCandidateType *type) {
  if (sdpTokenEquals(token, "host"))
    *type = xRtcIceCandidateType_Host;
  else if (sdpTokenEquals(token, "srflx"))
    *type = xRtcIceCandidateType_ServerReflexive;
  else if (sdpTokenEquals(token, "prflx"))
    *type = xRtcIceCandidateType_PeerReflexive;
  else if (sdpTokenEquals(token, "relay"))
    *type = xRtcIceCandidateType_Relay;
  else
    return false;
  return true;
}

static bool sdpCandidateValid(const xRtcSdpCandidate *candidate) {
  if (!candidate || candidate->component != 1 || !candidate->candidate.priority ||
      candidate->candidate.priority > INT32_MAX ||
      candidate->candidate.type < xRtcIceCandidateType_Host ||
      candidate->candidate.type > xRtcIceCandidateType_Relay ||
      !sdpIceStringValid(candidate->candidate.foundation, 1, XRTC_ICE_FOUNDATION_MAX) ||
      !iceValidAddress(&candidate->candidate.address))
    return false;
  if (sdpHasPortHints(candidate)) {
    const xRtcSdpPortHints *ports = &candidate->ports;
    const xRtcAddress      *base  = &candidate->candidate.address;
    if (candidate->candidate.type != xRtcIceCandidateType_ServerReflexive ||
        ports->predicted_count > XRTC_ICE_PREDICTED_PORTS_MAX)
      return false;
    for (uint8_t i = 0; i < ports->predicted_count; ++i)
      if (!iceValidPrediction(base, ports->predicted[i])) return false;
    if ((ports->birthday.count || ports->birthday.extended_limit) &&
        (!iceSameAddress(base, &ports->birthday.address) || !iceValidBirthday(&ports->birthday)))
      return false;
  }
  if (candidate->ufrag[0] && !sdpIceStringValid(candidate->ufrag, 4, XRTC_ICE_CREDENTIAL_MAX))
    return false;
  if (candidate->candidate.type == xRtcIceCandidateType_Host)
    return candidate->candidate.related.family == 0 && candidate->candidate.related.port == 0 &&
           candidate->candidate.related.scope == 0;
  const xRtcAddress *related = &candidate->candidate.related;
  return sdpValidPrivacyAddress(related) || iceValidAddress(related);
}

static bool sdpLineAttribute(const SdpLine *line, const char *name, const char **value,
                             size_t *value_size) {
  size_t prefix = strlen(name);
  if (!line || line->size < prefix + 3 || line->data[0] != 'a' || line->data[1] != '=' ||
      memcmp(line->data + 2, name, prefix) != 0 || line->data[2 + prefix] != ':')
    return false;
  *value      = line->data + 3 + prefix;
  *value_size = line->size - (3 + prefix);
  return true;
}

static bool sdpLineAttributeFlag(const SdpLine *line, const char *name) {
  size_t size = 2 + strlen(name);
  return line && line->size == size && memcmp(line->data, "a=", 2) == 0 &&
         memcmp(line->data + 2, name, size - 2) == 0;
}

static bool sdpSplitLine(const char *sdp, size_t size, size_t *cursor, SdpLine *line) {
  if (!sdp || !size || !cursor || !line || *cursor >= size) return false;
  size_t start = *cursor;
  size_t pos   = start;
  while (pos < size && sdp[pos] != '\n')
    ++pos;
  size_t end = pos;
  if (end > start && sdp[end - 1] == '\r') --end;
  if (pos < size) ++pos;
  *cursor    = pos;
  line->data = sdp + start;
  line->size = end - start;
  return true;
}

static bool sdpHasOptionToken(const char *data, size_t size, const char *wanted) {
  size_t   cursor = 0;
  SdpToken token;
  while (sdpTokenNext(data, size, &cursor, &token))
    if (sdpTokenEquals(&token, wanted)) return true;
  return false;
}

static xErrno sdpParseFingerprint(const char *data, size_t size, xRtcSdpFingerprint *out) {
  size_t   cursor = 0;
  SdpToken algorithm;
  SdpToken digest;
  if (!sdpTokenNext(data, size, &cursor, &algorithm) ||
      !sdpTokenNext(data, size, &cursor, &digest) || sdpTokenNext(data, size, &cursor, &algorithm))
    return xErrno_InvalidArg;
  if (!sdpTokenCaseEquals(&algorithm, "sha-256")) return xErrno_NotSupported;
  if (digest.len != XRTC_SDP_FINGERPRINT_SIZE * 3 - 1) return xErrno_InvalidArg;
  for (size_t i = 0; i < XRTC_SDP_FINGERPRINT_SIZE; ++i) {
    if (i && digest.data[i * 3 - 1] != ':') return xErrno_InvalidArg;
    if (!sdpIsHex((unsigned char)digest.data[i * 3]) ||
        !sdpIsHex((unsigned char)digest.data[i * 3 + 1]))
      return xErrno_InvalidArg;
    unsigned char high = (unsigned char)digest.data[i * 3];
    unsigned char low  = (unsigned char)digest.data[i * 3 + 1];
    unsigned      h    = high <= '9' ? high - '0' : (high | 32) - 'a' + 10;
    unsigned      l    = low <= '9' ? low - '0' : (low | 32) - 'a' + 10;
    out->digest[i]     = (uint8_t)((h << 4) | l);
  }
  return xErrno_Ok;
}

static bool sdpParsePorts(SdpToken token, uint16_t *ports, uint8_t *count, uint8_t limit) {
  if (*count) return false;
  size_t start = 0;
  for (size_t i = 0; i <= token.len; ++i) {
    if (i < token.len && token.data[i] != ',') continue;
    uint64_t port;
    if (*count == limit || !sdpParseUnsigned(token.data + start, i - start, &port) || !port ||
        port > UINT16_MAX)
      return false;
    ports[(*count)++] = (uint16_t)port;
    start             = i + 1;
  }
  return true;
}

static bool sdpParseBirthday(SdpToken token, xRtcSdpCandidate *candidate) {
  xRtcIceBirthday *offer = &candidate->ports.birthday;
  if (offer->count || token.len <= 7 || token.data[6] != '/') return false;
  offer->address = candidate->candidate.address;
  SdpToken value = {token.data + 7, token.len - 7};
  if (sdpSliceEquals(token.data, 6, "varies")) {
    offer->varies = true;
    return sdpParsePorts(value, offer->ports, &offer->count, XRTC_ICE_BIRTHDAY_INLINE_MAX);
  }
  uint64_t count;
  if (!sdpSliceEquals(token.data, 6, "stable") || !sdpParseUnsignedToken(&value, &count) ||
      !count || count > XRTC_ICE_BIRTHDAY_INLINE_MAX)
    return false;
  offer->count = (uint8_t)count;
  return true;
}

static xErrno sdpParseCandidate(const char *data, size_t size, xRtcSdpCandidate *out) {
  if (!data || !size || size > XRTC_SDP_CANDIDATE_MAX_SIZE || !out || memchr(data, '\0', size))
    return xErrno_InvalidArg;
  memset(out, 0, sizeof(*out));
  size_t cursor = 0;
  while (cursor < size && sdpAsciiSpace((unsigned char)data[cursor]))
    ++cursor;
  size_t end = size;
  while (end > cursor && sdpAsciiSpace((unsigned char)data[end - 1]))
    --end;
  if (end > cursor && data[end - 1] == '\n') {
    --end;
    if (end > cursor && data[end - 1] == '\r') --end;
    while (end > cursor && sdpAsciiSpace((unsigned char)data[end - 1]))
      --end;
  }
  if (cursor == end) return xErrno_InvalidArg;
  if (end - cursor >= 12 && memcmp(data + cursor, "a=candidate:", 12) == 0)
    cursor += 12;
  else if (end - cursor >= 10 && memcmp(data + cursor, "candidate:", 10) == 0)
    cursor += 10;
  data += cursor;
  size = end - cursor;
  if (memchr(data, '\r', size) || memchr(data, '\n', size)) return xErrno_InvalidArg;
  cursor = 0;

  SdpToken foundation, component_token, transport, priority_token, address_token, port_token,
    typ_token, type_token;
  if (!sdpTokenNext(data, size, &cursor, &foundation) ||
      !sdpTokenNext(data, size, &cursor, &component_token) ||
      !sdpTokenNext(data, size, &cursor, &transport) ||
      !sdpTokenNext(data, size, &cursor, &priority_token) ||
      !sdpTokenNext(data, size, &cursor, &address_token) ||
      !sdpTokenNext(data, size, &cursor, &port_token) ||
      !sdpTokenNext(data, size, &cursor, &typ_token) ||
      !sdpTokenNext(data, size, &cursor, &type_token))
    return xErrno_InvalidArg;

  uint64_t component = 0, priority = 0, port = 0;
  if (!sdpParseUnsignedToken(&component_token, &component) || !component || component > 256 ||
      !sdpParseUnsignedToken(&priority_token, &priority) || !priority || priority > INT32_MAX ||
      !sdpParseUnsignedToken(&port_token, &port) || !port || port > UINT16_MAX ||
      !sdpTokenEquals(&typ_token, "typ"))
    return xErrno_InvalidArg;
  bool supported = sdpTokenCaseEquals(&transport, "UDP") && component == 1;
  if (!sdpCopyText(out->candidate.foundation, sizeof(out->candidate.foundation), foundation.data,
                   foundation.len) ||
      !sdpIceStringValid(out->candidate.foundation, 1, XRTC_ICE_FOUNDATION_MAX))
    return xErrno_InvalidArg;
  if (!sdpParseCandidateType(&type_token, &out->candidate.type)) supported = false;
  if (!sdpParseAddress(address_token.data, address_token.len, &out->candidate.address)) {
    if (!sdpLooksLikeHostname(address_token.data, address_token.len)) return xErrno_InvalidArg;
    supported = false;
  }
  out->candidate.address.port = (uint16_t)port;
  out->component              = 1;
  out->candidate.priority     = (uint32_t)priority;

  bool     saw_related = false, saw_related_port = false;
  uint64_t related_port = 0;
  SdpToken name, value;
  while (sdpTokenNext(data, size, &cursor, &name)) {
    if (!sdpTokenNext(data, size, &cursor, &value)) return xErrno_InvalidArg;
    if (sdpTokenEquals(&name, "raddr")) {
      if (saw_related) return xErrno_InvalidArg;
      if (!sdpParseAddress(value.data, value.len, &out->candidate.related)) {
        if (!sdpLooksLikeHostname(value.data, value.len)) return xErrno_InvalidArg;
        supported = false;
      }
      saw_related = true;
    } else if (sdpTokenEquals(&name, "rport")) {
      if (saw_related_port || !sdpParseUnsigned(value.data, value.len, &related_port) ||
          related_port > UINT16_MAX)
        return xErrno_InvalidArg;
      saw_related_port = true;
    } else if (sdpTokenEquals(&name, "ufrag")) {
      if (out->ufrag[0] || !sdpCopyText(out->ufrag, sizeof(out->ufrag), value.data, value.len) ||
          !sdpIceStringValid(out->ufrag, 4, XRTC_ICE_CREDENTIAL_MAX))
        return xErrno_InvalidArg;
    } else if (sdpTokenEquals(&name, "generation")) {
      uint64_t parsed = 0;
      if (out->has_generation || !sdpParseUnsigned(value.data, value.len, &parsed) ||
          parsed > UINT32_MAX)
        return xErrno_InvalidArg;
      out->generation     = (uint32_t)parsed;
      out->has_generation = true;
    } else if (sdpTokenEquals(&name, "network-cost")) {
      uint64_t parsed = 0;
      if (out->has_network_cost || !sdpParseUnsigned(value.data, value.len, &parsed) ||
          parsed > UINT32_MAX)
        return xErrno_InvalidArg;
      out->network_cost     = (uint32_t)parsed;
      out->has_network_cost = true;
    } else if (sdpTokenEquals(&name, "xpp-predicted")) {
      if (!sdpParsePorts(value, out->ports.predicted, &out->ports.predicted_count,
                         XRTC_ICE_PREDICTED_PORTS_MAX))
        return xErrno_InvalidArg;
    } else if (sdpTokenEquals(&name, "xpp-birthday")) {
      if (!sdpParseBirthday(value, out)) return xErrno_InvalidArg;
    } else if (sdpTokenEquals(&name, "xpp-birthday-limit")) {
      uint64_t limit;
      if (out->ports.birthday.extended_limit || !sdpParseUnsignedToken(&value, &limit) || !limit ||
          limit > XRTC_ICE_BIRTHDAY_MAX)
        return xErrno_InvalidArg;
      out->ports.birthday.extended_limit = (uint16_t)limit;
    }
  }
  if (saw_related != saw_related_port) return xErrno_InvalidArg;
  if (!supported) return xErrno_NotSupported;
  out->candidate.related.port = (uint16_t)related_port;
  if (!sdpCandidateValid(out)) return xErrno_InvalidArg;
  return xErrno_Ok;
}

static xErrno sdpAppendCandidate(xRtcSdpDescription     *description,
                                 const xRtcSdpCandidate *candidate) {
  if (description->candidate_count >= XRTC_SDP_MAX_CANDIDATES) return xErrno_Busy;
  if (description->candidate_count == description->candidate_capacity) {
    size_t capacity = description->candidate_capacity ? description->candidate_capacity * 2 : 4;
    if (capacity > XRTC_SDP_MAX_CANDIDATES) capacity = XRTC_SDP_MAX_CANDIDATES;
    xRtcSdpCandidate *next = realloc(description->candidates, capacity * sizeof(*next));
    if (!next) return xErrno_NoMemory;
    description->candidates         = next;
    description->candidate_capacity = capacity;
  }
  description->candidates[description->candidate_count++] = *candidate;
  return xErrno_Ok;
}

static xErrno sdpParseMediaLine(const SdpLine *line) {
  size_t   cursor = 2;
  SdpToken media, port, proto, fmt, extra;
  uint64_t number = 0;
  if (!sdpTokenNext(line->data, line->size, &cursor, &media) ||
      !sdpTokenNext(line->data, line->size, &cursor, &port) ||
      !sdpTokenNext(line->data, line->size, &cursor, &proto) ||
      !sdpTokenNext(line->data, line->size, &cursor, &fmt) ||
      !sdpParseUnsignedToken(&port, &number) || number > UINT16_MAX)
    return xErrno_InvalidArg;
  if (!number || !sdpTokenEquals(&media, "application") ||
      !sdpTokenEquals(&proto, "UDP/DTLS/SCTP") || !sdpTokenEquals(&fmt, "webrtc-datachannel") ||
      sdpTokenNext(line->data, line->size, &cursor, &extra))
    return xErrno_NotSupported;
  return xErrno_Ok;
}

static bool sdpSetupValid(xRtcSdpType type, xRtcSdpSetup setup) {
  if (type == xRtcSdpType_Offer) return setup == xRtcSdpSetup_Actpass;
  return type == xRtcSdpType_Answer &&
         (setup == xRtcSdpSetup_Active || setup == xRtcSdpSetup_Passive);
}

// Values are inherited from session level. The flags track duplicates only
// within the current level, so a media-level attribute can replace a default.
typedef struct {
  bool ufrag;
  bool password;
  bool tls_id;
  bool setup;
  bool fingerprint;
  bool other_algorithm;
} SdpAttributes;

static xErrno sdpParseAttribute(const SdpLine *line, bool media, SdpAttributes *seen,
                                xRtcSdpDescription *out) {
  const char *value;
  size_t      size;
  if (sdpLineAttribute(line, "ice-ufrag", &value, &size)) {
    if (seen->ufrag || !sdpCopyText(out->ice_ufrag, sizeof(out->ice_ufrag), value, size) ||
        !sdpIceStringValid(out->ice_ufrag, 4, XRTC_ICE_CREDENTIAL_MAX))
      return xErrno_InvalidArg;
    seen->ufrag = true;
  } else if (sdpLineAttribute(line, "ice-pwd", &value, &size)) {
    if (seen->password || !sdpCopyText(out->ice_pwd, sizeof(out->ice_pwd), value, size) ||
        !sdpIceStringValid(out->ice_pwd, 22, XRTC_ICE_CREDENTIAL_MAX))
      return xErrno_InvalidArg;
    seen->password = true;
  } else if (sdpLineAttribute(line, "ice-options", &value, &size)) {
    if (sdpHasOptionToken(value, size, "trickle")) out->trickle = true;
  } else if (sdpLineAttributeFlag(line, "end-of-candidates")) {
    out->end_of_candidates = true;
  } else if (sdpLineAttribute(line, "tls-id", &value, &size)) {
    if (seen->tls_id || !sdpCopyText(out->tls_id, sizeof(out->tls_id), value, size) ||
        !sdpTlsIdValid(out->tls_id))
      return xErrno_InvalidArg;
    seen->tls_id = true;
  } else if (sdpLineAttribute(line, "fingerprint", &value, &size)) {
    xErrno err = sdpParseFingerprint(value, size, &out->fingerprint);
    if (err == xErrno_NotSupported) {
      seen->other_algorithm = true;
      return xErrno_Ok;
    }
    if (err || seen->fingerprint) return xErrno_InvalidArg;
    seen->fingerprint = true;
  } else if (sdpLineAttribute(line, "setup", &value, &size)) {
    if (seen->setup) return xErrno_InvalidArg;
    if (sdpSliceEquals(value, size, "active"))
      out->setup = xRtcSdpSetup_Active;
    else if (sdpSliceEquals(value, size, "passive"))
      out->setup = xRtcSdpSetup_Passive;
    else if (sdpSliceEquals(value, size, "actpass"))
      out->setup = xRtcSdpSetup_Actpass;
    else
      return xErrno_NotSupported;
    seen->setup = true;
  } else if (media && sdpLineAttribute(line, "mid", &value, &size)) {
    if (out->mid[0] || !sdpCopyText(out->mid, sizeof(out->mid), value, size) ||
        !sdpMidStringValid(out->mid))
      return xErrno_InvalidArg;
  } else if (media && sdpLineAttribute(line, "sctp-port", &value, &size)) {
    uint64_t port;
    if (out->sctp_port || !sdpParseUnsigned(value, size, &port) || !port || port > UINT16_MAX)
      return xErrno_InvalidArg;
    out->sctp_port = (uint16_t)port;
  } else if (media && sdpLineAttribute(line, "max-message-size", &value, &size)) {
    uint64_t limit;
    if (out->has_max_message_size || !sdpParseUnsigned(value, size, &limit) || limit > UINT32_MAX)
      return xErrno_InvalidArg;
    out->has_max_message_size = true;
    out->max_message_size     = (uint32_t)limit;
  } else if (media && sdpLineAttribute(line, "candidate", &value, &size)) {
    xRtcSdpCandidate candidate;
    xErrno           err = sdpParseCandidate(value, size, &candidate);
    if (err == xErrno_NotSupported) return xErrno_Ok;
    if (err) return err;
    return sdpAppendCandidate(out, &candidate);
  }
  return xErrno_Ok;
}

static xErrno sdpParseDescription(const char *sdp, size_t size, xRtcSdpDescription *out) {
  size_t        cursor = 0;
  SdpLine       line;
  SdpAttributes session = {0}, media = {0};
  bool          in_media = false;
  bool          version = false, origin = false, name = false, time = false;
  while (sdpSplitLine(sdp, size, &cursor, &line)) {
    if (line.size < 3 || line.data[1] != '=' || memchr(line.data, '\r', line.size))
      return xErrno_InvalidArg;
    if (!version && line.data[0] != 'v') return xErrno_InvalidArg;
    switch (line.data[0]) {
    case 'v':
      if (version || !sdpSliceEquals(line.data, line.size, "v=0")) return xErrno_InvalidArg;
      version = true;
      break;
    case 'o':
      if (origin) return xErrno_InvalidArg;
      origin = true;
      break;
    case 's':
      if (!origin || name) return xErrno_InvalidArg;
      name = true;
      break;
    case 't':
      if (!name || time) return xErrno_InvalidArg;
      time = true;
      break;
    case 'm': {
      if (!time) return xErrno_InvalidArg;
      if (in_media) return xErrno_NotSupported;
      xErrno err = sdpParseMediaLine(&line);
      if (err) return err;
      in_media = true;
      break;
    }
    case 'a': {
      xErrno err = sdpParseAttribute(&line, in_media, in_media ? &media : &session, out);
      if (err) return err;
      break;
    }
    }
  }
  if (!in_media || !out->ice_ufrag[0] || !out->ice_pwd[0] || !out->mid[0] || !out->sctp_port ||
      (!session.setup && !media.setup))
    return xErrno_InvalidArg;
  // A media fingerprint set replaces the entire session set, including when
  // none of the algorithms in the media set is supported by the DTLS adapter.
  const SdpAttributes *identity = media.fingerprint || media.other_algorithm ? &media : &session;
  if (!identity->fingerprint)
    return identity->other_algorithm ? xErrno_NotSupported : xErrno_InvalidArg;
  return sdpSetupValid(out->type, out->setup) ? xErrno_Ok : xErrno_NotSupported;
}

xErrno xRtcSdpParse(const char *sdp, size_t size, xRtcSdpType type, xRtcSdpDescription *out) {
  if (!out) return xErrno_InvalidArg;
  *out = (xRtcSdpDescription){0};
  if (!sdp || !size || size > XRTC_SDP_MAX_SIZE || memchr(sdp, '\0', size) ||
      (type != xRtcSdpType_Offer && type != xRtcSdpType_Answer))
    return xErrno_InvalidArg;
  out->type             = type;
  out->max_message_size = XRTC_SDP_MAX_MESSAGE_SIZE_DEFAULT;
  xErrno err            = sdpParseDescription(sdp, size, out);
  if (err) xRtcSdpDestroy(out);
  return err;
}

void xRtcSdpDestroy(xRtcSdpDescription *description) {
  if (!description) return;
  free(description->candidates);
  *description = (xRtcSdpDescription){0};
}

xErrno xRtcSdpParseCandidate(const char *line, size_t size, xRtcSdpCandidate *out) {
  if (!out) return xErrno_InvalidArg;
  xErrno err = sdpParseCandidate(line, size, out);
  if (err) *out = (xRtcSdpCandidate){0};
  return err;
}

static void sdpPrint(SdpBuffer *buffer, const char *format, ...) {
  if (buffer->error) return;
  size_t  available = buffer->capacity - buffer->size;
  va_list args;
  va_start(args, format);
  int written = vsnprintf(buffer->data + buffer->size, available, format, args);
  va_end(args);
  if (written < 0)
    buffer->error = xErrno_InvalidArg;
  else if ((size_t)written >= available)
    buffer->error = xErrno_Busy;
  else
    buffer->size += (size_t)written;
}

static void sdpWriteAddress(SdpBuffer *buffer, const xRtcAddress *address) {
  const uint8_t *ip = address->ip;
  if (address->family == 4) {
    sdpPrint(buffer, "%u.%u.%u.%u", (unsigned)ip[0], (unsigned)ip[1], (unsigned)ip[2],
             (unsigned)ip[3]);
    return;
  }
  // Compress the first longest run of at least two zero words.
  unsigned words[8];
  size_t   best = 8, length = 1, run = 0;
  for (size_t i = 0; i < 8; ++i) {
    words[i] = ((unsigned)ip[2 * i] << 8) | ip[2 * i + 1];
    run      = words[i] ? 0 : run + 1;
    if (run > length) {
      best   = i + 1 - run;
      length = run;
    }
  }
  for (size_t i = 0; i < 8;) {
    if (i == best) {
      sdpPrint(buffer, "::");
      i += length;
    } else {
      if (i && i != best + length) sdpPrint(buffer, ":");
      sdpPrint(buffer, "%x", words[i++]);
    }
  }
  if (address->scope) sdpPrint(buffer, "%%%u", (unsigned)address->scope);
}

static void sdpWritePorts(SdpBuffer *buffer, const char *name, const uint16_t *ports,
                          uint8_t count) {
  if (!count) return;
  sdpPrint(buffer, " %s%u", name, (unsigned)ports[0]);
  for (uint8_t i = 1; i < count; ++i)
    sdpPrint(buffer, ",%u", (unsigned)ports[i]);
}

static void sdpWriteCandidate(SdpBuffer *buffer, const xRtcSdpCandidate *candidate) {
  if (!sdpCandidateValid(candidate)) {
    buffer->error = xErrno_InvalidArg;
    return;
  }
  const xRtcIceCandidate *ice = &candidate->candidate;
  sdpPrint(buffer, "a=candidate:%s 1 UDP %u ", ice->foundation, (unsigned)ice->priority);
  sdpWriteAddress(buffer, &ice->address);
  sdpPrint(buffer, " %u typ %s", (unsigned)ice->address.port, sdpCandidateTypeName(ice->type));
  if (ice->type != xRtcIceCandidateType_Host) {
    sdpPrint(buffer, " raddr ");
    sdpWriteAddress(buffer, &ice->related);
    sdpPrint(buffer, " rport %u", (unsigned)ice->related.port);
  }
  if (candidate->ufrag[0]) sdpPrint(buffer, " ufrag %s", candidate->ufrag);
  if (candidate->has_generation)
    sdpPrint(buffer, " generation %u", (unsigned)candidate->generation);
  if (candidate->has_network_cost)
    sdpPrint(buffer, " network-cost %u", (unsigned)candidate->network_cost);
  const xRtcSdpPortHints *ports = &candidate->ports;
  sdpWritePorts(buffer, "xpp-predicted ", ports->predicted, ports->predicted_count);
  const xRtcIceBirthday *offer = &ports->birthday;
  if (offer->varies)
    sdpWritePorts(buffer, "xpp-birthday varies/", offer->ports, offer->count);
  else if (offer->count)
    sdpPrint(buffer, " xpp-birthday stable/%u", (unsigned)offer->count);
  if (offer->extended_limit)
    sdpPrint(buffer, " xpp-birthday-limit %u", (unsigned)offer->extended_limit);
  sdpPrint(buffer, "\r\n");
}

xErrno xRtcSdpRenderCandidate(const xRtcSdpCandidate *candidate, char *out, size_t capacity,
                              size_t *needed) {
  if (!needed) return xErrno_InvalidArg;
  *needed = 0;
  char      line[XRTC_SDP_CANDIDATE_MAX_SIZE + 1];
  SdpBuffer buffer = {.data = line, .capacity = sizeof(line)};
  sdpWriteCandidate(&buffer, candidate);
  if (buffer.error) return buffer.error;
  *needed = buffer.size;
  if (!out || capacity <= buffer.size) return xErrno_Busy;
  memcpy(out, line, buffer.size + 1);
  return xErrno_Ok;
}

static void sdpWriteDescription(SdpBuffer *buffer, const xRtcSdpConfig *config) {
  sdpPrint(buffer,
           "v=0\r\no=- %" PRIu64 " %" PRIu64 " IN IP4 0.0.0.0\r\ns=-\r\nt=0 0\r\n"
           "a=group:BUNDLE %s\r\nm=application 9 UDP/DTLS/SCTP webrtc-datachannel\r\n"
           "c=IN IP4 0.0.0.0\r\na=mid:%s\r\na=ice-ufrag:%s\r\na=ice-pwd:%s\r\n",
           config->session_id, config->session_version, config->mid, config->mid, config->ice_ufrag,
           config->ice_pwd);
  if (config->trickle) sdpPrint(buffer, "a=ice-options:trickle\r\n");
  sdpPrint(buffer, "a=fingerprint:sha-256 ");
  for (size_t i = 0; i < XRTC_SDP_FINGERPRINT_SIZE; ++i)
    sdpPrint(buffer, "%s%02X", i ? ":" : "", (unsigned)config->fingerprint.digest[i]);
  const char *setup = config->setup == xRtcSdpSetup_Active    ? "active"
                      : config->setup == xRtcSdpSetup_Passive ? "passive"
                                                              : "actpass";
  unsigned    port  = config->sctp_port ? config->sctp_port : XRTC_SDP_SCTP_PORT_DEFAULT;
  sdpPrint(buffer, "\r\na=setup:%s\r\na=sctp-port:%u\r\n", setup, port);
  if (config->has_max_message_size || config->max_message_size)
    sdpPrint(buffer, "a=max-message-size:%u\r\n", (unsigned)config->max_message_size);
  if (config->tls_id[0]) sdpPrint(buffer, "a=tls-id:%s\r\n", config->tls_id);
  for (size_t i = 0; i < config->candidate_count && !buffer->error; ++i)
    sdpWriteCandidate(buffer, &config->candidates[i]);
  if (config->end_of_candidates) sdpPrint(buffer, "a=end-of-candidates\r\n");
}

xErrno xRtcSdpRender(const xRtcSdpConfig *config, xRtcSdpText *out) {
  if (!out) return xErrno_InvalidArg;
  *out = (xRtcSdpText){0};
  if (!config || !sdpIceStringValid(config->ice_ufrag, 4, XRTC_ICE_CREDENTIAL_MAX) ||
      !sdpIceStringValid(config->ice_pwd, 22, XRTC_ICE_CREDENTIAL_MAX) ||
      !sdpMidStringValid(config->mid) || (config->tls_id[0] && !sdpTlsIdValid(config->tls_id)) ||
      !sdpSetupValid(config->type, config->setup) ||
      config->candidate_count > XRTC_SDP_MAX_CANDIDATES ||
      (config->candidate_count && !config->candidates))
    return xErrno_InvalidArg;

  // Reserve the bounded session fields and room for each candidate once.
  size_t capacity = 2048 + config->candidate_count * XRTC_SDP_CANDIDATE_MAX_SIZE;
  if (capacity > XRTC_SDP_MAX_SIZE) capacity = XRTC_SDP_MAX_SIZE;
  SdpBuffer buffer = {.data = malloc(capacity + 1), .capacity = capacity + 1};
  if (!buffer.data) return xErrno_NoMemory;
  sdpWriteDescription(&buffer, config);
  if (buffer.error) {
    free(buffer.data);
    return buffer.error;
  }
  out->data = buffer.data;
  out->size = buffer.size;
  return xErrno_Ok;
}

void xRtcSdpTextRelease(xRtcSdpText *text) {
  if (!text) return;
  free(text->data);
  *text = (xRtcSdpText){0};
}

xErrno xRtcSdpResolveRole(xRtcSdpSetup local_setup, xRtcSdpSetup remote_setup,
                          xRtcSdpDtlsRole *out) {
  if (!out) return xErrno_InvalidArg;
  *out = xRtcSdpDtlsRole_Unresolved;
  if (local_setup < xRtcSdpSetup_Actpass || local_setup > xRtcSdpSetup_Passive ||
      remote_setup < xRtcSdpSetup_Actpass || remote_setup > xRtcSdpSetup_Passive)
    return xErrno_InvalidArg;
  if (local_setup == remote_setup)
    return local_setup == xRtcSdpSetup_Actpass ? xErrno_Ok : xErrno_NotSupported;
  if (local_setup == xRtcSdpSetup_Active || remote_setup == xRtcSdpSetup_Passive)
    *out = xRtcSdpDtlsRole_Client;
  else
    *out = xRtcSdpDtlsRole_Server;
  return xErrno_Ok;
}

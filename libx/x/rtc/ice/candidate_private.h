/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XRTC_ICE_CANDIDATE_PRIVATE_H
#define XRTC_ICE_CANDIDATE_PRIVATE_H

#include <string.h>

#include "../ice.h"

#define ICE_PORT_STEP_MAX 20

static inline bool iceValidAddress(const xRtcAddress *addr) {
  if (!addr || !addr->port) return false;
  if (addr->family == 4) return !addr->scope && addr->ip[0] != 0 && addr->ip[0] < 224;
  if (addr->family != 6 || addr->ip[0] == 0xff) return false;
  static const uint8_t unspecified[16] = {0};
  return memcmp(addr->ip, unspecified, 16) != 0;
}

static inline bool iceSameAddress(const xRtcAddress *a, const xRtcAddress *b) {
  return a->family == b->family && a->port == b->port && a->scope == b->scope &&
         memcmp(a->ip, b->ip, a->family == 4 ? 4 : 16) == 0;
}

static inline bool icePortHint(xRtcIceCandidateType type) {
  return type == xRtcIceCandidateType_PredictedPort;
}

// Native signaling and SDP must agree on which ports a mapping can advertise.
static inline bool iceValidPrediction(const xRtcAddress *base, uint16_t port) {
  if (!iceValidAddress(base) || base->family != 4 || port < XRTC_ICE_HINT_PORT_MIN ||
      port == base->port)
    return false;
  int distance = (int)port - base->port;
  return distance >= -ICE_PORT_STEP_MAX * XRTC_ICE_PREDICTED_PORTS_MAX &&
         distance <= ICE_PORT_STEP_MAX * XRTC_ICE_PREDICTED_PORTS_MAX;
}

static inline bool iceValidBirthday(const xRtcIceBirthday *offer) {
  return xRtcIceBirthdayPortsValid(offer) && offer->address.family == 4 &&
         iceValidAddress(&offer->address);
}

#endif /* XRTC_ICE_CANDIDATE_PRIVATE_H */

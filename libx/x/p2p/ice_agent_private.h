/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XP2P_ICE_AGENT_PRIVATE_H
#define XP2P_ICE_AGENT_PRIVATE_H

#include "ice_agent.h"
#include "sdp.h"

/* Share one decoded description between the peer and its ICE agent. */
XCAPI_LOCAL(void) xIceAgentApplyRemoteDescription(xIceAgent agent, const xIceSdp *parsed);

#endif // XP2P_ICE_AGENT_PRIVATE_H

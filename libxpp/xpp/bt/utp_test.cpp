/*
 * Copyright 2027 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include "test_helper.h"

#include <xpp/bt/utp.h>
#include <xpp/test.h>

TEST(BtUtp, TwoClientsShareTheTcpListenPort, async) {
  auto seed   = local().utp(xpp::bt::utp()).build();
  auto client = local().utp(xpp::bt::utp()).build();
  REQUIRE(seed && client);
  return download_pair(*seed, *client, xpp::bt::Transport::Utp);
}

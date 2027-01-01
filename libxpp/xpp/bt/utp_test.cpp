/*
 * Copyright 2027 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include "test_helper.h"

#include <xpp/bt/utp.h>

TEST(BtUtp, TwoClientsShareTheTcpListenPort) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);
  auto           seed   = local().utp(xpp::bt::utp()).build();
  auto           client = local().utp(xpp::bt::utp()).build();
  ASSERT_TRUE(seed && client);
  download_pair(*seed, *client, xpp::bt::Transport::Utp);
}

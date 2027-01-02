/*
 * Copyright 2027 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <stdio.h>
#include <string.h>

#include <x/bt/bt.h>
#include <x/crypto/provider.h>

typedef struct {
  xBtSession   session;
  xBtTorrentId torrent;
  xBtConnId    conn;
  uint8_t      bytes[3];
  unsigned     writes;
  bool         seed;
  bool         closed;
} Host;

static xErrno create(Host *host, xBtMetainfo meta, uint8_t seed) {
  xBtConfig config;
  xBtConfigInit(&config);
  config.seed[0]  = seed;
  config.max_jobs = 1;
  xErrno err      = xBtCreate(&config, &host->session);
  if (err) return err;
  xBtPeer       peer    = {.address = {.family = 4, .ip = {127, 0, 0, 1}, .port = 7001}};
  xBtAddOptions options = {.seed = host->seed};
  if (!host->seed) {
    options.peers      = &peer;
    options.peer_count = 1;
  }
  return xBtAddTorrent(host->session, 0, meta, &options, &host->torrent);
}

static xErrno work(Host *host, Host *remote) {
  xBtJob job;
  xErrno err = xBtPollJob(host->session, 0, XBT_ALL_JOBS, &job);
  if (err) return err;
  const xBtJobInfo *info   = xBtJobGetInfo(job);
  xBtJobResult      result = {0};
  switch (info->kind) {
  case xBtJobKind_PrepareStore:
    result.scan = host->seed;
    break;
  case xBtJobKind_Connect: {
    xBtPeer source = {.address = {.family = 4, .ip = {127, 0, 0, 1}, .port = 7002}};
    if (!remote) {
      result.status = xErrno_InvalidState;
      break;
    }
    host->conn    = info->conn;
    result.status = xBtAccept(remote->session, 0, &source, &remote->conn);
    break;
  }
  case xBtJobKind_StoreRead:
  case xBtJobKind_StoreWrite:
    if (info->len != sizeof(host->bytes) || info->offset || info->file) {
      result.status = xErrno_InvalidArg;
    } else if (info->kind == xBtJobKind_StoreRead) {
      memcpy(info->dst, host->bytes, info->len);
    } else {
      memcpy(host->bytes, info->src, info->len);
      ++host->writes;
    }
    break;
  case xBtJobKind_HashPiece:
    result.status = xBtJobExecute(job);
    break;
  case xBtJobKind_Publish:
  case xBtJobKind_CloseStore:
    break;
  default:
    result.status = xErrno_NotSupported;
  }
  err = xBtHandleJobResult(host->session, 0, info->id, &result);
  xBtJobRelease(job);
  return err ? err : result.status;
}

static xErrno step(Host *host, Host *remote) {
  xErrno err = work(host, remote);
  if (err && err != xErrno_Again) return err;
  xBtWrite write;
  err = xBtPollWrite(host->session, 0, &write);
  if (err == xErrno_Again) return xErrno_Ok;
  if (err) return err;
  size_t used = 0;
  size_t n    = write.len > 7 ? 7 : write.len;
  err         = xBtHandleRead(remote->session, 0, remote->conn, write.data, n, &used);
  if (err || used != n) return xErrno_InvalidState;
  return xBtHandleWriteResult(host->session, 0, write.id, xErrno_Ok, n);
}

static xErrno drain(Host *host) {
  xErrno err = xBtClose(host->session);
  if (!err) err = xBtClose(host->session);
  for (unsigned i = 0; !err && i < 32; ++i) {
    xBtEvent event;
    err = xBtPollEvent(host->session, &event);
    if (!err && event.kind == xBtEventKind_Closed) {
      host->closed = true;
      break;
    }
    if (err == xErrno_Again) err = work(host, NULL);
  }
  return err;
}

static int exchange(Host *seed, Host *client) {
  xBtStats stats = {0};
  for (unsigned i = 0; i < 16 && stats.state != xBtState_Completed; ++i) {
    if (work(seed, NULL) || xBtGetStats(seed->session, seed->torrent, &stats)) return 1;
  }
  if (stats.state != xBtState_Completed) return 2;
  for (unsigned i = 0; i < 128; ++i) {
    if (step(client, seed) || step(seed, client)) return 3;
    if (xBtGetStats(client->session, client->torrent, &stats)) return 4;
    if (stats.state == xBtState_Completed) break;
  }
  if (stats.state != xBtState_Completed || stats.available_bytes != 3 || stats.wire_received != 3 ||
      client->writes != 1 || seed->writes)
    return 5;
  xBtReadId request;
  if (xBtReadAt(client->session, client->torrent, 0, 0, 3, 0, &request) || work(client, seed))
    return 6;
  xBtRead read;
  if (xBtPollRead(client->session, &read)) return 7;
  bool ok = read.id == request && read.len == 3 && !memcmp(read.data, "abc", 3);
  xBtReadRelease(&read);
  if (!ok || drain(client) || drain(seed) || !client->closed || !seed->closed) return 8;
  return 0;
}

static int exercise(uint8_t run) {
  static const uint8_t encoded[] =
    "d4:infod6:lengthi3e4:name3:abc12:piece lengthi16384e6:pieces20:"
    "\xa9\x99\x3e\x36\x47\x06\x81\x6a\xba\x3e\x25\x71\x78\x50\xc2\x6c\x9c\xd0\xd8\x9d"
    "ee";
  xBtMetainfo meta;
  if (xBtMetainfoParse(encoded, sizeof(encoded) - 1, &meta)) return 9;
  Host   seed   = {.bytes = {'a', 'b', 'c'}, .seed = true};
  Host   client = {0};
  xErrno err    = create(&seed, meta, run);
  if (!err) err = create(&client, meta, run + 1);
  xBtMetainfoRelease(meta);
  int status = err ? 10 : exchange(&seed, &client);
  xBtDestroy(client.session);
  xBtDestroy(seed.session);
  return status;
}

int main(void) {
  if (xCryptoProviderInit()) return 11;
  for (uint8_t run = 0; run < 2; ++run) {
    puts("[ RUN      ]");
    fflush(stdout);
    int status = exercise(run);
    if (status) return status;
    puts("[       OK ]");
    fflush(stdout);
  }
  return 0;
}

/*
 * Copyright 2027 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include "metainfo_private.h"

#include <stdlib.h>
#include <string.h>

#include <x/base/atomic.h>
#include <x/crypto/sha1.h>
#include <x/crypto/sha256.h>

typedef struct {
  BtMeta  *meta;
  size_t   capacity;
  size_t   path_bytes;
  uint32_t files;
  uint64_t offset;
  int      compare;
  char     path[XBT_MAX_PATH + 1];
} Layout;

static int component(BtSpan text) {
  if (!text.len || text.len > XBT_MAX_PATH || btEqual(text, ".") || btEqual(text, "..")) return 0;
  for (size_t i = 0; i < text.len; ++i) {
    uint8_t c = text.data[i];
    if (!c || c == '/' || c == '\\' || c == ':') return 0;
  }
  return 1;
}

static char *copyString(BtSpan text) {
  char *copy = malloc(text.len + 1);
  if (copy) {
    memcpy(copy, text.data, text.len);
    copy[text.len] = 0;
  }
  return copy;
}

static int append(Layout *layout, size_t *length, const BtNode *key) {
  if (!key || key->kind != BT_STR || !component(key->str)) return 0;
  size_t pos = *length + (*length != 0);
  if (pos + key->str.len > XBT_MAX_PATH) return 0;
  if (*length) layout->path[*length] = '/';
  memcpy(layout->path + pos, key->str.data, key->str.len);
  *length               = pos + key->str.len;
  layout->path[*length] = 0;
  return 1;
}

static int attribute(const BtNode *node, char flag) {
  const BtNode *attr = btGet(node, "attr");
  return attr && attr->kind == BT_STR && memchr(attr->str.data, flag, attr->str.len);
}

static xErrno fileEntry(Layout *layout, const BtNode *entry, size_t path_len, int v2) {
  BtMeta       *meta = layout->meta;
  const BtNode *size = btGet(entry, "length");
  if (!size || size->kind != BT_INT || size->integer < 0 || attribute(entry, 'l'))
    return xErrno_InvalidArg;
  uint64_t length = (uint64_t)size->integer;
  uint32_t piece  = meta->info.piece_length;
  uint64_t max    = (uint64_t)XBT_MAX_PIECES * piece;
  uint32_t tail   = (uint32_t)(layout->offset % piece);
  if (attribute(entry, 'p')) {
    if (v2 || !tail || length != piece - tail) return xErrno_InvalidArg;
    layout->offset += length;
    return xErrno_Ok;
  }

  if (v2 && length && tail) layout->offset += piece - tail;
  if (!path_len || layout->files >= XBT_MAX_FILES || length > max - layout->offset)
    return xErrno_InvalidArg;
  if (layout->compare) {
    if (layout->files >= meta->info.file_count) return xErrno_InvalidArg;
    const xBtFile *existing = &meta->files[layout->files];
    if (length != existing->length || (length && layout->offset != existing->offset) ||
        strcmp(existing->path, layout->path))
      return xErrno_InvalidArg;
  } else {
    if (layout->files == layout->capacity) {
      size_t   capacity = layout->capacity ? layout->capacity * 2 : 8;
      xBtFile *files    = realloc(meta->files, capacity * sizeof(*files));
      if (!files) return xErrno_NoMemory;
      layout->capacity = capacity;
      meta->files      = files;
    }
    layout->path_bytes += path_len + 1;
    if (layout->path_bytes > XBT_MAX_METADATA * 2u) return xErrno_InvalidArg;
    char *path = copyString((BtSpan){(const uint8_t *)layout->path, path_len});
    if (!path) return xErrno_NoMemory;
    meta->files[layout->files] = (xBtFile){path, layout->offset, length, NULL};
    ++meta->info.file_count;
    meta->info.length += length;
  }
  if (v2) {
    const BtNode *root = btGet(entry, "pieces root");
    if (length) {
      if (!root || root->kind != BT_STR || root->str.len != 32) return xErrno_InvalidArg;
      meta->files[layout->files].root = root->str.data;
    } else if (root) {
      return xErrno_InvalidArg;
    }
  }
  ++layout->files;
  layout->offset += length;
  return xErrno_Ok;
}

static xErrno v1Layout(Layout *layout, const BtNode *info) {
  BtMeta       *meta   = layout->meta;
  const BtNode *files  = btGet(info, "files");
  const BtNode *pieces = btGet(info, "pieces");
  if (!pieces || pieces->kind != BT_STR) return xErrno_InvalidArg;
  if (files) {
    if (files->kind != BT_LIST || btGet(info, "length")) return xErrno_InvalidArg;
    meta->info.multi_file = true;
    const BtNode *file    = files + 1;
    for (size_t i = 0; i < files->count; ++i, file = btNext(file)) {
      if (file->kind != BT_DICT) return xErrno_InvalidArg;
      size_t len = 0;
      if (!attribute(file, 'p')) {
        const BtNode *path = btGet(file, "path");
        if (!path || path->kind != BT_LIST || !path->count) return xErrno_InvalidArg;
        for (size_t j = 0; j < path->count; ++j)
          if (!append(layout, &len, path + j + 1)) return xErrno_InvalidArg;
      }
      xErrno err = fileEntry(layout, file, len, 0);
      if (err) return err;
    }
  } else {
    size_t len = 0;
    if (!append(layout, &len, btGet(info, "name"))) return xErrno_InvalidArg;
    xErrno err = fileEntry(layout, info, len, 0);
    if (err) return err;
  }
  if (!layout->files || pieces->str.len != 20u * btCeilDiv(layout->offset, meta->info.piece_length))
    return xErrno_InvalidArg;
  meta->pieces       = pieces->str.data;
  meta->extent       = layout->offset;
  meta->info.v1.kind = xBtHashKind_V1;
  return xSha1(info->raw.data, info->raw.len, meta->info.v1.bytes);
}

static xErrno fileTree(Layout *layout, const BtNode *tree, size_t prefix) {
  if (!tree || tree->kind != BT_DICT || !tree->count) return xErrno_InvalidArg;
  const BtNode *key = tree + 1;
  for (size_t i = 0; i < tree->count; ++i, key = btNext(key + 1)) {
    const BtNode *child = key + 1;
    if (child->kind != BT_DICT) return xErrno_InvalidArg;
    if (!key->str.len) {
      if (!prefix || tree->count != 1) return xErrno_InvalidArg;
      return fileEntry(layout, child, prefix, 1);
    }
    size_t len = prefix;
    if (!append(layout, &len, key)) return xErrno_InvalidArg;
    xErrno err = fileTree(layout, child, len);
    if (err) return err;
  }
  return xErrno_Ok;
}

static xErrno verifyLayers(BtMeta *meta, const BtNode *layers) {
  if (!layers || layers->kind != BT_DICT || layers->count > meta->info.file_count)
    return xErrno_InvalidArg;
  // After this pass every key/value pair occupies exactly two sorted nodes.
  const BtNode *keys = layers + 1;
  for (size_t i = 0; i < layers->count; ++i) {
    if (keys[i * 2].str.len != 32 || keys[i * 2 + 1].kind != BT_STR) return xErrno_InvalidArg;
  }
  uint8_t *seen = calloc(layers->count + 1, 1);
  if (!seen) return xErrno_NoMemory;
  xErrno   err      = xErrno_Ok;
  size_t   verified = 0;
  uint32_t piece    = meta->info.piece_length;
  for (uint32_t i = 0; i < meta->info.file_count; ++i) {
    const xBtFile *file = &meta->files[i];
    if (file->length <= piece) continue;
    size_t lo = 0, hi = layers->count;
    while (lo < hi) {
      size_t mid = lo + (hi - lo) / 2;
      if (memcmp(keys[mid * 2].str.data, file->root, 32) < 0)
        lo = mid + 1;
      else
        hi = mid;
    }
    uint32_t count = btCeilDiv(file->length, piece);
    if (lo == layers->count || memcmp(keys[lo * 2].str.data, file->root, 32) ||
        keys[lo * 2 + 1].str.len != count * 32u) {
      err = xErrno_InvalidArg;
      break;
    }
    meta->layers[i] = keys[lo * 2 + 1].str.data;
    if (seen[lo]) continue;
    uint8_t root[32];
    err = btLayerRoot(meta->layers[i], count, btLog2(piece / XBT_BLOCK_SIZE), root);
    if (err || memcmp(file->root, root, 32)) {
      if (!err) err = xErrno_InvalidArg;
      break;
    }
    seen[lo] = 1;
    ++verified;
  }
  free(seen);
  if (err) return err;
  return verified == layers->count ? xErrno_Ok : xErrno_InvalidArg;
}

static xErrno v2Layout(Layout *layout, const BtNode *info, const BtNode *outer) {
  BtMeta  *meta = layout->meta;
  uint32_t size = meta->info.piece_length;
  if (size < XBT_BLOCK_SIZE || (size & (size - 1))) return xErrno_InvalidArg;
  layout->compare = meta->info.v1.kind != 0;
  layout->files   = 0;
  layout->offset  = 0;
  xErrno err      = fileTree(layout, btGet(info, "file tree"), 0);
  if (err) return err;
  if (!layout->files || layout->files != meta->info.file_count) return xErrno_InvalidArg;
  if (!layout->compare) {
    meta->extent          = layout->offset;
    meta->info.multi_file = layout->files != 1 || strchr(meta->files[0].path, '/') != NULL;
  }
  meta->layers = calloc(layout->files, sizeof(*meta->layers));
  if (!meta->layers) return xErrno_NoMemory;
  if (outer) {
    err = verifyLayers(meta, btGet(outer, "piece layers"));
    if (err) return err;
  }
  meta->info.v2.kind = xBtHashKind_V2;
  return xSha256(info->raw.data, info->raw.len, meta->info.v2.bytes);
}

// Order path separators before other bytes so a file and its descendants
// are adjacent, including when another path starts with the same characters.
static int pathOrder(const void *a, const void *b) {
  const char *x = *(const char *const *)a;
  const char *y = *(const char *const *)b;
  while (*x && *x == *y) {
    ++x;
    ++y;
  }
  if (!*x || !*y) return (unsigned char)*x - (unsigned char)*y;
  if (*x == '/') return -1;
  if (*y == '/') return 1;
  return (unsigned char)*x - (unsigned char)*y;
}

static xErrno checkPaths(const BtMeta *meta) {
  size_t       count = meta->info.file_count;
  const char **paths = malloc(count * sizeof(*paths));
  if (!paths) return xErrno_NoMemory;
  for (size_t i = 0; i < count; ++i)
    paths[i] = meta->files[i].path;
  qsort(paths, count, sizeof(*paths), pathOrder);
  xErrno err = xErrno_Ok;
  for (size_t i = 1; i < count; ++i) {
    size_t n = strlen(paths[i - 1]);
    if (!strncmp(paths[i], paths[i - 1], n) && (!paths[i][n] || paths[i][n] == '/')) {
      err = xErrno_InvalidArg;
      break;
    }
  }
  free(paths);
  return err;
}

static xErrno addUrl(BtMeta *meta, const BtNode *node, uint32_t tier) {
  if (!node || node->kind != BT_STR || !node->str.len || node->str.len > BT_MAX_URL ||
      memchr(node->str.data, 0, node->str.len) || meta->info.tracker_count == BT_TRACKERS)
    return xErrno_Ok;
  char *url = copyString(node->str);
  if (!url) return xErrno_NoMemory;
  meta->trackers[meta->info.tracker_count++] = (BtTrackerUrl){url, tier};
  return xErrno_Ok;
}

static xErrno trackers(BtMeta *meta, const BtNode *outer) {
  const BtNode *tiers = btGet(outer, "announce-list");
  if (tiers && tiers->kind == BT_LIST) {
    const BtNode *tier = tiers + 1;
    for (size_t i = 0; i < tiers->count; ++i, tier = btNext(tier)) {
      if (tier->kind != BT_LIST) continue;
      const BtNode *url = tier + 1;
      for (size_t j = 0; j < tier->count; ++j, url = btNext(url)) {
        xErrno err = addUrl(meta, url, (uint32_t)i);
        if (err) return err;
      }
    }
  }
  if (!meta->info.tracker_count) return addUrl(meta, btGet(outer, "announce"), 0);
  return xErrno_Ok;
}

static xErrno parseLayout(BtMeta *meta, const BtNode *info, const BtNode *outer) {
  if (!info || info->kind != BT_DICT) return xErrno_InvalidArg;
  const BtNode *version = btGet(info, "meta version");
  if (version && (version->kind != BT_INT || version->integer != 2)) return xErrno_NotSupported;
  const BtNode *name         = btGet(info, "name");
  const BtNode *length       = btGet(info, "piece length");
  const BtNode *private_flag = btGet(info, "private");
  if (!name || name->kind != BT_STR || !component(name->str) || !length || length->kind != BT_INT ||
      length->integer < 1 || length->integer > BT_MAX_PIECE)
    return xErrno_InvalidArg;
  if (private_flag &&
      (private_flag->kind != BT_INT || private_flag->integer < 0 || private_flag->integer > 1))
    return xErrno_InvalidArg;
  meta->info.name = copyString(name->str);
  if (!meta->info.name) return xErrno_NoMemory;
  meta->info.piece_length    = (uint32_t)length->integer;
  meta->info.private_torrent = private_flag && private_flag->integer;
  meta->info.encoded         = info->raw.data;
  meta->info.encoded_size    = info->raw.len;
  Layout layout              = {.meta = meta};
  xErrno err                 = xErrno_Ok;
  if (!version || btGet(info, "pieces") || btGet(info, "files") || btGet(info, "length"))
    err = v1Layout(&layout, info);
  if (!err && version) err = v2Layout(&layout, info, outer);
  if (!err) err = checkPaths(meta);
  if (!err && outer) err = trackers(meta, outer);
  if (!err) meta->info.piece_count = btCeilDiv(meta->extent, meta->info.piece_length);
  return err;
}

static xErrno decode(const uint8_t *data, size_t len, int full, xBtMetainfo *out) {
  if (!out) return xErrno_InvalidArg;
  *out = NULL;
  if (!data || !len || len > XBT_MAX_METADATA) return xErrno_InvalidArg;
  BtMeta *meta = calloc(1, sizeof(*meta));
  if (!meta) return xErrno_NoMemory;
  meta->refs  = 1;
  meta->bytes = malloc(len);
  if (!meta->bytes) {
    free(meta);
    return xErrno_NoMemory;
  }
  memcpy(meta->bytes, data, len);
  BtDoc  doc = {0};
  xErrno err = btDecode((BtSpan){meta->bytes, len}, 524288, 1, &doc);
  if (!err && (doc.root->kind != BT_DICT || doc.root->raw.len != len)) err = xErrno_InvalidArg;
  if (!err) {
    const BtNode *info = full ? btGet(doc.root, "info") : doc.root;
    err                = parseLayout(meta, info, full ? doc.root : NULL);
  }
  btDocFree(&doc);
  if (err)
    xBtMetainfoRelease(meta);
  else
    *out = meta;
  return err;
}

xErrno btParseInfo(const uint8_t *data, size_t len, xBtMetainfo *out) {
  return decode(data, len, 0, out);
}

xErrno xBtMetainfoParse(const uint8_t *data, size_t len, xBtMetainfo *out) {
  return decode(data, len, 1, out);
}

void xBtMetainfoRetain(xBtMetainfo handle) {
  BtMeta *meta = handle;
  if (meta) xAtomicAdd(&meta->refs, 1, xAtomicRelaxed);
}

void xBtMetainfoRelease(xBtMetainfo handle) {
  BtMeta *meta = handle;
  if (!meta || xAtomicSub(&meta->refs, 1, xAtomicAcqRel)) return;
  for (uint32_t i = 0; i < meta->info.file_count; ++i)
    free((void *)meta->files[i].path);
  for (size_t i = 0; i < meta->info.tracker_count; ++i)
    free(meta->trackers[i].url);
  free((void *)meta->info.name);
  free(meta->files);
  free(meta->layers);
  free(meta->bytes);
  free(meta);
}

const xBtInfo *xBtMetainfoInfo(xBtMetainfo handle) {
  const BtMeta *meta = handle;
  return meta ? &meta->info : NULL;
}

const xBtFile *xBtMetainfoFile(xBtMetainfo handle, xBtFileId file) {
  const BtMeta *meta = handle;
  return meta && file < meta->info.file_count ? &meta->files[file] : NULL;
}

const char *xBtMetainfoTracker(xBtMetainfo handle, size_t index, uint32_t *tier) {
  const BtMeta *meta = handle;
  if (!meta || index >= meta->info.tracker_count) return NULL;
  if (tier) *tier = meta->trackers[index].tier;
  return meta->trackers[index].url;
}

xErrno xBtMapFile(xBtMetainfo meta, xBtFileId id, uint64_t offset, size_t len, xBtRange *out) {
  const xBtFile *file = xBtMetainfoFile(meta, id);
  if (!file || offset > file->length || !out) return xErrno_InvalidArg;
  uint32_t size     = xBtMetainfoInfo(meta)->piece_length;
  uint64_t position = file->offset + offset;
  uint32_t begin    = (uint32_t)(position % size);
  if (len > size - begin) len = size - begin;
  if (len > file->length - offset) len = (size_t)(file->length - offset);
  *out = (xBtRange){(uint32_t)(position / size), begin, (uint32_t)len};
  return xErrno_Ok;
}

xErrno xBtMetainfoPiece(xBtMetainfo handle, uint32_t index, xBtPiece *out) {
  const BtMeta *meta = handle;
  if (!meta || !out || index >= meta->info.piece_count) return xErrno_InvalidArg;
  uint32_t size  = meta->info.piece_length;
  uint64_t start = (uint64_t)index * size;
  uint64_t end   = start + size;
  if (end > meta->extent) end = meta->extent;
  uint32_t lo = 0, hi = meta->info.file_count;
  while (lo < hi) {
    uint32_t       mid = lo + (hi - lo) / 2;
    const xBtFile *f   = &meta->files[mid];
    if (f->offset + f->length <= start)
      lo = mid + 1;
    else
      hi = mid;
  }
  uint64_t real = start;
  for (uint32_t i = lo; i < meta->info.file_count && real < end; ++i) {
    const xBtFile *f = &meta->files[i];
    if (f->offset >= end) break;
    if (f->length) real = f->offset + f->length;
  }
  if (real > end) real = end;
  uint32_t wire = (uint32_t)((meta->info.v1.kind ? end : real) - start);
  *out          = (xBtPiece){(uint32_t)(real - start), wire, lo};
  return xErrno_Ok;
}

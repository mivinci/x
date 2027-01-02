/*
 * Copyright 2027 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include "bencode_private.h"

#include <cstring>

#include <gtest/gtest.h>

#include <x/bt/test_bytes.h>

namespace {

BtSpan span(const char *data, size_t len) {
  return {reinterpret_cast<const uint8_t *>(data), len};
}

template <size_t N> BtSpan literal(const char (&text)[N]) {
  return span(text, N - 1);
}

class BtDocGuard {
public:
  explicit BtDocGuard(BtDoc *doc) : m_doc(doc) {}
  ~BtDocGuard() {
    btDocFree(m_doc);
  }

private:
  BtDoc *m_doc;
};

} // namespace

TEST(Bencode, NestedDictWithNulRoundTripsAndKeepsRawLength) {
  BtSpan   key      = literal("info");
  uint8_t  binary[] = {'f', 'i', 'l', 'e', 0, 1, 'z', 0};
  uint8_t  buffer[128];
  BtWriter writer = {buffer, 0, sizeof(buffer), xErrno_Ok};
  btText(&writer, "d");
  btString(&writer, key);
  btText(&writer, "d");
  btString(&writer, literal("name"));
  btString(&writer, BtSpan{binary, sizeof(binary)});
  btString(&writer, literal("pieces"));
  btString(&writer, literal("abc"));
  btText(&writer, "e");
  btText(&writer, "e");
  ASSERT_EQ(writer.error, xErrno_Ok);
  size_t encoded_len = writer.len;
  btText(&writer, "trailing");
  ASSERT_EQ(writer.error, xErrno_Ok);

  BtDoc      doc = {nullptr, 0};
  BtDocGuard guard(&doc);
  EXPECT_EQ(btDecode(BtSpan{buffer, writer.len}, 64, 1, &doc), xErrno_Ok);
  ASSERT_NE(doc.root, nullptr);
  EXPECT_EQ(doc.root->kind, BT_DICT);
  EXPECT_EQ(doc.root->raw.len, encoded_len);
  EXPECT_EQ(doc.count, 7u);

  const BtNode *info = btGet(doc.root, "info");
  ASSERT_NE(info, nullptr);
  EXPECT_EQ(info->kind, BT_DICT);
  const BtNode *name = btGet(info, "name");
  ASSERT_NE(name, nullptr);
  EXPECT_EQ(name->kind, BT_STR);
  EXPECT_EQ(name->str.len, sizeof(binary));
  EXPECT_EQ(std::memcmp(name->str.data, binary, sizeof(binary)), 0);
  EXPECT_EQ(btNext(doc.root), doc.root + doc.root->skip);
  EXPECT_EQ(btNext(info), info + info->skip);
}

TEST(Bencode, StrictAndUnorderedDictKeys) {
  const char bytes[] = "d1:a3:abce";
  BtSpan     input   = literal(bytes);
  BtDoc      doc     = {nullptr, 0};
  BtDocGuard guard(&doc);
  EXPECT_EQ(btDecode(input, 64, 1, &doc), xErrno_Ok);
  EXPECT_NE(btGet(doc.root, "a"), nullptr);

  const char unordered[] = "d1:b1:x1:a1:ye";
  BtSpan     bad         = literal(unordered);
  BtDoc      strict      = {nullptr, 0};
  EXPECT_EQ(btDecode(bad, 64, 1, &strict), xErrno_InvalidArg);
  EXPECT_EQ(strict.root, nullptr);
  EXPECT_EQ(strict.count, 0u);
  EXPECT_EQ(btDecode(bad, 64, 0, &strict), xErrno_Ok);
  ASSERT_NE(strict.root, nullptr);
  EXPECT_NE(btGet(strict.root, "b"), nullptr);
  btDocFree(&strict);

  const char duplicate[] = "d1:a1:x1:a1:ye";
  BtSpan     same        = literal(duplicate);
  strict                 = BtDoc{nullptr, 0};
  EXPECT_EQ(btDecode(same, 64, 1, &strict), xErrno_InvalidArg);
  EXPECT_EQ(strict.root, nullptr);
  EXPECT_EQ(btDecode(same, 64, 0, &strict), xErrno_Ok);
  ASSERT_NE(strict.root, nullptr);
  EXPECT_NE(btGet(strict.root, "a"), nullptr);
  btDocFree(&strict);
}

TEST(Bencode, EmptyContainersAndPerDictionaryKeyOrder) {
  const char nested[] = "d1:ad1:zi1ee1:blee";
  BtDoc      doc      = {nullptr, 0};
  BtDocGuard guard(&doc);
  EXPECT_EQ(btDecode(literal(nested), 64, 1, &doc), xErrno_Ok);
  ASSERT_NE(doc.root, nullptr);
  EXPECT_EQ(doc.root->kind, BT_DICT);
  EXPECT_EQ(doc.root->count, 2u);
  EXPECT_EQ(doc.root->skip, doc.count);
  const BtNode *a = btGet(doc.root, "a");
  ASSERT_NE(a, nullptr);
  EXPECT_EQ(a->kind, BT_DICT);
  EXPECT_EQ(a->count, 1u);
  const BtNode *z = btGet(a, "z");
  ASSERT_NE(z, nullptr);
  EXPECT_EQ(z->kind, BT_INT);
  EXPECT_EQ(z->integer, 1);
  EXPECT_EQ(z->skip, 1u);
  EXPECT_EQ(btNext(z), a + a->skip);
  const BtNode *b = btGet(doc.root, "b");
  ASSERT_NE(b, nullptr);
  EXPECT_EQ(b->kind, BT_LIST);
  EXPECT_EQ(b->count, 0u);
  EXPECT_EQ(b->skip, 1u);

  const char empty_dict[] = "de";
  BtDoc      empty        = {nullptr, 0};
  BtDocGuard empty_guard(&empty);
  EXPECT_EQ(btDecode(literal(empty_dict), 1, 1, &empty), xErrno_Ok);
  ASSERT_NE(empty.root, nullptr);
  EXPECT_EQ(empty.root->kind, BT_DICT);
  EXPECT_EQ(empty.root->count, 0u);
  EXPECT_EQ(empty.root->skip, 1u);
  EXPECT_EQ(empty.root->raw.len, 2u);
  EXPECT_EQ(btGet(empty.root, "a"), nullptr);

  const char empty_list[] = "le";
  BtDoc      list         = {nullptr, 0};
  BtDocGuard list_guard(&list);
  EXPECT_EQ(btDecode(literal(empty_list), 1, 1, &list), xErrno_Ok);
  ASSERT_NE(list.root, nullptr);
  EXPECT_EQ(list.root->kind, BT_LIST);
  EXPECT_EQ(list.root->count, 0u);
  EXPECT_EQ(list.root->skip, 1u);
  EXPECT_EQ(list.root->raw.len, 2u);
}

TEST(Bencode, RejectsMalformedLengthsAndLimits) {
  const char  leading[]  = "i01e";
  const char  negzero[]  = "i-0e";
  const char  overflow[] = "i999999999999999999999999e";
  const char  shortstr[] = "5:abc";
  const char  oddict[]   = "d1:ae";
  const char *cases[]    = {leading, negzero, overflow, shortstr, oddict};
  for (const char *text : cases) {
    BtDoc  doc = {nullptr, 0};
    size_t len = std::strlen(text);
    xErrno err = btDecode(span(text, len), 128, 1, &doc);
    EXPECT_EQ(err, xErrno_InvalidArg) << text;
    EXPECT_EQ(doc.root, nullptr);
    EXPECT_EQ(doc.count, 0u);
  }

  TestBytes nested(65, 'l');
  nested += "i1e";
  nested += TestBytes(65, 'e');
  BtDoc deep = {nullptr, 0};
  EXPECT_EQ(btDecode(span(nested.data(), nested.size()), 256, 1, &deep), xErrno_InvalidArg);
  EXPECT_EQ(deep.root, nullptr);

  TestBytes max_depth(64, 'l');
  max_depth += "i1e";
  max_depth += TestBytes(64, 'e');
  BtDoc      exact = {nullptr, 0};
  BtDocGuard exact_guard(&exact);
  EXPECT_EQ(btDecode(span(max_depth.data(), max_depth.size()), 65, 1, &exact), xErrno_Ok);
  EXPECT_EQ(exact.count, 65u);

  uint8_t huge[] = "999999999999999999999999:";
  BtDoc   doc    = {nullptr, 0};
  EXPECT_EQ(btDecode(BtSpan{huge, sizeof(huge) - 1}, 64, 1, &doc), xErrno_InvalidArg);
  EXPECT_EQ(doc.root, nullptr);

  uint8_t one[] = "i1e";
  doc           = BtDoc{nullptr, 0};
  EXPECT_EQ(btDecode(BtSpan{one, sizeof(one) - 1}, 1, 1, &doc), xErrno_Ok);
  EXPECT_EQ(doc.count, 1u);
  btDocFree(&doc);
  doc = BtDoc{nullptr, 0};
  EXPECT_EQ(btDecode(BtSpan{one, sizeof(one) - 1}, 0, 1, &doc), xErrno_InvalidArg);
  EXPECT_EQ(doc.root, nullptr);

  TestBytes two(2, 'l');
  two += "ei1ee";
  doc = BtDoc{nullptr, 0};
  EXPECT_EQ(btDecode(span(two.data(), two.size()), 2, 1, &doc), xErrno_InvalidArg);
  EXPECT_EQ(doc.root, nullptr);
  EXPECT_EQ(doc.count, 0u);
}

TEST(Bencode, WriterIsStickyAndBounded) {
  uint8_t  small[5];
  BtWriter writer = {small, 0, sizeof(small), xErrno_Ok};
  btString(&writer, literal("abcdef"));
  EXPECT_EQ(writer.error, xErrno_Busy);
  size_t len = writer.len;
  btText(&writer, "i1e");
  EXPECT_EQ(writer.error, xErrno_Busy);
  EXPECT_EQ(writer.len, len);

  uint8_t buffer[64];
  writer = BtWriter{buffer, 0, sizeof(buffer), xErrno_Ok};
  btInteger(&writer, INT64_MIN);
  btText(&writer, "|");
  btInteger(&writer, INT64_MAX);
  ASSERT_EQ(writer.error, xErrno_Ok);
  TestBytes text(reinterpret_cast<const char *>(buffer), writer.len);
  EXPECT_EQ(text, "i-9223372036854775808e|i9223372036854775807e");
}

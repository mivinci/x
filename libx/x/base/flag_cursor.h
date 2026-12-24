/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * flag_cursor.h - Command-line token cursor shared with C++ consumers
 */

#ifndef XBASE_FLAG_CURSOR_H
#define XBASE_FLAG_CURSOR_H

#include <stddef.h>
#include <string.h>

#include <x/base/base.h>

typedef enum {
  xFlagToken_Word,
  xFlagToken_Short,
  xFlagToken_Long
} xFlagTokenKind;

typedef struct {
  xFlagTokenKind kind;
  const char    *name;
  size_t         length;
  const char    *assigned;
  int            index;
} xFlagToken;

typedef struct {
  int          argc;
  char *const *argv;
  int          next;
  const char  *bundle;
  bool         literal;
} xFlagCursor;

XCAPI_INLINE(xFlagCursor) xFlagCursorStart(int argc, char *const argv[]) {
  xFlagCursor input = {argv ? argc : 0, argv, 1, NULL, false};
  return input;
}

/* "--" applies to the rest of argv. A short option's suffix stays pending
 * until its declaration says whether to consume it as a value.
 */
XCAPI_INLINE(bool) xFlagCursorNext(xFlagCursor *input, xFlagToken *token) {
  token->assigned = NULL;
  if (!input->bundle) {
    if (input->next >= input->argc || !input->argv[input->next]) return false;
    const char *word = input->argv[input->next++];
    if (!input->literal && strcmp(word, "--") == 0) {
      input->literal = true;
      if (input->next >= input->argc || !input->argv[input->next]) return false;
      word = input->argv[input->next++];
    }
    token->index = input->next - 1;
    if (input->literal || word[0] != '-' || !word[1]) {
      token->kind   = xFlagToken_Word;
      token->name   = word;
      token->length = strlen(word);
      return true;
    }
    if (word[1] == '-') {
      const char *key = word + 2;
      token->kind     = xFlagToken_Long;
      token->name     = key;
      token->length   = strcspn(key, "=");
      if (key[token->length]) token->assigned = key + token->length + 1;
      return true;
    }
    input->bundle = word + 1;
  }
  token->kind   = xFlagToken_Short;
  token->name   = input->bundle++;
  token->length = 1;
  token->index  = input->next - 1;
  if (!*input->bundle) input->bundle = NULL;
  return true;
}

/* Call once, immediately after Next, for an option which takes a value.
 * A value may be "--", a word, or another option's spelling.
 */
XCAPI_INLINE(const char *) xFlagCursorValue(xFlagCursor *input, const xFlagToken *token) {
  if (token->assigned) return token->assigned;
  if (input->bundle) {
    const char *value = input->bundle;
    input->bundle     = NULL;
    return value;
  }
  if (input->next >= input->argc) return NULL;
  return input->argv[input->next++];
}

#endif

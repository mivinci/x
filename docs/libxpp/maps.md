# Maps and sets

Maps own one value per unique key. Sets store just the keys. All six containers
are part of header-only Core and work in C++11 with exceptions and RTTI disabled.
Include one header, such as `#include <xpp/hash_map.h>`, or use
`#include <xpp/core.h>` for all six.

| Map | Set | Lookup |
| --- | --- | --- |
| `HashMap<K, V>` (`<xpp/hash_map.h>`) | `HashSet<K>` (`<xpp/hash_set.h>`) | O(1) average |
| `TreeMap<K, V>` (`<xpp/tree_map.h>`) | `TreeSet<K>` (`<xpp/tree_set.h>`) | Bounded by key width for default integer order, O(log n) otherwise |
| `FlatMap<K, V>` (`<xpp/flat_map.h>`) | `FlatSet<K>` (`<xpp/flat_set.h>`) | O(log n) |

## Inserting and borrowing

Map `insert(key, value)` replaces the value and returns the previous one as
`Option<V>`. Set `insert(key)` returns `true` only for a new key. Both support
`contains(key)` and `find(key)`. Iteration lends immutable keys. Map entries
expose the key as `.first` and the value as `.second`.

Map `remove(key)` transfers the value to the caller as `Option<V>`. Set
`remove(key)` returns whether the key was present. When a map owns
[`Box<T>`](smart-pointers/box.md) values, `XPP_IF_SOME(box, map.remove(key))`
keeps the removed owner alive in the branch. Use `**box` for the pointee.

Use `entry(key).try_or_insert(value)` to keep an existing value. It returns
`Result<Insertion, AllocError>`. On success, `.inserted` tells you whether the
key was new and `.value` is a mutable reference to the stored value in either case.

With the default policies, a container that owns `String` keys accepts a borrowed
`Str` for lookup. Here the map counts two occurrences of the same word. Each
`entry` call takes an owned `String`. The final `get` takes a `Str` and returns
`Option<int &>` without allocating a lookup key.

```cpp
#include <xpp/core.h>

int main() {
  xpp::HashMap<xpp::String, int> counts;
  XPP_IF_OK(word, xpp::Str::from_utf8("blue")) {
    for (int i = 0; i < 2; ++i) {
      XPP_IF_OK(item, counts.entry(word->to_string()).try_or_insert(1)) {
        if (!item->inserted) ++item->value;
      } else {
        return 1;
      }
    }
    XPP_IF_SOME(count, counts.get(*word)) {
      return *count == 2 ? 0 : 1;
    }
  }
  return 1;
}
```

## Ordering and reference lifetime

Hash containers use open addressing and have unspecified iteration order.
`DefaultHash<K>` supports integers, enums, pointers, `String` and `Str`. Keys
that compare equal under `Equal<K>` or a custom equality policy must hash
alike, including borrowed views. Insertion or reservation can rehash the
table, invalidating all iterators and references even if capacity stays the
same. Removal invalidates only the erased entry.

Tree and flat containers use a strict weak ordering, defaulting to `Less<K>`.
Keys are equivalent when neither precedes the other. `first()` and `last()`
return optional views. `lower_bound(key)` finds the first key at or after
the query, and `upper_bound(key)` finds the first key strictly after it.
Both return `end()` when the search runs past the last key. `range(start, stop)` borrows
the half-open interval `[start, stop)` in comparator order. Equal or reversed
bounds give an empty range. With descending order, `range(5, 2)` visits keys
`5`, `4` and `3` if present.

Tree containers preserve iterators and references to surviving entries across
insertion and removal. With the default `Less<K>`, integral keys up to 64 bits
other than `bool` use a compressed radix index. A lookup skips shared prefixes,
examines up to four bits per level and finishes in a short sorted run of at
most 18 entries. Iteration follows the entries in key order. Other key types
and custom comparators use a red-black tree with logarithmic lookup, insertion
and removal.

For small, trivially copyable entries the integer tree shares an allocation
between two slots. Removing an entry destroys it immediately. The tree reuses
the vacant slot on insertion and returns the allocation when both slots are
empty. Splitting or shrinking the index leaves the entries in place.

`FlatMap` keeps each key and value together in one [`Vec`](vec.md). `FlatSet`
uses one vector of keys. Both use binary search. Insertion and removal can
shift all entries from the change onward, so reacquire references in that
part of the vector. Reallocation invalidates all references.

## Allocation failure

All six containers default to `GlobalAllocator`. Use `try_insert` on any
container or `try_or_insert` on a map entry to handle allocation failure
as `AllocError`. Existing entries survive a failed allocation.
Hash and flat containers also offer `try_reserve(n)` for `n` additional keys.
The corresponding `insert`, `or_insert` and `reserve` calls use `XPP_ASSERT`
on allocation failure, including in release builds. Constructing arguments
such as `word->to_string()` can allocate before the container call.

With exceptions enabled, use nonthrowing moves for move-only keys and values.
Hash table growth and flat storage can copy entries when a move might throw.
Overwriting a value or shifting a sorted suffix requires nonthrowing assignment
or nonthrowing reconstruction. Hash policies marked `noexcept` let growth
compute hashes as it moves entries.

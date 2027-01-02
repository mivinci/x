/*
 * Copyright 2025 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * rc_test.cpp - Tests for Rc<T> and Option<Rc<T>>.
 *
 * Each refcount-changing path gets a dedicated test that asserts both
 * the visible refcount and (via the Tracker fixture) the absence of
 * leaks and double-frees.
 *
 *   - Rc::make:      count = 1
 *   - copy ctor:     count += 1
 *   - copy assign:   old.count -= 1, new.count += 1
 *   - move ctor:     count unchanged, source invalid
 *   - move assign:   old.count -= 1, source invalid
 *   - .clone() / Rc<T>::clone(&r): identical to copy ctor
 *   - covariant up-cast (Derived → Base): same inner, count tracked
 *   - Option<Rc<T>> Some/None transitions touch count correctly
 *   - Option<Rc<T>>::take() / unwrap(): count unchanged, Option → None
 *   - sizeof invariants
 *
 * Tracker counts live objects via a static; every TEST_F asserts the
 * count returned to zero at end of scope, so any missed dec or extra
 * delete fails the test on tear_down.
 */

#include <atomic>
#include <cstdint>
#include <type_traits>
#include <utility>

#include <xpp/allocator.h>
#include <xpp/option.h>
#include <xpp/rc.h>
#include <xpp/test.h>
#include <xpp/weak.h>

/* ── Compile-time guarantees ─────────────────────────────────────────── */

static_assert(sizeof(xpp::Rc<int>) == sizeof(int *), "Rc<int> must be sizeof(int*)");
static_assert(sizeof(xpp::Option<xpp::Rc<int>>) == sizeof(int *),
              "Option<Rc<int>> niche optimisation broken");

static_assert(std::is_copy_constructible<xpp::Rc<int>>::value, "Rc must be copyable");
static_assert(std::is_copy_assignable<xpp::Rc<int>>::value, "Rc must be copy-assignable");
static_assert(std::is_move_constructible<xpp::Rc<int>>::value, "Rc must be movable");
static_assert(std::is_move_assignable<xpp::Rc<int>>::value, "Rc must be move-assignable");
static_assert(!std::is_default_constructible<xpp::Rc<int>>::value,
              "Rc must NOT be default-constructible (always non-null)");
static_assert(std::is_nothrow_destructible<xpp::Rc<int>>::value, "Rc destructor must be noexcept");

static_assert(std::is_default_constructible<xpp::Option<xpp::Rc<int>>>::value,
              "Option<Rc<T>> must default-construct to None");
static_assert(std::is_copy_constructible<xpp::Option<xpp::Rc<int>>>::value,
              "Option<Rc<T>> must be copyable");
static_assert(std::is_nothrow_destructible<xpp::Option<xpp::Rc<int>>>::value,
              "Option<Rc<T>> destructor must be noexcept");

namespace {

/* ── Tracker fixture ────────────────────────────────────────────────── */

struct Tracker {
  static int alive;
  int        value;

  Tracker() : value(0) {
    ++alive;
  }
  explicit Tracker(int v) : value(v) {
    ++alive;
  }
  Tracker(const Tracker &)            = delete;
  Tracker(Tracker &&)                 = delete;
  Tracker &operator=(const Tracker &) = delete;
  Tracker &operator=(Tracker &&)      = delete;
  ~Tracker() {
    --alive;
  }
};
int Tracker::alive = 0;

class RcTrackerTest : public xpp::test::Fixture {
protected:
  void set_up() override {
    Tracker::alive = 0;
  }
  void tear_down() override {
    EXPECT_EQ(Tracker::alive, 0) << "leak: " << Tracker::alive << " Trackers still alive";
  }
};

/* ── Rc::make: count starts at 1, single allocation ───────────────────── */

TEST_F(RcTrackerTest, MakeRcCountStartsAtOne) {
  {
    xpp::Rc<Tracker> r = xpp::Rc<Tracker>::make(42);
    EXPECT_EQ(r->value, 42);
    EXPECT_EQ(r.strong_count(), 1u);
    EXPECT_EQ(Tracker::alive, 1);
  }
  EXPECT_EQ(Tracker::alive, 0);
}

TEST_F(RcTrackerTest, MakeRcWithDefaultCtor) {
  {
    xpp::Rc<Tracker> r = xpp::Rc<Tracker>::make();
    EXPECT_EQ(r->value, 0);
    EXPECT_EQ(r.strong_count(), 1u);
  }
  EXPECT_EQ(Tracker::alive, 0);
}

/* ── Copy: count += 1, both Rcs see the same Tracker ─────────────────── */

TEST_F(RcTrackerTest, CopyCtorBumpsCount) {
  {
    xpp::Rc<Tracker> a = xpp::Rc<Tracker>::make(7);
    EXPECT_EQ(a.strong_count(), 1u);
    {
      xpp::Rc<Tracker> b = a; // +1
      EXPECT_EQ(a.strong_count(), 2u);
      EXPECT_EQ(b.strong_count(), 2u);
      EXPECT_EQ(b->value, 7);
      EXPECT_EQ(a.get(), b.get()); // same Tracker
      EXPECT_EQ(Tracker::alive, 1);
    } // b dies: -1
    EXPECT_EQ(a.strong_count(), 1u);
    EXPECT_EQ(Tracker::alive, 1);
  }
  EXPECT_EQ(Tracker::alive, 0);
}

TEST_F(RcTrackerTest, CopyAssignBumpsAndDropsCorrectly) {
  {
    xpp::Rc<Tracker> a = xpp::Rc<Tracker>::make(1);
    xpp::Rc<Tracker> b = xpp::Rc<Tracker>::make(2);
    EXPECT_EQ(Tracker::alive, 2);

    b = a; // b's old Tracker dropped (count was 1 → 0 → deleted)
           // a's Tracker +1
    EXPECT_EQ(Tracker::alive, 1) << "old Tracker should be deleted";
    EXPECT_EQ(a.strong_count(), 2u);
    EXPECT_EQ(b->value, 1);
    EXPECT_EQ(a.get(), b.get());
  }
  EXPECT_EQ(Tracker::alive, 0);
}

TEST_F(RcTrackerTest, SelfAssignIsNoop) {
  {
    xpp::Rc<Tracker>  a     = xpp::Rc<Tracker>::make(99);
    xpp::Rc<Tracker> &alias = a;
    alias                   = a; // must not blow up
    EXPECT_EQ(a.strong_count(), 1u);
    EXPECT_EQ(a->value, 99);
  }
  EXPECT_EQ(Tracker::alive, 0);
}

/* ── Move: count unchanged ───────────────────────────────────────────── */

TEST_F(RcTrackerTest, MoveCtorDoesNotChangeCount) {
  {
    xpp::Rc<Tracker> a = xpp::Rc<Tracker>::make(5);
    EXPECT_EQ(a.strong_count(), 1u);
    xpp::Rc<Tracker> b = std::move(a);
    EXPECT_EQ(b.strong_count(), 1u) << "count unchanged on move";
    EXPECT_EQ(b->value, 5);
    EXPECT_EQ(Tracker::alive, 1);
    // a is in unspecified state; do not use it
  }
  EXPECT_EQ(Tracker::alive, 0);
}

TEST_F(RcTrackerTest, MoveAssignDropsOldRespectsCount) {
  {
    xpp::Rc<Tracker> a = xpp::Rc<Tracker>::make(1);
    xpp::Rc<Tracker> b = xpp::Rc<Tracker>::make(2);
    xpp::Rc<Tracker> c = a; // keep a alive after move
    EXPECT_EQ(a.strong_count(), 2u);
    EXPECT_EQ(Tracker::alive, 2);

    b = std::move(a); // b's old (count 1) dies; a's (count 2) inherited by b
    EXPECT_EQ(Tracker::alive, 1) << "b's old Tracker should be deleted";
    EXPECT_EQ(b.strong_count(), 2u);
    EXPECT_EQ(c.strong_count(), 2u);
    EXPECT_EQ(b.get(), c.get());
  }
  EXPECT_EQ(Tracker::alive, 0);
}

/* ── .clone() and Rc<T>::clone(&r): identical to copy ctor ───────────── */

TEST_F(RcTrackerTest, CloneEqualsCopy) {
  {
    xpp::Rc<Tracker> a = xpp::Rc<Tracker>::make(11);
    xpp::Rc<Tracker> b = a.clone();
    EXPECT_EQ(a.strong_count(), 2u);
    EXPECT_EQ(b.strong_count(), 2u);
    EXPECT_EQ(a.get(), b.get());
  }
  EXPECT_EQ(Tracker::alive, 0);
}

TEST_F(RcTrackerTest, StaticCloneEqualsMemberClone) {
  {
    xpp::Rc<Tracker> a = xpp::Rc<Tracker>::make(13);
    xpp::Rc<Tracker> b = xpp::Rc<Tracker>::clone(a); // Rust-style spelling
    EXPECT_EQ(a.strong_count(), 2u);
    EXPECT_EQ(b.strong_count(), 2u);
    EXPECT_EQ(a.get(), b.get());
  }
  EXPECT_EQ(Tracker::alive, 0);
}

/* ── Equality: pointer identity ──────────────────────────────────────── */

TEST_F(RcTrackerTest, EqualityIsPointerIdentity) {
  {
    xpp::Rc<Tracker> a = xpp::Rc<Tracker>::make(1);
    xpp::Rc<Tracker> b = a;
    xpp::Rc<Tracker> c = xpp::Rc<Tracker>::make(1); // distinct Tracker
    EXPECT_TRUE(a == b);
    EXPECT_FALSE(a == c) << "same value, different object";
    EXPECT_TRUE(a != c);
  }
  EXPECT_EQ(Tracker::alive, 0);
}

/* ── Covariant up-cast: Rc<Derived> → Rc<Base> ──────────────────────── */

struct Base {
  static int alive;
  int        tag;

  explicit Base(int t) : tag(t) {
    ++alive;
  }
  Base(const Base &)            = delete;
  Base &operator=(const Base &) = delete;
  virtual ~Base() {
    --alive;
  }
};
int Base::alive = 0;

struct Derived : Base {
  int extra;
  explicit Derived(int t, int e) : Base(t), extra(e) {}
};

class RcCovariantTest : public xpp::test::Fixture {
protected:
  void set_up() override {
    Base::alive = 0;
  }
  void tear_down() override {
    EXPECT_EQ(Base::alive, 0) << "leak: " << Base::alive << " Base/Derived still alive";
  }
};

TEST_F(RcCovariantTest, CopyConvertDerivedToBase) {
  {
    xpp::Rc<Derived> d = xpp::Rc<Derived>::make(7, 99);
    EXPECT_EQ(d.strong_count(), 1u);
    EXPECT_EQ(d->tag, 7);
    EXPECT_EQ(d->extra, 99);

    xpp::Rc<Base> b = d; // covariant copy: +1
    EXPECT_EQ(d.strong_count(), 2u);
    EXPECT_EQ(b.strong_count(), 2u);
    EXPECT_EQ(b->tag, 7);
    EXPECT_EQ(Base::alive, 1) << "still one logical object";
  }
  EXPECT_EQ(Base::alive, 0);
}

TEST_F(RcCovariantTest, MoveConvertDerivedToBase) {
  {
    xpp::Rc<Derived> d = xpp::Rc<Derived>::make(7, 99);
    xpp::Rc<Base>    b = std::move(d); // count unchanged
    EXPECT_EQ(b.strong_count(), 1u);
    EXPECT_EQ(b->tag, 7);
  }
  EXPECT_EQ(Base::alive, 0);
}

/* ── Option<Rc<T>>: niche optimisation and Some/None semantics ───────── */

class OptionRcTrackerTest : public xpp::test::Fixture {
protected:
  void set_up() override {
    Tracker::alive = 0;
  }
  void tear_down() override {
    EXPECT_EQ(Tracker::alive, 0) << "leak: " << Tracker::alive << " Trackers still alive";
  }
};

TEST_F(OptionRcTrackerTest, DefaultIsNone) {
  xpp::Option<xpp::Rc<Tracker>> o;
  EXPECT_TRUE(o.is_none());
  EXPECT_FALSE(o.is_some());
  EXPECT_FALSE(static_cast<bool>(o));
  EXPECT_EQ(Tracker::alive, 0);
}

TEST_F(OptionRcTrackerTest, ConstructFromRcBumpsCount) {
  {
    xpp::Rc<Tracker> r = xpp::Rc<Tracker>::make(8);
    EXPECT_EQ(r.strong_count(), 1u);
    {
      xpp::Option<xpp::Rc<Tracker>> o(r); // copy: +1
      EXPECT_TRUE(o.is_some());
      EXPECT_EQ(r.strong_count(), 2u);
      EXPECT_EQ(Tracker::alive, 1);
    } // o dies: -1
    EXPECT_EQ(r.strong_count(), 1u);
  }
  EXPECT_EQ(Tracker::alive, 0);
}

TEST_F(OptionRcTrackerTest, ConstructFromRcRvalueDoesNotBumpCount) {
  {
    xpp::Option<xpp::Rc<Tracker>> o(xpp::Rc<Tracker>::make(8));
    EXPECT_TRUE(o.is_some());
    EXPECT_EQ(Tracker::alive, 1);
  }
  EXPECT_EQ(Tracker::alive, 0);
}

TEST_F(OptionRcTrackerTest, AssignNoneDropsRc) {
  {
    xpp::Option<xpp::Rc<Tracker>> o(xpp::Rc<Tracker>::make(1));
    EXPECT_EQ(Tracker::alive, 1);
    o = xpp::none;
    EXPECT_TRUE(o.is_none());
    EXPECT_EQ(Tracker::alive, 0) << "Tracker should be deleted when Option goes None";
  }
}

TEST_F(OptionRcTrackerTest, CopyOptionBumpsCount) {
  {
    xpp::Rc<Tracker>              r = xpp::Rc<Tracker>::make(3);
    xpp::Option<xpp::Rc<Tracker>> o1(r);
    xpp::Option<xpp::Rc<Tracker>> o2 = o1; // copy: +1
    EXPECT_EQ(r.strong_count(), 3u);
  }
  EXPECT_EQ(Tracker::alive, 0);
}

TEST_F(OptionRcTrackerTest, MoveOptionDoesNotBumpCount) {
  {
    xpp::Rc<Tracker>              r = xpp::Rc<Tracker>::make(3);
    xpp::Option<xpp::Rc<Tracker>> o1(r); // count = 2
    EXPECT_EQ(r.strong_count(), 2u);
    xpp::Option<xpp::Rc<Tracker>> o2 = std::move(o1); // count unchanged
    EXPECT_EQ(r.strong_count(), 2u);
    EXPECT_TRUE(o1.is_none());
    EXPECT_TRUE(o2.is_some());
  }
  EXPECT_EQ(Tracker::alive, 0);
}

TEST_F(OptionRcTrackerTest, TakeMovesOutRcCountUnchanged) {
  {
    xpp::Rc<Tracker>              r = xpp::Rc<Tracker>::make(3);
    xpp::Option<xpp::Rc<Tracker>> o(r); // count = 2
    EXPECT_EQ(r.strong_count(), 2u);

    xpp::Rc<Tracker> taken = o.take(); // moves out; count unchanged
    EXPECT_TRUE(o.is_none());
    EXPECT_EQ(r.strong_count(), 2u) << "take() moves ownership, does not bump or drop";
    EXPECT_EQ(taken.get(), r.get());
  }
  EXPECT_EQ(Tracker::alive, 0);
}

TEST_F(OptionRcTrackerTest, UnwrapOnRvalue) {
  {
    xpp::Option<xpp::Rc<Tracker>> o(xpp::Rc<Tracker>::make(5)); // count = 1
    xpp::Rc<Tracker>              r = std::move(o).unwrap();
    EXPECT_EQ(r.strong_count(), 1u);
    EXPECT_EQ(r->value, 5);
  }
  EXPECT_EQ(Tracker::alive, 0);
}

} // namespace

/* ── Allocator parameter tests ──────────────────────────────────────── */

namespace {

struct RcCountingAlloc {
  std::atomic<int> *allocs;
  std::atomic<int> *deallocs;

  RcCountingAlloc(std::atomic<int> *a, std::atomic<int> *d) : allocs(a), deallocs(d) {}

  xpp::Result<xpp::Span<uint8_t>, xpp::AllocError> allocate(xpp::Layout layout) const {
    void *p = ::operator new(layout.size);
    if (!p) return xpp::Result<xpp::Span<uint8_t>, xpp::AllocError>(xpp::err, xpp::AllocError{});
    allocs->fetch_add(1, std::memory_order_relaxed);
    return xpp::Result<xpp::Span<uint8_t>, xpp::AllocError>(
      xpp::ok, xpp::Span<uint8_t>(static_cast<uint8_t *>(p), layout.size));
  }

  void deallocate(void *ptr, xpp::Layout) const {
    deallocs->fetch_add(1, std::memory_order_relaxed);
    ::operator delete(ptr);
  }
};

// EBO: empty Allocator must not inflate any of the handle types.
static_assert(sizeof(xpp::Rc<int, xpp::GlobalAllocator>) == sizeof(int *), "");
static_assert(sizeof(xpp::Option<xpp::Rc<int, xpp::GlobalAllocator>>) == sizeof(int *), "");
static_assert(sizeof(xpp::Weak<int, xpp::GlobalAllocator>) == sizeof(int *), "");

// Stateful Allocator also keeps handles at sizeof(T*) (Allocator in RcInner, not handle).
static_assert(sizeof(xpp::Rc<int, RcCountingAlloc>) == sizeof(int *), "");
static_assert(sizeof(xpp::Option<xpp::Rc<int, RcCountingAlloc>>) == sizeof(int *), "");
static_assert(sizeof(xpp::Weak<int, RcCountingAlloc>) == sizeof(int *), "");

TEST(RcAllocTest, MakeInWithStatefulAllocator) {
  std::atomic<int> allocs{0}, deallocs{0};
  {
    RcCountingAlloc               alloc(&allocs, &deallocs);
    xpp::Rc<int, RcCountingAlloc> r = xpp::Rc<int, RcCountingAlloc>::make_in(alloc, 42);
    EXPECT_EQ(*r, 42);
    EXPECT_EQ(allocs.load(), 1);
    EXPECT_EQ(deallocs.load(), 0);
  }
  EXPECT_EQ(allocs.load(), 1) << "exactly one allocation for the RcInner";
  EXPECT_EQ(deallocs.load(), 1) << "deallocated when last strong drops";
}

TEST(RcAllocTest, ThrowingConstructorReturnsTheBlockToItsAllocator) {
  struct Failure {};
  struct Item {
    Item() {
      throw Failure{};
    }
  };
  std::atomic<int> allocs{0}, deallocs{0};
  RcCountingAlloc  alloc(&allocs, &deallocs);
  EXPECT_THROW((xpp::Rc<Item, RcCountingAlloc>::make_in(alloc)), Failure);
  EXPECT_EQ(allocs.load(), 1);
  EXPECT_EQ(deallocs.load(), 1);
}

TEST(RcAllocTest, MakeSfinaeDispatchesOnFirstArg) {
  std::atomic<int> allocs{0}, deallocs{0};
  RcCountingAlloc  alloc(&allocs, &deallocs);

  // make(alloc, 42) — first arg is Allocator → uses alloc instance.
  xpp::Rc<int, RcCountingAlloc> r = xpp::Rc<int, RcCountingAlloc>::make(alloc, 42);
  EXPECT_EQ(*r, 42);
  EXPECT_EQ(allocs.load(), 1);
}

TEST(RcAllocTest, OverAlignedValueDropsBeforeItsLastWeakReference) {
  struct alignas(128) Value {
    explicit Value(int &drops) : drops(drops) {}
    ~Value() {
      ++drops;
    }
    int &drops;
  };
  int              drops = 0;
  xpp::Weak<Value> weak;
  {
    auto value = xpp::Rc<Value>::make(drops);
    weak       = xpp::Rc<Value>::downgrade(value);
    EXPECT_EQ(reinterpret_cast<std::uintptr_t>(value.get()) % alignof(Value), 0u);
    EXPECT_TRUE(weak.upgrade());
  }
  EXPECT_EQ(drops, 1);
  EXPECT_FALSE(weak.upgrade());
}

TEST(RcAllocTest, StatefulAllocatorSurvivesWeakOutlivingStrong) {
  // The trickiest path: weak outlives strong, so the Allocator must be
  // moved out of RcInner when the last weak drops (since the memory
  // containing it is being freed).
  std::atomic<int> allocs{0}, deallocs{0};
  RcCountingAlloc  alloc(&allocs, &deallocs);

  {
    xpp::Weak<int, RcCountingAlloc> w;
    {
      xpp::Rc<int, RcCountingAlloc> r = xpp::Rc<int, RcCountingAlloc>::make_in(alloc, 7);
      w                               = xpp::Rc<int, RcCountingAlloc>::downgrade(r);
      EXPECT_EQ(allocs.load(), 1);
      EXPECT_EQ(deallocs.load(), 0);
    } // r drops: T destroyed, but inner memory stays (weak still alive)
    EXPECT_EQ(deallocs.load(), 0) << "inner not freed while weak alive";

    // upgrade fails (strong == 0) but is safe.
    EXPECT_TRUE(w.upgrade().is_none());
  } // w drops: now inner is freed
  EXPECT_EQ(allocs.load(), 1);
  EXPECT_EQ(deallocs.load(), 1);
}

TEST(RcAllocTest, CloneAndDropWithStatefulAllocator) {
  std::atomic<int> allocs{0}, deallocs{0};
  RcCountingAlloc  alloc(&allocs, &deallocs);

  {
    xpp::Rc<int, RcCountingAlloc> r = xpp::Rc<int, RcCountingAlloc>::make_in(alloc, 1);
    xpp::Rc<int, RcCountingAlloc> s = r.clone();
    xpp::Rc<int, RcCountingAlloc> t = r;
    EXPECT_EQ(r.strong_count(), 3u);
    EXPECT_EQ(allocs.load(), 1) << "clones share the inner, no new alloc";
  }
  EXPECT_EQ(deallocs.load(), 1) << "one dealloc when last clone drops";
}

TEST(RcAllocTest, UpgradeBumpsStrongWithStatefulAllocator) {
  std::atomic<int> allocs{0}, deallocs{0};
  RcCountingAlloc  alloc(&allocs, &deallocs);

  {
    xpp::Rc<int, RcCountingAlloc>   r = xpp::Rc<int, RcCountingAlloc>::make_in(alloc, 9);
    xpp::Weak<int, RcCountingAlloc> w = xpp::Rc<int, RcCountingAlloc>::downgrade(r);
    EXPECT_EQ(r.strong_count(), 1u);

    xpp::Option<xpp::Rc<int, RcCountingAlloc>> upgraded = w.upgrade();
    ASSERT_TRUE(upgraded.is_some());
    EXPECT_EQ(r.strong_count(), 2u);

    xpp::Rc<int, RcCountingAlloc> r2 = std::move(upgraded).unwrap();
    EXPECT_EQ(*r2, 9);
  }
  EXPECT_EQ(deallocs.load(), 1);
}

TEST(RcAllocTest, CovariantCtorWithSameAlloc) {
  struct Base {
    int x;
    explicit Base(int v) : x(v) {}
  };
  struct Derived : Base {
    explicit Derived(int v) : Base(v) {}
  };

  std::atomic<int> allocs{0}, deallocs{0};
  RcCountingAlloc  alloc(&allocs, &deallocs);

  {
    xpp::Rc<Derived, RcCountingAlloc> d = xpp::Rc<Derived, RcCountingAlloc>::make_in(alloc, 77);
    xpp::Rc<Base, RcCountingAlloc>    b = d; // covariant, same Allocator
    EXPECT_EQ(b->x, 77);
    EXPECT_EQ(d.strong_count(), 2u);
  }
  EXPECT_EQ(deallocs.load(), 1);
}

} // namespace

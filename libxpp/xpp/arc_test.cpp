/*
 * Copyright 2025 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * arc_test.cpp - Tests for Arc<T>, Option<Arc<T>>, and ArcWeak<T>.
 *
 * Covers the same surface as rc_test.cpp + weak_test.cpp, plus a
 * concurrency smoke test: N threads each clone + drop an Arc M
 * times; final strong count must equal the number of survivors, no
 * leaks. ASan / TSan in CI catches torn counts and use-after-free
 * the deterministic Tracker count assertion wouldn't notice on its
 * own.
 */

#include <atomic>
#include <stdexcept>
#include <thread>
#include <type_traits>
#include <utility>

#include <xpp/allocator.h>
#include <xpp/arc.h>
#include <xpp/option.h>
#include <xpp/test.h>
#include <xpp/vec.h>

/* ── Compile-time guarantees ─────────────────────────────────────────── */

static_assert(sizeof(xpp::Arc<int>) == sizeof(int *), "Arc<int> must be sizeof(int*)");
static_assert(sizeof(xpp::Option<xpp::Arc<int>>) == sizeof(int *),
              "Option<Arc<int>> niche optimisation broken");
static_assert(sizeof(xpp::ArcWeak<int>) == sizeof(int *), "ArcWeak<int> must be sizeof(int*)");

static_assert(std::is_copy_constructible<xpp::Arc<int>>::value, "Arc must be copyable");
static_assert(std::is_move_constructible<xpp::Arc<int>>::value, "Arc must be movable");
static_assert(!std::is_default_constructible<xpp::Arc<int>>::value,
              "Arc must NOT be default-constructible (always non-null)");
static_assert(std::is_default_constructible<xpp::ArcWeak<int>>::value,
              "ArcWeak must default-construct (yields null)");

namespace {

/* ── Tracker fixture ────────────────────────────────────────────────── */

struct Tracker {
  static std::atomic<int> alive;
  int                     value;

  explicit Tracker(int v = 0) : value(v) {
    alive.fetch_add(1, std::memory_order_relaxed);
  }
  Tracker(const Tracker &)            = delete;
  Tracker(Tracker &&)                 = delete;
  Tracker &operator=(const Tracker &) = delete;
  Tracker &operator=(Tracker &&)      = delete;
  ~Tracker() {
    alive.fetch_sub(1, std::memory_order_relaxed);
  }
};
std::atomic<int> Tracker::alive{0};

class ArcTrackerTest : public xpp::test::Fixture {
protected:
  void set_up() override {
    Tracker::alive.store(0, std::memory_order_relaxed);
  }
  void tear_down() override {
    EXPECT_EQ(Tracker::alive.load(), 0) << "leak: Trackers still alive";
  }
};

/* ── Basics: Arc::make, copy/move, strong count, drop ─────────────────── */

TEST_F(ArcTrackerTest, MakeArcCountStartsAtOne) {
  {
    xpp::Arc<Tracker> a = xpp::Arc<Tracker>::make(42);
    EXPECT_EQ(a->value, 42);
    EXPECT_EQ(a.strong_count(), 1u);
    EXPECT_EQ(a.weak_count(), 0u);
  }
  EXPECT_EQ(Tracker::alive.load(), 0);
}

TEST_F(ArcTrackerTest, TryMakeReportsAllocationFailureBeforeConstructingTheValue) {
  struct FailingAllocator {
    xpp::Result<xpp::Span<uint8_t>, xpp::AllocError> allocate(xpp::Layout) const {
      return xpp::err(xpp::AllocError{});
    }
    void deallocate(void *, xpp::Layout) const {
      ADD_FAILURE() << "no allocation to release";
    }
  };
  auto failed = xpp::Arc<Tracker, FailingAllocator>::try_make(10);
  ASSERT_TRUE(failed.is_err());
  EXPECT_EQ(Tracker::alive.load(), 0);
  auto created = xpp::Arc<Tracker>::try_make(11);
  ASSERT_TRUE(created);
  EXPECT_EQ((*created)->value, 11);
  EXPECT_EQ(created->strong_count(), 1u);
}

TEST_F(ArcTrackerTest, CopyBumpsStrong) {
  {
    xpp::Arc<Tracker> a = xpp::Arc<Tracker>::make(7);
    {
      xpp::Arc<Tracker> b = a;
      EXPECT_EQ(a.strong_count(), 2u);
      EXPECT_EQ(b.strong_count(), 2u);
      EXPECT_EQ(a.get(), b.get());
    }
    EXPECT_EQ(a.strong_count(), 1u);
  }
  EXPECT_EQ(Tracker::alive.load(), 0);
}

TEST_F(ArcTrackerTest, MoveDoesNotBumpStrong) {
  {
    xpp::Arc<Tracker> a = xpp::Arc<Tracker>::make(5);
    xpp::Arc<Tracker> b = std::move(a);
    EXPECT_EQ(b.strong_count(), 1u);
    EXPECT_EQ(b->value, 5);
  }
  EXPECT_EQ(Tracker::alive.load(), 0);
}

TEST_F(ArcTrackerTest, CloneEqualsCopy) {
  {
    xpp::Arc<Tracker> a = xpp::Arc<Tracker>::make(1);
    xpp::Arc<Tracker> b = a.clone();
    xpp::Arc<Tracker> c = xpp::Arc<Tracker>::clone(a); // Rust spelling
    EXPECT_EQ(a.strong_count(), 3u);
  }
  EXPECT_EQ(Tracker::alive.load(), 0);
}

/* ── Option<Arc<T>> niche ────────────────────────────────────────────── */

TEST_F(ArcTrackerTest, OptionArcDefaultIsNone) {
  xpp::Option<xpp::Arc<Tracker>> o;
  EXPECT_TRUE(o.is_none());
}

TEST_F(ArcTrackerTest, OptionArcFromArcBumpsStrong) {
  {
    xpp::Arc<Tracker>              a = xpp::Arc<Tracker>::make(3);
    xpp::Option<xpp::Arc<Tracker>> o(a);
    EXPECT_TRUE(o.is_some());
    EXPECT_EQ(a.strong_count(), 2u);
  }
  EXPECT_EQ(Tracker::alive.load(), 0);
}

TEST_F(ArcTrackerTest, OptionArcTakeDoesNotChangeStrong) {
  {
    xpp::Arc<Tracker>              a = xpp::Arc<Tracker>::make(8);
    xpp::Option<xpp::Arc<Tracker>> o(a);
    EXPECT_EQ(a.strong_count(), 2u);

    xpp::Arc<Tracker> taken = o.take();
    EXPECT_TRUE(o.is_none());
    EXPECT_EQ(a.strong_count(), 2u) << "take is move, not clone";
    EXPECT_EQ(taken.get(), a.get());
  }
  EXPECT_EQ(Tracker::alive.load(), 0);
}

/* ── ArcWeak basics ──────────────────────────────────────────────────── */

TEST_F(ArcTrackerTest, ArcWeakDefaultIsNull) {
  xpp::ArcWeak<Tracker> w;
  EXPECT_TRUE(w.is_expired());
  EXPECT_TRUE(w.upgrade().is_none());
}

TEST_F(ArcTrackerTest, ArcDowngradeAndUpgrade) {
  {
    xpp::Arc<Tracker>     a = xpp::Arc<Tracker>::make(11);
    xpp::ArcWeak<Tracker> w = xpp::Arc<Tracker>::downgrade(a);
    EXPECT_EQ(a.weak_count(), 1u);
    EXPECT_FALSE(w.is_expired());

    xpp::Option<xpp::Arc<Tracker>> upgraded = w.upgrade();
    ASSERT_TRUE(upgraded.is_some());
    EXPECT_EQ(a.strong_count(), 2u);

    xpp::Arc<Tracker> b = std::move(upgraded).unwrap();
    EXPECT_EQ(b->value, 11);
  }
  EXPECT_EQ(Tracker::alive.load(), 0);
}

TEST_F(ArcTrackerTest, ArcWeakUpgradeAfterAllStrongsGoneIsNone) {
  xpp::ArcWeak<Tracker> w;
  {
    xpp::Arc<Tracker> a = xpp::Arc<Tracker>::make(13);
    w                   = xpp::ArcWeak<Tracker>(a);
  } // strong gone, Tracker destroyed
  EXPECT_EQ(Tracker::alive.load(), 0);
  EXPECT_TRUE(w.is_expired());
  EXPECT_TRUE(w.upgrade().is_none());
}

TEST_F(ArcTrackerTest, ArcWeakOutlivingAllStrongsDoesNotLeakInner) {
  {
    xpp::ArcWeak<Tracker> w;
    {
      xpp::Arc<Tracker> a = xpp::Arc<Tracker>::make(17);
      w                   = xpp::ArcWeak<Tracker>(a);
    }
    EXPECT_EQ(Tracker::alive.load(), 0);
    EXPECT_TRUE(w.is_expired());
  } // w dies → inner deallocated; ASan in CI confirms no leak
  EXPECT_EQ(Tracker::alive.load(), 0);
}

/* ── Concurrency smoke test ──────────────────────────────────────────── */

TEST_F(ArcTrackerTest, ClonesAndDropsAcrossThreadsDoNotLeak) {
  constexpr int k_threads    = 8;
  constexpr int k_iterations = 10000;

  {
    xpp::Arc<Tracker>        root = xpp::Arc<Tracker>::make(0);
    xpp::Vec<std::thread>    ts(k_threads);

    for (int i = 0; i < k_threads; ++i) {
      ts.push(std::thread([root]() {
        // Each thread takes a copy on entry, then clones & drops in a
        // loop. If any drop/clone races corrupt the count, total
        // alive Trackers at the end won't be 1.
        for (int j = 0; j < k_iterations; ++j) {
          xpp::Arc<Tracker> local = root.clone();
          (void)local; // dropped immediately
        }
      }));
    }
    for (auto &t : ts)
      t.join();

    // After every thread joined, only `root` should hold the Arc.
    EXPECT_EQ(root.strong_count(), 1u);
    EXPECT_EQ(Tracker::alive.load(), 1);
  }
  EXPECT_EQ(Tracker::alive.load(), 0);
}

TEST_F(ArcTrackerTest, UpgradeRacesWithLastDropEitherSomeOrNone) {
  // Many threads each race to upgrade against a single dropping
  // thread. Result of any single upgrade is either Some (we got
  // there before the last drop completed) or None (we didn't), and
  // either is OK — what matters is no UB / no count drift.
  constexpr int k_threads = 8;

  for (int trial = 0; trial < 200; ++trial) {
    xpp::Arc<Tracker>     a = xpp::Arc<Tracker>::make(trial);
    xpp::ArcWeak<Tracker> w = xpp::Arc<Tracker>::downgrade(a);

    std::atomic<int>         observed_some{0};
    xpp::Vec<std::thread>    ts(k_threads);

    for (int i = 0; i < k_threads; ++i) {
      ts.push(std::thread([&w, &observed_some]() {
        xpp::Option<xpp::Arc<Tracker>> r = w.upgrade();
        if (r.is_some()) {
          observed_some.fetch_add(1, std::memory_order_relaxed);
          // dropped here
        }
      }));
    }

    // Main thread drops the only strong reference concurrent with
    // the upgrade attempts.
    a = xpp::Arc<Tracker>::make(-1); // overwrite drops original
    (void)a;                         // suppress unused warning in release

    for (auto &t : ts)
      t.join();
    // No specific count to assert beyond "no UB and no leak" — both
    // are checked by ASan/TSan + the tear_down Tracker count.
    (void)observed_some;
  }
  // Tracker count returns to 0 once a falls out of scope on each iteration.
}

/* ── Allocator parameter tests ──────────────────────────────────────── */

// Stateful allocator that counts allocate/deallocate calls. Mirrors
// the CountingAllocator in allocator_test.cpp but with a copyable
// counter so it can be passed around by value into ArcInner.
struct ArcCountingAlloc {
  std::atomic<int> *allocs;
  std::atomic<int> *deallocs;

  ArcCountingAlloc(std::atomic<int> *a, std::atomic<int> *d) : allocs(a), deallocs(d) {}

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

// Compile-time: EBO must keep sizeof unchanged for empty Allocator.
static_assert(sizeof(xpp::Arc<int, xpp::GlobalAllocator>) == sizeof(int *),
              "Arc<T, GlobalAllocator> must be sizeof(T*)");
static_assert(sizeof(xpp::Option<xpp::Arc<int, xpp::GlobalAllocator>>) == sizeof(int *),
              "Option<Arc<T, GlobalAllocator>> niche broken");
static_assert(sizeof(xpp::ArcWeak<int, xpp::GlobalAllocator>) == sizeof(int *),
              "ArcWeak<T, GlobalAllocator> must be sizeof(T*)");

// Compile-time: stateful Allocator also keeps Arc/ArcWeak/Option at sizeof(T*).
// (Allocator lives in ArcInner, not in the handle.)
static_assert(sizeof(xpp::Arc<int, ArcCountingAlloc>) == sizeof(int *),
              "Arc<T, StatefulAlloc> must still be sizeof(T*)");
static_assert(sizeof(xpp::Option<xpp::Arc<int, ArcCountingAlloc>>) == sizeof(int *),
              "Option<Arc<T, StatefulAlloc>> niche still works");
static_assert(sizeof(xpp::ArcWeak<int, ArcCountingAlloc>) == sizeof(int *),
              "ArcWeak<T, StatefulAlloc> must still be sizeof(T*)");

TEST(ArcAllocTest, MakeWithGlobalAllocatorMatchesExistingBehavior) {
  // Explicit GlobalAllocator: default-constructed, behavior matches the
  // historical single-arg Arc<T>::make.
  xpp::Arc<int> a = xpp::Arc<int>::make(123);
  EXPECT_EQ(*a, 123);
  EXPECT_EQ(a.strong_count(), 1u);
}

TEST(ArcAllocTest, MakeInWithStatefulAllocator) {
  std::atomic<int> allocs{0}, deallocs{0};
  {
    ArcCountingAlloc                alloc(&allocs, &deallocs);
    xpp::Arc<int, ArcCountingAlloc> a = xpp::Arc<int, ArcCountingAlloc>::make_in(alloc, 99);
    EXPECT_EQ(*a, 99);
    EXPECT_EQ(allocs.load(), 1);
    EXPECT_EQ(deallocs.load(), 0);
  }
  EXPECT_EQ(allocs.load(), 1) << "exactly one allocation for the ArcInner";
  EXPECT_EQ(deallocs.load(), 1) << "deallocated when last strong drops";
}

TEST(ArcAllocTest, ThrowingConstructorReturnsTheBlockToItsAllocator) {
  struct Fails {
    Fails() {
      throw std::invalid_argument("construction failed");
    }
  };
  std::atomic<int> allocs{0}, deallocs{0};
  ArcCountingAlloc alloc(&allocs, &deallocs);
  using Arc = xpp::Arc<Fails, ArcCountingAlloc>;
  EXPECT_THROW(Arc::make_in(alloc), std::invalid_argument);
  EXPECT_EQ(allocs.load(), 1);
  EXPECT_EQ(deallocs.load(), 1);
}

TEST(ArcAllocTest, MakeSfinaeDispatchesOnFirstArg) {
  std::atomic<int> allocs{0}, deallocs{0};
  ArcCountingAlloc alloc(&allocs, &deallocs);

  // make(alloc, 42) — first arg is Allocator → uses alloc instance.
  xpp::Arc<int, ArcCountingAlloc> a = xpp::Arc<int, ArcCountingAlloc>::make(alloc, 42);
  EXPECT_EQ(*a, 42);
  EXPECT_EQ(allocs.load(), 1);

  // make(7) — first arg is int (not Allocator) → default-constructs Allocator.
  // ArcCountingAlloc is not default-constructible, so this would fail
  // to compile if uncommented; we rely on the SFINAE path firing only
  // when default-construction is possible. Skip for this allocator.
  (void)a;
}

TEST(ArcAllocTest, StatefulAllocatorSurvivesWeakOutlivingStrong) {
  // The trickiest path: weak outlives strong, so the Allocator must be
  // moved out of ArcInner when the last weak drops (since the memory
  // containing it is being freed).
  std::atomic<int> allocs{0}, deallocs{0};
  ArcCountingAlloc alloc(&allocs, &deallocs);

  {
    xpp::ArcWeak<int, ArcCountingAlloc> w;
    {
      xpp::Arc<int, ArcCountingAlloc> a = xpp::Arc<int, ArcCountingAlloc>::make_in(alloc, 7);
      w                                 = xpp::Arc<int, ArcCountingAlloc>::downgrade(a);
      EXPECT_EQ(allocs.load(), 1);
      EXPECT_EQ(deallocs.load(), 0);
    } // a drops: T destroyed, but inner memory stays (weak still alive)
    EXPECT_EQ(deallocs.load(), 0) << "inner not freed while weak alive";

    // upgrade fails (strong == 0) but is safe.
    EXPECT_TRUE(w.upgrade().is_none());
  } // w drops: now inner is freed
  EXPECT_EQ(allocs.load(), 1);
  EXPECT_EQ(deallocs.load(), 1);
}

TEST(ArcAllocTest, StatefulAllocatorWithOptionArc) {
  std::atomic<int> allocs{0}, deallocs{0};
  ArcCountingAlloc alloc(&allocs, &deallocs);

  {
    xpp::Option<xpp::Arc<int, ArcCountingAlloc>> o;
    EXPECT_TRUE(o.is_none());

    xpp::Arc<int, ArcCountingAlloc> a = xpp::Arc<int, ArcCountingAlloc>::make_in(alloc, 5);
    o                                 = a; // bump strong
    EXPECT_EQ(a.strong_count(), 2u);
    EXPECT_EQ(allocs.load(), 1);
  }
  EXPECT_EQ(deallocs.load(), 1);
}

TEST(ArcAllocTest, CloneAndDropWithStatefulAllocator) {
  std::atomic<int> allocs{0}, deallocs{0};
  ArcCountingAlloc alloc(&allocs, &deallocs);

  {
    xpp::Arc<int, ArcCountingAlloc> a = xpp::Arc<int, ArcCountingAlloc>::make_in(alloc, 1);
    xpp::Arc<int, ArcCountingAlloc> b = a.clone();
    xpp::Arc<int, ArcCountingAlloc> c = a;
    EXPECT_EQ(a.strong_count(), 3u);
    EXPECT_EQ(allocs.load(), 1) << "clones share the inner, no new alloc";
  }
  EXPECT_EQ(deallocs.load(), 1) << "one dealloc when last clone drops";
}

TEST(ArcAllocTest, CovariantCtorWithSameAlloc) {
  struct Base {
    int x;
    explicit Base(int v) : x(v) {}
  };
  struct Derived : Base {
    explicit Derived(int v) : Base(v) {}
  };

  std::atomic<int> allocs{0}, deallocs{0};
  ArcCountingAlloc alloc(&allocs, &deallocs);

  {
    xpp::Arc<Derived, ArcCountingAlloc> d = xpp::Arc<Derived, ArcCountingAlloc>::make_in(alloc, 77);
    xpp::Arc<Base, ArcCountingAlloc>    b = d; // covariant, same Allocator
    EXPECT_EQ(b->x, 77);
    EXPECT_EQ(d.strong_count(), 2u);
  }
  EXPECT_EQ(deallocs.load(), 1);
}

} // namespace

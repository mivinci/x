# Testing with xpp

Include `<xpp/test.h>` to declare a case. Each executable owns a registry. CTest
selects executables, and the runner selects individual cases by `Suite.Case`.

```cpp
#include <xpp/test.h>

TEST(Math, Addition) {
  int value = 40;
  REQUIRE(value > 0);
  EXPECT_EQ(value + 2, 42);
}
```

## Build a test executable

The Core component supplies a C++11 runner. Link `xpp::test_main` for the entry
point. Add the component under test just as you would for an application.

```cmake
cmake_minimum_required(VERSION 3.16)
project(checks LANGUAGES CXX)
find_package(x CONFIG REQUIRED COMPONENTS core)
enable_testing()
add_executable(checks checks.cpp)
target_link_libraries(checks PRIVATE xpp::test_main)
add_test(NAME checks COMMAND checks)
```

For asynchronous tests, request the `runtime` component and link
`xpp::runtime` alongside `xpp::test_main`. CMake enables the runtime adapter
when a target uses that component. When compiling directly, include
`<xpp/test/async.h>` beside `<xpp/test.h>` and link the runtime dependencies.

For a custom entry point, link `xpp::test`, include `<xpp/test/runner.h>`
and return `xpp::test::run(argc, argv)` from `main`. Process any application
arguments before calling the runner.

If a translation unit uses another library's test macros, include
`<xpp/test/prefixed.h>` for `XPP_TEST`, `XPP_EXPECT_EQ` and `XPP_REQUIRE`.
The default entry point diagnoses occupied short names at inclusion time.
Give each executable a single runner. A different test framework has its own
registry. The standalone `<xpp/test/runtime.h>` controller works independently
of either macro entry point.

## Select an execution environment

| Declaration | Execution |
| --- | --- |
| `TEST(Suite, Name)` | Synchronous `void` body on the runner thread |
| `TEST(Suite, Name, async)` | An `xpp::Promise<void>` body on a fresh current-thread runtime |
| `TEST(Suite, Name, workers(4))` | A pinned root with four worker loops and migratable scoped children |
| `TEST(Suite, Name, paused, 10)` | Virtual time with a 10 ms case deadline |

The optional fourth argument is a deadline in milliseconds. It defaults to
30,000 and covers asynchronous setup, the body and scoped descendants.
The runner calls `block_on` and waits through cancellation and cleanup.
Use [scoped tasks](promise/structured.md) to keep a child's work in the case.
Dropping a join handle leaves the child in the group.

```cpp
#include <xpp/promise.h>
#include <xpp/test.h>

TEST(Timer, ChildFinishes, paused, 10) {
  xpp::test::tasks().spawn([] { return xpp::after(7); }).detach();
  return xpp::resolve();
}

TEST(Pool, ExecutesWork, workers(4)) {
  REQUIRE(xpp::test::executors().len() == 4);
  auto child = xpp::test::tasks().spawn([] { return 6 * 7; });
  return child.join().then([](int value) { EXPECT_EQ(value, 42); });
}
```

Use `spawn_local` on the group for thread-bound work. Reserve `spawn_service`
for a service that should stop when ordinary work finishes. A submission
through `xpp::spawn` or an executor starts an independent root. Keep and join
its handle when the test depends on its completion. A late failure from an
independent root is reported while teardown joins it. Only a member of the
cleanup scope can cancel that scope with a fatal assertion. Join external
threads before the case returns.

The deadline follows `xpp::task::scope_for` semantics. Once the deadline has
expired, a queued continuation cannot start. Cancellation is cooperative.
Give CTest a process-level `TIMEOUT` to bound a blocking call.

## Assertions and control flow

`EXPECT(expr)` and `EXPECT_EQ(a, b)` record a failure and continue.
`REQUIRE(expr)` records a fatal failure and exits the current body.
The operands are evaluated once. Append `<<` to a check to supply details
that the runner evaluates only on failure. Use `SCOPED_TRACE(value)` for
context shared by checks in the same lexical scope.

C++11 asynchronous cases return a Promise chain. In a free helper returning
`xpp::Promise<void>`, write `REQUIRE(condition, return)` to propagate failure.
In C++20 coroutine bodies and helpers, use `REQUIRE(condition, co_await)`.

```cpp
#include <xpp/promise.h>
#include <xpp/test.h>

#if XPP_HAS_COROUTINES
TEST(Timer, Coroutine, async) {
  co_await xpp::after(1);
  auto answer = co_await xpp::resolve(42);
  REQUIRE(answer > 0, co_await);
  EXPECT_EQ(answer, 42);
}
#endif
```

A fatal check notifies the runner even if the task's join handle is detached
or a `JoinSet` result goes unread. The failed Promise propagates through
`.then()`, `co_await` and `.into_result()` up to the test boundary. A normal
operation's cancellation remains available as an `xpp::AsyncError`.

Use `ASSERT_TRUE`, `ASSERT_EQ` and `FAIL()` in a synchronous `void` helper or a
`void` callback inside an async case. They return from the current function.
For a chain that must stop before the next continuation, give the callback
an explicit `-> xpp::Promise<void>` return type and use `REQUIRE(condition, return)`.
In synchronous code, use `ASSERT_NO_FATAL_FAILURE(helper())` in the caller
to stop it as well. Use `SKIP() << "reason"` when a prerequisite is
unavailable. A failure already recorded takes precedence over a skip.
`EXPECT_THROW` and `ASSERT_THROW` require `XPP_ENABLE_EXCEPTIONS=ON`.
`EXPECT_DEATH` and `EXPECT_EXIT` rerun the selected case in a fresh process
and check its termination and standard error.

## Fixtures and parameters

A fixture lives until its case has finished cleaning up. Each repetition and
parameter value gets a fresh instance. Override `set_up()` and `tear_down()`
on `xpp::test::Fixture`. For asynchronous hooks, derive from
`xpp::test::AsyncFixture` and override `set_up_async()` and
`tear_down_async()`. Both return `xpp::Promise<void>`. The latter runs in
a fresh scope on the same runtime with its own 30,000 ms deadline, including
when asynchronous setup failed.

Define static `set_up_suite()` and `tear_down_suite()` hooks for resources shared
by a suite. They run once per selected suite and repetition. All selected cases
in a suite must agree on both hooks, including when using `--shuffle`.

```cpp
#include <xpp/test.h>

class Buffer : public xpp::test::ParamFixture<unsigned> {};

TEST_P(Buffer, HasCapacity) {
  EXPECT_GT(param(), 0u);
}

INSTANTIATE_TEST_SUITE_P(Small, Buffer, xpp::test::values(1u, 8u));
```

An array also works as the third argument. The resulting cases are
`Small/Buffer.HasCapacity/0` and `Small/Buffer.HasCapacity/1`. For a fixture
template, pass `xpp::test::Types<T, U>` to `TYPED_TEST_SUITE` and use
`TYPED_TEST` with `TypeParam` in the body.

`xpp::test::temp_dir()` returns an `xpp::Result<xpp::Path, int>` containing a
borrowed native path or an OS error. The runner creates the directory on
first use and removes it after teardown. Independent processes and repeated
tests get separate directories.

## Control time and replay

For step-by-step assertions, create an `xpp::test::Runtime` inside a
synchronous case. Its [paused clock](promise/timers.md#test-with-a-paused-clock)
supports `run_until_idle()`, `advance(ms)` and `elapse(ms)`. For blocking
`.await()` calls on real I/O, use `xpp::test::Runtime rt(xpp::test::Clock::Real)`.

With `X_SIMULATION=ON`, include `<xpp/test/simulation/check.h>` in a
synchronous case and pass a seed and a `void(xpp::test::Simulation &)`
scenario to `xpp::test::simulate`. A failure reports the seed, scheduling
policy, decision count and a command to replay the saved journal.
The runner writes the journal in the working directory. Set `XPP_SIM_REPLAY`
to read that file on a subsequent run. See [simulation testing](promise/simulation.md)
for controlling worker scheduling and network faults.

## Run selected cases

```sh
./checks --list
./checks --filter='Math.*:Timer.*-Timer.Slow'
./checks --shuffle --seed=42 --repeat=3 --fail-fast
./checks --json=results.json
```

Filters use `*` and `?` wildcards. Separate alternatives with `:` and put
exclusions after `-`. A seed enables shuffling. The JSON report contains
one record per case and iteration with its status and diagnostics.
The runner returns 0 on success, 1 for a failed test and 2 for runner errors
such as a duplicate case, an invalid option or an empty selection.

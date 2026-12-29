/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include <gtest/gtest.h>
#include <xpp/promise/combinators.h>
#include <xpp/runtime.h>
#include <xpp/task/budget.h>
#include <xpp/task/scope.h>
#include <xpp/task/spawn.h>
#include <xpp/tracing/dispatch.h>
#include <xpp/tracing/instrument.h>
#include <xpp/tuple.h>

namespace xpp {
namespace {

using tracing::Event;
using tracing::Subscriber;

struct Message {
  std::string bytes;
};

struct Record {
  xTraceKind kind    = xTraceKind_TaskSubmit;
  uint64_t   task_id = 0;
  uint64_t   subject = 0;
  uint64_t   value   = 0;
};

struct TraceState {
  std::mutex              mutex;
  std::condition_variable changed;
  std::vector<Message>    messages;
  std::vector<Record>     records;
  uint64_t                flushes = 0;
  uint64_t                closes  = 0;
};

struct TraceLayer {
  std::shared_ptr<TraceState> state;

  explicit TraceLayer(std::shared_ptr<TraceState> value) : state(std::move(value)) {}

  void on_event(const Event &event, const tracing::Context &) {
    Message message;
    message.bytes.assign(event.message().data(), event.message().size());
    std::lock_guard<std::mutex> lock(state->mutex);
    state->messages.push_back(std::move(message));
  }

#if X_TRACING
  void on_runtime(const xTraceRecord &record) {
    Record saved;
    saved.kind    = record.kind;
    saved.task_id = record.task_id;
    saved.subject = record.subject;
    saved.value   = record.value;
    std::lock_guard<std::mutex> lock(state->mutex);
    state->records.push_back(saved);
  }
#endif

  void flush() {
    {
      std::lock_guard<std::mutex> lock(state->mutex);
      ++state->flushes;
    }
    state->changed.notify_all();
  }

  void close() {
    {
      std::lock_guard<std::mutex> lock(state->mutex);
      ++state->closes;
    }
    state->changed.notify_all();
  }
};

Subscriber make_subscriber(const std::shared_ptr<TraceState> &state) {
  auto builder = tracing::registry();
  builder.emplace<TraceLayer>(state).runtime_buffer(1, 256);
  auto built = builder.build();
  EXPECT_TRUE(built.is_ok());
  return built.is_ok() ? std::move(built).unwrap() : Subscriber();
}

uint64_t flush_count(const std::shared_ptr<TraceState> &state) {
  std::lock_guard<std::mutex> lock(state->mutex);
  return state->flushes;
}

uint64_t close_count(const std::shared_ptr<TraceState> &state) {
  std::lock_guard<std::mutex> lock(state->mutex);
  return state->closes;
}

bool wait_for_flush(const std::shared_ptr<TraceState> &state, uint64_t expected = 1) {
  TraceState                  *raw = state.get();
  std::unique_lock<std::mutex> lock(raw->mutex);
  return raw->changed.wait_for(lock, std::chrono::seconds(5),
                               [raw, expected] { return raw->flushes >= expected; });
}

void expect_shutdown_flush(const std::shared_ptr<TraceState> &state) {
  EXPECT_TRUE(wait_for_flush(state, 1)) << "Runtime shutdown did not flush its subscriber";
  EXPECT_EQ(flush_count(state), 1u);
  EXPECT_EQ(close_count(state), 0u);
}

std::vector<Message> messages(const std::shared_ptr<TraceState> &state) {
  std::lock_guard<std::mutex> lock(state->mutex);
  return state->messages;
}

#if X_TRACING
std::vector<Record> records(const std::shared_ptr<TraceState> &state) {
  std::lock_guard<std::mutex> lock(state->mutex);
  return state->records;
}
#endif

struct Checkpoint {
  uint64_t subscriber = 0;
  uint64_t task       = 0;
  uint64_t span       = 0;
};

Checkpoint checkpoint() {
  Checkpoint result;
  result.subscriber = tracing::current().id();
  result.span       = tracing::current_span().id();
#if X_TRACING
  result.task = xTraceCurrent().task_id;
#endif
  return result;
}

struct Observations {
  Checkpoint before;
  Checkpoint after_yield;
  Checkpoint scope_after_children;
  Checkpoint root_after_scope;
  Checkpoint inherited;
  Checkpoint structured_with_default;
  Checkpoint structured_with_span;
  Checkpoint independent;
  uint64_t   explicit_span = 0;
};

void expect_observations(const Observations &actual, uint64_t default_id, uint64_t override_id) {
  EXPECT_EQ(actual.before.subscriber, default_id);
  EXPECT_EQ(actual.after_yield.subscriber, default_id);
  EXPECT_EQ(actual.scope_after_children.subscriber, default_id);
  EXPECT_EQ(actual.root_after_scope.subscriber, default_id);
  EXPECT_EQ(actual.inherited.subscriber, default_id);
  EXPECT_EQ(actual.structured_with_default.subscriber, override_id);
  EXPECT_EQ(actual.structured_with_span.subscriber, override_id);
  EXPECT_EQ(actual.independent.subscriber, default_id);
  EXPECT_EQ(actual.before.span, 0u);
  EXPECT_EQ(actual.after_yield.span, 0u);
  EXPECT_EQ(actual.scope_after_children.span, 0u);
  EXPECT_EQ(actual.root_after_scope.span, 0u);
  EXPECT_EQ(actual.inherited.span, 0u);
  EXPECT_EQ(actual.structured_with_default.span, 0u);
  EXPECT_EQ(actual.independent.span, 0u);
#if X_TRACING
  (void)default_id;
  (void)override_id;
  EXPECT_NE(actual.before.task, 0u);
  EXPECT_EQ(actual.after_yield.task, actual.before.task);
  EXPECT_EQ(actual.root_after_scope.task, actual.before.task);
  EXPECT_NE(actual.scope_after_children.task, 0u);
  EXPECT_NE(actual.scope_after_children.task, actual.before.task);
  EXPECT_NE(actual.inherited.task, 0u);
  EXPECT_NE(actual.inherited.task, actual.scope_after_children.task);
  EXPECT_NE(actual.structured_with_default.task, 0u);
  EXPECT_NE(actual.structured_with_default.task, actual.scope_after_children.task);
  EXPECT_NE(actual.structured_with_span.task, 0u);
  EXPECT_NE(actual.structured_with_span.task, actual.scope_after_children.task);
  EXPECT_NE(actual.independent.task, 0u);
  EXPECT_NE(actual.independent.task, actual.scope_after_children.task);
  EXPECT_NE(actual.explicit_span, 0u);
  EXPECT_EQ(actual.structured_with_span.span, actual.explicit_span);
#else
  EXPECT_EQ(actual.before.task, 0u);
  EXPECT_EQ(actual.after_yield.task, 0u);
  EXPECT_EQ(actual.scope_after_children.task, 0u);
  EXPECT_EQ(actual.root_after_scope.task, 0u);
  EXPECT_EQ(actual.inherited.task, 0u);
  EXPECT_EQ(actual.structured_with_default.task, 0u);
  EXPECT_EQ(actual.structured_with_span.task, 0u);
  EXPECT_EQ(actual.independent.task, 0u);
  EXPECT_EQ(actual.explicit_span, 0u);
#endif
}

Observations run_observations(Runtime &runtime, const Subscriber &override_sub) {
  return runtime.block_on([override_sub] {
    Observations observations;
    observations.before = checkpoint();
    return task::yield_now()
      .then([observations, override_sub]() mutable {
        observations.after_yield = checkpoint();
        return task::scope([observations, override_sub](task::Scope group) mutable {
          auto inherited =
            group.spawn([] { return task::yield_now().then([] { return checkpoint(); }); });
          auto overridden                 = tracing::with_default(override_sub, [] {
            return task::scope([](task::Scope inner) {
              auto child =
                inner.spawn([] { return task::yield_now().then([] { return checkpoint(); }); });
              return child.join();
            });
          });
          auto structured_and_independent = tracing::with_default(override_sub, [group] {
            tracing::Span structured       = tracing::span("structured");
            auto          structured_child = structured.in_scope([group] {
              return group.spawn(
                [] { return task::yield_now().then([] { return checkpoint(); }); });
            });
            auto          independent      = structured.in_scope([group] {
              return task::spawn(
                [] { return task::yield_now().then([] { return checkpoint(); }); });
            });
            return all(structured_child.join(), independent.join())
              .then([structured](xpp::Tuple<Checkpoint, Checkpoint> children) {
                return xpp::make_tuple(xpp::get<0>(children), xpp::get<1>(children),
                                       structured.id());
              });
          });
          return all(inherited.join(), std::move(overridden), std::move(structured_and_independent))
            .then([observations](
                    xpp::Tuple<Checkpoint, Checkpoint, xpp::Tuple<Checkpoint, Checkpoint, uint64_t>>
                      observed) mutable {
              observations.scope_after_children    = checkpoint();
              observations.inherited               = xpp::get<0>(observed);
              observations.structured_with_default = xpp::get<1>(observed);
              const auto &nested                   = xpp::get<2>(observed);
              observations.structured_with_span    = xpp::get<0>(nested);
              observations.independent             = xpp::get<1>(nested);
              observations.explicit_span           = xpp::get<2>(nested);
              return observations;
            });
        });
      })
      .then([](Observations observations) {
        observations.root_after_scope = checkpoint();
        return observations;
      });
  });
}

TEST(TracingRuntimeTaskTest, SerialLocalAndPoolRuntimesKeepTheirOwnDefaults) {
  auto local_state          = std::make_shared<TraceState>();
  auto pool_state           = std::make_shared<TraceState>();
  auto local_override_state = std::make_shared<TraceState>();
  auto pool_override_state  = std::make_shared<TraceState>();
  auto local                = make_subscriber(local_state);
  auto pool                 = make_subscriber(pool_state);
  auto local_override       = make_subscriber(local_override_state);
  auto pool_override        = make_subscriber(pool_override_state);
  ASSERT_TRUE(local);
  ASSERT_TRUE(pool);
  ASSERT_TRUE(local_override);
  ASSERT_TRUE(pool_override);

  {
    auto         runtime = Runtime::builder().subscriber(local).build().expect("runtime setup");
    Observations observations = run_observations(runtime, local_override);
    expect_observations(observations, local.id(), local_override.id());
    runtime.shutdown();
  }
  expect_shutdown_flush(local_state);
  EXPECT_EQ(flush_count(local_override_state), 0u);
  EXPECT_EQ(tracing::current().id(), 0u);
  EXPECT_FALSE(tracing::current_span());
  {
    auto runtime = Runtime::builder().workers(2).subscriber(pool).build().expect("runtime setup");
    Observations observations = run_observations(runtime, pool_override);
    expect_observations(observations, pool.id(), pool_override.id());
    for (unsigned i = 0; i != 4; ++i)
      EXPECT_EQ(
        runtime.spawn([] { return task::yield_now().then([] { return tracing::current().id(); }); })
          .join()
          .await(),
        pool.id());
    runtime.shutdown();
  }
  expect_shutdown_flush(pool_state);
  EXPECT_EQ(flush_count(pool_override_state), 0u);
  EXPECT_EQ(tracing::current().id(), 0u);
  EXPECT_FALSE(tracing::current_span());

  tracing::in_scope(local, [] { tracing::info("after-runtimes"); });
  auto pool_messages = messages(pool_state);
  for (const auto &message : pool_messages)
    EXPECT_NE(message.bytes, "after-runtimes");
  auto local_messages = messages(local_state);
  ASSERT_FALSE(local_messages.empty());
  EXPECT_EQ(local_messages.back().bytes, "after-runtimes");
  EXPECT_EQ(close_count(local_state), 0u);
  EXPECT_EQ(close_count(pool_state), 0u);
}

struct BranchResults {
  Checkpoint before;
  Checkpoint override_branch;
  Checkpoint default_branch;
  Checkpoint scope_restored;
  Checkpoint root_restored;
};

TEST(TracingRuntimeTaskTest, ParallelBranchesKeepTheirSubscribersAfterYield) {
  auto       default_state = std::make_shared<TraceState>();
  auto       branch_state  = std::make_shared<TraceState>();
  Subscriber default_sub   = make_subscriber(default_state);
  Subscriber branch_sub    = make_subscriber(branch_state);
  ASSERT_TRUE(default_sub);
  ASSERT_TRUE(branch_sub);
  auto runtime =
    Runtime::builder().workers(2).subscriber(default_sub).build().expect("runtime setup");

  BranchResults results = runtime.block_on([branch_sub] {
    BranchResults r;
    r.before = checkpoint();
    return task::scope([branch_sub, r](task::Scope group) mutable {
             auto override_branch = group.spawn([branch_sub] {
               return tracing::with_default(branch_sub, [] {
                 return task::yield_now().then([] {
                   tracing::info("override-branch");
                   return checkpoint();
                 });
               });
             });
             auto default_branch  = group.spawn([] {
               return task::yield_now().then([] {
                 tracing::info("runtime-branch");
                 return checkpoint();
               });
             });
             return all(override_branch.join(), default_branch.join())
               .then([r](xpp::Tuple<Checkpoint, Checkpoint> observed) mutable {
                 r.override_branch = xpp::get<0>(observed);
                 r.default_branch  = xpp::get<1>(observed);
                 r.scope_restored  = checkpoint();
                 return r;
               });
           })
      .then([](BranchResults r) {
        r.root_restored = checkpoint();
        return r;
      });
  });

  EXPECT_EQ(results.before.subscriber, default_sub.id());
  EXPECT_EQ(results.override_branch.subscriber, branch_sub.id());
  EXPECT_EQ(results.default_branch.subscriber, default_sub.id());
  EXPECT_EQ(results.scope_restored.subscriber, default_sub.id());
  EXPECT_EQ(results.root_restored.subscriber, default_sub.id());
  EXPECT_EQ(results.before.span, 0u);
  EXPECT_EQ(results.override_branch.span, 0u);
  EXPECT_EQ(results.default_branch.span, 0u);
  EXPECT_EQ(results.scope_restored.span, 0u);
  EXPECT_EQ(results.root_restored.span, 0u);
#if X_TRACING
  EXPECT_NE(results.before.task, 0u);
  EXPECT_EQ(results.root_restored.task, results.before.task);
  EXPECT_NE(results.override_branch.task, 0u);
  EXPECT_NE(results.default_branch.task, 0u);
  EXPECT_NE(results.scope_restored.task, 0u);
  EXPECT_NE(results.scope_restored.task, results.before.task);
  EXPECT_NE(results.override_branch.task, results.default_branch.task);
#else
  EXPECT_EQ(results.before.task, 0u);
  EXPECT_EQ(results.override_branch.task, 0u);
  EXPECT_EQ(results.default_branch.task, 0u);
  EXPECT_EQ(results.scope_restored.task, 0u);
  EXPECT_EQ(results.root_restored.task, 0u);
#endif

  runtime.shutdown();
  expect_shutdown_flush(default_state);
  EXPECT_EQ(flush_count(branch_state), 0u);
  EXPECT_EQ(close_count(branch_state), 0u);
  auto default_messages = messages(default_state);
  ASSERT_EQ(default_messages.size(), 1u);
  EXPECT_EQ(default_messages[0].bytes, "runtime-branch");
  auto branch_messages = messages(branch_state);
  ASSERT_EQ(branch_messages.size(), 1u);
  EXPECT_EQ(branch_messages[0].bytes, "override-branch");
  EXPECT_EQ(tracing::current().id(), 0u);
  EXPECT_FALSE(tracing::current_span());
}

#if X_TRACING
struct TaskCounts {
  unsigned submit  = 0;
  unsigned enqueue = 0;
  unsigned begin   = 0;
  unsigned end     = 0;
  unsigned finish  = 0;
  unsigned publish = 0;
};

struct TaskLifecycle {
  std::map<uint64_t, TaskCounts> tasks;
  unsigned                       mismatches = 0;

  explicit TaskLifecycle(const std::vector<Record> &input) {
    for (const auto &record : input) {
      if (record.kind > xTraceKind_TaskPublish) continue;
      if (!record.task_id || record.task_id != record.subject) {
        ++mismatches;
        continue;
      }
      TaskCounts &counts = tasks[record.task_id];
      switch (record.kind) {
      case xTraceKind_TaskSubmit:
        ++counts.submit;
        break;
      case xTraceKind_TaskEnqueue:
        ++counts.enqueue;
        break;
      case xTraceKind_TaskPollBegin:
        ++counts.begin;
        break;
      case xTraceKind_TaskPollEnd:
        ++counts.end;
        break;
      case xTraceKind_TaskFinish:
        ++counts.finish;
        break;
      case xTraceKind_TaskPublish:
        ++counts.publish;
        break;
      default:
        break;
      }
    }
  }

  bool coherent() const {
    if (mismatches || tasks.empty()) return false;
    for (const auto &entry : tasks) {
      const uint64_t id = entry.first;
      if (!id) return false;
      const TaskCounts &counts = entry.second;
      if (counts.submit != 1 || counts.publish != 1 || counts.finish != 1 || counts.enqueue < 1 ||
          counts.begin < 1 || counts.begin != counts.end)
        return false;
    }
    return true;
  }
};

TEST(TracingRuntimeTaskTest, NativeTaskLifecycleUsesOneStableId) {
  for (unsigned workers = 1; workers <= 2; ++workers) {
    auto       state      = std::make_shared<TraceState>();
    Subscriber subscriber = make_subscriber(state);
    ASSERT_TRUE(subscriber);
    EXPECT_EQ(subscriber.stats().runtime_dropped, 0u);
    {
      auto runtime =
        Runtime::builder().workers(workers).subscriber(subscriber).build().expect("runtime setup");
      auto    shared = runtime.spawn([] { return task::yield_now().then([] { return 9; }); });
      EXPECT_EQ(shared.join().await(), 9);
      for (unsigned i = 0; i != 3; ++i) {
        auto task = runtime.spawn([] { return task::yield_now().then([] { return 9; }); });
        EXPECT_EQ(task.join().await(), 9);
      }
      auto pinned = runtime.executor().spawn([] { return task::yield_now(); });
      pinned.join().await();
      runtime.shutdown();
    }
    expect_shutdown_flush(state);
    EXPECT_EQ(subscriber.stats().runtime_dropped, 0u);
    TaskLifecycle lifecycle(records(state));
    EXPECT_EQ(lifecycle.mismatches, 0u) << "workers=" << workers;
    EXPECT_GE(lifecycle.tasks.size(), 5u) << "workers=" << workers;
    EXPECT_TRUE(lifecycle.coherent()) << "workers=" << workers;
  }
}

TEST(TracingRuntimeTaskTest, SubmitReportsParentForPinnedAndSharedChildren) {
  auto       state      = std::make_shared<TraceState>();
  Subscriber subscriber = make_subscriber(state);
  ASSERT_TRUE(subscriber);
  auto runtime =
    Runtime::builder().workers(2).subscriber(subscriber).build().expect("runtime setup");
  uint64_t parent = 0, local = 0, shared = 0;
  runtime.block_on([&] {
    return task::scope([&](task::Scope group) {
      parent = xTraceCurrent().task_id;
      group.spawn_local([&] { local = xTraceCurrent().task_id; }).detach();
      group.spawn([&] { shared = xTraceCurrent().task_id; }).detach();
    });
  });
  runtime.shutdown();
  expect_shutdown_flush(state);
  ASSERT_NE(parent, 0u);
  ASSERT_NE(local, 0u);
  ASSERT_NE(shared, 0u);
  ASSERT_NE(local, shared);
  std::map<uint64_t, uint64_t> parents;
  for (const auto &record : records(state)) {
    if (record.kind == xTraceKind_TaskSubmit) parents[record.task_id] = record.value;
  }
  EXPECT_EQ(parents[local], parent);
  EXPECT_EQ(parents[shared], parent);
}
#else
TEST(TracingRuntimeTaskTest, DisabledTracingStillDeliversStructuredLogs) {
  auto       state      = std::make_shared<TraceState>();
  Subscriber subscriber = make_subscriber(state);
  ASSERT_TRUE(subscriber);
  auto runtime = Runtime::builder().subscriber(subscriber).build().expect("runtime setup");
  runtime.block_on([] {
    tracing::info("before-yield", {{"answer", 42}});
    return task::yield_now().then([] { tracing::warn("after-yield"); });
  });
  runtime.shutdown();
  expect_shutdown_flush(state);
  EXPECT_EQ(tracing::current().id(), 0u);
  EXPECT_FALSE(tracing::current_span());
  auto seen = messages(state);
  ASSERT_EQ(seen.size(), 2u);
  EXPECT_EQ(seen[0].bytes, "before-yield");
  EXPECT_EQ(seen[1].bytes, "after-yield");
  EXPECT_EQ(close_count(state), 0u);
}
#endif

} // namespace
} // namespace xpp

/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include "tracing.h"

#include <cstdint>
#include <utility>

#include <xpp/arc.h>
#include <xpp/event.h>
#include <xpp/http/client.h>
#include <xpp/http/request.h>
#include <xpp/http/response.h>
#include <xpp/http/test/server.h>
#include <xpp/promise.h>
#include <xpp/sql.h>
#include <xpp/sql/sqlite.h>
#include <xpp/sync/cancellation_token.h>
#include <xpp/sys/mutex.h>
#include <xpp/test.h>
#include <xpp/tracing/span.h>
#include <xpp/tracing/trace_context.h>

namespace {

namespace tr   = xpp::tracing;
namespace http = xpp::http;
namespace sql  = xpp::sql;

struct Records {
  tr::Context server;
  tr::Context query;
  tr::Context cleanup;
  int         queries      = 0;
  int         closed       = 0;
  bool        waited       = false;
  bool        failed       = false;
  bool        reused       = false;
  uint64_t    rows         = 0;
  uint64_t    execution_ns = 0;
  uint64_t    first_row_ns = 0;
  uint64_t    cleanup_ns   = 0;
};

struct Layer {
  xpp::Arc<xpp::sys::Mutex<Records>> state;
  xpp::sync::CancellationToken       cleaned;

  void on_new_span(const tr::SpanData &data) {
    auto records = state->lock();
    if (data.context.role() == tr::SpanRole::HttpServer) records->server = data.context;
    if (data.name == "sql.cleanup") {
      records->cleanup = data.context;
      EXPECT_TRUE(data.fields.empty());
    }
    if (data.context.role() != tr::SpanRole::SqlClient) return;
    ++records->queries;
    records->query = data.context;
    EXPECT_EQ(data.name, "sql.query");
    ASSERT_EQ(data.fields.size(), 1u);
    EXPECT_EQ(data.fields[0].key, "db.system.name");
    EXPECT_EQ(data.fields[0].value.as_string(), "sqlite");
  }

  void on_record(tr::SpanId id, tr::Fields fields) {
    auto records = state->lock();
    for (auto &field : fields) {
      if (id == records->query.span_id) {
        if (field.key == "db.pool.wait_ns")
          records->waited = field.value.kind() == tr::Kind::U64;
        else if (field.key == "db.execution_ns")
          records->execution_ns = field.value.as_u64();
        else if (field.key == "db.first_row_ns")
          records->first_row_ns = field.value.as_u64();
        else if (field.key == "db.response.returned_rows")
          records->rows = field.value.as_u64();
        else if (field.key == "error.type")
          records->failed = field.value.as_string() == "decode";
        else
          ADD_FAILURE() << "Unexpected SQL attribute";
      } else if (id == records->cleanup.span_id) {
        if (field.key == "db.cleanup_ns")
          records->cleanup_ns = field.value.as_u64();
        else if (field.key == "db.connection.reused")
          records->reused = field.value.as_bool();
        else
          ADD_FAILURE() << "Unexpected SQL cleanup attribute";
      }
    }
  }

  void on_close(tr::SpanId id) {
    {
      auto records = state->lock();
      if (id == records->query.span_id) ++records->closed;
      if (id != records->cleanup.span_id) return;
    }
    cleaned.cancel();
  }
};

class SqlTracing : public xpp::test::Fixture {
protected:
  xpp::EventLoop loop;
  xpp::WaitScope scope{loop};
  Layer          layer{xpp::Arc<xpp::sys::Mutex<Records>>::make(), {}};
};

TEST_F(SqlTracing, QueryInheritsHttpTraceAndSamplingWithoutRecordingSqlOrValues) {
  auto pool = sql::SqlitePool::connect(":memory:").await();
  ASSERT_TRUE(pool);
  auto subscriber = tr::registry().distributed("users").sample(0).with(layer).build();
  ASSERT_TRUE(subscriber);
  auto server = tr::in_scope(*subscriber, [&] {
    return http::test::Server([&](http::Request) {
      return sql::query_scalar<int>("SELECT length(?1) AS private_column")
        .bind("private-value")
        .fetch_one(*pool)
        .then([](sql::Result<int> result) {
          EXPECT_TRUE(result && *result == 13);
          return http::Result<http::Response>(xpp::ok, http::Response::ok());
        });
    });
  });
  auto client = http::Client::builder().proxy("").http1_only().timeout(5000).build();
  ASSERT_TRUE(client);
  const char *sampled   = "00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01";
  const char *unsampled = "00-11112222333344445555666677778888-9999aaaabbbbcccc-00";
  for (auto parent : {sampled, unsampled}) {
    auto request = http::RequestBuilder().url(server.url()).header("traceparent", parent).body();
    ASSERT_TRUE(request);
    ASSERT_TRUE(client->send(std::move(*request)).await());
  }
  ASSERT_TRUE(pool->close().await());
  auto recorded = *layer.state->lock();
  EXPECT_EQ(recorded.queries, 1);
  EXPECT_EQ(recorded.closed, 1);
  EXPECT_EQ(recorded.query.parent_id, recorded.server.span_id);
  const auto wire     = recorded.query.trace_context();
  auto       incoming = tr::parse_traceparent(sampled);
  ASSERT_TRUE(incoming);
  EXPECT_EQ(wire.trace_id_high, incoming.unwrap().trace_id_high);
  EXPECT_EQ(wire.trace_id_low, incoming.unwrap().trace_id_low);
  EXPECT_TRUE(wire.sampled());
  EXPECT_TRUE(recorded.waited);
  EXPECT_EQ(recorded.rows, 1u);
  EXPECT_GT(recorded.first_row_ns, 0u);
  EXPECT_GE(recorded.execution_ns, recorded.first_row_ns);
  EXPECT_FALSE(recorded.failed);
}

TEST_F(SqlTracing, DecodeErrorTracksCleanupAcrossTheWorkerHandoff) {
  auto pool = sql::SqlitePool::builder().max_connections(1).connect(":memory:").await();
  ASSERT_TRUE(pool);
  auto subscriber = tr::registry().distributed("users").with(layer).build();
  ASSERT_TRUE(subscriber);
  auto result = tr::in_scope(*subscriber, [&] {
    return sql::query_scalar<int>("SELECT ?1").bind("redacted").fetch_one(*pool).await();
  });
  ASSERT_FALSE(result);
  EXPECT_EQ(result.unwrap_err().kind(), sql::ErrorKind::Decode);
  ASSERT_TRUE(xpp::timeout(5000, layer.cleaned.cancelled()).await());
  ASSERT_TRUE(pool->close().await());
  auto recorded = *layer.state->lock();
  EXPECT_EQ(recorded.closed, 1);
  EXPECT_TRUE(recorded.failed);
  EXPECT_EQ(recorded.cleanup.parent_id, recorded.query.span_id);
  EXPECT_GT(recorded.cleanup_ns, 0u);
  EXPECT_TRUE(recorded.reused);
}

} // namespace

# 异步数据库客户端

2026-12-30 [路线图第 2 项](xpp-roadmap.md#下一阶段)的 SQL 部分已实现。
[手册](../docs/libxpp/sql.md)包含连接池、查询和事务示例，
[三驱动契约测试](../libxpp/xpp/sql/driver_test.cpp)覆盖 PostgreSQL、SQLite 和 MySQL。

## SQL 公共接口

- [x] 让 `xpp::sql` 的连接池、独占连接和事务都能执行同一个查询。池可跨任务共享，
  连接与事务独占使用。事务中的所有语句使用同一条物理连接。连接上限由整个池共享。
  [连接池测试](../libxpp/xpp/sql/pool_test.cpp)验证独占、排队、预热失败和延迟提交确认。
- [x] [`with_transaction`](../docs/libxpp/sql.md#connections-transactions-and-shutdown)
  在回调返回 `Ok` 后提交，收到提交确认后交付结果。回调返回 `Err` 时回滚并保留原始错误。
  需要手动控制事务的调用方使用 `pool.begin()`。
- [x] 提供参数绑定、执行、可选单行、逐行读取和收集结果。原生 SQL 保留驱动方言。
  可移植查询由驱动在插入参数时生成占位符，参数值独立传递。验证乱序和重复参数、
  字符串中的问号、PostgreSQL JSON 操作符，以及每条连接的预编译语句缓存失效。
- [x] 复用 [Serde](../docs/libxpp/serde/README.md) 将列映射到结构体。区分查询无行、
  列值为 NULL、空字符串、缺列和类型错误。保留数据库原始错误码。C++11 与
  `-fno-exceptions` 下通过 `Promise<sql::Result<T>>` 交付结果，C++20 可用 `co_await`。
  大结果集用 [Stream](../docs/libxpp/stream.md#errors-and-end-of-stream) 按需拉取，
  限制预取行数和字节数，验证慢消费者及首批行交付后的查询错误。

### 跨库查询

用同一个 C++11 业务函数在三种驱动上实测了以下查询。
业务函数也能接受已借出的连接或事务。假设 `id` 是主键，`email` 可以为 NULL。

```cpp
struct User {
  int64_t                  id;
  xpp::String              name;
  xpp::Option<xpp::String> email;
};
XPP_SERDE(User, (id), (name), (email))

template <class Db>
xpp::Promise<xpp::sql::Result<xpp::Option<User>>> find_user(Db &db, int64_t id) {
  return xpp::sql::query_as<User>("SELECT id, name, email FROM users WHERE id = ")
    .push_bind(id)
    .fetch_optional(db);
}
```

`push_bind` 记录参数位置和值，执行时按驱动生成占位符。直接写 PostgreSQL 的
`WHERE id = $1` 时用 `bind(id)` 绑定已有占位符。两种方式都让驱动单独传值。
无记录返回 `Ok(None)`，记录中的可空邮箱由 `User::email` 的 `Option<String>` 表示。
连接池、连接和事务也共享 `execute`、`fetch` 和 `fetch_all`，分别返回执行结果、
`Stream<sql::Result<T>>` 和异步收集的 `Vec<T>`。驱动扩展单独提供。

2026-12-29 在 SQLite 3.54.0 的内存库中，依次用 `sqlite3_bind_int` 将槽位 1、2
绑定为 10、20。`SELECT $2, $1, $2` 的两个参数名按出现顺序为 `$2`、`$1`，
返回 10、20、10。`SELECT ?2, ?1, ?2` 返回 20、10、20。
[SQLite 测试](../libxpp/xpp/sql/sqlite_test.cpp)覆盖了这两种绑定顺序。

## 驱动与连接回收

- [x] 按类型选择驱动，各自独立启用和链接。PostgreSQL 的 libpq 非阻塞查询接入
  [EventLoop](../docs/libxpp/event.md)。SQLite 和 MySQL 的同步调用使用池内有界工作线程。
- [x] 排队时取消会释放等待位置。丢弃未完成的结果流或事务后，SQLite 异步重置并按需
  回滚，PostgreSQL 和 MySQL 丢弃未清理的会话。清理完成后再释放槽位。提交确认丢失
  时报告 `CommitUnknown`，由调用方核对。健康连接上的临时表和会话设置由调用方管理。
- [x] 用容量为 1 的池交错执行 A 和 B。A 在事务中写入并读一行后提前退出，
  B 已在排队。验证 B 只收到自己的结果、看不到 A 的未提交写入，池容量最终恢复。
  [PostgreSQL 专项测试](../libxpp/xpp/sql/postgres_test.cpp)覆盖跨 worker 丢弃、晚到错误、
  缓存失效和 Runtime 关停。
- [x] [HTTP 调用 SQL](../libxpp/xpp/sql/tracing_test.cpp)继承上游 trace 和采样决定，
  分别记录等连接、执行、首行和清理耗时。对照结果见[压测记录](../libxpp/bench/sql/README.md)。

## 后续验证

- [ ] 长结果集业务引入大字段或首行延迟目标时，复测 libpq 的逐行模式和
  `prefetch_rows(16)`。M4 上 4 worker 的 64 行整数查询从每秒 68,268 次提高到
  84,900 次，P99 从 110.19 降至 95.58 µs，仍高于 Tokio 的 91.06 µs。
  同时记录首行等待、完整读取耗时、CPU 和峰值驻留内存，再决定预取策略。
- [ ] 当单行小查询成为热点时，按[同一压测](../libxpp/bench/sql/README.md)复测
  4 worker 的客户端 CPU 和尾延迟。当前 XPP 每次 13.66 µs CPU，Tokio 每次
  8.30 µs。优先分离 libpq 单行结果分配、事件注册和 Promise 调用链的成本。
- [ ] 当 MySQL 长查询的取消延迟开始影响排队时，评估兼容两种 Connector/C 的主动取消。
  目前超时后由工作线程等原生调用返回并关闭连接，期间继续占用槽位。验收时用单连接池记录
  从调用方超时到下一个查询完成的延迟，并确认迟到的结果不会交给新调用方。
- [ ] 当业务需要在运行时切换数据库时，再设计按连接串动态选驱动的接口。
  当应用具备稳定的迁移文件和表结构后，再评估构建期 SQL 检查。

## Redis

- [ ] 有缓存或消息订阅用例时，单独设计 Redis 命令、流水线和订阅接口。优先验证
  流水线中途取消时后续响应仍与请求对应。按实际需求复用连接预算、超时与追踪。

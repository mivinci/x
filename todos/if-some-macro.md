# TODO: 仿 KJ 的 Option/Result 局部解包宏

> 来源：2026-12-25 讨论（Rust `if let` / Cap'n Proto KJ `KJ_IF_MAYBE`、`KJ_IF_SOME` 对比）
> 优先级：低——纯语法糖，不改语义、不解决实际缺陷
>
> 状态：2026-12-27 已实现 C++11 宏 [`XPP_IF_SOME`](../docs/libxpp/option.md#binding-a-some-value)
> 和 [`XPP_IF_OK`](../docs/libxpp/result.md#binding-an-ok-value)，测试见 [option_test.cpp](../libxpp/xpp/option_test.cpp)。
> 左值借用，右值由条件变量持有，`Option<T&>` 始终借用原对象。`Result<void, E>` 用 `is_ok()` 判断。
> 以下保留原始提案。

## 动机

`libxpp/xpp` 非测试代码有 439 处 `.unwrap()`、`libxpp/examples` 有 92 处，其中不少是
「先判 `is_some()` / `operator bool`，再在块内 `unwrap()`」的固定套路，例如：

```cpp
if (auto peer = co_await listener.accept()) {
  xpp::spawn(echo, std::move(peer->first));
}
```

`Result::operator*` / `operator->` 在 release 下是无检查的（debug assert，
见 [result.md](../docs/libxpp/result.md)），直接写 `*r` 比 `unwrap()` 更弱。
KJ 用 `KJ_IF_MAYBE(name, exp)`（1.x，指针式）和 `KJ_IF_SOME(name, exp)`（2.0，
C++17 引用式）在一条 `if` 里完成「判有值 + 绑定解包后的值」，省掉显式 `unwrap()`
且保留检查，值得在 xpp 提供一个等效的小工具。

## 内容

- 新增 `XPP_IF_SOME(name, expr)`（针对 `Option<T>`）与 `XPP_IF_OK(name, expr)`
  （针对 `Result<T, E>`），块内 `name` 为**保证非空**的类指针变量，用 `*name` /
  `name->` 访问，不再调用 `unwrap()`。
- 实现走 KJ 1.x 的 C++11 路线：`#define XPP_IF_SOME(name, exp) if (auto name = ::xpp::_::read_some(exp))`。
  内部 helper 对左值 / 右值 / const 重载，返回可空且持有所有权的轻量包装（类似 KJ 的
  `NullableValue`），由 `auto` 移动进 `if` 的条件变量，避免右值临时悬空。
  空值时返回空包装，绝不 panic。
- 覆盖 `Option<T>`、`Result<T, E>`、move-only `T`、右值临时与 `const` 引用，
  补对应单测；文档说明与 `map` / `and_then` / `unwrap_or` 的适用边界。
- 若后续确实需要「解不出就提前返回」，再评估单独加 `XPP_UNWRAP_OR_RETURN`；
  该宏依赖 GCC/Clang statement expression，不纳入第一版。

## 非目标

- 不引入 C++17 `if (init; cond)` 或引用绑定——xpp 核心仍是 C++11
- 不改 `Option<T>` / `Result<T, E>` 的公开 API，不移除 `unwrap()`
- 不改写存量代码，不把它设为推荐的错误传播方式（跨函数仍用 `Result` 组合子）
- 不依赖 KJ 或任何第三方库，也不依赖 GCC/Clang 专有扩展

## 触发条件

- 用户明确提出需要，或新代码里「判空 + `unwrap()`」的重复明显增多时
- 动手前先补齐右值临时、move-only `T` 与 `const` 的测试用例，确认无悬空与额外拷贝

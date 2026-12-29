# X 项目设计哲学

[English](./)

## 为什么要做这个项目

C++11 引入了右值引用，随之而来的是**移动语义**——这个机制表面上看是一个性能优化（避免拷贝大对象），但它实际上要深刻得多。在移动语义出现之前，C++ 只有两种传递值的方式：拷贝，或者传指针。拷贝是安全的但昂贵；指针廉价但危险——类型系统里没有任何东西告诉你谁拥有这块内存、它什么时候会被释放、甚至它是否还有效。这就是为什么 C++ 代码库里总是萦绕着"这该谁 free？"和"这指针还活着吗？"之类的问题——这些问题在有 GC 的语言里根本不存在，C++ 开发者只能自己承担，靠 valgrind 跑内存泄漏、靠 ASan 查越界、靠一次次调试定位悬挂指针。

```cpp
#include <cstdint>
#include <utility>

#include <xpp/span.h>
#include <xpp/vec.h>

void inspect(xpp::Span<const uint8_t> bytes);
void process(xpp::Vec<uint8_t> bytes);

void submit_frame(xpp::Vec<uint8_t> frame) {
    process(frame);              // 拷贝一份帧数据。
    inspect(frame.as_span());    // 在这次调用中借用原始数据。
    process(std::move(frame));   // 把原缓冲区的所有权交给 process。
}
```

`inspect` 借用一个视图，调用方要保证视图使用期间缓冲区一直有效。`process` 按值接收 `Vec`。第一次调用会拷贝整帧数据。最后一次调用中，`std::move(frame)` 让编译器选用移动构造函数，把缓冲区的**所有权**交给参数对象，原来的 `frame` 变为空。新的所有者通过 RAII 自动释放缓冲区。

Rust 接过了这个理念并把它做成了语言的基础——每个值有且仅有一个所有者，编译器在编译期强制检查借用规则，你不需要运行时就能获得内存安全。C++ 做不到 Rust 那种编译器级别的保证，但能用库来做相当接近的事情。这就是 **libxpp** 的由来：一个 C++11 封装库，利用移动语义实现了 `Own<T>`（单所有者堆分配）、`Box<T>`、`Rc<T>` / `Arc<T>`（共享所有权）、`NonNull<T>`（非空指针抽象），以及一整套 Rust 风格的类型：`Option<T>`、`Result<T, E>`、`Enum<Ts...>`。目标是让值语义——特别是移动语义——成为写 C++ 的默认方式，这样代码读起来就是"我有一个值，我把它移动给你"，而不是"给你指针，别忘了释放"。

## 智能指针只是开始

扎实的值类型是必要的，但还不够。一门现代语言还需要一个好的**异步 I/O** 叙事。C/C++ 生态不缺事件库——libevent、libev，以及我个人最爱的 libuv——但这些是*事件通知*库，不是*异步编程*框架。它们告诉你某个 socket 可读了，但不给你 Go 或 Rust 那种体验：写一段看起来是顺序执行的代码，在 I/O 边界处自动挂起和恢复。

我们希望只写一次 socket 读取接口，让调用方选择怎样使用结果。C++11 可以用 `.then()` 接上下一步，C++20 协程可以对同一个操作使用 `co_await`。两种写法都要能在等待读取时挂起，在归属循环上恢复，并把结果或错误传给调用方。同一个读取操作还应当能与定时器组合来设置超时，或与另一个读取操作并发推进。

也许有人会问：为什么不直接用 Boost.Asio？Asio 确实是 C++ 生态里最成熟的异步库，但它的问题在于设计时 C++11 还没普及，整个库建立在一个庞大的回调链和 `io_service` 调度模型上，类型系统参与感很弱，错误处理几乎全靠 `error_code`。Coroutine 支持是后期用宏和模板"粘"上去的，而非原生设计。我们想要的是一个从头开始就把类型安全、移动语义和多种 await 方式作为一等公民来设计的异步栈。

## Promise\<T\> 抽象

Rust 的 `Future` trait 是蓝图：一个异步操作就是一个状态机，被 poll 的时候要么返回 `Poll::Ready(value)`，要么返回 `Poll::Pending` 并注册一个 waker 以便在有进展时被唤醒。执行器通过循环调用 `poll()` 来驱动状态机，直到 future 完成。

在 libxpp 里，`Promise<T>` 持有一个类型擦除的节点。协程帧、适配器和回调链都通过节点的 `poll(context)` 推进。`context` 提供可复制的 `PromiseWaker`。节点在等待期间保存它，等 I/O 完成、定时器触发或通道收到消息后再通知调用方。

[运行时构建器](libxpp/promise/executor.md#start-a-runtime) 默认在调用线程上创建一个事件循环。在 `.build()` 前加上 `.workers(2)` 就会启动两个工作线程，每个线程驱动自己的循环。用 `Executor` 可以把任务提交到指定循环。

## 如何使用

库作者只需提供一套返回 `Promise<T>` 的异步接口。下面两个例子中，`fetch_value()` 的实现、`compute()` 的签名和调用方代码都相同。C++11 用 `.then()` 表达拿到值之后的操作，C++20 可以直接在协程中用 `co_await` 取值。

### C++11 用 `.then()` 组合操作

```cpp
#include <xpp/panic.h>
#include <xpp/promise.h>
#include <xpp/runtime.h>

xpp::Promise<int> fetch_value() {
    return xpp::after(1).then([] { return 21; });
}

xpp::Promise<int> compute(xpp::Promise<int> input) {
    return input.then([](int x) { return x * 2; });
}

int main() {
    auto runtime = xpp::Runtime::builder().build();
    if (!runtime) return 1;
    int result = runtime->block_on([] { return compute(fetch_value()); });
    XPP_ASSERT(result == 42, "结果应为读取值的两倍");
}
```

`.then()` 消耗原 Promise，输入就绪时执行回调。回调可以返回一个值，也可以返回下一步的 `Promise<U>`。两者都能组成一条返回 `Promise<U>` 的链。

### C++20 用 `co_await` 等待同一个接口

```cpp
#include <utility>

#include <xpp/panic.h>
#include <xpp/promise.h>
#include <xpp/runtime.h>

xpp::Promise<int> fetch_value() {
    return xpp::after(1).then([] { return 21; });
}

xpp::Promise<int> compute(xpp::Promise<int> input) {
    int x = co_await std::move(input);
    co_return x * 2;
}

int main() {
    auto runtime = xpp::Runtime::builder().build();
    if (!runtime) return 1;
    int result = runtime->block_on([] { return compute(fetch_value()); });
    XPP_ASSERT(result == 42, "结果应为读取值的两倍");
}
```

`std::move(input)` 将具名 Promise 交给协程等待。协程可以等待回调链返回的 Promise，C++11 风格的调用者也能在协程的返回值上继续调用 `.then()`。两种写法共用轮询和唤醒机制，组合操作时无需创建独立任务。

### 同步入口和 fiber 中的 `.await()`

上面两个例子都在 `main()` 里检查运行时是否启动成功，再把函数传给 `runtime->block_on`。运行时在事件循环中调用这个函数，驱动它返回的 Promise 直到完成。普通任务、事件回调、线程池工作函数、`.then()` 回调和协程调用同步 `.await()` 时，默认会终止程序，启用 xpp 异常后则会抛出 `xpp::BlockingAwaitError`。即使结果已经就绪，检查也会在首次轮询前执行，具名 Promise 仍可交给合法的调用方等待。详见 [等待 Promise](libxpp/promise/await.md)。

启用 `XPP_FIBER` 后，`xpp::fiber()` 会在独立的栈上立即开始执行。遇到挂起的 `.await()` 时，控制权交还给本次恢复它的调用方。生产者发出唤醒通知后，归属循环会从就绪队列中取出这个 fiber，继续执行原来的栈。

```cpp
#include <xpp/fiber.h>
#include <xpp/panic.h>
#include <xpp/runtime.h>

int main() {
    auto runtime = xpp::Runtime::builder().build();
    if (!runtime) return 1;
    int result = runtime->block_on([] {
        return xpp::fiber([] {
            int a = xpp::after(1).then([] { return 20; }).await();
            int b = xpp::after(1).then([] { return 22; }).await();
            return a + b;
        });
    });
    XPP_ASSERT(result == 42, "fiber 返回的和有误");
}
```

## 构建异步技术栈

以 `Promise<T>` 为基础，我们可以构建 Rust 开发者熟悉的那套异步模块：

- **I/O 工具**：`BufReader`/`BufWriter` 做高效缓冲读写，`io::copy()` 和 `io::read_all()` 处理常见模式，`Duplex`/`Simplex` 做进程内通信
- **网络**：`TcpStream` 做异步 TCP，`TcpListener` 接受连接，`UdpSocket`、DNS 解析、基于 OpenSSL 或 mbedTLS 的 TLS
- **文件系统**：带游标追踪的异步 `File`、`stat`、目录操作
- **Channel**：`oneshot`（单值）、`mpsc`（有界和无界）、`broadcast`（多消费者 + 滞后检测）、`watch`（版本追踪的最新值），外加 `Notify` 做纯粹的信号通知

我们在 API 设计上刻意同时对齐 STL（命名惯例、迭代器模式）和 Tokio（channel 语义、异步方法签名、错误类型）。Rust 开发者看到 `mpsc::channel<int>(cap)` 应该会感到熟悉，C++ 开发者看到 `rx.recv()` 和 `tx.send(v)` 也不会有距离感。这不是一个附加的偏好，而是一个设计约束。

## 底层基础：libx

底层的 C99 库 **libx** 提供事件循环、非阻塞 I/O、定时器、无锁 MPSC 队列和跨平台有栈 fiber。C 接口通过回调通知操作完成。**libxpp** 将这些操作封装为有明确结果类型、只能移动的 Promise，供调用方用 `.then()` 或 `co_await` 组合。

## 走进设计

如果上面的内容让你想进一步了解每个模块的细节，以下是各部分的入口：

- **[类型系统](libxpp/smart-pointers/)** — `Own<T>`、`Box<T>`、`Rc<T>`、`Arc<T>`、`NonNull<T>` 如何在库层面实现 Rust 风格的所有权，以及和编译器强制 borrow checker 相比的边界在哪
- **[Promise 模型](libxpp/promise/)** — `.then()` 和 `co_await` 如何共用 poll 和唤醒机制，错误与取消如何传播，以及哪些地方可以同步调用 `.await()`
- **[异步 I/O](libxpp/io/)** — 从原始 `AsyncFd` 往上经过 `BufReader`/`BufWriter` 到类型安全的 `TcpStream` 和 `File` 的分层架构，以及 `io::copy`、`Duplex`/`Simplex` 等工具
- **[Channel](libxpp/channels/)** — 完整的 Tokio 对齐套件：`oneshot`、`mpsc`（有界用无锁环形缓冲区，无界用无锁链表）、带滞后恢复的 `broadcast`、版本追踪"已读"语义的 `watch`，以及可复用的唤醒原语 `Notify`
- **[线程模型](libxpp/promise/executor.md)** — 通过 `Executor` 和 `Runtime` 提交任务，使用 `JoinHandle` 获取结果或请求取消。
- **[Network](libxpp/net/)** — 异步 TCP、UDP、DNS、TLS，全部建立在同一个 `Promise<T>` 基础上
- **[Filesystem](libxpp/fs.md)** — 异步文件 I/O，带游标追踪，支持 stat、目录操作等
- **[追踪与结构化日志](libxpp/tracing.md)** — 带类型的事件、作用域 Span、有界异步输出、指标、采样与 Perfetto 轨迹
- **[定时器与超时](libxpp/promise/timers.md)** — 用 `after()` 延时，用 `race()` 为操作设置时限。

贯穿始终的设计哲学是同一个：善用 C++ 已经给我们的东西（移动语义、RAII、协程代码生成），构建一个用起来像 Rust + Tokio 的异步体验，底层跑在 C 的基础上，能融入现有 C++ 项目而无需语言分支或自定义编译器。

---

应用可以逐个将函数实现从 C++11 的 `.then()` 链迁移到 C++20 协程。函数仍然返回 `Promise<T>`，调用方可以沿用原来的代码。

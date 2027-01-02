/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * promise/result.h - Internal continuations for Promise<Result<T, E>>.
 */

#ifndef XPP_PROMISE_RESULT_H
#define XPP_PROMISE_RESULT_H

#include <memory>
#include <type_traits>
#include <utility>

#include <xpp/promise/error.h>
#include <xpp/promise/node.h>
#include <xpp/result.h>

namespace xpp {

template <class T> Promise<T> resolve(T value);

namespace _ {

// A borrowed value keeps its identity. A void success has no payload.
template <class T> struct CheckedValue {
  using Type = Result<T, AsyncError>;
  static Type success(T &&value) {
    return Type(ok, std::move(value));
  }
};

template <class T> struct CheckedValue<T &> {
  using Type = Result<T *, AsyncError>;
  static Type success(T &value) {
    return Type(ok, std::addressof(value));
  }
};

template <> struct CheckedValue<void> {
  using Type = Result<void, AsyncError>;
  static Type success(Void) {
    return Type(ok);
  }
};

template <class T> using CheckedResult = typename CheckedValue<T>::Type;

// A fiber can be cancelled while its caller is parked, outside a node's
// poll(). A checked wait must still return to the fiber for stack cleanup.
template <class T> struct CancelledAwait {
  static T finish() {
    XPP_THROW(TaskCancelled(), "xpp task cancelled");
  }
};

template <class T> struct CancelledAwait<Result<T, AsyncError>> {
  static Result<T, AsyncError> finish() {
    return err(AsyncError::Cancelled);
  }
};

// This boundary consumes only runtime failures. A business Result remains
// the payload, and a user exception outside the known types keeps unwinding.
template <class T> class CheckedNode final : public PromiseNode<CheckedResult<T>> {
  using Output = CheckedResult<T>;

public:
  explicit CheckedNode(OwnPromiseNode<T> source) : m_source(std::move(source)) {}

  Option<Output> poll(const PromiseContext &cx) override {
    const bool outer = cx.m_undriven;
#if XPP_HAS_EXCEPTIONS
    try {
#endif
      auto value = m_source->poll(cx);
#if !XPP_HAS_EXCEPTIONS
      if (cx.failed()) {
        auto failure = cx.take_failure();
        if (failure.origin == Failure::Stop) return cx.fail(failure);
        if (failure.origin == Failure::Contract)
          unhandled_error(failure.message, __FILE__, __LINE__);
        return reject(cx, outer, failure.code);
      }
#endif
      if (!value) return none;
      return CheckedValue<T>::success(std::move(value).unwrap());
#if XPP_HAS_EXCEPTIONS
    } catch (const TaskCancelled &) {
      return reject(cx, outer, AsyncError::Cancelled);
    } catch (const ExecutorClosed &) {
      return reject(cx, outer, AsyncError::ExecutorClosed);
    } catch (const WorkPoolFull &) {
      return reject(cx, outer, AsyncError::WorkPoolFull);
    } catch (const std::bad_alloc &) {
      return reject(cx, outer, AsyncError::OutOfMemory);
    } catch (const SubmissionFailed &) {
      return reject(cx, outer, AsyncError::SubmissionFailed);
    }
#endif
  }

private:
  Output reject(const PromiseContext &cx, bool outer, AsyncError error) {
    // Release waiters from abandoned siblings before continuing on Err.
    m_source.reset();
    cx.m_undriven = outer;
    return Output(err, error);
  }

  OwnPromiseNode<T> m_source;
};

// Match the outer type without requiring a complete value or error type.
template <class R> struct ResultInput;

template <class T, class E> struct ResultInput<Result<T, E>> {
  using Value = T;
  using Error = E;

  template <class Func> using OkOutput = StoredResult<Func, T>;
  template <class Func> static OkOutput<Func> call(Func &fn, Result<T, E> &input) {
    return fn(std::move(input).unwrap_unchecked());
  }
};

template <class E> struct ResultInput<Result<void, E>> {
  using Value = void;
  using Error = E;

  template <class Func> using OkOutput = StoredResult<Func>;
  template <class Func> static OkOutput<Func> call(Func &fn, Result<void, E> &) {
    return fn();
  }
};

// Match the input error type exactly, even when two error types are convertible.
template <class R, class Func, class Out = typename ResultInput<R>::template OkOutput<Func>,
          class E = typename ResultInput<R>::Error>
struct AndThen;

template <class R, class Func, class U, class E> struct AndThen<R, Func, Result<U, E>, E> {
  using Output = Result<U, E>;

  template <class F> static Output apply(F &fn, R &input) {
    if (input.is_err()) return Output(err, std::move(input).unwrap_err_unchecked());
    return ResultInput<R>::call(fn, input);
  }
};

template <class R, class Func, class U, class E> struct AndThen<R, Func, Promise<Result<U, E>>, E> {
  using Output = Promise<Result<U, E>>;

  template <class F> static Output apply(F &fn, R &input) {
    if (input.is_ok()) return ResultInput<R>::call(fn, input);
    return xpp::resolve(Result<U, E>(err, std::move(input).unwrap_err_unchecked()));
  }
};

// A map stores its output as a value. Only and_then accepts a promise.
template <class U, class Value = typename std::decay<U>::type>
using SyncValue =
  typename std::enable_if<std::is_same<Value, typename ReducePromise<Value>::Type>::value,
                          Value>::type;

template <class R, class Func,
          class U = SyncValue<typename ResultInput<R>::template OkOutput<Func>>>
struct MapOk {
  using Output = Result<U, typename ResultInput<R>::Error>;

  template <class F> static Output apply(F &fn, R &input) {
    if (input.is_err()) return Output(err, std::move(input).unwrap_err_unchecked());
    return map(fn, input, std::is_void<U>());
  }

private:
  template <class F> static Output map(F &fn, R &input, std::false_type) {
    return Output(ok, ResultInput<R>::call(fn, input));
  }

  template <class F> static Output map(F &fn, R &input, std::true_type) {
    ResultInput<R>::call(fn, input);
    return Output(ok);
  }
};

template <class R, class Func, class E = typename ResultInput<R>::Error,
          class F = SyncValue<StoredResult<Func, E>>,
          class   = typename std::enable_if<!std::is_void<F>::value>::type>
struct MapErr {
  using Output = Result<typename ResultInput<R>::Value, F>;

  template <class Fn> static Output apply(Fn &fn, R &input) {
    return std::move(input).map_err([&fn](E &&error) -> F { return fn(std::move(error)); });
  }
};

template <class Op>
using ResultPromise = Promise<typename ReducePromise<typename Op::Output>::Type>;

template <class Op, class Func> struct ResultContinuation {
  template <class F> explicit ResultContinuation(F &&fn) : m_fn(std::forward<F>(fn)) {}

  template <class R> typename Op::Output operator()(R &&input) {
    return Op::apply(m_fn, input);
  }

private:
  Func m_fn;
};

} // namespace _
} // namespace xpp

#endif // XPP_PROMISE_RESULT_H

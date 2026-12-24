/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * promise/result.h - Internal continuations for Promise<Result<T, E>>.
 */

#ifndef XPP_PROMISE_RESULT_H
#define XPP_PROMISE_RESULT_H

#include <type_traits>
#include <utility>

#include <xpp/promise/node.h>
#include <xpp/result.h>

namespace xpp {

template <class T> Promise<T> resolve(T value);

namespace _ {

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

/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_STREAM_RECEIVER_H
#define XPP_STREAM_RECEIVER_H

#include <utility>

#include <xpp/stream/core.h>
#include <xpp/sync/broadcast.h>
#include <xpp/sync/mpsc.h>

namespace xpp {
namespace _ {

template <class T, class Receiver = sync::mpsc::Receiver<T>>
class StreamReceiver final : public StreamSource<T> {
public:
  explicit StreamReceiver(Receiver receiver) : m_receiver(std::move(receiver)) {}

  StreamStep<T> poll_next(const PromiseContext &cx, StreamBudget &budget) override {
    if (!budget.allow(cx)) return none;
    if (!m_pending) m_pending = _extract_node(m_receiver.recv());
    auto item = m_pending->poll(cx);
    if (!item) return none;
    m_pending.reset();
    if (item.unwrap().is_some()) budget.consumed(cx);
    return item;
  }

  void detach() noexcept override {
    m_pending.reset();
  }

private:
  Receiver                  m_receiver;
  OwnPromiseNode<Option<T>> m_pending;
};

template <class T>
class StreamBroadcast final : public StreamSource<Result<T, sync::broadcast::RecvError>> {
public:
  using Item = Result<T, sync::broadcast::RecvError>;

  explicit StreamBroadcast(sync::broadcast::Receiver<T> receiver)
      : m_receiver(std::move(receiver)) {}

  StreamStep<Item> poll_next(const PromiseContext &cx, StreamBudget &budget) override {
    if (!budget.allow(cx)) return none;
    if (!m_pending) m_pending = _extract_node(m_receiver.recv());
    auto item = m_pending->poll(cx);
    if (!item) return none;
    m_pending.reset();
    const Item &result = item.unwrap();
    if (result.is_err() && result.unwrap_err() == sync::broadcast::RecvError::Closed)
      return StreamStep<Item>(Option<Item>(none));
    budget.consumed(cx);
    return StreamStep<Item>(std::move(item));
  }

  void detach() noexcept override {
    m_pending.reset();
  }

private:
  sync::broadcast::Receiver<T> m_receiver;
  OwnPromiseNode<Item>         m_pending;
};

} // namespace _

namespace stream {

template <class T> Stream<T> from_receiver(sync::mpsc::Receiver<T> receiver) {
  return _::make_stream<T, _::StreamReceiver<T>>(std::move(receiver));
}

template <class T> Stream<T> from_receiver(sync::mpsc::UnboundedReceiver<T> receiver) {
  using Model = _::StreamReceiver<T, sync::mpsc::UnboundedReceiver<T>>;
  return _::make_stream<T, Model>(std::move(receiver));
}

template <class T>
Stream<Result<T, sync::broadcast::RecvError>> from_receiver(sync::broadcast::Receiver<T> receiver) {
  using Item = Result<T, sync::broadcast::RecvError>;
  return _::make_stream<Item, _::StreamBroadcast<T>>(std::move(receiver));
}

} // namespace stream
} // namespace xpp

#endif // XPP_STREAM_RECEIVER_H

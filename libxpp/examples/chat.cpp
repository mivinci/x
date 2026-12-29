/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

// xpp_chat [port] — open the printed address in two browser tabs.

#include "server.h"

#include <cstdint>
#include <utility>

#include <xpp/arc.h>
#include <xpp/http/server.h>
#include <xpp/promise.h>
#include <xpp/rc.h>
#include <xpp/runtime.h>
#include <xpp/stream/receiver.h>
#include <xpp/sync/broadcast.h>
#include <xpp/vec.h>
#include <xpp/ws/socket.h>
#include <xpp/ws/upgrade.h>

namespace {

// One bounded history per room. Each socket advances its own cursor.
struct Room {
  explicit Room(xpp::String name)
      : name(std::move(name)), messages(xpp::sync::broadcast::channel<xpp::ws::Message>(64).first) {
  }

  xpp::String                                    name;
  xpp::sync::broadcast::Sender<xpp::ws::Message> messages;
};

// Only sessions own rooms. The last disconnect releases the message history.
struct Chat {
  xpp::Arc<Room> join(xpp::String name) {
    for (size_t i = 0; i < rooms.len();) {
      auto room = rooms[i].upgrade();
      if (!room) {
        rooms.swap_remove(i);
        continue;
      }
      if (room.as_deref()->name == name) return std::move(room).unwrap();
      ++i;
    }
    auto room = xpp::Arc<Room>::make(std::move(name));
    rooms.push(xpp::Arc<Room>::downgrade(room));
    return room;
  }

  xpp::Vec<xpp::ArcWeak<Room>> rooms;
};

bool valid_room(const xpp::String &name) {
  if (name.empty() || name.len() > 32) return false;
  for (auto c : name.as_bytes()) {
    if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' ||
        c == '_')
      continue;
    return false;
  }
  return true;
}

xpp::Promise<void> session(xpp::ws::WebSocket socket, xpp::Arc<Room> room) {
  auto feed    = xpp::stream::from_receiver(room->messages.subscribe());
  auto receive = socket.messages().for_each([room](xpp::ws::Result<xpp::ws::Message> item) {
    if (!item) return xpp::resolve(xpp::Result<void, uint16_t>(xpp::err, item.unwrap_err().code));
    if (!item.unwrap().is_text()) return xpp::resolve(xpp::Result<void, uint16_t>(xpp::err, 1003));
    room->messages.try_send(std::move(item).unwrap());
    return xpp::resolve(xpp::Result<void, uint16_t>(xpp::ok));
  });

  // A lagged receiver or blocked write retires only this subscriber.
  auto forward = std::move(feed).for_each(
    [socket](xpp::Result<xpp::ws::Message, xpp::sync::broadcast::RecvError> item) {
      if (!item) return xpp::resolve(xpp::Result<void, uint16_t>(xpp::err, 1013));
      return xpp::timeout(2000, socket.send(std::move(item).unwrap()))
        .then([](xpp::Option<xpp::ws::Result<void>> sent) -> xpp::Result<void, uint16_t> {
          if (!sent || !sent.unwrap()) return xpp::err(uint16_t{1013});
          return xpp::ok;
        });
    });

  return xpp::race(std::move(receive), std::move(forward))
    .then([socket](xpp::Result<void, uint16_t> result) {
      if (!socket.is_open()) return xpp::resolve();
      return socket.close(result ? 1000 : result.unwrap_err()).discard();
    });
}

const char page[] = R"html(<!doctype html>
<html lang="en">
<meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>xpp chat</title>
<style>
*{box-sizing:border-box}
body{margin:0;background:#f2f4ee;color:#18372f;font:16px/1.5 "DM Sans",system-ui,sans-serif}
main{max-width:760px;margin:auto;height:100dvh;padding:24px;display:flex;flex-direction:column;gap:18px}
header,form{display:flex;align-items:center;gap:10px}
h1{font-size:24px;margin:0;letter-spacing:-.05em}
output{margin-left:auto;font-size:14px}
input,button{min-width:0;border:1px solid #c9d2ca;border-radius:10px;padding:11px 14px;font:inherit}
input{flex:1;width:100%;background:#fff;color:inherit}
button{background:#14624f;border-color:transparent;color:white;cursor:pointer;font-weight:600}
button:disabled{opacity:.5;cursor:default}
#log{flex:1;overflow:auto;border:1px solid #d8e1da;border-radius:16px;background:#fff;padding:20px}
#log:empty:before{content:"No messages yet";color:#63756f}
p{margin:0 0 10px;width:fit-content;max-width:95%;padding:9px 14px;border-radius:12px;
  background:#e7f4ea;overflow-wrap:anywhere;white-space:pre-wrap}
@media(max-width:480px){main{padding:14px;gap:12px}#join{flex-wrap:wrap}#name{flex-basis:100%}}
</style>
<main>
  <header><h1>xpp chat</h1><output id="status" aria-live="polite"></output></header>
  <form id="join">
    <input id="name" aria-label="Display name" placeholder="Display name" maxlength="32">
    <input id="room" aria-label="Room" value="lobby" pattern="[a-zA-Z0-9_\-]{1,32}" required>
    <button>Join room</button>
  </form>
  <section id="log" role="log" aria-label="Messages"></section>
  <form id="compose">
    <input id="text" aria-label="Message" placeholder="Message" autocomplete="off" required>
    <button id="send" disabled>Send</button>
  </form>
</main>
<script>
const byId = id => document.getElementById(id);
const log = byId("log"), connection = byId("status"), text = byId("text"), send = byId("send");
let socket;
function join() {
  if (socket) socket.close();
  const room = byId("room").value;
  const ws = new WebSocket((location.protocol === "https:" ? "wss://" : "ws://") +
                          location.host + "/chat/" + room);
  socket = ws;
  log.replaceChildren();
  send.disabled = true;
  connection.value = "Connecting…";
  ws.onopen = () => {
    if (ws !== socket) return;
    send.disabled = false;
    connection.value = "Connected to #" + room;
    text.focus();
  };
  ws.onmessage = e => {
    if (ws !== socket) return;
    const message = document.createElement("p");
    message.textContent = e.data;
    log.append(message);
    if (log.childElementCount > 200) log.firstChild.remove();
    log.scrollTop = log.scrollHeight;
  };
  ws.onclose = () => {
    if (ws !== socket) return;
    send.disabled = true;
    connection.value = "Disconnected · Join to reconnect";
  };
}
byId("join").onsubmit = e => { e.preventDefault(); join(); };
byId("compose").onsubmit = e => {
  e.preventDefault();
  if (socket.readyState !== WebSocket.OPEN || !text.value.trim()) return;
  const name = byId("name").value.trim() || "Guest";
  const message = name + " · " + text.value;
  if (new TextEncoder().encode(message).length > 4096) {
    text.setCustomValidity("Use a shorter message (4096 bytes including the name).");
    text.reportValidity();
    return;
  }
  socket.send(message);
  text.value = "";
};
byId("compose").oninput = byId("name").oninput = () => text.setCustomValidity("");
join();
</script>
</html>)html";

xpp::http::Router routes() {
  auto              chat = xpp::Arc<Chat>::make();
  xpp::http::Router router;
  router.route("GET /", [](xpp::http::Request) {
    return xpp::http::Response::builder()
      .header("Content-Type", "text/html; charset=utf-8")
      .body(page);
  });
  router.route("GET /health", [](xpp::http::Request) { return xpp::http::Response::ok("ok"); });
  router.route("GET /chat/:room", [chat](xpp::http::Request, xpp::String name) {
    if (!valid_room(name)) return xpp::http::Response::bad_request("invalid room");
    xpp::ws::Options options;
    options.max_message_bytes = 4096;
    options.max_write_bytes   = 4096 + 14;
    options.close_timeout_ms  = 1000;
    return xpp::ws::upgrade(
      [chat, name](xpp::ws::WebSocket socket) {
        return session(std::move(socket), chat->join(name));
      },
      options);
  });

  return router;
}

xpp::Promise<int> run(uint16_t port) {
  auto stop = xpp::Rc<example::Shutdown>::make();
  if (!stop->install()) return xpp::resolve(example::fail("cannot register shutdown signals"));
  return example::listen(port).then([stop](xpp::io::Result<xpp::net::TcpListener> listener) {
    if (!listener) return xpp::resolve(example::fail(listener.unwrap_err().message()));
    auto service =
      xpp::http::serve(std::move(listener).unwrap(), routes(), stop->signal.cancelled())
        .then([](xpp::http::Result<void> result) {
          return result ? 0 : example::fail("chat server failed");
        });
    return stop->drain(std::move(service),
                       "Closing unfinished chat sessions after shutdown timeout");
  });
}

} // namespace

int main(int argc, char **argv) {
  auto args = example::ListenArgs::parse(argc, argv);
  if (!args) return args.unwrap_err().report();
  auto runtime = xpp::Runtime::builder().build();
  if (!runtime) return example::fail(xpp::runtime_error_message(runtime.unwrap_err()));
  return runtime->block_on(run, args->port);
}

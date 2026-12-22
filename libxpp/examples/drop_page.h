/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_EXAMPLES_DROP_PAGE_H
#define XPP_EXAMPLES_DROP_PAGE_H

namespace example {

const char drop_page[] = R"html(<!doctype html>
<html lang="en">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>Drop · File transfer</title>
<link rel="icon" href="data:,">
<style>
* { box-sizing:border-box }
[hidden] { display:none!important }
:root { color-scheme:light; --ink:#182133; --muted:#586378; --blue:#284cd6; --line:#dae0ea }
body { margin:0; background:#f3f5fa; color:var(--ink); font:16px/1.45 "DM Sans",system-ui,sans-serif }
main { width:min(100% - 36px,540px); margin:clamp(32px,12vh,160px) auto }
header,.row,.actions,.meter { display:flex; align-items:center; gap:14px }
header,.meter { justify-content:space-between }
h1,h2,p { margin:0 }
h1 { display:flex; align-items:center; gap:12px; font-size:30px; letter-spacing:-1.3px }
h1::before { content:""; width:25px; height:25px; background:var(--blue);
             border-radius:50% 50% 50% 4px; transform:rotate(-45deg) }
h2 { font-size:17px; letter-spacing:-.3px; overflow-wrap:anywhere }
p,output,.meter { color:var(--muted); font-size:14px }
output { display:flex; align-items:center; gap:7px }
output::before { content:""; width:8px; height:8px; border-radius:50%; background:#d79017 }
output.live::before { background:#00895c }
section { background:white; margin-top:18px; padding:24px; border:1px solid var(--line);
          border-radius:18px; box-shadow:0 4px 10px #162b5b05 }
.row>div { flex:1; min-width:0 }
.file { position:relative; height:50px; width:40px; background:#e1e8ff; border-radius:6px;
        clip-path:polygon(0 0,66% 0,100% 27%,100% 100%,0 100%) }
.file::before,.file::after { content:""; position:absolute; left:9px; top:26px; width:21px;
                            height:3px; background:#5271dc; border-radius:2px }
.file::after { top:34px; width:14px }
button,a { font:inherit; font-weight:600; font-size:15px; cursor:pointer; border:0;
           text-decoration:none; border-radius:10px; padding:12px 18px; text-align:center;
           background:var(--blue); color:white }
button:hover,a:hover { filter:brightness(.92) }
button:disabled { opacity:.45; cursor:default }
.secondary { background:#eef1fa; color:#314262 }
#upload { border:1.5px dashed #a8b7d8; text-align:center; padding:32px 22px }
#upload.drag { border-color:var(--blue); background:#e9eeff }
#upload p { margin:4px 0 17px }
#transfer h2 { margin-bottom:16px }
progress { display:block; accent-color:var(--blue); width:100%; height:12px; margin-bottom:7px }
.meter { font-variant-numeric:tabular-nums; gap:6px; flex-wrap:wrap }
.actions { margin-top:22px; gap:10px; flex-wrap:wrap }
.actions button,.actions a { flex:1 }
#notice { margin-top:20px }
#retry { margin-top:12px }
@media(max-width:490px) {
  section { padding:19px }
  .row { flex-wrap:wrap }
  .row button { width:100% }
}
</style>
</head>
<body>
<main>
  <header><h1>Drop</h1><output id="status">Connecting…</output></header>
  <section class="row" id="download" hidden>
    <span class="file" aria-hidden="true"></span>
    <div><h2 id="name"></h2><p id="size"></p></div>
    <button id="get">Download</button>
  </section>
  <section id="upload" hidden>
    <h2>Send a file</h2>
    <p>Drop a file here or choose one from this device.</p>
    <input type="file" id="file" hidden>
    <button id="choose" class="secondary">Choose file</button>
  </section>
  <section id="transfer" hidden>
    <h2 id="filename"></h2>
    <progress id="progress" aria-label="Transfer progress" max="1"></progress>
    <div class="meter"><span id="stage" role="status"></span><span id="amount"></span></div>
    <div class="actions">
      <button id="pause">Pause</button>
      <button id="cancel" class="secondary">Cancel</button>
      <a id="save" hidden>Save file</a>
      <button id="back" hidden class="secondary">Done</button>
    </div>
  </section>
  <p role="alert" id="notice"></p>
  <button id="retry" class="secondary" hidden>Reconnect</button>
</main>
<script>
const el = id => document.getElementById(id);
const key = location.hash.slice(1);
const chunk = 16 * 1024;
let link, info, task, retryTimer, watchdog, uploaded = false;

function bytes(n) {
  if (n < 1024) return n + ' B';
  const power = Math.min(4, Math.floor(Math.log(n) / Math.log(1024)));
  return (n / 1024 ** power).toFixed(1) + [' B',' KiB',' MiB',' GiB',' TiB'][power];
}

function render() {
  const ready = Boolean(link && link.ready);
  el('download').hidden = task || !info || !info.name;
  el('upload').hidden = task || !info || !info.receive || uploaded;
  el('get').disabled = el('choose').disabled = !ready;
  el('transfer').hidden = !task;
  if (!task) return;
  const t = task;
  el('filename').textContent = t.file ? t.file.name : t.name;
  el('progress').value = t.done ? 1 : t.offset / (t.size || 1);
  el('amount').textContent = bytes(t.offset) + ' / ' + bytes(t.size);
  el('stage').textContent = t.done ? (t.file ? 'Sent' : 'Ready to save') :
      t.cancelling ? 'Cancelling…' : t.error ? 'Interrupted' :
      t.paused ? 'Paused' : !ready ? 'Reconnecting…' : t.finishing ? 'Saving…' :
      t.file ? 'Sending' : 'Receiving';
  el('pause').hidden = t.done || t.cancelling || t.finishing;
  el('pause').textContent = t.paused || t.error ? 'Resume' : 'Pause';
  el('cancel').hidden = t.done || t.finishing;
  el('cancel').disabled = Boolean(t.cancelling);
  el('back').hidden = !t.done || (t.file && !info.name);
  el('save').hidden = !t.done || Boolean(t.file);
}

function reset() {
  clearTimeout(watchdog);
  if (task && task.url) URL.revokeObjectURL(task.url);
  task = null;
  el('notice').textContent = '';
  render();
}

function interrupt(reason) {
  clearTimeout(watchdog);
  task.error = true;
  task.started = task.waiting = task.finishing = false;
  el('notice').textContent = reason;
  render();
}

// At most one outstanding chunk. Only advance after a write acknowledgement
// or a complete binary message. An old File read may finish after reconnect.
async function advance() {
  const t = task, current = link;
  render();
  if (!t || t.done || !current || !current.ready || t.waiting) return;
  if (t.cancelling && !t.file) return reset();
  if (!t.cancelling && (t.paused || t.error)) return;
  if (!t.file && !t.cancelling && t.offset === t.size) {
    t.done = true;
    t.url = URL.createObjectURL(new Blob(t.parts));
    t.parts = [];
    el('save').download = t.name;
    el('save').href = t.url;
    render();
    return;
  }
  t.waiting = true;
  try {
    let frame;
    if (t.cancelling) frame = 'cancel';
    else if (!t.file) frame = 'get ' + t.offset;
    else if (!t.started) frame = 'put ' + t.id + ' ' + t.size;
    else if (t.offset === t.size) {
      t.finishing = true;
      frame = 'finish';
      render();
    } else {
      frame = await t.file.slice(t.offset, t.offset + chunk).arrayBuffer();
      if (current !== link || task !== t) return;
      if (t.cancelling || t.paused) {
        t.waiting = false;
        return advance();
      }
    }
    current.channel.send(frame);
    watchdog = setTimeout(() => disconnect(current), 30000);
  } catch (error) {
    if (current === link && t === task) interrupt(error.message);
  }
}

function received(current, frame) {
  if (current !== link) return;
  clearTimeout(watchdog);
  if (!current.ready) {
    info = JSON.parse(frame);
    el('name').textContent = info.name;
    el('size').textContent = bytes(info.size);
    current.ready = true;
    // File traffic uses SCTP. Keep the signaling session alive even while paused.
    current.keepalive = setInterval(() => {
      const socket = current.socket;
      if (socket.readyState === WebSocket.OPEN && !socket.bufferedAmount) socket.send('keepalive');
    }, 20000);
    el('status').textContent = current.relay ? 'Connected via TURN' : 'Connected';
    el('status').className = 'live';
    el('notice').textContent = !task && !info.name && !info.receive ?
        'The file has already been received.' : '';
    if (task) task.waiting = task.started = task.finishing = false;
    return advance();
  }
  if (!task || !task.waiting) return;
  const t = task;
  t.waiting = false;
  // A saved file stays saved, even if Cancel overtook its lost confirmation.
  if (t.file && frame === 'done' && (t.finishing || t.cancelling)) {
    t.done = uploaded = true;
    return render();
  }
  if (frame === 'cancelled' && t.cancelling) return reset();
  if (t.cancelling) return advance();
  if (typeof frame === 'string' && frame.startsWith('error ')) return interrupt(frame.slice(6));
  if (t.file && typeof frame === 'string' && /^ack [0-9]+$/.test(frame)) {
    const next = Number(frame.slice(4));
    if (next > t.size || (t.started && next !== Math.min(t.offset + chunk, t.size)))
      return interrupt('Unexpected upload offset');
    t.offset = next;
    t.started = true;
  } else if (!t.file && frame instanceof ArrayBuffer &&
             frame.byteLength === Math.min(chunk, t.size - t.offset)) {
    t.parts.push(frame);
    t.offset += frame.byteLength;
  } else {
    return interrupt('Unexpected response');
  }
  advance();
}

function sendFile(file) {
  if (!file || task || !link || !link.ready || !info.receive || uploaded) return;
  const id = Array.from(crypto.getRandomValues(new Uint8Array(16)),
                        byte => byte.toString(16).padStart(2,'0')).join('');
  task = {file, id, size:file.size, offset:0};
  advance();
}

el('get').onclick = () => {
  task = {name:info.name, size:info.size, offset:0, parts:[]};
  advance();
};
el('choose').onclick = () => el('file').click();
el('file').onchange = event => {
  sendFile(event.target.files[0]);
  event.target.value = '';
};
el('upload').ondragover = event => {
  event.preventDefault();
  el('upload').classList.add('drag');
};
el('upload').ondragleave = () => el('upload').classList.remove('drag');
el('upload').ondrop = event => {
  event.preventDefault();
  el('upload').classList.remove('drag');
  sendFile(event.dataTransfer.files[0]);
};
el('pause').onclick = () => {
  task.paused = !task.paused && !task.error;
  task.error = false;
  el('notice').textContent = '';
  advance();
};
el('cancel').onclick = () => {
  task.cancelling = true;
  advance();
};
el('back').onclick = reset;

function disconnect(current, reason = '') {
  if (current !== link) return;
  clearTimeout(watchdog);
  clearInterval(current.keepalive);
  if (!reason && !current.ready && !info)
    reason = 'Could not establish the connection. Check that the sender is online.';
  link = null;
  if (current.peer) current.peer.close();
  current.socket.close();
  el('status').className = '';
  el('status').textContent = reason ? 'Disconnected' : 'Reconnecting…';
  el('notice').textContent = reason;
  el('retry').hidden = !reason;
  render();
  if (!reason) retryTimer = setTimeout(connect, 1500);
}

async function answer(current, offer) {
  const iceServers = [];
  if (offer.stun) iceServers.push({urls:'stun:' + offer.stun});
  if (offer.turn) iceServers.push({urls:'turn:' + offer.turn + '?transport=udp',
                                   username:offer.username, credential:offer.credential});
  const pc = current.peer = new RTCPeerConnection({
    iceServers, iceTransportPolicy:offer.relay ? 'relay' : 'all'
  });
  current.relay = offer.relay;
  pc.ondatachannel = event => {
    const dc = current.channel = event.channel;
    dc.binaryType = 'arraybuffer';
    dc.onmessage = event => received(current, event.data);
    dc.onclose = dc.onerror = () => disconnect(current);
  };
  pc.onconnectionstatechange = () => {
    if (pc.connectionState === 'failed') disconnect(current);
  };
  // The native side learns mDNS-hidden hosts from incoming ICE checks.
  const pending = [];
  let sent = false;
  pc.onicecandidate = event => {
    const c = event.candidate;
    if (!c || current !== link || !/^candidate:\S+ 1 udp \d+ [0-9.]+ /i.test(c.candidate)) return;
    if (sent) current.socket.send(c.candidate);
    else pending.push(c.candidate);
  };
  await pc.setRemoteDescription({type:'offer', sdp:offer.sdp});
  const local = await pc.createAnswer();
  await pc.setLocalDescription(local);
  if (current !== link) return;
  current.socket.send(local.sdp);
  sent = true;
  for (const line of pending) current.socket.send(line);
}

function connect() {
  clearTimeout(retryTimer);
  el('retry').hidden = true;
  el('notice').textContent = '';
  el('status').textContent = 'Connecting…';
  const socket = new WebSocket((location.protocol === 'https:' ? 'wss://' : 'ws://') +
                               location.host + '/signal');
  const current = link = {socket};
  socket.onopen = () => socket.send(key);
  let messages = Promise.resolve();
  socket.onmessage = event => {
    messages = messages.then(() => {
      if (current !== link) return;
      if (!current.peer) return answer(current, JSON.parse(event.data));
      return current.peer.addIceCandidate({candidate:event.data, sdpMLineIndex:0});
    }).catch(error => disconnect(current, error.message));
  };
  socket.onclose = event => {
    const reason = event.code === 1008 ? 'Open the complete link from the sender.' :
                   event.code === 1013 ? 'This link is in use. Close the other tab and reconnect.' : '';
    disconnect(current, reason);
  };
  watchdog = setTimeout(() => disconnect(current, 'Connection timed out.'), 35000);
}

el('retry').onclick = connect;
if (!/^[0-9a-f]{32}$/.test(key)) {
  el('status').textContent = 'Disconnected';
  el('notice').textContent = 'Open the complete link from the sender.';
} else if (!window.RTCPeerConnection) {
  el('status').textContent = 'WebRTC unavailable';
  el('notice').textContent = 'Use a browser with WebRTC support.';
} else connect();
</script>
</body>
</html>)html";

} // namespace example

#endif // XPP_EXAMPLES_DROP_PAGE_H

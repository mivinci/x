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
const otherFileReceived = 'A different file has already been received.';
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
  if (ready && t.waiting && !t.cancelling && link.inFlight > t.offset)
    el('stage').textContent += ' · ' + bytes(link.inFlight - t.offset) + ' in flight';
  el('pause').hidden = t.done || t.cancelling || t.finishing;
  el('pause').textContent = t.paused || t.error ? 'Resume' : 'Pause';
  el('cancel').hidden = t.done || t.finishing;
  el('cancel').disabled = Boolean(t.cancelling);
  el('back').hidden = !t.done || (t.file && !info.name);
  el('save').hidden = !t.done || Boolean(t.file);
}

function reset() {
  if (task && task.url) URL.revokeObjectURL(task.url);
  task = null;
  el('notice').textContent = '';
  render();
}

function interrupt(reason) {
  clearTimeout(watchdog);
  task.error = reason;
  task.started = task.waiting = task.finishing = false;
  // Resume a failed transfer on a fresh session so no ranges can carry over.
  if (link.transport) disconnect(link);
  el('notice').textContent = reason;
  render();
}

// Admit one request at a time. A file read can outlive its connection.
async function advance() {
  const t = task, current = link;
  render();
  if (!t || t.done || !current || !current.ready || current.pinging || t.waiting) return;
  if (t.cancelling && !t.file && !current.transport) return reset();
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
  // Cancel can be clicked while the previous request still awaits a reply.
  t.waiting = t.cancelling ? 'cancel' : 'transfer';
  watchdog = setTimeout(() => disconnect(current), 30000);
  try {
    let frame;
    if (t.cancelling) frame = current.transport ? 'cancel ' + (t.file ? t.id : 'get') : 'cancel';
    else if (!t.file) frame = 'get ' + t.offset;
    else if (!t.started) frame = 'put ' + t.id + ' ' + t.size;
    else if (t.offset === t.size) {
      t.finishing = true;
      frame = 'finish';
      render();
    } else {
      const end = Math.min(t.offset + current.chunk, t.size);
      frame = await t.file.slice(t.offset, end).arrayBuffer();
      if (current !== link || task !== t) return;
      if (t.cancelling || t.paused) {
        clearTimeout(watchdog);
        t.waiting = false;
        return advance();
      }
      if (frame.byteLength !== end - t.offset) return interrupt('Cannot read the selected file.');
    }
    current.send(frame);
  } catch (error) {
    if (current !== link || task !== t) return;
    if (t.cancelling) disconnect(current);
    else interrupt(error.message);
  }
}

function connected(current, description) {
  if (current !== link) return;
  clearTimeout(watchdog);
  info = description;
  el('name').textContent = info.name;
  el('size').textContent = bytes(info.size);
  current.ready = true;
  current.keepalive = setInterval(current.keepAlive, 20000);
  el('status').textContent = current.relay ? 'Connected via TURN' : 'Connected';
  el('status').className = 'live';
  el('notice').textContent = !task && !info.name && !info.receive ?
      'The file has already been received.' : (task && task.error) || '';
  if (task) task.waiting = task.started = task.finishing = false;
  advance();
}

function received(current, frame) {
  if (current !== link || !task || !task.waiting) return;
  clearTimeout(watchdog);
  const t = task, cancelReply = t.waiting === 'cancel';
  t.waiting = false;
  current.inFlight = 0;
  // A saved file stays saved, even if Cancel overtook its lost confirmation.
  if (t.file && frame === 'done' && (t.finishing || cancelReply)) {
    if (current.transport && t.offset !== t.size) return disconnect(current);
    t.offset = t.size;
    t.done = uploaded = true;
    return render();
  }
  if (frame === 'cancelled' && cancelReply) {
    reset();
    if (t.file && !info.receive) el('notice').textContent = otherFileReceived;
    return;
  }
  if (t.cancelling) return advance();
  if (typeof frame === 'string' && frame.startsWith('error ')) return interrupt(frame.slice(6));
  if (t.file && !t.finishing && typeof frame === 'string' && /^ack [0-9]+$/.test(frame)) {
    const next = Number(frame.slice(4));
    if (!Number.isSafeInteger(next) || next > t.size || (current.transport && next < t.offset) ||
        (t.started && next !== Math.min(t.offset + current.chunk, t.size)))
      return interrupt('Unexpected upload offset');
    t.offset = next;
    t.started = true;
  } else if (!t.file && frame instanceof ArrayBuffer &&
             frame.byteLength === Math.min(current.batch, t.size - t.offset)) {
    t.parts.push(frame);
    t.offset += frame.byteLength;
  } else {
    return interrupt('Unexpected response');
  }
  advance();
}

function sendFile(file) {
  if (!file || task || !link || !link.ready || !info.receive || uploaded) return;
  if (!Number.isSafeInteger(file.size) || file.size < 0) {
    el('notice').textContent = 'File too large.';
    return;
  }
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
  current.close();
  el('status').className = '';
  el('status').textContent = reason ? 'Disconnected' : 'Reconnecting…';
  el('notice').textContent = reason;
  el('retry').hidden = !reason;
  render();
  if (!reason) retryTimer = setTimeout(connect, 1500);
}

function createPeer(current, offer) {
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
    dc.onmessage = event => {
      if (current !== link) return;
      if (current.ready) received(current, event.data);
      else connected(current, JSON.parse(event.data));
    };
    dc.onclose = dc.onerror = () => disconnect(current);
  };
  pc.onconnectionstatechange = () => {
    if (pc.connectionState === 'failed') disconnect(current);
  };
  return pc;
}

async function answer(current, offer) {
  const pc = current.peer || createPeer(current, offer);
  const pending = [];
  let sent = false;
  let ufrag = '';
  current.negotiation = offer.negotiation;
  const send = data => {
    if (sent) current.socket.send(data);
    else pending.push(data);
  };
  pc.onicecandidate = ({candidate:c}) => {
    if (current !== link || current.negotiation !== offer.negotiation) return;
    if (c && c.usernameFragment && ufrag && c.usernameFragment !== ufrag) return;
    send(JSON.stringify({type:'candidate', data:c?.candidate || '', mid:c?.sdpMid || '',
                         index:c?.sdpMLineIndex || 0, ufrag:c?.usernameFragment || ufrag,
                         negotiation:offer.negotiation}));
  };
  await pc.setRemoteDescription({type:'offer', sdp:offer.sdp});
  const local = await pc.createAnswer();
  ufrag = /^a=ice-ufrag:(\S+)/m.exec(local.sdp)?.[1] || '';
  await pc.setLocalDescription(local);
  if (current !== link) return;
  current.socket.send(JSON.stringify({type:'answer', data:local.sdp, mid:'', index:0, ufrag,
                                     negotiation:offer.negotiation}));
  sent = true;
  for (const line of pending) current.socket.send(line);
}

function connectRtc() {
  if (!window.RTCPeerConnection) {
    el('status').textContent = 'WebRTC unavailable';
    el('notice').textContent = 'Use a browser with WebRTC support.';
    return;
  }
  const socket = new WebSocket((location.protocol === 'https:' ? 'wss://' : 'ws://') +
                               location.host + '/signal');
  const current = link = {
    socket, chunk:16 * 1024, batch:16 * 1024,
    send: frame => current.channel.send(frame),
    close() {
      if (current.peer) current.peer.close();
      socket.close();
    },
    keepAlive() {
      // File traffic uses SCTP. Keep signaling alive even while paused.
      if (socket.readyState === WebSocket.OPEN && !socket.bufferedAmount) socket.send('keepalive');
    }
  };
  socket.onopen = () => socket.send(key);
  let messages = Promise.resolve();
  socket.onmessage = event => {
    messages = messages.then(() => {
      if (current !== link) return;
      const signal = JSON.parse(event.data);
      if (signal.sdp) return answer(current, signal);
      if (!current.peer || signal.negotiation !== current.negotiation) return;
      return current.peer.addIceCandidate({candidate:signal.data, sdpMid:signal.mid,
        sdpMLineIndex:signal.index, usernameFragment:signal.ufrag});
    }).catch(error => disconnect(current, error.message));
  };
  socket.onclose = event => {
    const reason = event.code === 1008 ? 'Open the complete link from the sender.' :
                   event.code === 1013 ? 'This link is in use. Close the other tab and reconnect.' : '';
    disconnect(current, reason);
  };
  watchdog = setTimeout(() => disconnect(current, 'Connection timed out.'), 35000);
}

let openLink = connectRtc;
)html"
#ifdef X_HAS_WEBTRANSPORT
R"html(
const rangeSize = 65536;
const batchSize = 4 * rangeSize;
const encode = new TextEncoder();
const decode = new TextDecoder('utf-8', {fatal:true, ignoreBOM:true});

// A stream read can split a UTF-8 sequence or include the first payload bytes.
async function readLine(reader, limit) {
  const bytes = new Uint8Array(limit);
  let used = 0;
  for (;;) {
    const {value, done} = await reader.read();
    if (done) throw new Error('Missing line terminator');
    const lf = value.indexOf(10);
    const length = lf < 0 ? value.length : lf;
    if (used + length >= limit) throw new Error('Line too long');
    bytes.set(value.subarray(0, length), used);
    used += length;
    if (lf >= 0) return {line:decode.decode(bytes.subarray(0, used)), tail:value.subarray(lf + 1)};
  }
}

class CommandError extends Error {}

async function command(current, text) {
  const request = encode.encode(text + '\n');
  if (request.length > 128 || text.includes('\n')) throw new Error('Invalid request');
  await current.writer.write(request);
  const {line, tail} = await readLine(current.reader, 4096);
  if (tail.length) throw new Error('Extra control data');
  if (line.startsWith('error ')) throw new CommandError(line.slice(6));
  return line;
}

// Reserve one slot per expected stream before issuing get. A surplus stream
// must never become the first range of the next request.
async function incomingRanges(current) {
  const reader = current.transport.incomingUnidirectionalStreams.getReader();
  try {
    while (current === link) {
      const {value, done} = await reader.read();
      if (done || current !== link) return;
      const accept = current.ranges.shift();
      if (!accept) throw new Error('Unexpected download stream');
      accept(value);
    }
  } finally {
    reader.releaseLock();
  }
}

async function receiveRange(stream, start, buffer, seen) {
  const reader = stream.getReader();
  try {
    const {line, tail} = await readLine(reader, 17);
    const offset = Number(line);
    const index = offset - start;
    if (!/^[0-9]+$/.test(line) || !Number.isSafeInteger(offset) || index < 0 ||
        index >= buffer.length || index % rangeSize || seen.has(index))
      throw new Error('Unexpected download offset');
    seen.add(index);
    const end = Math.min(index + rangeSize, buffer.length);
    let pos = index, part = tail;
    for (;;) {
      if (pos + part.length > end) throw new Error('Oversized download range');
      buffer.set(part, pos);
      pos += part.length;
      const next = await reader.read();
      if (next.done) break;
      part = next.value;
    }
    if (pos !== end) throw new Error('Incomplete download range');
  } finally {
    reader.releaseLock();
  }
}

async function sendData(current, frame) {
  const stream = await current.transport.createUnidirectionalStream({waitUntilAvailable:true});
  const writer = stream.getWriter();
  try {
    await writer.write(new Uint8Array(frame));
    await writer.close();
  } finally {
    writer.releaseLock();
  }
}

async function transfer(current, frame) {
  const start = task.offset;
  if (typeof frame === 'string' && frame.startsWith('get ')) {
    const buffer = new Uint8Array(Math.min(batchSize, task.size - start));
    const seen = new Set();
    current.progress = {kind:'get', end:start + buffer.length};
    const reads = [];
    for (let i = 0; i < buffer.length; i += rangeSize) {
      const next = new Promise(resolve => current.ranges.push(resolve));
      reads.push(next.then(stream => receiveRange(stream, start, buffer, seen)));
    }
    // 'sent' confirms queued writes. Each range still needs its own exact FIN.
    reads.push(command(current, frame).then(reply => {
      if (reply !== 'sent ' + (start + buffer.length)) throw new Error('Unexpected batch end');
    }));
    await Promise.all(reads);
    return buffer.buffer;
  }
  if (frame instanceof ArrayBuffer) {
    current.progress = {kind:'put', end:start + frame.byteLength};
    const [reply] = await Promise.all([
      command(current, 'data ' + frame.byteLength), sendData(current, frame)
    ]);
    return reply;
  }
  const reply = await command(current, frame);
  if (frame.startsWith('cancel ') && reply !== 'cancelled' &&
      (frame === 'cancel get' || reply !== 'done'))
    throw new Error('Unexpected cancellation response');
  return reply;
}

async function progress(current) {
  const reader = current.transport.datagrams.readable.getReader();
  const decoder = new TextDecoder('utf-8', {ignoreBOM:true});
  try {
    while (current === link) {
      const {value, done} = await reader.read();
      if (done || current !== link) return;
      const batch = current.progress;
      if (!batch || value.length > 20) continue;
      const match = /^(get|put) ([0-9]{1,16})$/.exec(decoder.decode(value));
      if (!match || match[1] !== batch.kind) continue;
      const end = Number(match[2]);
      if (end <= task.offset || end > batch.end || end <= current.inFlight) continue;
      if (end !== batch.end && (end - task.offset) % rangeSize) continue;
      current.inFlight = end;
      render();
    }
  } finally {
    reader.releaseLock();
  }
}

async function ping(current) {
  if (current !== link || current.pinging || (task && task.waiting)) return;
  current.pinging = true;
  watchdog = setTimeout(() => disconnect(current), 30000);
  try {
    const reply = await command(current, 'ping');
    if (current !== link) return;
    if (reply !== 'pong') throw new Error('Unexpected keepalive response');
    clearTimeout(watchdog);
    current.pinging = false;
    advance();
  } catch {
    disconnect(current);
  }
}

async function connectTransport() {
  if (!window.WebTransport) {
    el('status').textContent = 'WebTransport unavailable';
    el('notice').textContent = 'Use a browser with WebTransport support.';
    return;
  }
  const current = link = {
    chunk:rangeSize, batch:batchSize, ranges:[], inFlight:0,
    keepAlive: () => ping(current),
    close: () => current.transport?.close(),
    send(frame) {
      transfer(current, frame).then(reply => {
        current.progress = null;
        received(current, reply);
      }).catch(error => {
        if (current !== link) return;
        if (error instanceof CommandError && error.message === 'Upload conflict') {
          reset();
          return disconnect(current, info.receive ?
              'Another upload is pending. Reconnect in the original tab to resume or cancel it.' :
              otherFileReceived);
        }
        if (error instanceof CommandError && error.message !== 'Timeout' && !task.cancelling)
          interrupt(error.message);
        else disconnect(current);
      });
    }
  };
  watchdog = setTimeout(() => disconnect(current), 30000);
  try {
    const transport = new WebTransport('https://' + location.host + '/transport');
    current.transport = transport;
    const closed = () => { if (current.ready) disconnect(current); };
    transport.closed.then(closed, closed);
    await transport.ready;
    if (current !== link) return;
    const control = await transport.createBidirectionalStream();
    if (current !== link) return;
    current.writer = control.writable.getWriter();
    current.reader = control.readable.getReader();
    const hello = JSON.parse(await command(current, key));
    if (current !== link) return;
    if (typeof hello.name !== 'string' || !Number.isSafeInteger(hello.size) ||
        hello.size < 0 || typeof hello.receive !== 'boolean')
      throw new Error('Invalid file information');
    if (task && !task.file && !task.done &&
        (task.name !== hello.name || task.size !== hello.size))
      return disconnect(current, 'The shared file changed. Open the new link from the sender.');
    incomingRanges(current).then(closed, closed);
    progress(current).catch(() => {}); // Unreliable hints never gate a transfer.
    connected(current, hello);
  } catch (error) {
    let reason = '';
    if (error instanceof CommandError) {
      if (error.message === 'Unauthorized') reason = 'Open the complete link from the sender.';
      else if (error.message === 'Busy') {
        if (!info) reason = 'This link is in use. Close the other tab and reconnect.';
      } else reason = error.message;
    }
    disconnect(current, reason);
  }
}

// The original WebRTC page can also be served behind an HTTPS proxy.
if (location.pathname === '/transport') openLink = connectTransport;
)html"
#endif
R"html(
function connect() {
  clearTimeout(retryTimer);
  el('retry').hidden = true;
  el('notice').textContent = '';
  el('status').textContent = 'Connecting…';
  openLink();
}

el('retry').onclick = connect;
// Explicitly release the peer's TURN allocations while the page still owns
// its transport. A restored page needs a new signaling connection.
addEventListener('pagehide', () => {
  clearTimeout(retryTimer);
  clearTimeout(watchdog);
  const active = link;
  link = null;
  if (active) {
    clearInterval(active.keepalive);
    active.close();
  }
});
addEventListener('pageshow', event => {
  if (event.persisted && !link && /^[0-9a-f]{32}$/.test(key)) connect();
});
if (!/^[0-9a-f]{32}$/.test(key)) {
  el('status').textContent = 'Disconnected';
  el('notice').textContent = 'Open the complete link from the sender.';
} else connect();
</script>
</body>
</html>)html";

} // namespace example

#endif // XPP_EXAMPLES_DROP_PAGE_H

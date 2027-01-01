// Optional Playwright integration for the public xpp_rtc_echo example.
const assert = require('node:assert/strict');
const {spawn} = require('node:child_process');
const {once} = require('node:events');
const readline = require('node:readline');
const {chromium, firefox} = require('playwright');

const executable = process.argv[2] || './build/libxpp/xpp_rtc_echo';

async function bounded(work, ms, what) {
  let alarm;
  try {
    return await Promise.race([work, new Promise((_, reject) => {
      alarm = setTimeout(() => reject(new Error(what + ' timed out')), ms);
    })]);
  } finally {
    clearTimeout(alarm);
  }
}

async function description(lines) {
  let sdp = '';
  for (;;) {
    const {value, done} = await lines.next();
    assert.ok(!done, 'Host exited before completing its SDP');
    if (!value) break;
    sdp += value + '\r\n';
  }
  assert.ok(sdp.includes('a=end-of-candidates'), 'Incomplete native SDP');
  return sdp;
}

async function setup(page, nativeAnswer) {
  await page.evaluate(offerer => {
    const pc = window.pc = new RTCPeerConnection({iceServers: []});
    pc.oniceconnectionstatechange = () => console.log('ICE', pc.iceConnectionState);
    pc.onconnectionstatechange = () => console.log('Connection', pc.connectionState);
    const opened = window.opened = dc => new Promise((resolve, reject) => {
      dc.binaryType = 'arraybuffer';
      dc.onopen = () => resolve(dc);
      dc.onerror = () => reject(new Error('Failed to open ' + dc.label));
      if (dc.readyState === 'open') resolve(dc);
    });
    if (offerer) {
      window.ready = opened(pc.createDataChannel('echo'));
    } else {
      window.ready = new Promise(resolve => {
        pc.ondatachannel = ({channel}) => resolve(opened(channel));
      });
    }
  }, nativeAnswer);
}

async function exchange(page, host, lines, nativeAnswer, restart) {
  let remote = nativeAnswer ? null : await description(lines);
  const local = await page.evaluate(async ({offer, restart}) => {
    if (offer) await pc.setRemoteDescription({type:'offer', sdp:offer});
    const gathered = new Promise(resolve => {
      pc.onicecandidate = ({candidate}) => { if (!candidate) resolve(); };
    });
    const draft = offer ? await pc.createAnswer() : await pc.createOffer({iceRestart:restart});
    await pc.setLocalDescription(draft);
    if (pc.iceGatheringState !== 'complete') await gathered;
    return pc.localDescription.sdp;
  }, {offer:remote, restart});
  host.stdin.write(local.trimEnd() + '\r\n\r\n');
  if (nativeAnswer) {
    remote = await description(lines);
    await page.evaluate(sdp => pc.setRemoteDescription({type:'answer',sdp}), remote);
  }
  const fragment = sdp => /^a=ice-ufrag:(\S+)/m.exec(sdp)?.[1];
  assert.ok(fragment(local) && fragment(remote), 'Missing ICE username fragment');
  return {local:fragment(local), remote:fragment(remote)};
}

async function negotiate(page, host, nativeAnswer, restart) {
  const output = readline.createInterface({input:host.stdout, crlfDelay:Infinity});
  const lines = output[Symbol.asyncIterator]();
  try {
    await setup(page, nativeAnswer);
    const initial = await exchange(page, host, lines, nativeAnswer, false);
    if (!restart) return;
    await page.evaluate(async () => {
      const dc = window.original = await window.ready;
      await new Promise((resolve, reject) => {
        dc.onmessage = ({data}) => data === 'before restart' ? resolve() :
          reject(new Error('Wrong pre-restart echo'));
        dc.onclose = dc.onerror = () => reject(new Error('Lost channel before restart'));
        dc.send('before restart');
      });
    });
    const next = await exchange(page, host, lines, nativeAnswer, true);
    assert.ok(next.local !== initial.local && next.remote !== initial.remote,
              'Both peers must replace their ICE credentials');
  } finally {
    host.stdin.end();
    output.close();
  }
}

async function exercise(page) {
  return page.evaluate(async () => {
    const tests = [];
    async function echo(dc, payload) {
      const reply = new Promise((resolve, reject) => {
        dc.onmessage = event => resolve(event.data);
        dc.onerror = () => reject(new Error('Channel error'));
        dc.onclose = () => reject(new Error('Early channel close'));
      });
      dc.send(payload);
      const data = await reply;
      if (typeof payload === 'string') {
        if (data !== payload) throw new Error('Unexpected text reply');
      } else {
        const view = new Uint8Array(data);
        if (!(data instanceof ArrayBuffer) || view.length !== payload.length ||
            view.some((value, i) => value !== payload[i])) throw new Error('Binary mismatch');
      }
      tests.push(typeof data === 'string' ? 'text ' + data.length : 'bytes ' + data.byteLength);
      console.log('Echo', tests.at(-1));
    }
    function close(dc) {
      const done = new Promise(resolve => { dc.onclose = resolve; });
      dc.close();
      return done;
    }
    function burst(dc, total) {
      return new Promise((resolve, reject) => {
        let count = 0;
        dc.onmessage = ({data}) => {
          if (data !== 'item ' + count) return reject(new Error('Out-of-order burst'));
          if (++count === total) resolve();
        };
        dc.onerror = () => reject(new Error('Burst channel error'));
        dc.onclose = () => reject(new Error('Truncated burst'));
        for (let i = 0; i < total; ++i) dc.send('item ' + i);
      });
    }
    const first = await window.ready;
    if (window.original && (first !== window.original || first.readyState !== 'open'))
      throw new Error('ICE restart replaced or closed the original channel');
    console.log('Opened', first.id);
    if (first.label !== 'echo') throw new Error('Unexpected label');
    await echo(first, 'hello 文档');
    await echo(first, '');
    await echo(first, new Uint8Array());
    await echo(first, Uint8Array.from({length:16384}, (_, i) => (i * 157) & 255));
    const limit = Math.min(pc.sctp.maxMessageSize, 262144);
    if (limit > 16384) {
      await echo(first, Uint8Array.from({length:limit}, (_, i) => (i * 37 + i % 13) & 255));
    }
    await burst(first, 64);
    console.log('Burst received');
    // The native example reads one channel at a time. Fill more than its
    // 128-message receive queue before the first reset lets it read this one.
    const slow = await window.opened(pc.createDataChannel('slow-reader'));
    const resumed = burst(slow, 192);
    if (slow.bufferedAmount) {
      await new Promise(resolve => { slow.onbufferedamountlow = resolve; });
    }
    await Promise.all([close(first), resumed]);
    await close(slow);
    console.log('Slow reader resumed, 192 messages verified');
    const fast = await window.opened(pc.createDataChannel('updates',
      {ordered:false, maxRetransmits:0}));
    console.log('Opened', fast.id);
    if (fast.ordered || fast.maxRetransmits !== 0) throw new Error('Lost reliability policy');
    await echo(fast, 'unreliable');
    await close(fast);
    const again = await window.opened(pc.createDataChannel('echo'));
    await echo(again, 'after reset');
    await close(again);
    pc.close();
    return tests;
  });
}

async function run(browser, nativeAnswer, restart) {
  const page = await browser.newPage();
  const args = nativeAnswer ? ['--answer'] : [];
  if (restart) args.push('--restart');
  const host = spawn(executable, args, {stdio:['pipe','pipe','inherit']});
  const exit = once(host, 'exit');
  const role = (nativeAnswer ? 'answer' : 'offer') + (restart ? ' restart' : '');
  page.on('console', message => console.log(role, message.text()));
  try {
    await bounded(negotiate(page, host, nativeAnswer, restart), restart ? 25000 : 12000,
                  'Negotiation');
    const tests = await bounded(exercise(page), 20000, 'Echo and stream reset');
    const [code] = await bounded(exit, 5000, 'Peer shutdown');
    assert.equal(code, 0);
    console.log(role, 'passed', tests.join(', '));
  } finally {
    if (host.exitCode === null) host.kill('SIGTERM');
    await page.close();
  }
}

async function main() {
  if (process.argv[3] && !['chromium', 'firefox'].includes(process.argv[3]))
    throw new Error('Select chromium or firefox');
  for (const engine of [chromium, firefox]) {
    if (process.argv[3] && engine.name() !== process.argv[3]) continue;
    const browser = await engine.launch(engine === chromium
      ? {executablePath:process.env.CHROME_PATH || chromium.executablePath()} : {});
    try {
      console.log(engine.name(), browser.version());
      for (const restart of [false, true]) {
        await run(browser, false, restart);
        await run(browser, true, restart);
      }
    } finally {
      await browser.close();
    }
  }
}

main().catch(error => {
  console.error(error.stack || error);
  process.exitCode = 1;
});

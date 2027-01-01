// Run with Node and the optional Playwright package. See docs/libxpp/drop.md.
const assert = require('node:assert/strict');
const { spawn } = require('node:child_process');
const { randomBytes } = require('node:crypto');
const fs = require('node:fs');
const os = require('node:os');
const path = require('node:path');
const readline = require('node:readline');
const { chromium } = require('playwright');

const args = process.argv.slice(2);
const relay = args.includes('--relay-only');
const idle = args.includes('--idle');
const paths = args.filter(arg => arg !== '--relay-only' && arg !== '--idle');
if (paths.length > 1 || paths[0]?.startsWith('-')) {
  throw new Error('Usage: node scripts/test-xpp-drop.cjs [path-to-xpp_drop] [--relay-only] [--idle]');
}
const executable = paths[0] || './build/libxpp/xpp_drop';

async function closeBrowser(browser) {
  let timer;
  try {
    await Promise.race([
      browser.close(),
      new Promise((_, reject) => {
        timer = setTimeout(() => reject(new Error('Browser shutdown timed out')), 40000);
      }),
    ]);
    assert.equal(browser.isConnected(), false);
  } finally {
    clearTimeout(timer);
  }
}

function shareLink(host) {
  return new Promise((resolve, reject) => {
    const lines = readline.createInterface({ input: host.stdout });
    const timer = setTimeout(() => reject(new Error('Share startup timed out')), 10000);
    lines.on('line', line => {
      const match = /^Open (http:\/\/\S+\/#[a-f0-9]{32})$/.exec(line);
      if (match) {
        clearTimeout(timer);
        resolve(match[1]);
      }
    });
    host.once('error', reject);
    host.once('close', () => {
      clearTimeout(timer);
      reject(new Error('Host exited before sharing a link'));
    });
  });
}

// Cut the channel after the host has sent a response, before the page can
// process it. The real browser and host must negotiate a new association.
function interruptTransfers() {
  window.cuts = [];
  window.frames = [];
  window.RTCPeerConnection = class extends RTCPeerConnection {
    constructor(configuration) {
      super(configuration);
      window.peer = this;
      this.addEventListener('datachannel', ({ channel }) => {
        const send = channel.send.bind(channel);
        channel.send = data => {
          frames.push(typeof data === 'string' ? data : data.byteLength);
          send(data);
        };
        channel.addEventListener('message', event => {
          const frame = event.data;
          if (window.pauseUpload && frame === 'ack 16384') {
            window.pauseUpload = false;
            document.querySelector('#pause').click();
            return;
          }
          const download = cuts.length === 0 && frames.at(-1) === 'get 32768';
          const upload = cuts.length === 1 && frame === 'ack 32768';
          // Lose the confirmation twice. The page retries the first time and
          // cancels the second time, after the host has saved the file.
          const finish = (cuts.length === 2 || cuts.length === 3) && frame === 'done';
          if (cuts.length === 4 && /^ack /.test(frame)) document.querySelector('#cancel').click();
          if (download || upload || finish) {
            cuts.push(frames.length);
            event.stopImmediatePropagation();
            channel.close();
          }
        }, true);
      });
    }
  };
}

async function selectedPair() {
  const stats = await window.peer.getStats();
  for (const record of stats.values()) {
    if (record.type !== 'transport' || !record.selectedCandidatePairId) continue;
    const selected = stats.get(record.selectedCandidatePairId);
    return {
      types: [stats.get(selected.localCandidateId).candidateType,
              stats.get(selected.remoteCandidateId).candidateType],
      requestsReceived: selected.requestsReceived,
      responsesSent: selected.responsesSent,
    };
  }
  throw new Error('No ICE pair selected');
}

// Break signaling after admission and before returning the SDP answer. The
// host must release the slot immediately so the next tab can negotiate.
async function interruptNegotiation(context, address) {
  const page = await context.newPage();
  const [origin, key] = address.split('#');
  await page.goto(origin);
  try {
    await page.evaluate(token => new Promise((resolve, reject) => {
      const socket = new WebSocket('ws://' + location.host + '/signal');
      const timer = setTimeout(() => reject(new Error('Offer timed out')), 5000);
      let received = false;
      socket.onopen = () => socket.send(token);
      socket.onmessage = event => {
        if (received) return;
        const offer = JSON.parse(event.data);
        if (!offer.sdp?.includes('m=application')) return reject(new Error('Expected an offer'));
        received = true;
        socket.close();
      };
      socket.onclose = () => {
        clearTimeout(timer);
        if (received) resolve();
        else reject(new Error('Signaling closed before the offer'));
      };
    }), key);
  } finally {
    await page.close();
  }
}

async function exercise(browser, address, folder, name, input, destination) {
  const context = await browser.newContext({ acceptDownloads: true });
  try {
    await interruptNegotiation(context, address);
    const page = await context.newPage();
    page.setDefaultTimeout(45000);
    const errors = [];
    page.on('pageerror', error => errors.push(error.message));
    await page.addInitScript(interruptTransfers);
    await page.goto(address);
    await page.locator('#get').waitFor();
    assert.equal(await page.textContent('#name'), name);
    const { types: pair } = await page.evaluate(selectedPair);
    if (relay) assert.deepEqual(pair, ['relay', 'relay']);

    const other = await context.newPage();
    await other.goto(address.split('#')[0] + '#' + '0'.repeat(32));
    await other.getByText(/complete link/).waitFor();
    await other.goto(address.split('#')[0] + '?second#' + address.split('#')[1]);
    await other.getByText(/in use/).waitFor();
    await other.close();

    await page.click('#get');
    await page.locator('#save').waitFor();
    const download = page.waitForEvent('download');
    await page.click('#save');
    assert.ok(fs.readFileSync(await (await download).path()).equals(input));
    await page.click('#back');

    const file = { name: 'upload.bin', buffer: randomBytes(input.length),
                   mimeType: 'application/octet-stream' };
    await page.evaluate(() => { window.pauseUpload = true; });
    await page.setInputFiles('#file', file);
    await page.getByText('Paused', { exact: true }).waitFor();
    if (idle) {
      // The native WebSocket expires after 60 seconds without inbound traffic.
      // A reconnect can restore the UI while silently replacing the association.
      const before = await page.evaluate(selectedPair);
      const samePeer = await page.evaluate(async () => {
        const paused = window.peer;
        await new Promise(resolve => setTimeout(resolve, 65000));
        return paused === window.peer && paused.connectionState === 'connected';
      });
      assert.ok(samePeer, 'The signaling connection expired during the pause');
      const after = await page.evaluate(selectedPair);
      assert.ok(after.requestsReceived > before.requestsReceived &&
                after.responsesSent > before.responsesSent,
                'The browser did not answer any ICE checks during the pause');
    }
    await page.click('#cancel');
    await page.locator('#choose').waitFor();
    assert.ok(!fs.existsSync(destination));
    assert.deepEqual(fs.readdirSync(folder), [name]);

    await page.setInputFiles('#file', file);
    await page.getByText('Sent', { exact: true }).waitFor();
    const { cuts, frames } = await page.evaluate(() => ({ cuts: window.cuts, frames: window.frames }));
    assert.equal(cuts.length, 4);
    assert.equal(frames[cuts[0]], 'get 32768');
    const resumed = frames.slice(cuts[1]);
    const bytes = resumed.filter(frame => typeof frame === 'number');
    assert.equal(bytes.reduce((n, len) => n + len, 0), file.buffer.length - 32768);
    assert.match(resumed[0], /^put /);
    assert.deepEqual(frames.slice(cuts[2], cuts[3]), [resumed[0], 'finish']);
    assert.deepEqual(frames.slice(cuts[3]), [resumed[0], 'cancel']);
    assert.ok(fs.readFileSync(destination).equals(file.buffer));
    assert.deepEqual(fs.readdirSync(folder).sort(), [name, path.basename(destination)].sort());
    // A fresh page gets the host's current capabilities, without the
    // previous tab's local knowledge that it finished an upload.
    await page.close();
    const fresh = await context.newPage();
    fresh.on('pageerror', error => errors.push(error.message));
    await fresh.goto(address);
    await fresh.locator('#get').waitFor();
    assert.equal(await fresh.locator('#upload').isVisible(), false);
    assert.deepEqual(errors, []);
    return pair.join('/');
  } finally {
    await context.close();
  }
}

async function run() {
  const folder = fs.mkdtempSync(path.join(os.tmpdir(), 'xpp-drop-'));
  const name = 'Notes & "文档".bin';
  const input = randomBytes(256 * 1024 + 13);
  const source = path.join(folder, name);
  const destination = path.join(folder, 'reply.bin');
  fs.writeFileSync(source, input);
  const flags = ['--send', source, '--receive', destination];
  if (relay) flags.push('--relay-only', '--share-turn');
  const host = spawn(executable, flags, { stdio: ['ignore', 'pipe', 'inherit'] });
  const closed = new Promise(resolve => host.once('close', resolve));
  let browser, pair, shutdownError;
  try {
    const address = await shareLink(host);
    browser = await chromium.launch({ executablePath: process.env.CHROME_PATH });
    pair = await exercise(browser, address, folder, name, input, destination);
  } finally {
    host.kill('SIGTERM');
    const timer = setTimeout(() => host.kill('SIGKILL'), 5000);
    await closed;
    clearTimeout(timer);
    // Let the transfer failure propagate even when browser cleanup also fails.
    if (browser) await closeBrowser(browser).catch(error => { shutdownError = error; });
  }
  // The exercise verified these two fixtures. Unexpected files must be
  // visible as a test failure, including any partial upload left on shutdown.
  fs.unlinkSync(source);
  fs.unlinkSync(destination);
  fs.rmdirSync(folder);
  if (shutdownError) throw shutdownError;
  assert.equal(host.exitCode, 0, 'xpp_drop did not shut down cleanly');
  console.log('Verified', pair, input.length, 'bytes each way, four reconnects');
}

run().catch(error => {
  console.error(String(error.stack || error).replace(/#[0-9a-f]{32}/gi, '#[redacted]'));
  process.exit(1);
});

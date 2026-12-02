// The bridge over BleTransport, with tests/fake_ble_helper.mjs standing in for
// the Swift helper (no Bluetooth hardware involved).

import assert from 'node:assert/strict';
import { EventEmitter } from 'node:events';
import fs from 'node:fs';
import { PassThrough } from 'node:stream';
import path from 'node:path';
import { fileURLToPath } from 'node:url';
import { test } from 'node:test';

import { AlmaClient } from '../lib/alma_client.mjs';
import { DeviceStore } from '../lib/devices.mjs';
import { createLogger } from '../lib/log.mjs';
import { Bridge } from '../lib/server.mjs';
import { BleTransport } from '../lib/transport_ble.mjs';
import { startMockAlma, tempDir } from './helpers.mjs';

const FAKE = fileURLToPath(new URL('./fake_ble_helper.mjs', import.meta.url));
const ID = '6F1C2D3E-4A5B-4C6D-8E9F-0A1B2C3D4E5F';

function captureLogger() {
  const lines = [];
  const log = createLogger({ verbose: true, sink: { log: (...a) => lines.push(a.join(' ')) } });
  const waitFor = (pred, timeoutMs = 4000) =>
    new Promise((resolve, reject) => {
      const start = Date.now();
      const tick = () => {
        if (pred(lines)) return resolve();
        if (Date.now() - start > timeoutMs) return reject(new Error(`timeout; log:\n${lines.join('\n')}`));
        setTimeout(tick, 10);
      };
      tick();
    });
  return { lines, log, waitFor };
}

const count = (lines, s) => lines.filter((l) => l.includes(s)).length;

test('bridge session over the BLE transport: chunked hello, welcome, replay, idle drop and reconnect', async () => {
  const mock = await startMockAlma();
  mock.data.approvals = [{ requestId: 'tool-approval-1', title: 'Allow?', message: 'ls', threadId: 't', metadata: { command: 'ls' } }];
  const dir = tempDir();
  const { lines, log, waitFor } = captureLogger();
  const transport = new BleTransport({ command: process.execPath, args: [FAKE, 'card'], log });
  const devices = new DeviceStore(path.join(dir, 'devices.json'));
  const prompts = [];
  const bridge = new Bridge({
    alma: new AlmaClient({ baseUrl: mock.url, timeoutMs: 1000 }),
    asr: { transcribe: async () => ({ ok: false, err: 'x' }) },
    devices,
    confirmDevice: async (req) => prompts.push(req) && false,
    sendToThread: async () => ({ ok: true }),
    transport,
    log,
    pollIntervalMs: 50,
    idleTimeoutMs: 400,
  });
  try {
    await bridge.start();
    await waitFor((l) => count(l, 'BLE: rx pong') >= 1 && count(l, 'BLE: rx approval') >= 1);
    assert.ok(count(lines, 'BLE: rx welcome') === 1 && count(lines, 'BLE: rx status') >= 1);
    assert.ok(lines.some((l) => l.includes('BLE link up: AlmaPager-TEST [BLE 6F1C2D3E], MTU 23')));
    assert.ok(lines.some((l) => l.includes('Bluetooth poweredOn, scanning for cards')));
    assert.equal(count(lines, 'ignored a malformed line'), 3);
    assert.deepEqual(prompts, []);
    // First device remembered, with its peripheral id pushed to the helper.
    assert.deepEqual(devices.list().map((d) => [d.dev, d.link]), [['ble-card', ID]]);
    await waitFor((l) => count(l, `BLE: cmd prefer ${ID}`) === 1);

    // The fake card stops pinging: idle timeout -> disconnect -> reconnect.
    await waitFor((l) => count(l, 'BLE: cmd disconnect') >= 1 && count(l, 'BLE: rx welcome') >= 2, 5000);
    assert.equal(prompts.length, 0, 'a remembered device is not prompted');
    assert.equal(lines.some((l) => l.includes('should-be-ignored')), false, 'token never logged');
    assert.equal(fs.readFileSync(path.join(dir, 'devices.json'), 'utf8').includes('should-be-ignored'), false);
  } finally {
    await bridge.stop();
    await mock.close();
    fs.rmSync(dir, { recursive: true, force: true });
  }
  assert.equal(transport.helper, null);
});

test('a remembered peripheral id is passed to the helper as --prefer, with --name', async () => {
  const dir = tempDir();
  const devices = new DeviceStore(path.join(dir, 'devices.json'));
  devices.remember('ble-card', { link: ID });
  const { log, waitFor } = captureLogger();
  const transport = new BleTransport({ command: process.execPath, args: [FAKE, 'card'], nameFilter: 'AlmaPager-', preferred: devices.links(), log });
  let links = 0;
  await transport.start(() => (links += 1));
  try {
    await waitFor((l) => l.some((x) => x.includes(`BLE: argv --name AlmaPager- --prefer ${ID}`)));
    await waitFor(() => links === 1);
  } finally {
    await transport.stop();
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test('a macOS privacy abort before any Bluetooth state is explained, and gives up after 3 tries', async () => {
  // Fake child processes that die with SIGABRT right away, like a TCC kill
  // (simulated, so no real crash reports are produced).
  let spawns = 0;
  const spawnImpl = () => {
    spawns += 1;
    const child = new EventEmitter();
    child.stdout = new PassThrough();
    child.stderr = new PassThrough();
    child.stdin = new PassThrough();
    child.kill = () => {};
    setTimeout(() => child.emit('exit', null, 'SIGABRT'), 5);
    return child;
  };
  const { lines, log, waitFor } = captureLogger();
  let fatal;
  const transport = new BleTransport({ command: 'fake', log, spawnImpl, restartInitialMs: 10, onFatal: (m) => (fatal = m) });
  await transport.start(() => {});
  try {
    await waitFor(() => fatal !== undefined);
    assert.equal(spawns, 3);
    assert.match(fatal, /Terminal\.app or iTerm2/);
    assert.equal(count(lines, 'stopped by macOS before Bluetooth started'), 3);
    await new Promise((r) => setTimeout(r, 60));
    assert.equal(spawns, 3, 'no restart after giving up');
  } finally {
    await transport.stop();
  }
});

test('helper crash is reported with the Bluetooth hint and restarted with backoff', async () => {
  const { lines, log, waitFor } = captureLogger();
  const transport = new BleTransport({ command: process.execPath, args: [FAKE, 'crash'], log, restartInitialMs: 20, restartMaxMs: 40 });
  await transport.start(() => assert.fail('no link expected'));
  try {
    await waitFor((l) => count(l, 'BLE helper exited (code 3)') >= 3);
    assert.ok(lines.some((l) => l.includes('Bluetooth unauthorized') && l.includes('Privacy & Security > Bluetooth')));
  } finally {
    await transport.stop();
  }
  const n = count(lines, 'BLE helper exited');
  await new Promise((r) => setTimeout(r, 100));
  assert.equal(count(lines, 'BLE helper exited'), n, 'no restarts after stop()');
});

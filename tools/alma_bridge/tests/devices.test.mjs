import assert from 'node:assert/strict';
import fs from 'node:fs';
import path from 'node:path';
import { PassThrough } from 'node:stream';
import { after, test } from 'node:test';

import { confirmBanner, createDeviceConfirmer, isYes } from '../lib/confirm.mjs';
import { DEVICE_DECISION, DeviceStore } from '../lib/devices.mjs';
import { silentLogger } from '../lib/log.mjs';
import { tempDir } from './helpers.mjs';

const dir = tempDir();
after(() => fs.rmSync(dir, { recursive: true, force: true }));

test('allow-list: first device needs no prompt, known passes, a different one needs confirmation', () => {
  const file = path.join(dir, 'nested', 'devices.json');
  const store = new DeviceStore(file);
  assert.equal(store.decide('card-a'), DEVICE_DECISION.first);
  store.remember('card-a', { fw: '1.0', link: 'AAAA-1' });
  assert.equal(store.decide('card-a'), DEVICE_DECISION.known);
  assert.equal(store.decide('card-b'), DEVICE_DECISION.confirm);
  store.remember('card-b');
  assert.equal(store.decide('card-b'), DEVICE_DECISION.known);
  assert.equal(fs.statSync(file).mode & 0o777, 0o600);

  const reloaded = new DeviceStore(file);
  assert.deepEqual(reloaded.list().map((d) => d.dev), ['card-a', 'card-b']);
  assert.deepEqual(reloaded.links(), ['AAAA-1']);
  assert.equal(reloaded.list()[0].fw, '1.0');
});

test('remember keeps firstSeen and earlier fields; forget one or all', () => {
  const store = new DeviceStore(path.join(dir, 'b.json'));
  store.remember('x', { fw: '1', link: 'L' });
  const first = store.list()[0].firstSeen;
  store.remember('x', {});
  assert.equal(store.list()[0].firstSeen, first);
  assert.equal(store.list()[0].fw, '1');
  assert.equal(store.list()[0].link, 'L');
  store.remember('y');
  assert.equal(store.remove('x'), true);
  assert.equal(store.remove('x'), false);
  assert.equal(store.decide('x'), DEVICE_DECISION.confirm);
  assert.equal(store.clear(), 1);
  assert.equal(store.decide('x'), DEVICE_DECISION.first);
  assert.deepEqual(new DeviceStore(path.join(dir, 'b.json')).list(), []);
});

test('v1 files carry over device ids but drop token hashes', () => {
  const file = path.join(dir, 'v1.json');
  fs.writeFileSync(file, JSON.stringify({ version: 1, devices: { old: { tokenHash: 'ab'.repeat(32), pairedAt: '2026-11-30T00:00:00.000Z', fw: '0.1' } } }));
  const store = new DeviceStore(file);
  assert.equal(store.decide('old'), DEVICE_DECISION.known);
  assert.equal(store.list()[0].firstSeen, '2026-11-30T00:00:00.000Z');
  store.remember('old');
  const text = fs.readFileSync(file, 'utf8');
  assert.ok(!text.includes('tokenHash'));
  assert.equal(JSON.parse(text).version, 2);
});

test('a missing file is an empty list; a corrupt file is an error', () => {
  assert.deepEqual(new DeviceStore(path.join(dir, 'none.json')).list(), []);
  const bad = path.join(dir, 'bad.json');
  fs.writeFileSync(bad, '{not json');
  assert.throws(() => new DeviceStore(bad), /cannot read/);
});

test('confirm: only y/yes (any case) means yes', () => {
  for (const a of ['y', 'Y', 'yes', ' YES ']) assert.equal(isYes(a), true, a);
  for (const a of ['', 'n', 'no', 'yep', 'y y', undefined]) assert.equal(isYes(a), false, String(a));
  assert.match(confirmBanner({ dev: 'b', peer: 'p', known: ['a'] }), /New card b \(p\).*remembered: a.*\[y\/N\] $/);
});

const req = { dev: 'card-b', fw: '1', peer: 'AlmaPager-1A2B', known: ['card-a'] };

test('confirm: terminal answers, serialized one at a time', async () => {
  const input = new PassThrough();
  const output = new PassThrough();
  let shown = '';
  output.on('data', (d) => (shown += d));
  const confirm = createDeviceConfirmer({ input, output, interactive: true, log: silentLogger });
  const first = confirm(req);
  const second = confirm({ ...req, dev: 'card-c' });
  await new Promise((r) => setImmediate(r));
  assert.ok(shown.includes('card-b') && !shown.includes('card-c'), 'second question waits for the first');
  input.write('y\n');
  assert.equal(await first, true);
  await new Promise((r) => setImmediate(r));
  assert.ok(shown.includes('card-c'));
  input.write('\n'); // default is No
  assert.equal(await second, false);
});

test('confirm: timeout, non-interactive terminal, and auto-confirm', async () => {
  const input = new PassThrough();
  const output = new PassThrough();
  output.resume();
  const timed = createDeviceConfirmer({ input, output, interactive: true, timeoutMs: 30, log: silentLogger });
  assert.equal(await timed(req), false);
  const warned = [];
  const headless = createDeviceConfirmer({ interactive: false, log: { ...silentLogger, warn: (m) => warned.push(m) } });
  assert.equal(await headless(req), false);
  assert.match(warned[0], /refused: no interactive terminal/);
  assert.equal(await createDeviceConfirmer({ autoConfirm: true, interactive: false, log: silentLogger })(req), true);
});

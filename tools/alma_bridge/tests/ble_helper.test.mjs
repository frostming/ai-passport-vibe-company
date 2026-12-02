import assert from 'node:assert/strict';
import { execFileSync } from 'node:child_process';
import fs from 'node:fs';
import path from 'node:path';
import { after, test } from 'node:test';

import { HELPER_SOURCE, HelperBuildError, HelperProcess, buildHelper, helperBinaryPath, lineSplitter, parseHelperLine } from '../lib/ble_helper.mjs';
import { tempDir } from './helpers.mjs';

const dir = tempDir();
after(() => fs.rmSync(dir, { recursive: true, force: true }));
const ID = '6F1C2D3E-4A5B-4C6D-8E9F-0A1B2C3D4E5F';

test('parses and validates helper events', () => {
  assert.deepEqual(parseHelperLine('{"ev":"state","bt":"unauthorized","scanning":false}'), { ev: 'state', bt: 'unauthorized', scanning: false });
  assert.deepEqual(parseHelperLine('{"ev":"state","bt":"weird","scanning":1}'), { ev: 'state', bt: 'unknown', scanning: false });
  assert.deepEqual(parseHelperLine(JSON.stringify({ ev: 'connected', id: ID.toLowerCase(), name: 'AlmaPager-1A2B', mtu: 185 })), {
    ev: 'connected',
    id: ID,
    name: 'AlmaPager-1A2B',
    mtu: 185,
    write: 'without-response',
  });
  assert.equal(parseHelperLine('{"ev":"connected","id":"not-a-uuid"}'), null);
  assert.equal(parseHelperLine(JSON.stringify({ ev: 'connected', id: ID, mtu: 99999 })).mtu, 23);
  assert.deepEqual(parseHelperLine('{"ev":"data","b64":"AQAC"}'), { ev: 'data', bytes: Buffer.from([1, 0, 2]) });
  assert.equal(parseHelperLine('{"ev":"data","b64":"@@"}'), null);
  assert.equal(parseHelperLine('{"ev":"data","b64":""}'), null);
  assert.deepEqual(parseHelperLine(`{"ev":"disconnected","id":"${ID}","reason":"x","linked":true}`), { ev: 'disconnected', id: ID, reason: 'x', linked: true });
  assert.deepEqual(parseHelperLine('{"ev":"log","level":"shout","msg":"hi"}'), { ev: 'log', level: 'info', msg: 'hi' });
  for (const bad of ['', '   ', 'nope', '[]', '{"ev":1}', '{"ev":"unknown"}', 'null', `{"ev":"log","msg":"${'x'.repeat(70000)}"}`]) {
    assert.equal(parseHelperLine(bad), null, bad.slice(0, 20));
  }
});

test('line splitter reassembles lines across arbitrary chunks', () => {
  const lines = [];
  const push = lineSplitter((l) => lines.push(l));
  const text = '{"a":1}\n{"b":2}\n\n{"c":3}\n';
  for (let i = 0; i < text.length; i += 3) push(text.slice(i, i + 3));
  push('{"tail":');
  assert.deepEqual(lines, ['{"a":1}', '{"b":2}', '', '{"c":3}']);
  push('true}\n');
  assert.equal(lines.at(-1), '{"tail":true}');
});

test('HelperProcess parses a real child process stream and forwards commands', async () => {
  const script = `
    const out = (s) => process.stdout.write(s);
    out('{"ev":"state","bt":"poweredOn","scan');
    setTimeout(() => out('ning":true}\\ngarbage\\n{"ev":"data","b64":"AQID"}\\n'), 20);
    process.stdin.setEncoding('utf8');
    let buf = '';
    process.stdin.on('data', (d) => {
      buf += d;
      if (buf.includes('\\n')) { out(JSON.stringify({ ev: 'log', level: 'info', msg: 'got ' + JSON.parse(buf.split('\\n')[0]).cmd }) + '\\n'); process.exit(0); }
    });`;
  const h = new HelperProcess({ command: process.execPath, args: ['-e', script] });
  const events = [];
  let invalid = 0;
  h.on('event', (e) => events.push(e));
  h.on('invalid', () => (invalid += 1));
  await new Promise((r) => setTimeout(r, 80));
  assert.equal(h.send({ cmd: 'scan' }), true);
  const exit = await new Promise((r) => h.once('exit', r));
  assert.equal(exit.code, 0);
  assert.deepEqual(events, [
    { ev: 'state', bt: 'poweredOn', scanning: true },
    { ev: 'data', bytes: Buffer.from([1, 2, 3]) },
    { ev: 'log', level: 'info', msg: 'got scan' },
  ]);
  assert.equal(invalid, 1);
  assert.equal(h.send({ cmd: 'scan' }), false, 'no writes after exit');
});

test('HelperProcess reports a missing executable as an exit', async () => {
  const h = new HelperProcess({ command: path.join(dir, 'does-not-exist') });
  const exit = await new Promise((r) => h.once('exit', r));
  assert.equal(exit.error.code, 'ENOENT');
  await h.stop();
});

test('buildHelper compiles once per source hash and cleans old builds', async () => {
  const cacheDir = path.join(dir, 'cache');
  fs.mkdirSync(cacheDir);
  fs.writeFileSync(path.join(cacheDir, 'AlmaPagerBLE-0000000000000000'), 'old');
  const calls = [];
  const fakeExec = (cmd, args, _opts, cb) => {
    calls.push({ cmd, args });
    fs.writeFileSync(args[args.indexOf('-o') + 1], '#!/bin/sh\n');
    cb(null, '', '');
  };
  const a = await buildHelper({ cacheDir, execFileImpl: fakeExec });
  assert.equal(a.built, true);
  assert.equal(a.bin, helperBinaryPath({ cacheDir }));
  assert.equal(calls[0].cmd, 'swiftc');
  assert.deepEqual(calls[0].args.slice(0, 1), ['-O']);
  assert.ok(calls[0].args.includes(HELPER_SOURCE));
  assert.ok(calls[0].args.includes('__info_plist'));
  assert.ok(!a.bin.startsWith(path.dirname(HELPER_SOURCE)), 'binary lives outside the repository');
  assert.equal(fs.existsSync(path.join(cacheDir, 'AlmaPagerBLE-0000000000000000')), false);
  const b = await buildHelper({ cacheDir, execFileImpl: fakeExec });
  assert.equal(b.built, false);
  assert.equal(calls.length, 1);
});

test('buildHelper explains a missing swiftc and a compile error', async () => {
  const cacheDir = path.join(dir, 'cache2');
  const enoent = (_c, _a, _o, cb) => cb(Object.assign(new Error('spawn swiftc ENOENT'), { code: 'ENOENT' }), '', '');
  await assert.rejects(buildHelper({ cacheDir, execFileImpl: enoent }), (err) => err instanceof HelperBuildError && /xcode-select --install/.test(err.message));
  const fails = (_c, _a, _o, cb) => cb(Object.assign(new Error('exit 1'), { code: 1 }), '', 'error: boom');
  await assert.rejects(buildHelper({ cacheDir, execFileImpl: fails }), /swiftc failed: error: boom/);
  assert.deepEqual(fs.readdirSync(cacheDir).filter((f) => f.startsWith('AlmaPagerBLE-')), []);
});

const isMacOS = process.platform === 'darwin';
const hasSwiftc =
  isMacOS &&
  (() => {
    try {
      execFileSync('swiftc', ['--version'], { stdio: 'ignore' });
      return true;
    } catch {
      return false;
    }
  })();

test(
  'the Swift helper compiles and passes its self-test (no Bluetooth access)',
  {
    skip: !isMacOS ? 'CoreBluetooth helper requires macOS' : !hasSwiftc && 'swiftc not installed',
    timeout: 300_000,
  },
  async () => {
  const cacheDir = path.join(dir, 'swift');
  const { bin, built } = await buildHelper({ cacheDir });
  assert.equal(built, true);
  const out = execFileSync(bin, ['--self-test'], { encoding: 'utf8' });
  const ev = parseHelperLine(out.trim());
  assert.deepEqual(ev, { ev: 'selftest', ok: true, version: '2.0' });
  // The usage description is embedded for the macOS Bluetooth prompt.
  assert.ok(fs.readFileSync(bin).includes('NSBluetoothAlwaysUsageDescription'));
});

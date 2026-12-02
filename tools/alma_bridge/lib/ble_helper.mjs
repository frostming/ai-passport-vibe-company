// Build and drive the Swift CoreBluetooth helper (ble/AlmaPagerBLE.swift).
//
// The helper is compiled on demand with `swiftc -O` into a cache directory
// outside the repository (default ~/.cache/alma-pager) and rebuilt whenever
// the source hash changes. Node talks to it over stdio with newline-delimited
// JSON; see the header of the Swift file for the message set.

import { execFile, spawn } from 'node:child_process';
import crypto from 'node:crypto';
import { EventEmitter } from 'node:events';
import fs from 'node:fs';
import os from 'node:os';
import path from 'node:path';
import { fileURLToPath } from 'node:url';

export const HELPER_SOURCE = fileURLToPath(new URL('../ble/AlmaPagerBLE.swift', import.meta.url));
export const BT_STATES = Object.freeze(['unknown', 'resetting', 'unsupported', 'unauthorized', 'poweredOff', 'poweredOn']);
const LOG_LEVELS = new Set(['debug', 'info', 'warn', 'error']);
const UUID_RE = /^[0-9A-F]{8}-[0-9A-F]{4}-[0-9A-F]{4}-[0-9A-F]{4}-[0-9A-F]{12}$/i;
const B64_RE = /^[A-Za-z0-9+/]*={0,2}$/;
const MAX_LINE = 64 * 1024;

// Embedded into the binary so macOS can show a Bluetooth usage reason. The
// permission itself is granted to the terminal app that runs the bridge.
const INFO_PLIST = `<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
  <key>CFBundleIdentifier</key><string>ai.alma.pager.ble-helper</string>
  <key>CFBundleName</key><string>AlmaPagerBLE</string>
  <key>NSBluetoothAlwaysUsageDescription</key><string>The Alma Pager bridge connects to your AI Passport card over Bluetooth LE.</string>
</dict>
</plist>
`;

export function defaultCacheDir() {
  return path.join(os.homedir(), '.cache', 'alma-pager');
}

export function helperSourceHash(source = HELPER_SOURCE) {
  return crypto.createHash('sha256').update(fs.readFileSync(source)).update(INFO_PLIST).digest('hex').slice(0, 16);
}

export function helperBinaryPath({ cacheDir = defaultCacheDir(), source = HELPER_SOURCE } = {}) {
  return path.join(cacheDir, `AlmaPagerBLE-${helperSourceHash(source)}`);
}

export class HelperBuildError extends Error {}

/**
 * Return the path of an up-to-date helper binary, compiling it if needed.
 * Older builds in the cache directory are removed after a successful build.
 */
export async function buildHelper({ cacheDir = defaultCacheDir(), source = HELPER_SOURCE, swiftc = 'swiftc', log, execFileImpl = execFile } = {}) {
  const bin = helperBinaryPath({ cacheDir, source });
  if (fs.existsSync(bin)) return { bin, built: false };
  fs.mkdirSync(cacheDir, { recursive: true, mode: 0o700 });
  const plist = path.join(cacheDir, 'Info.plist');
  fs.writeFileSync(plist, INFO_PLIST);
  const tmp = `${bin}.${process.pid}.tmp`;
  log?.info?.(`compiling BLE helper (${path.basename(bin)}); this takes a few seconds the first time`);
  const args = ['-O', '-o', tmp, source, '-Xlinker', '-sectcreate', '-Xlinker', '__TEXT', '-Xlinker', '__info_plist', '-Xlinker', plist];
  await new Promise((resolve, reject) => {
    execFileImpl(swiftc, args, { maxBuffer: 4 * 1024 * 1024 }, (err, _stdout, stderr) => {
      if (!err) return resolve();
      fs.rmSync(tmp, { force: true });
      if (err.code === 'ENOENT') {
        return reject(new HelperBuildError(`${swiftc} not found; install the Xcode Command Line Tools (xcode-select --install)`));
      }
      reject(new HelperBuildError(`swiftc failed: ${String(stderr || err.message).trim().slice(0, 2000)}`));
    });
  });
  fs.chmodSync(tmp, 0o755);
  fs.renameSync(tmp, bin);
  for (const f of fs.readdirSync(cacheDir)) {
    if (f.startsWith('AlmaPagerBLE-') && path.join(cacheDir, f) !== bin) fs.rmSync(path.join(cacheDir, f), { force: true });
  }
  return { bin, built: true };
}

/**
 * Parse and validate one helper output line. Returns the event object or
 * null for anything malformed or unknown (the caller logs and ignores it).
 */
export function parseHelperLine(line) {
  if (typeof line !== 'string' || !line.trim() || line.length > MAX_LINE) return null;
  let m;
  try {
    m = JSON.parse(line);
  } catch {
    return null;
  }
  if (!m || typeof m !== 'object' || Array.isArray(m) || typeof m.ev !== 'string') return null;
  const s = (v, max = 256) => (typeof v === 'string' ? v.slice(0, max) : '');
  switch (m.ev) {
    case 'state':
      return { ev: 'state', bt: BT_STATES.includes(m.bt) ? m.bt : 'unknown', scanning: m.scanning === true };
    case 'connected':
      if (typeof m.id !== 'string' || !UUID_RE.test(m.id)) return null;
      return {
        ev: 'connected',
        id: m.id.toUpperCase(),
        name: s(m.name, 64),
        mtu: Number.isInteger(m.mtu) && m.mtu > 3 && m.mtu <= 1024 ? m.mtu : 23,
        write: m.write === 'with-response' ? 'with-response' : 'without-response',
      };
    case 'data': {
      if (typeof m.b64 !== 'string' || !B64_RE.test(m.b64)) return null;
      const bytes = Buffer.from(m.b64, 'base64');
      return bytes.length ? { ev: 'data', bytes } : null;
    }
    case 'disconnected':
      return { ev: 'disconnected', id: s(m.id, 64), reason: s(m.reason), linked: m.linked === true };
    case 'log':
      return { ev: 'log', level: LOG_LEVELS.has(m.level) ? m.level : 'info', msg: s(m.msg, 1000) };
    case 'selftest':
    case 'version':
      return { ev: m.ev, ok: m.ok === true, version: s(m.version, 32) };
    default:
      return null;
  }
}

/** Split a byte stream into lines; returns a push(chunk) function. */
export function lineSplitter(onLine) {
  let pending = '';
  return (chunk) => {
    pending += chunk;
    let i;
    while ((i = pending.indexOf('\n')) >= 0) {
      onLine(pending.slice(0, i));
      pending = pending.slice(i + 1);
    }
    if (pending.length > MAX_LINE) pending = ''; // runaway line: drop it
  };
}

/**
 * One running helper process. Emits 'event' (parsed objects), 'invalid'
 * (count only, never the raw line) and 'exit' ({code, signal}).
 */
export class HelperProcess extends EventEmitter {
  constructor({ command, args = [], spawnImpl = spawn }) {
    super();
    this.child = spawnImpl(command, args, { stdio: ['pipe', 'pipe', 'pipe'] });
    this.exited = false;
    this.stderrTail = '';
    this.child.stdout.setEncoding('utf8');
    this.child.stdout.on(
      'data',
      lineSplitter((line) => {
        const ev = parseHelperLine(line);
        if (ev) this.emit('event', ev);
        else if (line.trim()) this.emit('invalid');
      }),
    );
    this.child.stderr.setEncoding('utf8');
    this.child.stderr.on('data', (d) => (this.stderrTail = (this.stderrTail + d).slice(-2000)));
    this.child.stdin.on('error', () => {});
    const finish = (info) => {
      if (this.exited) return;
      this.exited = true;
      this.emit('exit', info);
    };
    this.child.on('error', (err) => finish({ code: null, signal: null, error: err }));
    this.child.on('exit', (code, signal) => finish({ code, signal, stderr: this.stderrTail.trim() }));
  }

  send(cmd) {
    if (this.exited || !this.child.stdin.writable) return false;
    this.child.stdin.write(JSON.stringify(cmd) + '\n');
    return true;
  }

  stop() {
    if (this.exited) return Promise.resolve();
    return new Promise((resolve) => {
      const t = setTimeout(() => this.child.kill('SIGKILL'), 1500);
      this.once('exit', () => {
        clearTimeout(t);
        resolve();
      });
      this.child.stdin.end();
      this.child.kill('SIGTERM');
    });
  }
}

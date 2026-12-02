// BLE transport (default): the Mac is the GATT central, the card the
// peripheral. All radio work happens in the Swift helper; this module turns
// its stdio events into the link interface described in transport_tcp.mjs.
// At most one card is connected at a time.

import { EventEmitter } from 'node:events';

import { HelperProcess, buildHelper } from './ble_helper.mjs';
import { silentLogger } from './log.mjs';

export const SERVICE_UUID = 'a1a70001-5d8f-4c1e-9b7a-0a1a2a3a4a5a';
export const RX_UUID = 'a1a70002-5d8f-4c1e-9b7a-0a1a2a3a4a5a';
export const TX_UUID = 'a1a70003-5d8f-4c1e-9b7a-0a1a2a3a4a5a';

const BT_HINTS = {
  unauthorized:
    'Bluetooth permission denied for this terminal app: System Settings > Privacy & Security > Bluetooth, enable it, then restart the bridge.',
  poweredOff: 'Bluetooth is off: turn it on in Control Center; the bridge resumes scanning by itself.',
  unsupported: 'this Mac has no usable Bluetooth LE controller.',
};

const MAX_EARLY_ABORTS = 3;
const TCC_HINT =
  'This is the macOS privacy check: the app that runs the bridge must be able to ask for Bluetooth. ' +
  'Run the bridge from Terminal.app or iTerm2 (not from a shell embedded in another app) and allow Bluetooth when asked; ' +
  'see ~/Library/Logs/DiagnosticReports/AlmaPagerBLE-*.ips (namespace TCC) for details.';

class BleLink extends EventEmitter {
  constructor(transport, { id, name, mtu, write }) {
    super();
    this.kind = 'ble';
    this.transport = transport;
    this.id = id;
    this.name = name;
    this.mtu = mtu;
    this.writeMode = write;
    this.peer = `${name || 'card'} [BLE ${id.slice(0, 8)}]`;
    this.closed = false;
  }

  write(buf) {
    if (!this.closed) this.transport.helper?.send({ cmd: 'write', b64: buf.toString('base64') });
  }

  close() {
    if (this.closed) return;
    this.transport.helper?.send({ cmd: 'disconnect' });
    this.finish();
  }

  block() {
    this.transport.ignored.add(this.id);
    this.transport.helper?.send({ cmd: 'ignore', id: this.id });
  }

  finish() {
    if (this.closed) return;
    this.closed = true;
    if (this.transport.link === this) this.transport.link = null;
    setImmediate(() => this.emit('close'));
  }
}

export class BleTransport {
  /**
   * @param opts.command   helper executable; when absent the Swift helper is built
   * @param opts.args      extra helper arguments (tests)
   * @param opts.nameFilter only connect to cards whose advertised name contains this
   * @param opts.preferred BLE peripheral identifiers to reconnect to first
   * @param opts.cacheDir  where the compiled helper lives
   */
  constructor({
    command,
    args = [],
    nameFilter,
    preferred = [],
    cacheDir,
    swiftc,
    log = silentLogger,
    spawnImpl,
    restartInitialMs = 1000,
    restartMaxMs = 30_000,
    onFatal,
  } = {}) {
    Object.assign(this, { command, extraArgs: args, nameFilter, cacheDir, swiftc, log, spawnImpl, restartInitialMs, restartMaxMs, onFatal });
    this.earlyAborts = 0;
    this.preferred = [...preferred];
    this.ignored = new Set();
    this.helper = null;
    this.link = null;
    this.bt = 'unknown';
    this.scanning = false;
    this.stopped = false;
    this.restartMs = restartInitialMs;
    this.restartTimer = null;
  }

  async start(onLink) {
    this.onLink = onLink;
    if (!this.command) {
      const opts = { log: this.log };
      if (this.cacheDir) opts.cacheDir = this.cacheDir;
      if (this.swiftc) opts.swiftc = this.swiftc;
      const { bin, built } = await buildHelper(opts);
      if (built) this.log.info('BLE helper compiled');
      this.command = bin;
    }
    this.spawn();
  }

  describe() {
    return `Bluetooth LE (service ${SERVICE_UUID}${this.nameFilter ? `, name contains "${this.nameFilter}"` : ''})`;
  }

  helperArgs() {
    const args = [...this.extraArgs];
    if (this.nameFilter) args.push('--name', this.nameFilter);
    const prefer = this.preferred.filter((id) => !this.ignored.has(id));
    if (prefer.length) args.push('--prefer', prefer.join(','));
    return args;
  }

  spawn() {
    const helper = new HelperProcess({ command: this.command, args: this.helperArgs(), spawnImpl: this.spawnImpl });
    this.helper = helper;
    let sawState = false;
    helper.on('event', (ev) => {
      if (ev.ev === 'state') {
        sawState = true;
        this.earlyAborts = 0;
      }
      this.onEvent(ev);
    });
    helper.on('invalid', () => this.log.debug('BLE helper: ignored a malformed line'));
    helper.on('exit', ({ code, signal, error, stderr }) => {
      if (this.helper !== helper) return;
      this.helper = null;
      this.link?.finish();
      if (this.stopped) return;
      if (signal === 'SIGABRT' && !sawState) {
        // macOS kills a process that touches Bluetooth when the app
        // responsible for it (the terminal) has no Bluetooth usage
        // description, before CoreBluetooth reports any state.
        this.earlyAborts += 1;
        this.log.warn(`BLE helper was stopped by macOS before Bluetooth started (SIGABRT). ${TCC_HINT}`);
        if (this.earlyAborts >= MAX_EARLY_ABORTS) {
          this.log.warn(`giving up after ${this.earlyAborts} attempts`);
          this.onFatal?.(`BLE helper cannot start: ${TCC_HINT}`);
          return;
        }
      }
      const why = error ? error.message : signal ? `signal ${signal}` : `code ${code}`;
      this.log.warn(`BLE helper exited (${why})${stderr ? `: ${stderr.split('\n').at(-1)}` : ''}; restarting in ${this.restartMs / 1000} s`);
      this.restartTimer = setTimeout(() => this.spawn(), this.restartMs);
      this.restartMs = Math.min(this.restartMs * 2, this.restartMaxMs);
    });
  }

  onEvent(ev) {
    switch (ev.ev) {
      case 'state': {
        const changed = ev.bt !== this.bt || ev.scanning !== this.scanning;
        this.bt = ev.bt;
        this.scanning = ev.scanning;
        if (!changed) return;
        if (BT_HINTS[ev.bt]) this.log.warn(`Bluetooth ${ev.bt}: ${BT_HINTS[ev.bt]}`);
        else this.log.info(`Bluetooth ${ev.bt}${ev.scanning ? ', scanning for cards' : ''}`);
        return;
      }
      case 'connected': {
        this.restartMs = this.restartInitialMs;
        this.link?.finish();
        const link = new BleLink(this, ev);
        this.link = link;
        this.log.info(`BLE link up: ${link.peer}, MTU ${ev.mtu}, ${ev.write}`);
        this.onLink(link);
        return;
      }
      case 'data':
        this.link?.emit('data', ev.bytes);
        return;
      case 'disconnected':
        if (ev.linked) this.log.info(`BLE link down (${ev.reason || 'disconnected'})`);
        else this.log.debug(`BLE connection attempt ended (${ev.reason || 'disconnected'})`);
        if (this.link && (!ev.id || ev.id.toUpperCase() === this.link.id)) this.link.finish();
        return;
      case 'log':
        if (ev.level === 'debug') this.log.debug(`BLE: ${ev.msg}`);
        else if (ev.level === 'info') this.log.info(`BLE: ${ev.msg}`);
        else this.log.warn(`BLE: ${ev.msg}`);
        return;
      default:
    }
  }

  /** Update the reconnect preference (remembered cards' peripheral ids). */
  prefer(ids) {
    this.preferred = [...new Set(ids)];
    this.helper?.send({ cmd: 'prefer', ids: this.preferred.filter((id) => !this.ignored.has(id)) });
  }

  async stop() {
    this.stopped = true;
    clearTimeout(this.restartTimer);
    this.link?.finish();
    await this.helper?.stop();
  }
}

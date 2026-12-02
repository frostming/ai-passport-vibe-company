// Remembered-device allow-list (protocol v2). BLE bonding is the security
// boundary; this list only makes sure a *different* card cannot take over the
// bridge without a confirmation in the terminal. Stored in a 0600 file under
// ~/.config/alma-pager (never inside the repository). No secrets are kept.

import fs from 'node:fs';
import os from 'node:os';
import path from 'node:path';

export function defaultDevicesFile() {
  return path.join(os.homedir(), '.config', 'alma-pager', 'devices.json');
}

/** Decision for a hello from `dev`. */
export const DEVICE_DECISION = Object.freeze({
  first: 'first', // nothing remembered yet: remember this one, no prompt
  known: 'known', // already remembered
  confirm: 'confirm', // another device is remembered: ask in the terminal
});

const str = (v, max) => (typeof v === 'string' && v ? v.slice(0, max) : undefined);

export class DeviceStore {
  constructor(file = defaultDevicesFile()) {
    this.file = file;
    this.devices = {};
    this.load();
  }

  load() {
    let data;
    try {
      data = JSON.parse(fs.readFileSync(this.file, 'utf8'));
    } catch (err) {
      if (err.code === 'ENOENT') return;
      throw new Error(`cannot read ${this.file}: ${err.message}`);
    }
    const devices = data && typeof data.devices === 'object' && data.devices ? data.devices : {};
    // v1 files kept a token hash per device; tokens are retired, so only the
    // device ids carry over.
    for (const [dev, e] of Object.entries(devices)) {
      this.devices[dev] = {
        firstSeen: str(e?.firstSeen, 40) ?? str(e?.pairedAt, 40),
        lastSeen: str(e?.lastSeen, 40),
        fw: str(e?.fw, 64),
        link: str(e?.link, 64),
      };
    }
  }

  save() {
    fs.mkdirSync(path.dirname(this.file), { recursive: true, mode: 0o700 });
    const tmp = `${this.file}.${process.pid}.tmp`;
    fs.writeFileSync(tmp, JSON.stringify({ version: 2, devices: this.devices }, null, 2) + '\n', { mode: 0o600 });
    fs.chmodSync(tmp, 0o600);
    fs.renameSync(tmp, this.file);
  }

  decide(dev) {
    if (dev in this.devices) return DEVICE_DECISION.known;
    return Object.keys(this.devices).length ? DEVICE_DECISION.confirm : DEVICE_DECISION.first;
  }

  /** Add or refresh a device. `link` is the BLE peripheral identifier, if any. */
  remember(dev, { fw, link } = {}) {
    const now = new Date().toISOString();
    const prev = this.devices[dev];
    this.devices[dev] = {
      firstSeen: prev?.firstSeen ?? now,
      lastSeen: now,
      fw: str(fw, 64) ?? prev?.fw,
      link: str(link, 64) ?? prev?.link,
    };
    this.save();
  }

  remove(dev) {
    if (!(dev in this.devices)) return false;
    delete this.devices[dev];
    this.save();
    return true;
  }

  clear() {
    const n = Object.keys(this.devices).length;
    this.devices = {};
    this.save();
    return n;
  }

  list() {
    return Object.entries(this.devices).map(([dev, e]) => ({ dev, ...e }));
  }

  /** BLE peripheral identifiers of remembered devices (reconnect preference). */
  links() {
    return [...new Set(Object.values(this.devices).map((e) => e.link).filter(Boolean))];
  }
}

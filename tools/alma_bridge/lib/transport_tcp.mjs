// TCP transport: used by the simulator and the tests (`--transport tcp`).
//
// Transport interface shared with transport_ble.mjs:
//   transport.start(onLink) -> Promise   onLink(link) for every new link
//   transport.stop()        -> Promise
//   transport.describe()    -> string    for the startup log line
// Link interface:
//   link.kind ('tcp' | 'ble'), link.peer (display string), link.id (stable
//   transport identifier or undefined), link.write(buf), link.close(reason),
//   link.block?() (refuse this peer for the rest of the run),
//   events 'data' (Buffer) and 'close' (emitted once).

import { EventEmitter } from 'node:events';
import net from 'node:net';

class TcpLink extends EventEmitter {
  constructor(socket) {
    super();
    this.kind = 'tcp';
    this.socket = socket;
    this.peer = `${socket.remoteAddress}:${socket.remotePort}`;
    this.id = undefined;
    this.closed = false;
    socket.setNoDelay(true);
    socket.on('data', (chunk) => this.emit('data', chunk));
    socket.on('error', () => {});
    socket.on('close', () => this.finish());
  }

  write(buf) {
    if (!this.closed) this.socket.write(buf);
  }

  close() {
    if (this.closed) return;
    this.socket.end();
    setTimeout(() => this.socket.destroy(), 500).unref();
  }

  finish() {
    if (this.closed) return;
    this.closed = true;
    this.emit('close');
  }
}

export class TcpTransport {
  constructor({ host = '127.0.0.1', port = 47110, log } = {}) {
    Object.assign(this, { host, port, log });
    this.server = null;
  }

  async start(onLink) {
    this.server = net.createServer((socket) => onLink(new TcpLink(socket)));
    await new Promise((resolve, reject) => {
      this.server.once('error', reject);
      this.server.listen(this.port, this.host, () => {
        this.server.off('error', reject);
        resolve();
      });
    });
    this.port = this.server.address().port;
  }

  describe() {
    return `TCP ${this.host}:${this.port}`;
  }

  stop() {
    return new Promise((resolve) => (this.server ? this.server.close(() => resolve()) : resolve()));
  }
}

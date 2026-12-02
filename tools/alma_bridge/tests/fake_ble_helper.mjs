#!/usr/bin/env node
// Stand-in for the Swift BLE helper in tests: speaks the same stdio JSON
// protocol and plays a scripted card, with no Bluetooth involved.
//
//   node fake_ble_helper.mjs card   [helper args...]
//     connects a fake card (MTU 23), sends hello + ping split into 20-byte
//     notifications, reports every JSON frame the bridge writes as a log
//     line "rx <t>", answers {"cmd":"disconnect"} with a disconnected event and
//     reconnects once.
//   node fake_ble_helper.mjs crash  -> Bluetooth unauthorized, then exit 3

import readline from 'node:readline';

import { FRAME_JSON, FrameDecoder, chunkBytes, encodeJson } from '../lib/framing.mjs';

const ID = '6F1C2D3E-4A5B-4C6D-8E9F-0A1B2C3D4E5F';
const scenario = process.argv[2];
const out = (obj) => process.stdout.write(JSON.stringify(obj) + '\n');
const log = (msg) => out({ ev: 'log', level: 'info', msg });

if (scenario === 'crash') {
  out({ ev: 'state', bt: 'unauthorized', scanning: false });
  process.exit(3);
}

let connects = 0;
let decoder;
const connect = () => {
  connects += 1;
  decoder = new FrameDecoder();
  out({ ev: 'state', bt: 'poweredOn', scanning: false });
  out({ ev: 'connected', id: ID, name: 'AlmaPager-TEST', mtu: 23, write: 'without-response' });
  const bytes = Buffer.concat([encodeJson({ t: 'hello', v: 2, dev: 'ble-card', fw: 'fake', token: 'should-be-ignored' }), encodeJson({ t: 'ping' })]);
  for (const piece of chunkBytes(bytes, 20)) out({ ev: 'data', b64: piece.toString('base64') });
};

// Robustness: junk and unknown events must be ignored by the parser.
process.stdout.write('this is not json\n');
out({ ev: 'bogus', x: 1 });
out({ ev: 'data', b64: '!!!' });
log(`argv ${process.argv.slice(3).join(' ')}`);
out({ ev: 'state', bt: 'poweredOn', scanning: true });
connect();

const rl = readline.createInterface({ input: process.stdin });
rl.on('line', (line) => {
  const cmd = JSON.parse(line);
  if (cmd.cmd === 'write') {
    for (const f of decoder.push(Buffer.from(cmd.b64, 'base64'))) {
      if (f.type === FRAME_JSON) log(`rx ${JSON.parse(f.payload).t}`);
    }
  } else {
    log(`cmd ${cmd.cmd}${cmd.ids ? ` ${cmd.ids.join(',')}` : ''}`);
    if (cmd.cmd === 'disconnect') {
      out({ ev: 'disconnected', id: ID, reason: 'requested by bridge', linked: true });
      if (connects < 2) setTimeout(connect, 50);
    }
  }
});
rl.on('close', () => process.exit(0));

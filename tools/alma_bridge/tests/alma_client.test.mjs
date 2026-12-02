import assert from 'node:assert/strict';
import fs from 'node:fs';
import path from 'node:path';
import { after, test } from 'node:test';

import { AlmaClient, AlmaHttpError, createThreadSender } from '../lib/alma_client.mjs';
import { readWavPcm } from '../sim_device.mjs';
import { startMockAlma, tempDir } from './helpers.mjs';

const dir = tempDir();
after(() => fs.rmSync(dir, { recursive: true, force: true }));

test('client reads lists and maps HTTP errors', async () => {
  const mock = await startMockAlma();
  try {
    mock.data.threads = [{ id: 't' }];
    const alma = new AlmaClient({ baseUrl: mock.url + '/' });
    assert.deepEqual(await alma.listThreads(), [{ id: 't' }]);
    assert.deepEqual(await alma.userQuestions(), []);
    assert.equal((await alma.health()).name, 'Test Mac');
    await assert.rejects(alma.answerApproval('nope', 'deny'), (err) => err instanceof AlmaHttpError && err.status === 409);
    await assert.rejects(alma.runStatus('missing'), (err) => err.status === 404);
  } finally {
    await mock.close();
  }
});

test('thread sender passes text on stdin and drops ALMA_THREAD_ID', async () => {
  const out = path.join(dir, 'cli-out.json');
  const fake = path.join(dir, 'fake-cli.mjs');
  fs.writeFileSync(
    fake,
    `import fs from 'node:fs';
const stdin = fs.readFileSync(0, 'utf8');
fs.writeFileSync(${JSON.stringify(out)}, JSON.stringify({ args: process.argv.slice(2), stdin, env: { thread: process.env.ALMA_THREAD_ID ?? null, url: process.env.ALMA_API_URL } }));
process.exit(process.argv.includes('fail-thread') ? 1 : 0);
`,
  );
  const prev = process.env.ALMA_THREAD_ID;
  process.env.ALMA_THREAD_ID = 'calling-thread';
  try {
    const send = createThreadSender({ cliArgv: [process.execPath, fake], almaUrl: 'http://localhost:1' });
    const r = await send('thread-x', '--model 不是参数');
    assert.equal(r.ok, true);
    const got = JSON.parse(fs.readFileSync(out, 'utf8'));
    assert.deepEqual(got.args, ['thread', 'send', 'thread-x', '--file', '-']);
    assert.equal(got.stdin, '--model 不是参数');
    assert.deepEqual(got.env, { thread: null, url: 'http://localhost:1' });
    assert.equal((await send('fail-thread', 'x')).ok, false);
    assert.equal((await createThreadSender({ cliArgv: [path.join(dir, 'missing-cli')], almaUrl: 'x' })('t', 'x')).ok, false);
  } finally {
    if (prev === undefined) delete process.env.ALMA_THREAD_ID;
    else process.env.ALMA_THREAD_ID = prev;
  }
});

test('simulator WAV reader finds the data chunk and checks the format', () => {
  const wav = (rate, extraChunk) => {
    const data = Buffer.alloc(8, 1);
    const fmt = Buffer.alloc(16);
    fmt.writeUInt16LE(1, 0);
    fmt.writeUInt16LE(1, 2);
    fmt.writeUInt32LE(rate, 4);
    fmt.writeUInt32LE(rate * 2, 8);
    fmt.writeUInt16LE(2, 12);
    fmt.writeUInt16LE(16, 14);
    const chunk = (id, body) => {
      const h = Buffer.alloc(8);
      h.write(id, 0, 'ascii');
      h.writeUInt32LE(body.length, 4);
      return Buffer.concat([h, body, body.length & 1 ? Buffer.alloc(1) : Buffer.alloc(0)]);
    };
    const body = Buffer.concat([chunk('fmt ', fmt), extraChunk ? chunk('FLLR', Buffer.alloc(3)) : Buffer.alloc(0), chunk('data', data)]);
    const head = Buffer.alloc(12);
    head.write('RIFF', 0, 'ascii');
    head.writeUInt32LE(body.length + 4, 4);
    head.write('WAVE', 8, 'ascii');
    return Buffer.concat([head, body]);
  };
  const f = path.join(dir, 'a.wav');
  fs.writeFileSync(f, wav(16000, true));
  assert.deepEqual(readWavPcm(f), Buffer.alloc(8, 1));
  fs.writeFileSync(f, wav(44100, false));
  assert.throws(() => readWavPcm(f), /16 kHz/);
});

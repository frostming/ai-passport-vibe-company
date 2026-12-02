#!/usr/bin/env node
// Alma Pager bridge: connects a FoloToy AI Passport card over Bluetooth LE to
// the local Alma desktop app. See README.md and PROTOCOL.md in this folder.

import { parseArgs } from 'node:util';
import fs from 'node:fs';
import path from 'node:path';

import { AlmaClient, DEFAULT_ALMA_URL, createThreadSender, resolveAlmaCli } from './lib/alma_client.mjs';
import { DEFAULT_WHISPER_MODULE, WhisperAsr, resolveModelPath } from './lib/asr.mjs';
import { MultiBackend } from './lib/backends.mjs';
import { HelperBuildError, defaultCacheDir } from './lib/ble_helper.mjs';
import { createDeviceConfirmer } from './lib/confirm.mjs';
import { DeviceStore, defaultDevicesFile } from './lib/devices.mjs';
import { createLogger } from './lib/log.mjs';
import { Bridge } from './lib/server.mjs';
import { DEFAULT_T3_HOME, T3Client, readT3RuntimeState } from './lib/t3_client.mjs';
import { BleTransport } from './lib/transport_ble.mjs';
import { TcpTransport } from './lib/transport_tcp.mjs';

const HELP = `Usage: node tools/alma_bridge/bridge.mjs [options]

Transport
  --transport <ble|tcp>   ble (default; the card) or tcp (simulator/tests),
                          env ALMA_PAGER_TRANSPORT
  --name <text>           BLE: only connect to cards whose advertised name
                          contains <text> (e.g. AlmaPager-1A2B)
  --cache-dir <dir>       BLE: where the compiled Swift helper is kept
                          (default ${defaultCacheDir()}, env ALMA_PAGER_CACHE_DIR)
  --port <n>              TCP: port (default 47110, env ALMA_PAGER_PORT)
  --host <addr>           TCP: listen address (default 127.0.0.1)

Backends
  --backend <mode>        auto (default: Alma + T3 Code when installed),
                          alma, t3, or both (env ALMA_PAGER_BACKEND)
  --alma-url <url>        Alma API base URL (default ${DEFAULT_ALMA_URL}, env ALMA_URL)
  --alma-cli <path>       Alma CLI used for "thread send" (default: bundled CLI, then "alma")
  --t3-url <url>          T3 Code server origin (default: from server-runtime.json, env T3_URL)
  --t3-home <dir>         T3 Code data directory (default ${DEFAULT_T3_HOME}, env T3CODE_HOME)
  --t3-cli <path>         T3 Code CLI used to issue/revoke a scoped session (default: ~/.t3/bin/t3)
  --t3-token <token>      Explicit T3 Code bearer token (env T3_TOKEN; skips CLI session minting)

Speech and polling
  --whisper-module <dir>  @fugood/whisper.node path (env ALMA_PAGER_WHISPER_MODULE)
  --whisper-model <file>  ggml model file (env ALMA_PAGER_WHISPER_MODEL; default: Alma's model)
  --language <code>       Speech language: zh (default), en, auto, ...
  --include-subagents     Also report subagent threads finishing
  --poll-ms <n>           Polling interval (default 2000)

Devices
  --devices-file <file>   Remembered-device list (default ${defaultDevicesFile()})
  --list-devices          Print remembered devices and exit
  --forget-device [id]    Forget one device, or all of them without an id, and exit
  --trust-new-devices     Allow a new device without asking (tests only;
                          env ALMA_PAGER_TRUST_NEW_DEVICES=1)

  --verbose               Debug logging
  -h, --help              Show this help
`;

function parseCli(argv) {
  // "--forget-device" may appear without a value (forget all).
  const args = [...argv];
  const fi = args.indexOf('--forget-device');
  if (fi >= 0 && (fi === args.length - 1 || args[fi + 1].startsWith('-'))) args.splice(fi + 1, 0, '*');
  const { values } = parseArgs({
    args,
    options: {
      transport: { type: 'string' },
      name: { type: 'string' },
      'cache-dir': { type: 'string' },
      port: { type: 'string' },
      host: { type: 'string' },
      backend: { type: 'string' },
      'alma-url': { type: 'string' },
      'alma-cli': { type: 'string' },
      't3-url': { type: 'string' },
      't3-home': { type: 'string' },
      't3-cli': { type: 'string' },
      't3-token': { type: 'string' },
      'whisper-module': { type: 'string' },
      'whisper-model': { type: 'string' },
      language: { type: 'string' },
      'devices-file': { type: 'string' },
      'include-subagents': { type: 'boolean' },
      'poll-ms': { type: 'string' },
      'trust-new-devices': { type: 'boolean' },
      'list-devices': { type: 'boolean' },
      'forget-device': { type: 'string' },
      verbose: { type: 'boolean' },
      help: { type: 'boolean', short: 'h' },
    },
    strict: true,
  });
  const env = process.env;
  const int = (v, name) => {
    const n = Number(v);
    if (!Number.isInteger(n) || n < 0 || n > 65535 * 1000) throw new Error(`invalid ${name}: ${v}`);
    return n;
  };
  const transport = values.transport ?? env.ALMA_PAGER_TRANSPORT ?? 'ble';
  if (transport !== 'ble' && transport !== 'tcp') throw new Error(`invalid --transport: ${transport}`);
  const backend = values.backend ?? env.ALMA_PAGER_BACKEND ?? 'auto';
  if (!['auto', 'alma', 't3', 'both'].includes(backend)) throw new Error(`invalid --backend: ${backend}`);
  return {
    help: values.help === true,
    transport,
    nameFilter: values.name,
    cacheDir: values['cache-dir'] ?? env.ALMA_PAGER_CACHE_DIR ?? defaultCacheDir(),
    port: int(values.port ?? env.ALMA_PAGER_PORT ?? 47110, '--port'),
    host: values.host ?? '127.0.0.1',
    backend,
    almaUrl: values['alma-url'] ?? env.ALMA_URL ?? DEFAULT_ALMA_URL,
    almaCli: values['alma-cli'] ?? env.ALMA_PAGER_ALMA_CLI,
    t3Url: values['t3-url'] ?? env.T3_URL,
    t3Home: values['t3-home'] ?? env.T3CODE_HOME ?? DEFAULT_T3_HOME,
    t3Cli: values['t3-cli'] ?? env.T3CODE_CLI_PATH,
    t3Token: values['t3-token'] ?? env.T3_TOKEN,
    whisperModule: values['whisper-module'] ?? env.ALMA_PAGER_WHISPER_MODULE ?? DEFAULT_WHISPER_MODULE,
    whisperModel: values['whisper-model'] ?? env.ALMA_PAGER_WHISPER_MODEL,
    language: values.language ?? env.ALMA_PAGER_LANGUAGE ?? 'zh',
    devicesFile: values['devices-file'] ?? env.ALMA_PAGER_DEVICES_FILE ?? defaultDevicesFile(),
    includeSubagents: values['include-subagents'] === true,
    pollMs: int(values['poll-ms'] ?? 2000, '--poll-ms'),
    trustNewDevices: values['trust-new-devices'] === true || env.ALMA_PAGER_TRUST_NEW_DEVICES === '1',
    listDevices: values['list-devices'] === true,
    forgetDevice: values['forget-device'],
    verbose: values.verbose === true,
  };
}

function hasT3Installed(opts) {
  if (opts.t3Url || opts.t3Token || opts.t3Cli) return true;
  if (readT3RuntimeState(opts.t3Home)) return true;
  return fs.existsSync(path.join(opts.t3Home, 'bin', 't3'));
}

async function main() {
  let opts;
  try {
    opts = parseCli(process.argv.slice(2));
  } catch (err) {
    console.error(`${err.message}\n\n${HELP}`);
    process.exit(2);
  }
  if (opts.help) {
    console.log(HELP);
    return;
  }
  const major = Number(process.versions.node.split('.')[0]);
  if (major < 22) {
    console.error(`Node.js 22 or newer is required (found ${process.versions.node}).`);
    process.exit(1);
  }

  const log = createLogger({ verbose: opts.verbose });
  const devices = new DeviceStore(opts.devicesFile);
  if (opts.listDevices) {
    const list = devices.list();
    if (!list.length) console.log('No remembered devices.');
    for (const d of list) console.log(`${d.dev}\tfirst seen ${d.firstSeen ?? '?'}\tlast seen ${d.lastSeen ?? '?'}\tfw ${d.fw ?? '?'}`);
    return;
  }
  if (opts.forgetDevice) {
    if (opts.forgetDevice === '*') console.log(`Forgot ${devices.clear()} device(s).`);
    else console.log(devices.remove(opts.forgetDevice) ? `Forgot ${opts.forgetDevice}.` : `No such device: ${opts.forgetDevice}`);
    console.log('To remove the Bluetooth bond too, use System Settings > Bluetooth > (card) > Forget This Device.');
    return;
  }

  const useAlma = opts.backend === 'alma' || opts.backend === 'both' || opts.backend === 'auto';
  const useT3 = opts.backend === 't3' || opts.backend === 'both' || (opts.backend === 'auto' && hasT3Installed(opts));

  const almaClient = useAlma ? new AlmaClient({ baseUrl: opts.almaUrl }) : null;
  const t3Client = useT3
    ? new T3Client({
        baseUrl: opts.t3Url,
        token: opts.t3Token,
        t3Home: opts.t3Home,
        t3Cli: opts.t3Cli,
        log: (m) => log.debug(m),
      })
    : null;

  const backendList = [];
  if (almaClient) {
    backendList.push({
      name: 'alma',
      label: 'Alma',
      tag: 'Alma',
      client: almaClient,
      sendToThread: createThreadSender({ cliArgv: resolveAlmaCli(opts.almaCli), almaUrl: opts.almaUrl }),
    });
  }
  if (t3Client) {
    backendList.push({
      name: 't3',
      label: 'T3 Code',
      tag: 'T3',
      client: t3Client,
    });
  }
  const backend = new MultiBackend({ backends: backendList, log });

  const asr = new WhisperAsr({
    modulePath: opts.whisperModule,
    language: opts.language,
    log: (m) => log.info(m),
    modelPath: async () => {
      let almaInfo;
      if (almaClient) {
        try {
          almaInfo = await almaClient.whisperModels();
        } catch {
          almaInfo = undefined;
        }
      }
      return resolveModelPath({ explicit: opts.whisperModel, almaInfo });
    },
  });
  let shutdown = async () => process.exit(1);
  const transport =
    opts.transport === 'tcp'
      ? new TcpTransport({ host: opts.host, port: opts.port, log })
      : new BleTransport({
          nameFilter: opts.nameFilter,
          cacheDir: opts.cacheDir,
          log,
          onFatal: (msg) => {
            console.error(msg);
            process.exitCode = 1;
            shutdown('BLE unavailable', 1);
          },
        });
  const bridge = new Bridge({
    alma: backend,
    asr,
    devices,
    log,
    transport,
    pollIntervalMs: opts.pollMs,
    includeSubagents: opts.includeSubagents,
    confirmDevice: createDeviceConfirmer({ autoConfirm: opts.trustNewDevices, log }),
    sendToThread: (threadId, text) => backend.sendToThread(threadId, text),
  });

  try {
    await bridge.start();
  } catch (err) {
    if (err instanceof HelperBuildError) console.error(`Cannot build the BLE helper: ${err.message}`);
    else if (opts.transport === 'tcp') console.error(`Cannot listen on ${opts.host}:${opts.port}: ${err.message}`);
    else console.error(`Cannot start the BLE transport: ${err.message}`);
    await bridge.stop().catch(() => {});
    process.exit(1);
  }
  const sources = [];
  if (almaClient) sources.push(`Alma ${opts.almaUrl}`);
  if (t3Client) sources.push(`T3 Code ${t3Client.baseUrl ?? opts.t3Url ?? opts.t3Home}`);
  log.info(`Alma Pager bridge on ${transport.describe()} (${sources.join(' + ')})`);
  const known = devices.list();
  log.info(
    known.length
      ? `remembered devices: ${known.map((d) => d.dev).join(', ')} (${opts.devicesFile})`
      : 'no remembered device yet: the first card that connects will be remembered',
  );
  if (opts.trustNewDevices) log.warn('--trust-new-devices is on: any card can connect without confirmation. Use only for tests.');
  if (opts.transport === 'tcp' && opts.host !== '127.0.0.1' && opts.host !== '::1') {
    log.warn('TCP transport has no link encryption; keep it on a loopback address.');
  }

  let stopping = false;
  shutdown = async (sig, code = 0) => {
    if (stopping) return;
    stopping = true;
    log.info(`${sig}: shutting down`);
    const force = setTimeout(() => process.exit(code), 3000);
    force.unref();
    await bridge.stop().catch(() => {});
    process.exit(code);
  };
  process.on('SIGINT', () => shutdown('SIGINT'));
  process.on('SIGTERM', () => shutdown('SIGTERM'));
  process.on('SIGHUP', () => shutdown('SIGHUP'));
}

main().catch((err) => {
  console.error(err?.stack ?? err);
  process.exit(1);
});

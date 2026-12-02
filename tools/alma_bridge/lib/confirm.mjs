// Terminal confirmation for a new card while another one is remembered.
// One question at a time; no answer within the timeout, no interactive
// terminal, or anything but y/yes means "no".

import readline from 'node:readline';

export const CONFIRM_TIMEOUT_MS = 120_000;

export function isYes(answer) {
  return /^\s*y(es)?\s*$/i.test(String(answer ?? ''));
}

export function confirmBanner({ dev, peer, known = [] }) {
  const k = known.length ? known.join(', ') : 'none';
  return `New card ${dev} (${peer}) wants to connect; remembered: ${k}. Allow and remember it? [y/N] `;
}

/**
 * @param opts.autoConfirm  allow every device without asking (tests only)
 * @param opts.input/output streams (default process.stdin / process.stdout)
 * @param opts.interactive  whether input is a usable terminal
 */
export function createDeviceConfirmer({
  autoConfirm = false,
  log,
  input = process.stdin,
  output = process.stdout,
  interactive = Boolean(process.stdin.isTTY),
  timeoutMs = CONFIRM_TIMEOUT_MS,
} = {}) {
  let chain = Promise.resolve();
  return (req) => {
    const ask = () =>
      new Promise((resolve) => {
        const banner = confirmBanner(req);
        if (autoConfirm) {
          log?.info(`${banner}y (--trust-new-devices)`);
          return resolve(true);
        }
        if (!interactive) {
          log?.warn(`${banner}-> refused: no interactive terminal (run the bridge in a terminal, or --forget-device first)`);
          return resolve(false);
        }
        const rl = readline.createInterface({ input, output, terminal: false });
        let answered = false;
        const timer = setTimeout(() => {
          output.write('\n');
          log?.info('no answer; device refused');
          rl.close();
        }, timeoutMs);
        rl.on('close', () => {
          clearTimeout(timer);
          if (!answered) resolve(false);
        });
        rl.question(banner, (answer) => {
          answered = true;
          rl.close();
          resolve(isYes(answer));
        });
      });
    const next = chain.then(ask, ask);
    chain = next.catch(() => {});
    return next;
  };
}

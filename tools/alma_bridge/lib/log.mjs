// Minimal timestamped logger. Callers must never pass plaintext tokens.

export function createLogger({ verbose = false, sink = console } = {}) {
  const ts = () => new Date().toISOString().slice(11, 19);
  return {
    verbose,
    info: (...a) => sink.log(`[${ts()}]`, ...a),
    // stdout only: whisper.cpp writes its own diagnostics to stderr.
    warn: (...a) => sink.log(`[${ts()}] WARN`, ...a),
    debug: (...a) => {
      if (verbose) sink.log(`[${ts()}] debug`, ...a);
    },
  };
}

export const silentLogger = { verbose: false, info() {}, warn() {}, debug() {} };

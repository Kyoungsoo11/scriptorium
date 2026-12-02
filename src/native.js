'use strict';
// Wrappers around scriptorium-core.exe (native/scriptorium-core.cpp): file decoding (Media Foundation), audio
// capture (WASAPI), and a persistent whisper.cpp recognizer. Talks over pipes only.

const childProcess = require('node:child_process');
const { EventEmitter } = require('node:events');

/** Splits a byte stream into Float32Arrays, carrying partial samples over. */
class FloatStream {
  constructor() {
    this.rest = Buffer.alloc(0);
  }
  push(chunk) {
    const buf = this.rest.length ? Buffer.concat([this.rest, chunk]) : chunk;
    const usable = buf.length - (buf.length % 4);
    this.rest = Buffer.from(buf.subarray(usable));
    if (usable === 0) return null;
    const own = Buffer.from(buf.subarray(0, usable)); // aligned copy
    return new Float32Array(own.buffer, own.byteOffset, usable / 4);
  }
}

function jsonLines(stream, onLine) {
  let text = '';
  stream.setEncoding('utf8');
  stream.on('data', d => {
    text += d;
    let i;
    while ((i = text.indexOf('\n')) >= 0) {
      const line = text.slice(0, i).trim();
      text = text.slice(i + 1);
      if (!line) continue;
      try {
        onLine(JSON.parse(line));
      } catch {
        onLine({ text: line });
      }
    }
  });
}

function coreJson(env, command) {
  const r = childProcess.spawnSync(env.coreExe, [command], { encoding: 'utf8', windowsHide: true });
  if (r.status !== 0) throw new Error(`scriptorium-core ${command} failed: ${r.stderr || r.error?.message}`);
  return JSON.parse(r.stdout);
}

/** Audio endpoints: { id, name, input, output, default, muted? }. */
function listDevices(env) {
  return coreJson(env, 'devices');
}

/**
 * Programs with an audio session, one per process tree:
 * { pid, exe, name, title, playing, devices: [{ id, playing }] }.
 * Playing ones first. `pid` is the tree's root, the value `record --app` takes.
 */
function listApps(env) {
  return coreJson(env, 'apps').sort((a, b) => b.playing - a.playing || a.name.localeCompare(b.name));
}

/**
 * Decodes a media file to 16 kHz mono float. onInfo gets { duration, sourceRate, channels };
 * onChunk is awaited before more is read (backpressure). Passing an AbortSignal terminates decoding early.
 */
function decodeFile(env, file, { onInfo, onChunk, signal } = {}) {
  return new Promise((resolve, reject) => {
    const abortErr = () => signal?.reason || Object.assign(new Error('interrupted'), { name: 'AbortError' });
    if (signal?.aborted) return reject(abortErr());
    const p = childProcess.spawn(env.coreExe, ['decode', file], { windowsHide: true });
    const fs = new FloatStream();
    let errors = [];
    let chain = Promise.resolve();
    let failed = null;
    let samples = 0;
    const onAbort = () => {
      if (!failed) failed = abortErr();
      try {
        p.kill();
      } catch {
        // ignore
      }
    };
    signal?.addEventListener('abort', onAbort, { once: true });
    const cleanup = () => signal?.removeEventListener('abort', onAbort);
    jsonLines(p.stderr, msg => {
      if (msg.duration !== undefined) onInfo?.(msg);
      else if (msg.error) errors.push(msg.error);
    });
    p.stdout.on('data', chunk => {
      if (failed) return;
      const arr = fs.push(chunk);
      if (!arr) return;
      samples += arr.length;
      p.stdout.pause();
      chain = chain
        .then(() => {
          if (!failed) return onChunk(arr, samples);
        })
        .catch(e => {
          failed = failed || e;
          try {
            p.kill();
          } catch {
            // ignore
          }
        })
        .finally(() => {
          if (!p.stdout.destroyed) p.stdout.resume();
        });
    });
    p.on('error', err => {
      cleanup();
      reject(failed || err);
    });
    p.on('close', code => {
      cleanup();
      chain.then(() => {
        if (failed) return reject(failed);
        if (code !== 0) return reject(new Error(errors.join('; ') || `could not decode ${file} (exit ${code})`));
        resolve({ samples });
      });
    });
  });
}

/**
 * Live microphone + system audio, mixed by scriptorium-core. With `outputDevice` (an output device
 * id or "default") system loopback captures that playback endpoint (and disambiguates `app`). With
 * `app` (an exe name or pid) only that program's sound is taken instead of everything played.
 * Emits 'data' (Float32Array), 'started' (with microphoneMuted, system, app), 'audio-state'
 * ({event:'mute',source:'microphone',muted}, {event:'silent',source:'microphone',silent} or
 * {event:'app-exited',exe}), 'warning', 'error', 'end'.
 */
class Capture extends EventEmitter {
  constructor(env, { mic = 'default', system = true, outputDevice = null, app = null }) {
    super();
    this.args = ['capture', '--mic', mic];
    if (!system) this.args.push('--no-system');
    if (outputDevice) this.args.push('--output-device', String(outputDevice));
    if (app) this.args.push('--app', String(app));
    this.env = env;
  }

  start() {
    return new Promise((resolve, reject) => {
      this.proc = childProcess.spawn(this.env.coreExe, this.args, { windowsHide: true });
      this.proc.stdin.on('error', () => {});
      const fs = new FloatStream();
      let started = false;
      let lastError = null;
      jsonLines(this.proc.stderr, msg => {
        if (msg.event === 'started') {
          started = true;
          this.emit('started', msg);
          resolve(msg);
        } else if (msg.event === 'mute' || msg.event === 'silent' || msg.event === 'app-exited') this.emit('audio-state', msg);
        else if (msg.warning) this.emit('warning', msg.warning);
        else if (msg.error) {
          lastError = msg.error;
          if (started) this.emit('error', new Error(msg.error));
        }
      });
      this.proc.stdout.on('data', chunk => {
        const arr = fs.push(chunk);
        if (arr) this.emit('data', arr);
      });
      this.proc.on('error', reject);
      this.proc.on('close', code => {
        this.closed = true;
        if (!started) reject(new Error(lastError || `audio capture failed (exit ${code})`));
        this.emit('end', code);
      });
    });
  }

  /** Asks scriptorium-core to stop and waits until all audio has been delivered. */
  stop() {
    if (!this.proc || this.closed) return Promise.resolve();
    return new Promise(resolve => {
      this.once('end', resolve);
      try {
        this.proc.stdin.end('stop\n');
      } catch {
        this.proc.kill();
      }
      setTimeout(() => this.proc.kill(), 5000).unref();
    });
  }
}

/** One persistent whisper.cpp process; requests are answered in order. */
class Whisper {
  constructor(env, { language = 'auto', threads, beam, prompt, gpu, useGpu = true, verbose = false }) {
    const args = ['whisper', '--model', env.whisperModel, '--lang', language];
    if (threads) args.push('--threads', String(threads));
    if (beam) args.push('--beam', String(beam));
    if (prompt) args.push('--prompt', prompt);
    if (!useGpu) args.push('--no-gpu');
    if (gpu !== undefined) args.push('--gpu', String(gpu));
    if (verbose) args.push('--verbose');
    this.env = env;
    this.args = args;
    this.pending = new Map();
    this.nextId = 1;
    this.closed = false;
    this.exitError = null;
  }

  start() {
    return new Promise((resolve, reject) => {
      this.closed = false;
      this.exitError = null;
      this.proc = childProcess.spawn(this.env.coreExe, this.args, { windowsHide: true });
      let ready = false;
      let lastError = null;
      const failPending = err => {
        for (const job of this.pending.values()) job.reject(err);
        this.pending.clear();
      };
      jsonLines(this.proc.stderr, msg => {
        if (msg.event === 'ready') {
          ready = true;
          this.system = msg.system;
          resolve(msg);
        } else if (msg.error) lastError = msg.error;
      });
      jsonLines(this.proc.stdout, msg => {
        const job = this.pending.get(msg.id);
        if (!job) return;
        this.pending.delete(msg.id);
        if (msg.error) job.reject(new Error(msg.error));
        else job.resolve(msg);
      });
      this.proc.stdin.on('error', err => {
        this.closed = true;
        this.exitError = this.exitError || new Error(lastError || err.message);
        if (!ready) reject(this.exitError);
        failPending(this.exitError);
      });
      this.proc.on('error', err => {
        this.closed = true;
        this.exitError = this.exitError || err;
        if (!ready) reject(this.exitError);
        failPending(this.exitError);
      });
      this.proc.on('close', code => {
        this.closed = true;
        const err = new Error(lastError || `speech recognizer exited (${code})`);
        if (!this.exitError || lastError) this.exitError = err;
        if (!ready) reject(this.exitError);
        failPending(this.exitError);
      });
    });
  }

  /**
   * Transcribes samples; segment times come back in ms, shifted by offsetMs. `language`
   * overrides the process language for this request only.
   */
  transcribe(samples, { offsetMs = 0, language } = {}) {
    if (language && !/^[a-z]{2,3}$|^auto$/.test(language)) throw new Error(`bad language ${language}`);
    if (
      !this.proc ||
      this.closed ||
      this.proc.exitCode !== null ||
      this.proc.signalCode !== null ||
      this.proc.stdin.destroyed ||
      !this.proc.stdin.writable
    ) {
      return Promise.reject(this.exitError || new Error('speech recognizer exited'));
    }
    const id = this.nextId++;
    return new Promise((resolve, reject) => {
      this.pending.set(id, { resolve, reject });
      try {
        this.proc.stdin.write(`T ${id} ${Math.round(offsetMs)} ${samples.length}${language ? ` ${language}` : ''}\n`);
        this.proc.stdin.write(Buffer.from(samples.buffer, samples.byteOffset, samples.byteLength));
      } catch (err) {
        this.pending.delete(id);
        reject(this.exitError || err);
      }
    });
  }

  close({ force = false } = {}) {
    this.closed = true;
    if (this.proc && this.proc.exitCode === null && this.proc.signalCode === null) {
      if (!this.proc.stdin.destroyed) {
        try {
          this.proc.stdin.end();
        } catch {
          // ignore
        }
      }
      if (force) {
        try {
          this.proc.kill();
        } catch {
          // ignore
        }
      }
    }
  }
}

module.exports = { listDevices, listApps, decodeFile, Capture, Whisper, FloatStream };

'use strict';
// Wrappers around scriptorium-core.exe: devices/apps, MF decoding, WASAPI capture, persistent Whisper.

const childProcess = require('node:child_process');
const { EventEmitter } = require('node:events');

const EMPTY_BUF = Buffer.alloc(0);

class FloatStream {
  constructor() { this.rest = EMPTY_BUF; }
  push(chunk) {
    if (!this.rest.length && chunk.length >= 4 && (chunk.length & 3) === 0 && (chunk.byteOffset & 3) === 0) {
      return new Float32Array(chunk.buffer, chunk.byteOffset, chunk.length / 4);
    }
    const buf = this.rest.length ? Buffer.concat([this.rest, chunk]) : chunk;
    const usable = buf.length - (buf.length & 3);
    this.rest = usable === buf.length ? EMPTY_BUF : Buffer.from(buf.subarray(usable));
    if (!usable) return null;
    if ((buf.byteOffset & 3) === 0) return new Float32Array(buf.buffer, buf.byteOffset, usable / 4);
    const own = Buffer.from(buf.subarray(0, usable));
    return new Float32Array(own.buffer, own.byteOffset, usable / 4);
  }
}

function jsonLines(stream, onLine) {
  let text = '';
  stream.setEncoding('utf8').on('data', d => {
    text += d;
    for (let i; (i = text.indexOf('\n')) >= 0; ) {
      const line = text.slice(0, i).trim();
      text = text.slice(i + 1);
      if (line) try { onLine(JSON.parse(line)); } catch { onLine({ text: line }); }
    }
  });
}

function coreJson(env, command) {
  const r = childProcess.spawnSync(env.coreExe, [command], { encoding: 'utf8', windowsHide: true });
  if (r.status !== 0) throw new Error(`scriptorium-core ${command} failed: ${r.stderr || r.error?.message}`);
  return JSON.parse(r.stdout);
}

const listDevices = env => coreJson(env, 'devices');
const listApps = env => coreJson(env, 'apps').sort((a, b) => b.playing - a.playing || a.name.localeCompare(b.name));

function decodeFile(env, file, { onInfo, onChunk, signal } = {}) {
  return new Promise((resolve, reject) => {
    const abortErr = () => signal?.reason || Object.assign(new Error('interrupted'), { name: 'AbortError' });
    if (signal?.aborted) return reject(abortErr());
    const p = childProcess.spawn(env.coreExe, ['decode', file], { windowsHide: true });
    const fs = new FloatStream(), errors = [];
    let chain = Promise.resolve(), failed = null, samples = 0;
    const kill = () => { try { p.kill(); } catch {} };
    const onAbort = () => { failed ||= abortErr(); kill(); };
    signal?.addEventListener('abort', onAbort, { once: true });
    const cleanup = () => signal?.removeEventListener('abort', onAbort);
    jsonLines(p.stderr, m => { if (m.duration !== undefined) onInfo?.(m); else if (m.error) errors.push(m.error); });
    p.stdout.on('data', chunk => {
      if (failed) return;
      const arr = fs.push(chunk);
      if (!arr) return;
      samples += arr.length;
      p.stdout.pause();
      chain = chain.then(() => !failed && onChunk(arr, samples)).catch(e => { failed ||= e; kill(); }).finally(() => !p.stdout.destroyed && p.stdout.resume());
    });
    p.on('error', err => { cleanup(); reject(failed || err); });
    p.on('close', code => {
      cleanup();
      chain.then(() => failed ? reject(failed) : code !== 0 ? reject(new Error(errors.join('; ') || `could not decode ${file} (exit ${code})`)) : resolve({ samples }));
    });
  });
}

class Capture extends EventEmitter {
  constructor(env, { mic = 'default', system = true, outputDevice = null, app = null }) {
    super();
    this.env = env;
    this.args = ['capture', '--mic', mic, ...(!system ? ['--no-system'] : []), ...(outputDevice ? ['--output-device', String(outputDevice)] : []), ...(app ? ['--app', String(app)] : [])];
  }
  start() {
    return new Promise((resolve, reject) => {
      this.proc = childProcess.spawn(this.env.coreExe, this.args, { windowsHide: true });
      this.proc.stdin.on('error', () => {});
      const fs = new FloatStream();
      let started = false, lastError = null;
      jsonLines(this.proc.stderr, m => {
        if (m.event === 'started') { started = true; this.emit('started', m); resolve(m); }
        else if (['mute', 'silent', 'app-exited'].includes(m.event)) this.emit('audio-state', m);
        else if (m.warning) this.emit('warning', m.warning);
        else if (m.error) { lastError = m.error; if (started) this.emit('error', new Error(m.error)); }
      });
      this.proc.stdout.on('data', chunk => { const a = fs.push(chunk); if (a) this.emit('data', a); });
      this.proc.on('error', reject);
      this.proc.on('close', code => {
        this.closed = true;
        if (!started) reject(new Error(lastError || `audio capture failed (exit ${code})`));
        this.emit('end', code);
      });
    });
  }
  stop() {
    if (!this.proc || this.closed) return Promise.resolve();
    return new Promise(resolve => {
      this.once('end', resolve);
      try { this.proc.stdin.end('stop\n'); } catch { this.proc.kill(); }
      setTimeout(() => this.proc.kill(), 5000).unref();
    });
  }
}

class Whisper {
  constructor(env, { language = 'auto', threads, beam, prompt, gpu, useGpu = true, verbose = false, onStatus } = {}) {
    const args = [
      'whisper', '--model', env.whisperModel, '--lang', language,
      ...(env.cacheDir ? ['--cache-dir', env.cacheDir] : []),
      ...(threads ? ['--threads', String(threads)] : []), ...(beam ? ['--beam', String(beam)] : []),
      ...(prompt ? ['--prompt', prompt] : []), ...(!useGpu ? ['--no-gpu'] : []),
      ...(gpu !== undefined ? ['--gpu', String(gpu)] : []), ...(verbose ? ['--verbose'] : []),
    ];
    Object.assign(this, { env, args, onStatus, pending: new Map(), nextId: 1, closed: false, exitError: null });
  }
  start() {
    return new Promise((resolve, reject) => {
      this.closed = false; this.exitError = null;
      this.proc = childProcess.spawn(this.env.coreExe, this.args, { windowsHide: true });
      let ready = false, lastError = null;
      const fail = (err, force) => {
        this.closed = true;
        if (!this.exitError || force) this.exitError = err;
        if (!ready) reject(this.exitError);
        for (const job of this.pending.values()) job.reject(this.exitError);
        this.pending.clear();
      };
      jsonLines(this.proc.stderr, m => {
        if (m.event === 'ready') { ready = true; this.system = m.system; resolve(m); }
        else if (m.event === 'optimizing') this.onStatus?.('optimizing speech model for CPU (one-time)');
        else if (m.error) lastError = m.error;
      });
      jsonLines(this.proc.stdout, m => {
        const job = this.pending.get(m.id);
        if (!job) return;
        this.pending.delete(m.id);
        m.error ? job.reject(new Error(m.error)) : job.resolve(m);
      });
      this.proc.stdin.on('error', err => fail(new Error(lastError || err.message)));
      this.proc.on('error', err => fail(err));
      this.proc.on('close', code => fail(new Error(lastError || `speech recognizer exited (${code})`), Boolean(lastError)));
    });
  }
  transcribe(samples, { offsetMs = 0, language } = {}) {
    if (language && !/^[a-z]{2,3}$|^auto$/.test(language)) throw new Error(`bad language ${language}`);
    const p = this.proc;
    if (!p || this.closed || p.exitCode !== null || p.signalCode !== null || p.stdin.destroyed || !p.stdin.writable) {
      return Promise.reject(this.exitError || new Error('speech recognizer exited'));
    }
    const id = this.nextId++;
    return new Promise((resolve, reject) => {
      this.pending.set(id, { resolve, reject });
      try {
        p.stdin.write(`T ${id} ${Math.round(offsetMs)} ${samples.length}${language ? ` ${language}` : ''}\n`);
        p.stdin.write(Buffer.from(samples.buffer, samples.byteOffset, samples.byteLength));
      } catch (err) { this.pending.delete(id); reject(this.exitError || err); }
    });
  }
  close({ force = false } = {}) {
    this.closed = true;
    const p = this.proc;
    if (!p || p.exitCode !== null || p.signalCode !== null) return;
    if (!p.stdin.destroyed) try { p.stdin.end(); } catch {}
    if (force) try { p.kill(); } catch {}
  }
}

module.exports = { listDevices, listApps, decodeFile, Capture, Whisper, FloatStream };

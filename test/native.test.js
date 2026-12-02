'use strict';
const test = require('node:test');
const assert = require('node:assert/strict');
const childProcess = require('node:child_process');
const fs = require('node:fs');
const os = require('node:os');
const path = require('node:path');

const { resolveEnv } = require('../src/env');
const { Capture, Whisper, decodeFile } = require('../src/native');
const { TranscriptionRun } = require('../src/transcriber');

function withFakeCoreSpawn(script, fn) {
  const origSpawn = childProcess.spawn;
  childProcess.spawn = (_exe, _args, opts) => origSpawn(process.execPath, ['-e', script], opts);
  return Promise.resolve()
    .then(fn)
    .finally(() => {
      childProcess.spawn = origSpawn;
    });
}

test('Whisper handles stdin EPIPE without crashing and rejects transcribe() after exit', async () => {
  const unhandled = [];
  const onUncaught = e => unhandled.push(e);
  process.on('uncaughtException', onUncaught);

  // Child prints ready, immediately exits on first byte so large stdin writes hit EPIPE or closed process
  const childScript = `
    process.stderr.write(JSON.stringify({ event: 'ready', system: 'CPU' }) + '\\n');
    process.stdin.once('data', () => {
      process.stderr.write(JSON.stringify({ error: 'simulated crash' }) + '\\n');
      process.exit(1);
    });
  `;
  try {
    await withFakeCoreSpawn(childScript, async () => {
      const w = new Whisper({ coreExe: 'fake', whisperModel: 'm.bin' }, {});
      await w.start();
      // Large payload increases likelihood of EPIPE during write, and first chunk triggers child exit
      const samples = new Float32Array(16000 * 10);
      await assert.rejects(() => w.transcribe(samples));
      // Wait for process close event to settle, then calling transcribe() again must reject immediately
      await new Promise(r => setTimeout(r, 50));
      await assert.rejects(() => w.transcribe(new Float32Array(1600)), /simulated crash|speech recognizer exited|EPIPE/);
      // Also calling transcribe() after explicit close() must reject immediately
      const w2 = new Whisper({ coreExe: 'fake', whisperModel: 'm.bin' }, {});
      await w2.start();
      w2.close();
      await assert.rejects(() => w2.transcribe(new Float32Array(1600)), /speech recognizer exited/);
      await new Promise(r => w2.proc.once('close', r));
    });
    assert.deepEqual(unhandled, []);
  } finally {
    process.off('uncaughtException', onUncaught);
  }
});

test('TranscriptionRun.feed() aborts immediately when this.error is already set or in-flight fails', async () => {
  let pushCalls = 0;
  const run = new TranscriptionRun({
    env: {},
    store: null,
    note: { title: 't', type: 'file' },
    options: {},
    log: () => {},
  });
  run.detector = {
    speaking: false,
    push() {
      pushCalls++;
      return [{ start: 0, samples: new Float32Array(1600) }];
    },
  };
  run.packer = {
    speechSeconds: 0,
    add(region) {
      return [{ audio: region.samples, pieces: [{ chunkStart: 0, origStart: 0, length: region.samples.length }] }];
    },
  };

  // 1. Pre-existing error stops feed() before VAD push() runs
  run.error = new Error('whisper crashed');
  await assert.rejects(() => run.feed(new Float32Array(1600)), /whisper crashed/);
  assert.equal(pushCalls, 0);

  // 2. Failing in-flight job while waiting at MAX_IN_FLIGHT aborts feed() immediately
  run.error = null;
  let rejectJob;
  run.whisper = {
    transcribe() {
      return new Promise((_resolve, reject) => {
        if (!rejectJob) rejectJob = reject;
      });
    },
    close() {},
  };
  await run.feed(new Float32Array(1600)); // 1st in-flight
  const second = run.feed(new Float32Array(1600)); // 2nd in-flight -> hits MAX_IN_FLIGHT (2) and waits
  rejectJob(new Error('in-flight failure'));
  await assert.rejects(() => second, /in-flight failure/);
});

test('scriptorium-core.exe handles decode errors and process-loopback capture cleanly', async t => {
  const core = resolveEnv().coreExe;
  if (process.platform !== 'win32' || !fs.existsSync(core)) {
    t.skip('Windows native binary not built');
    return;
  }

  // Corrupt/non-media decode returns clean exit 1 with JSON error (no crash)
  const tmpFile = path.join(os.tmpdir(), `scriptorium-bad-${process.pid}.m4a`);
  fs.writeFileSync(tmpFile, 'not valid audio');
  try {
    const dec = childProcess.spawnSync(core, ['decode', tmpFile], { encoding: 'utf8', windowsHide: true });
    assert.equal(dec.status, 1);
    const errObj = JSON.parse(dec.stderr.trim());
    assert.ok(errObj.error);
  } finally {
    fs.rmSync(tmpFile, { force: true });
  }

  // Process loopback capture exercises heap-allocated COM Activation, unique_ptr<Resampler>, and shared_ptr stop flag
  const dummy = childProcess.spawn(process.execPath, ['-e', 'setTimeout(()=>{}, 5000)'], { windowsHide: true });
  try {
    const cap = childProcess.spawn(core, ['capture', '--mic', 'none', '--app', String(dummy.pid)], { windowsHide: true });
    let stderr = '';
    let stoppedSent = false;
    cap.stderr.setEncoding('utf8').on('data', chunk => {
      stderr += chunk;
      if (!stoppedSent && stderr.includes('"event":"started"')) {
        stoppedSent = true;
        cap.stdin.end('stop\n');
      }
    });
    const code = await new Promise(resolve => cap.on('close', resolve));
    assert.equal(code, 0, stderr);
    assert.match(stderr, /"event":"started"/);
    assert.match(stderr, /"event":"stopped"/);
  } finally {
    dummy.kill();
  }

  // apps JSON includes per-output-device session info (`devices: [{ id, playing }]`)
  const devsRes = childProcess.spawnSync(core, ['devices'], { encoding: 'utf8', windowsHide: true });
  assert.equal(devsRes.status, 0, devsRes.stderr);
  const devices = JSON.parse(devsRes.stdout);
  const appsRes = childProcess.spawnSync(core, ['apps'], { encoding: 'utf8', windowsHide: true });
  assert.equal(appsRes.status, 0, appsRes.stderr);
  const apps = JSON.parse(appsRes.stdout);
  assert.ok(Array.isArray(apps));
  for (const app of apps) {
    assert.ok(Array.isArray(app.devices), 'each app must expose output devices');
    for (const d of app.devices) {
      assert.equal(typeof d.id, 'string');
      assert.equal(typeof d.playing, 'boolean');
    }
  }

  // --output-device validation & real playback device loopback
  const badCombo = childProcess.spawnSync(core, ['capture', '--no-system', '--output-device', 'default'], {
    encoding: 'utf8',
    windowsHide: true,
  });
  assert.equal(badCombo.status, 1);
  assert.match(badCombo.stderr, /cannot be used together/);

  const missingOut = childProcess.spawnSync(core, ['capture', '--mic', 'none', '--output-device', '{0.0.0.00000000}.{00000000-0000-0000-0000-000000000000}'], {
    encoding: 'utf8',
    windowsHide: true,
  });
  assert.equal(missingOut.status, 1);
  assert.match(missingOut.stderr, /output device not found/);

  const inputDev = devices.find(d => d.input);
  if (inputDev) {
    const wrongFlow = childProcess.spawnSync(core, ['capture', '--mic', 'none', '--output-device', inputDev.id], {
      encoding: 'utf8',
      windowsHide: true,
    });
    assert.equal(wrongFlow.status, 1);
    assert.match(wrongFlow.stderr, /not a playback device/);
  }

  const outputDev = devices.find(d => d.output && !d.default) || devices.find(d => d.output);
  if (outputDev) {
    const cap = childProcess.spawn(core, ['capture', '--mic', 'none', '--output-device', outputDev.id], { windowsHide: true });
    let stderr = '';
    let stoppedSent = false;
    cap.stderr.setEncoding('utf8').on('data', chunk => {
      stderr += chunk;
      if (!stoppedSent && stderr.includes('"event":"started"')) {
        stoppedSent = true;
        cap.stdin.end('stop\n');
      }
    });
    const code = await new Promise(resolve => cap.on('close', resolve));
    assert.equal(code, 0, stderr);
    const started = stderr
      .split(/\r?\n/)
      .filter(Boolean)
      .map(l => JSON.parse(l))
      .find(m => m.event === 'started');
    assert.equal(started.system, outputDev.name);
  }
});

test('Whisper forwards --cache-dir and reports optimizing status event', async () => {
  const statuses = [];
  const childScript = `
    process.stderr.write(JSON.stringify({ event: 'optimizing' }) + '\\n');
    process.stderr.write(JSON.stringify({ event: 'ready', system: 'CPU' }) + '\\n');
  `;
  await withFakeCoreSpawn(childScript, async () => {
    const w = new Whisper({ coreExe: 'fake', whisperModel: 'm.bin', cacheDir: 'C:\\cache' }, { onStatus: m => statuses.push(m) });
    assert.ok(w.args.includes('--cache-dir'));
    assert.ok(w.args.includes('C:\\cache'));
    await w.start();
    w.close();
  });
  assert.deepEqual(statuses, ['optimizing speech model for CPU (one-time)']);
});

test('scriptorium-core.exe cache guardrails skip ineligible models, clean stale temps, and fall back on unloadable cache', t => {
  const core = resolveEnv().coreExe;
  if (!fs.existsSync(core)) {
    t.skip('scriptorium-core.exe not built');
    return;
  }
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'scriptorium-cache-guard-'));
  const cacheDir = path.join(dir, 'cache');
  fs.mkdirSync(cacheDir);
  const makeGgml = (name, { nState, ftype, withTensor = false }) => {
    const hdr = Buffer.alloc(48);
    hdr.writeUInt32LE(0x67676d6c, 0); // GGML_FILE_MAGIC
    const hp = [51865, 64, nState, 4, 1, 16, nState, 4, 1, 80, ftype];
    hp.forEach((v, i) => hdr.writeInt32LE(v, 4 + i * 4));
    const parts = [hdr];
    if (withTensor) {
      // Minimal filters (1x1 float), vocab (1 token "a"), and 1 Q5_0 2D tensor [256, 1] with unknown name "w"
      const meta = Buffer.alloc(21);
      meta.writeInt32LE(1, 0); meta.writeInt32LE(1, 4); meta.writeFloatLE(0, 8);
      meta.writeInt32LE(1, 12); meta.writeUInt32LE(1, 16); meta.write('a', 20);
      const tHdr = Buffer.alloc(21);
      tHdr.writeInt32LE(2, 0); tHdr.writeInt32LE(1, 4); tHdr.writeInt32LE(6, 8); // nd=2, len=1, GGML_TYPE_Q5_0=6
      tHdr.writeInt32LE(256, 12); tHdr.writeInt32LE(1, 16); tHdr.write('w', 20);
      parts.push(meta, tHdr, Buffer.alloc((256 / 32) * 22));
    }
    const file = path.join(dir, name);
    fs.writeFileSync(file, Buffer.concat(parts));
    return file;
  };
  const runCore = model => childProcess.spawnSync(core, ['whisper', '--model', model, '--cache-dir', cacheDir, '--no-gpu'], {
    encoding: 'utf8',
    windowsHide: true,
  });
  try {
    // Stale dead-PID temp file in cacheDir must be cleaned up automatically
    const staleTmp = path.join(cacheDir, 'old-0123456789abcdef.q4_k.bin.99999999.tmp');
    fs.writeFileSync(staleTmp, 'partial');

    // Non-256-aligned model (e.g. tiny: n_audio_state=384) must skip Q4_K conversion and load cleanly
    const tiny = makeGgml('tiny.bin', { nState: 384, ftype: 2008 });
    const rTiny = runCore(tiny);
    assert.equal(rTiny.status, 0, rTiny.stderr);
    assert.match(rTiny.stderr, /"event":"ready"/);
    assert.doesNotMatch(rTiny.stderr, /"event":"optimizing"/);
    assert.equal(fs.existsSync(staleTmp), false, 'dead-PID stale .tmp should be removed');
    assert.deepEqual(fs.readdirSync(cacheDir), []);

    // ALL_F32 model (ftype=0) must skip Q4_K conversion (3D conv weights are F32, not F16) and load cleanly
    const allF32 = makeGgml('f32.bin', { nState: 256, ftype: 0 });
    const rF32 = runCore(allF32);
    assert.equal(rF32.status, 0, rF32.stderr);
    assert.match(rF32.stderr, /"event":"ready"/);
    assert.doesNotMatch(rF32.stderr, /"event":"optimizing"/);
    assert.deepEqual(fs.readdirSync(cacheDir), []);

    // Eligible 256-aligned Q5_0 model converts on AVX2 CPUs, and if cached load fails, deletes cache & falls back to original path
    const mini = makeGgml('mini.bin', { nState: 256, ftype: 2008, withTensor: true });
    const rMini = runCore(mini);
    assert.equal(rMini.status, 1, rMini.stderr);
    if (/AVX2 = 1/.test(rTiny.stderr)) assert.match(rMini.stderr, /"event":"optimizing"/);
    assert.match(rMini.stderr, /cannot load model .*mini\.bin/);
    assert.deepEqual(fs.readdirSync(cacheDir), [], 'unloadable cached file and temps must not remain');
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test('Capture builds expected core args for outputDevice and app', () => {
  const c1 = new Capture({ coreExe: 'core' }, { mic: 'default', system: true, outputDevice: '{dev-1}' });
  assert.deepEqual(c1.args, ['capture', '--mic', 'default', '--output-device', '{dev-1}']);
  const c2 = new Capture({ coreExe: 'core' }, { mic: 'none', system: true, outputDevice: '{dev-1}', app: 'chrome.exe' });
  assert.deepEqual(c2.args, ['capture', '--mic', 'none', '--output-device', '{dev-1}', '--app', 'chrome.exe']);
  const c3 = new Capture({ coreExe: 'core' }, { mic: 'default', system: false });
  assert.deepEqual(c3.args, ['capture', '--mic', 'default', '--no-system']);
});

test('decodeFile cancels immediately on pre-aborted or mid-decode AbortSignal', async () => {
  const pre = new AbortController();
  pre.abort(new Error('already aborted'));
  await assert.rejects(() => decodeFile({ coreExe: 'unused' }, 'f.wav', { signal: pre.signal }), /already aborted/);

  const script = `
    process.stderr.write(JSON.stringify({ duration: 10, sourceRate: 16000, channels: 1 }) + '\\n');
    const chunk = Buffer.from(new Float32Array(1600).buffer);
    const t = setInterval(() => process.stdout.write(chunk), 20);
    process.on('SIGTERM', () => { clearInterval(t); process.exit(0); });
  `;
  const ac = new AbortController();
  let chunks = 0;
  await withFakeCoreSpawn(script, async () => {
    await assert.rejects(
      () =>
        decodeFile({ coreExe: 'fake' }, 'f.wav', {
          signal: ac.signal,
          onChunk: () => {
            chunks++;
            if (chunks === 2) ac.abort(new Error('interrupted'));
          },
        }),
      /interrupted/,
    );
  });
  assert.equal(chunks, 2);
});

test('scriptorium-core.exe resampler matches expected output count, quality, alias rejection, and speed', t => {
  const core = resolveEnv().coreExe;
  if (process.platform !== 'win32' || !fs.existsSync(core)) {
    t.skip('Windows native binary not built');
    return;
  }
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'scriptorium-resampler-'));
  const writeSineWav = (file, sr, ch, seconds, freq) => {
    const frames = sr * seconds;
    const dataBytes = frames * ch * 2;
    const buf = Buffer.alloc(44 + dataBytes);
    buf.write('RIFF', 0);
    buf.writeUInt32LE(36 + dataBytes, 4);
    buf.write('WAVE', 8);
    buf.write('fmt ', 12);
    buf.writeUInt32LE(16, 16);
    buf.writeUInt16LE(1, 20);
    buf.writeUInt16LE(ch, 22);
    buf.writeUInt32LE(sr, 24);
    buf.writeUInt32LE(sr * ch * 2, 28);
    buf.writeUInt16LE(ch * 2, 32);
    buf.writeUInt16LE(16, 34);
    buf.write('data', 36);
    buf.writeUInt32LE(dataBytes, 40);
    for (let i = 0; i < frames; i++) {
      const v = Math.round(0.5 * 32767 * Math.sin((2 * Math.PI * freq * i) / sr));
      for (let c = 0; c < ch; c++) buf.writeInt16LE(v, 44 + (i * ch + c) * 2);
    }
    fs.writeFileSync(file, buf);
  };
  const decodeAndMeasure = (sr, ch, sec, freq) => {
    const f = path.join(dir, `in-${sr}-${ch}-${freq}.wav`);
    writeSineWav(f, sr, ch, sec, freq);
    const t0 = Date.now();
    const r = childProcess.spawnSync(core, ['decode', f], { maxBuffer: 64 * 1024 * 1024, windowsHide: true });
    const ms = Date.now() - t0;
    assert.equal(r.status, 0, r.stderr.toString('utf8'));
    const meta = JSON.parse(r.stderr.toString('utf8').trim());
    assert.equal(meta.sourceRate, sr);
    assert.equal(meta.channels, ch);
    const samples = new Float32Array(r.stdout.buffer, r.stdout.byteOffset, r.stdout.byteLength / 4);
    let sumSq = 0;
    const margin = 1600;
    for (let i = margin; i < samples.length - margin; i++) sumSq += samples[i] * samples[i];
    const rms = Math.sqrt(sumSq / (samples.length - margin * 2));
    return { samples, rms, ms };
  };
  try {
    // 1. 48 kHz stereo -> 16 kHz mono (exact integer step=3, 30 s benchmark + passband 1 kHz)
    const r48 = decodeAndMeasure(48000, 2, 30, 1000);
    assert.equal(r48.samples.length, 30 * 16000 + 8);
    assert.ok(Math.abs(r48.rms - 0.5 / Math.SQRT2) < 0.002, `48k RMS ${r48.rms}`);
    assert.ok(r48.ms < 5000, `30 s 48kHz decode+resample took ${r48.ms} ms`);

    // 2. 44.1 kHz stereo -> 16 kHz mono (fractional step=2.75625 via LUT interpolation)
    const r44 = decodeAndMeasure(44100, 2, 10, 1000);
    assert.equal(r44.samples.length, 10 * 16000 + 9);
    assert.ok(Math.abs(r44.rms - 0.5 / Math.SQRT2) < 0.002, `44.1k RMS ${r44.rms}`);

    // 3. 16 kHz mono passthrough (step=1.0, exact sample count)
    const r16 = decodeAndMeasure(16000, 1, 2, 1000);
    assert.equal(r16.samples.length, 2 * 16000);
    assert.ok(Math.abs(r16.rms - 0.5 / Math.SQRT2) < 0.001, `16k RMS ${r16.rms}`);

    // 4. 44.1 kHz 12 kHz stopband -> strongly attenuated below 16 kHz Nyquist (8 kHz)
    const alias = decodeAndMeasure(44100, 1, 3, 12000);
    assert.ok(alias.rms < 0.002, `expected 12 kHz attenuation, got RMS ${alias.rms}`);
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

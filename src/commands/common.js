'use strict';
// Shared command helpers: output, option checks, thread budgeting, and run-folder state queries.

const fs = require('node:fs');
const os = require('node:os');
const path = require('node:path');
const { checkRequired } = require('../env');
const { Store, UsageError } = require('../store');
const { render, FORMATS } = require('../format');
const { alive } = require('../activity');

const DEFAULT_LANGUAGE = 'ko';
const GLOBAL_VALUES = ['data-dir', 'models-dir', 'model', 'whisper-model', 'native', 'log-file'];
const GLOBAL_BOOLEANS = ['quiet', 'help'];
const TRANSCRIBE_VALUES = ['lang', 'style', 'prompt', 'backend', 'gpu', 'threads', 'beam', 'speakers', 'vad-threshold', 'title', 'format', 'out', 'output-dir'];
const TRANSCRIBE_BOOLEANS = ['diarize', 'save', 'stream', 'text', 'overwrite'];
const RECORD_VALUES = [...TRANSCRIBE_VALUES, 'duration', 'mic', 'output-device', 'app', 'audio-out'];
const RECORD_BOOLEANS = [...TRANSCRIBE_BOOLEANS, 'system', 'audio', 'detach'];

const makeLog = opts => msg => { if (!opts.quiet) process.stderr.write(`[scriptorium] ${msg}\n`); };
const printJson = data => process.stdout.write(`${JSON.stringify(data, null, process.stdout.isTTY ? 2 : 0)}\n`);
const openStore = env => new Store(env.dbPath);
const streamer = opts => (opts.stream ? e => process.stdout.write(`${JSON.stringify(e)}\n`) : null);
const withStore = (env, fn) => { const s = openStore(env); try { return fn(s); } finally { s.close(); } };

function stateFiles(env, prefix = 'recording-') {
  if (!env?.runDir || !fs.existsSync(env.runDir)) return [];
  return fs.readdirSync(env.runDir).filter(f => f.startsWith(prefix) && f.endsWith('.json')).map(f => {
    const file = path.join(env.runDir, f);
    try { return { file, ...JSON.parse(fs.readFileSync(file, 'utf8')) }; } catch { return null; }
  }).filter(Boolean);
}

const runningRecordings = env => stateFiles(env).filter(s => alive(s.pid) || (fs.rmSync(s.file, { force: true }), false));
const runningTranscriptions = env => stateFiles(env, 'transcribe-').filter(s => alive(s.pid));
const busyFiles = env => [...runningRecordings(env), ...runningTranscriptions(env)];
const autoThreads = (env, cpus = os.availableParallelism?.() ?? os.cpus().length) =>
  Math.max(2, Math.min(4, Math.floor(cpus / (2 * (runningRecordings(env).length + runningTranscriptions(env).length + 1)))));

function transcriptionOptions(opts, env) {
  if (opts.backend && !['auto', 'cpu', 'gpu'].includes(opts.backend)) throw new UsageError('--backend takes auto, cpu or gpu');
  if (opts.style && !['verbatim', 'clean'].includes(opts.style)) throw new UsageError('--style takes verbatim or clean');
  const check = (name, v, ok, msg) => {
    if (v === undefined) return undefined;
    const n = Number(v);
    if (!ok(n)) throw new UsageError(`--${name} ${msg}`);
    return n;
  };
  const positive = (name, v) => check(name, v, n => Number.isInteger(n) && n >= 1, 'takes a whole number of 1 or more');
  if (opts.format && !FORMATS.includes(opts.format)) throw new UsageError(`--format takes ${FORMATS.join(', ')}`);
  const speakers = positive('speakers', opts.speakers);
  if (opts.diarize === false && speakers > 1) throw new UsageError('--speakers needs speaker separation; drop --no-diarize');
  const lang = opts.lang || DEFAULT_LANGUAGE;
  return {
    language: lang === 'auto' ? undefined : lang, style: opts.style, diarize: opts.diarize ?? speakers !== undefined, prompt: opts.prompt, speakers,
    useGpu: opts.backend !== 'cpu', gpu: opts.gpu, threads: positive('threads', opts.threads) ?? (env ? autoThreads(env) : undefined),
    beam: positive('beam', opts.beam), vadThreshold: check('vad-threshold', opts['vad-threshold'], n => n > 0 && n < 1, 'takes a number between 0 and 1'),
  };
}

function requireModels(env, options) {
  const missing = checkRequired(env, options).filter(r => !r.ok);
  if (missing.length) throw new Error(`Missing ${missing.map(m => `${m.name} (${m.path})`).join(', ')}. Run "scriptorium doctor" to see what is missing.`);
}

function formatFor(opts, outFile) {
  if (opts.format) return opts.format;
  const ext = outFile ? path.extname(outFile).slice(1).toLowerCase() : '';
  return FORMATS.includes(ext) ? ext : 'json';
}

function deliver(result, opts, { stream, title }) {
  const out = opts.out;
  if (out) { fs.mkdirSync(path.dirname(path.resolve(out)), { recursive: true }); fs.writeFileSync(out, render(result.segments, formatFor(opts, out), { title })); }
  const summary = { ...result, ...(out && { saved: path.resolve(out) }) };
  if (stream) { const { segments, ...rest } = summary; return stream({ event: 'done', ...rest, segmentCount: segments.length }); }
  if (opts.format && !out) return process.stdout.write(render(result.segments, opts.format, { title }));
  printJson(summary);
}

module.exports = {
  GLOBAL_VALUES, GLOBAL_BOOLEANS, TRANSCRIBE_VALUES, TRANSCRIBE_BOOLEANS, RECORD_VALUES, RECORD_BOOLEANS,
  DEFAULT_LANGUAGE, makeLog, printJson, openStore, withStore, alive, stateFiles, runningRecordings,
  runningTranscriptions, busyFiles, autoThreads, transcriptionOptions, requireModels, formatFor, deliver, streamer,
};

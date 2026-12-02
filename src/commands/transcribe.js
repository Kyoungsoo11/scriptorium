'use strict';
// `transcribe <file>...`: decodes and transcribes files into notes and "(mm:ss)" .txt transcripts.

const fs = require('node:fs');
const path = require('node:path');
const { UsageError } = require('../store');
const native = require('../native');
const { TranscriptionRun } = require('../transcriber');
const { writeFinished, TranscribeState } = require('../activity');
const { outputDir, textPathFor, checkNames } = require('../output');
const { makeLog, openStore, transcriptionOptions, requireModels, deliver, streamer, busyFiles } = require('./common');

function transcribeTargets(env, opts, files) {
  const dir = outputDir(opts), running = busyFiles(env), seen = new Set();
  const targets = files.map(file => {
    const abs = path.resolve(file);
    if (!fs.existsSync(abs)) throw new UsageError(`No such file: ${file}`);
    const st = fs.statSync(abs);
    if (st.isFile() && st.size === 0) throw new UsageError(`Empty file (0 bytes): ${file}`);
    const title = opts.title || path.parse(abs).name;
    return { abs, title, txt: opts.text === false ? null : textPathFor(dir, title) };
  });
  for (const t of targets) {
    if (!t.txt) continue;
    const key = t.txt.toLowerCase();
    if (seen.has(key)) throw new UsageError(`Two files would both be saved as ${path.basename(t.txt)}; transcribe them separately with --title`);
    seen.add(key);
    checkNames({ base: t.txt.replace(/\.txt$/i, ''), wav: null, txt: t.txt }, running, { overwrite: opts.overwrite });
  }
  return targets;
}

async function cmdTranscribe(env, opts, files) {
  if (!files.length) throw new UsageError('transcribe needs at least one file');
  if (opts.out && files.length > 1) throw new UsageError('--out takes one input file; run once per file');
  if (opts.title && files.length > 1) throw new UsageError('--title takes one input file; run once per file');
  const log = makeLog(opts), options = transcriptionOptions(opts, env), targets = transcribeTargets(env, opts, files);
  requireModels(env, options);
  const store = opts.save === false ? null : openStore(env), stream = streamer(opts), results = [];
  const activity = new TranscribeState(env, { count: files.length, files: targets.map(t => t.abs) });
  let current = null, currentRun = null, ac = null, interrupted = false;
  const interruptErr = () => Object.assign(new Error('interrupted'), { name: 'AbortError', exitCode: 130 });
  const onSignal = () => {
    if (interrupted) {
      try { currentRun?.save(false, { syncSearch: true }); } catch {}
      activity.close();
      if (current) writeFinished(env, { kind: 'transcribe', ...current, ok: false, noteId: currentRun?.note?.id ?? null, error: 'interrupted' });
      process.exit(130);
    }
    interrupted = true;
    const err = interruptErr();
    ac?.abort(err); currentRun?.abort?.(err);
  };
  const signals = ['SIGINT', 'SIGTERM', 'SIGBREAK'];
  signals.forEach(s => process.on(s, onSignal));
  try {
    for (const [index, { abs, title, txt }] of targets.entries()) {
      if (interrupted) throw interruptErr();
      current = { id: `${process.pid}-${index}`, title };
      if (txt) { fs.mkdirSync(path.dirname(txt), { recursive: true }); fs.writeFileSync(txt, ''); }
      const loadAudio = async () => {
        let out = new Float32Array(run.fedSamples), off = 0;
        await native.decodeFile(env, abs, {
          signal: ac.signal,
          onChunk: chunk => {
            if (off + chunk.length > out.length) {
              const next = new Float32Array(Math.max(off + chunk.length, out.length * 2));
              next.set(out.subarray(0, off));
              out = next;
            }
            out.set(chunk, off);
            off += chunk.length;
          },
        });
        return off === out.length ? out : out.subarray(0, off);
      };
      const run = new TranscriptionRun({ env, store, note: { title, type: 'file', sourcePath: abs }, options, log, onEvent: stream || undefined, textPath: txt, loadAudio });
      currentRun = run; ac = new AbortController();
      const started = Date.now();
      let total = null;
      const tick = () => activity.update({ totalSeconds: total, doneSeconds: Math.round(Math.min(run.transcribedSeconds, total ?? Infinity)) });
      activity.update({ index, title, file: abs, textPath: txt, phase: 'transcribing', totalSeconds: null, doneSeconds: 0 });
      const progress = setInterval(() => {
        const sec = run.transcribedSeconds;
        log(`  transcribed ${Math.round(sec)} s${total ? ` / ${Math.round(total)} s (${Math.round((sec / total) * 100)}%)` : ''}`);
      }, 15000);
      const ticker = setInterval(tick, 2000);
      try {
        await run.start();
        if (interrupted) throw interruptErr();
        await native.decodeFile(env, abs, {
          signal: ac.signal,
          onInfo: info => { total = info.duration > 0 ? info.duration : null; log(`transcribing ${path.basename(abs)}${total ? ` (${Math.round(total)} s)` : ''} on ${run.backend}, ${options.threads ?? 'default'} threads`); tick(); },
          onChunk: chunk => run.feed(chunk),
        });
        if (interrupted) throw interruptErr();
        clearInterval(ticker); activity.update({ phase: 'finishing' });
        const result = await run.finish();
        clearInterval(progress);
        if (txt) run.attachFile('text', txt, { format: 'timed' });
        Object.assign(result, { sourcePath: abs, textPath: txt, elapsedSeconds: Math.round((Date.now() - started) / 100) / 10 });
        log(`done: ${result.segments.length} segments, ${result.speakers.length} speakers, ${result.elapsedSeconds} s`);
        deliver(result, opts, { stream, title });
        writeFinished(env, { kind: 'transcribe', ...current, ok: true, noteId: result.noteId, textPath: txt });
        current = currentRun = ac = null;
        results.push(result);
      } catch (err) {
        clearInterval(progress); clearInterval(ticker);
        const finalErr = interrupted ? interruptErr() : err;
        if (txt && run.segments.length && run.note) run.attachFile('text', txt, { format: 'timed' });
        writeFinished(env, { kind: 'transcribe', ...current, ok: false, noteId: run.note?.id ?? null, error: finalErr.message });
        current = currentRun = ac = null;
        throw await run.fail(finalErr);
      }
    }
  } finally { signals.forEach(s => process.off(s, onSignal)); activity.close(); store?.close(); }
  return results;
}

module.exports = { cmdTranscribe, transcribeTargets };

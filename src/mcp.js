'use strict';
// `scriptorium mcp`: newline-delimited JSON-RPC 2.0 MCP server over stdio.

const fs = require('node:fs');
const path = require('node:path');
const crypto = require('node:crypto');
const readline = require('node:readline');
const { spawn } = require('node:child_process');

const { resolveEnv } = require('./env');
const { alive } = require('./activity');
const { listDevices, listApps } = require('./native');
const notes = require('./commands/notes');
const { DEFAULT_LANGUAGE } = require('./commands/common');
const { setPaused, stopRecordings, recordingStatus } = require('./commands/record');

const VERSION = require('../package.json').version;
const CLI = path.join(__dirname, '..', 'bin', 'scriptorium.js');
const DEFAULT_TEXT_LIMIT = 40000, STOP_WAIT_S = 50;

const INSTRUCTIONS =
  'Scriptorium transcribes lectures/meetings offline on Windows using Cohere Transcribe 2 Nano. Use scriptorium_transcribe_file + scriptorium_get_job (~0.06x CPU time; longer with diarize), ' +
  'scriptorium_start_recording / scriptorium_control_recording for live capture (mic + system audio; mic "none" = system only; app = one program). ' +
  'Files go to Documents\\Scriptorium (<title>.wav/.txt). Defaults: language "ko" (14 languages or "auto"), style "verbatim" (or "clean" to drop fillers), diarize false (enable only for multiple speakers). Paginate long transcripts with offset/maxChars.';

const str = (description, extra = {}) => ({ type: 'string', description, ...extra });
const int = (description, extra = {}) => ({ type: 'integer', description, ...extra });
const bool = description => ({ type: 'boolean', description });
const tool = (name, title, description, properties, required, annotations) => ({
  name, title, description, inputSchema: { type: 'object', properties, ...(required?.length && { required }) }, annotations,
});

const FMT = ['md', 'timed', 'txt', 'srt', 'vtt', 'json'];
const RO = { readOnlyHint: true }, RW = { readOnlyHint: false, destructiveHint: false }, IDEM = { ...RW, idempotentHint: true };
const TRANSCRIBE_PROPS = {
  language: str('Spoken language code (default "ko"; 14 languages or "auto").', { default: DEFAULT_LANGUAGE }),
  style: str('Transcript style: "verbatim" (default, keeps fillers) or "clean" (removes fillers and repetitions).', { enum: ['verbatim', 'clean'] }),
  diarize: bool('Separate speakers at end (default false; multi-speaker only).'),
  speakers: int('Known speaker count; turns diarize on.', { minimum: 1 }),
  title: str('Title and .wav/.txt file name.'),
  overwrite: bool('Replace existing files with this name (default false).'),
  prompt: str('Optional vocabulary hint (used only with custom Whisper models; ignored by Transcribe 2 Nano).'),
};

const TOOLS = [
  tool('scriptorium_transcribe_file', 'Transcribe an audio or video file', 'Starts transcribing a local audio/video file and returns jobId; poll scriptorium_get_job for progress and result.',
    { path: str('Absolute local file path.'), ...TRANSCRIBE_PROPS }, ['path'], { ...RW, openWorldHint: false }),
  tool('scriptorium_get_job', 'Check a transcription job', 'Returns status ("running", "done", "failed") for a jobId, or lists recent jobs when omitted.',
    { jobId: str('Job id from scriptorium_transcribe_file.') }, null, RO),
  tool('scriptorium_start_recording', 'Start recording and transcribing', 'Starts background live recording and transcription; returns noteId. Relay microphoneMuted or warnings immediately.',
    {
      mic: str('"default", "none" for system audio only, or input device id from scriptorium_list_devices.'),
      systemAudio: bool('Also capture computer playback audio (default true).'),
      outputDevice: str('"default" or output device id (output: true) from scriptorium_list_devices. Incompatible with systemAudio false.'),
      app: str('Record only this running program (exe name or pid from scriptorium_list_devices). Incompatible with systemAudio false.'),
      duration: str('Auto-stop after recorded time, e.g. "50m", "1h30m".'),
      ...TRANSCRIBE_PROPS,
    }, null, { ...RW, openWorldHint: false }),
  tool('scriptorium_control_recording', 'Pause, resume or stop a recording', `Pause/resume excludes paused time; "stop" ends recording and waits up to ${STOP_WAIT_S} s for transcript.`,
    { action: str('"pause", "resume" or "stop".', { enum: ['pause', 'resume', 'stop'] }), noteId: str('Target recording id (optional if only one runs).') }, ['action'], RW),
  tool('scriptorium_list_recordings', 'Running recordings', 'Lists active recordings with elapsed/recorded time and audio warnings (microphoneMuted, microphoneSilent).', {}, null, RO),
  tool('scriptorium_list_notes', 'List or search notes', 'Lists notes newest first; optional search matches titles and transcript text.',
    { search: str('Words to find in titles or transcripts.'), limit: int('Maximum notes (default 50).', { minimum: 1, maximum: 500 }) }, null, RO),
  tool('scriptorium_get_transcript', 'Read a transcript', 'Reads a note transcript in pages; pass returned nextOffset to continue.',
    { noteId: str('Note id.'), format: str('Output format (default "md").', { enum: FMT }), offset: int('Character offset (default 0).', { minimum: 0 }), maxChars: int(`Chars per page (default ${DEFAULT_TEXT_LIMIT}).`, { minimum: 1000, maximum: 200000 }) },
    ['noteId'], RO),
  tool('scriptorium_export_transcript', 'Save a transcript to a file', 'Writes a note transcript to a local file (srt, vtt, txt, md, timed, or json).',
    { noteId: str('Note id.'), path: str('Absolute output file path.'), format: str('Output format.', { enum: FMT }) }, ['noteId', 'path'], { readOnlyHint: false, destructiveHint: true }),
  tool('scriptorium_rename_speaker', 'Name a speaker', 'Assigns a display name to a speaker label (e.g. SPEAKER_00) and rewrites its .txt file.',
    { noteId: str('Note id.'), speaker: str('Speaker label.'), name: str('Display name.') }, ['noteId', 'speaker', 'name'], IDEM),
  tool('scriptorium_rename_note', 'Rename a note', 'Updates the title of an existing Scriptorium note.',
    { noteId: str('Note id.'), title: str('New title.') }, ['noteId', 'title'], IDEM),
  tool('scriptorium_list_devices', 'Audio devices', 'Lists microphones (with muted), output devices (for outputDevice), and active audio apps (with per-device sessions).', {}, null, RO),
];

class ToolError extends Error {}
const present = v => v !== undefined && v !== null && v !== '';
const pairArgs = pairs => pairs.flatMap(([k, v]) => (present(v) ? [k, String(v)] : []));
const envArgs = env => (env ? pairArgs([['--data-dir', env.dataDir], ['--models-dir', env.modelsDir], ['--model', env.asrModel || env.whisperModel], ['--native', env.nativeDir]]) : []);
const transcribeArgs = a => [
  ...pairArgs([['--lang', a.language], ['--style', a.style], ['--speakers', a.speakers], ['--title', a.title], ['--prompt', a.prompt]]),
  ...(a.diarize === true ? ['--diarize'] : a.diarize === false ? ['--no-diarize'] : []),
  ...(a.overwrite === true ? ['--overwrite'] : []),
];
const recordArgs = a => [
  'record', '--detach', ...transcribeArgs(a),
  ...pairArgs([['--mic', a.mic], ['--output-device', a.outputDevice], ['--app', a.app], ['--duration', a.duration]]),
  ...(a.systemAudio === false ? ['--no-system'] : []),
];

const direct = async fn => { try { return await fn(); } catch (e) { throw new ToolError(e.message); } };
const need = (a, ...keys) => { for (const k of keys) if (!present(a[k])) throw new ToolError(`${k} is required`); };

function cliJson(args, { env, timeoutMs = 120000 } = {}) {
  return new Promise((resolve, reject) => {
    const p = spawn(process.execPath, [CLI, ...args, ...envArgs(env), '--quiet'], { windowsHide: true });
    let stdout = '', stderr = '';
    p.stdout.setEncoding('utf8').on('data', d => (stdout += d));
    p.stderr.setEncoding('utf8').on('data', d => (stderr += d));
    const timer = setTimeout(() => p.kill(), timeoutMs);
    p.on('error', reject);
    p.on('close', code => {
      clearTimeout(timer);
      if (code === 0) { try { return resolve(JSON.parse(stdout)); } catch (e) { return reject(e); } }
      const line = stderr.split('\n').map(l => l.trim()).find(l => l.startsWith('scriptorium:'));
      reject(new ToolError(line ? line.replace(/^scriptorium:\s*/, '') : stderr.trim() || `exit ${code}`));
    });
  });
}

function jobsDir(env) { const d = path.join(env.runDir, 'jobs'); fs.mkdirSync(d, { recursive: true }); return d; }

function startJob(env, a) {
  need(a, 'path');
  const file = path.resolve(String(a.path));
  if (!fs.existsSync(file)) throw new ToolError(`No such file: ${file}`);
  const id = crypto.randomBytes(6).toString('hex'), dir = jobsDir(env);
  const out = fs.openSync(path.join(dir, `${id}.out`), 'w'), log = fs.openSync(path.join(dir, `${id}.log`), 'w');
  const child = spawn(process.execPath, [CLI, 'transcribe', file, ...envArgs(env), ...transcribeArgs(a)], { detached: true, stdio: ['ignore', out, log], windowsHide: true });
  child.unref(); fs.closeSync(out); fs.closeSync(log);
  const job = { jobId: id, pid: child.pid, file, startedAt: new Date().toISOString() };
  fs.writeFileSync(path.join(dir, `${id}.json`), JSON.stringify(job));
  return { ...job, status: 'running', hint: 'Check with scriptorium_get_job; expect about 0.06x the audio length on CPU (longer with speaker separation).' };
}

function readJob(env, id) {
  const dir = jobsDir(env);
  if (!/^[0-9a-f]{12}$/.test(String(id))) throw new ToolError(`Unknown job ${id}`);
  const metaFile = path.join(dir, `${id}.json`);
  if (!fs.existsSync(metaFile)) throw new ToolError(`Unknown job ${id} (finished jobs may have been cleaned up; the transcript is in scriptorium_list_notes)`);
  const job = JSON.parse(fs.readFileSync(metaFile, 'utf8'));
  const read = ext => { try { return fs.readFileSync(path.join(dir, `${id}.${ext}`), 'utf8'); } catch { return ''; } };
  const out = read('out').trim(), log = read('log');
  if (out) try { const { segments, ...result } = JSON.parse(out); return { ...job, status: 'done', result: { ...result, segmentCount: segments?.length ?? 0 } }; } catch {}
  const elapsedSeconds = Math.round((Date.now() - Date.parse(job.startedAt)) / 1000);
  if (alive(job.pid)) {
    const total = /transcribing .* \((\d+) s\)/.exec(log)?.[1], done = [...log.matchAll(/transcribed (\d+) s/g)].pop()?.[1];
    return {
      ...job, status: 'running', stage: /separating speakers/.test(log) ? 'separating speakers' : total ? 'transcribing' : 'starting', elapsedSeconds,
      progress: total ? { transcribedSeconds: Number(done || 0), totalSeconds: Number(total), percent: Math.round((100 * Number(done || 0)) / Number(total)) } : null,
    };
  }
  const err = log.split('\n').map(l => l.trim()).filter(l => l.startsWith('scriptorium:')).pop();
  return { ...job, status: 'failed', elapsedSeconds, error: err ? err.replace(/^scriptorium:\s*/, '') : 'The job stopped without a result.' };
}

const HANDLERS = {
  scriptorium_transcribe_file: startJob,
  scriptorium_get_job: (env, a) => a.jobId ? readJob(env, a.jobId) : {
    jobs: fs.readdirSync(jobsDir(env)).filter(f => f.endsWith('.json'))
      .map(f => { try { const j = readJob(env, f.slice(0, -5)); return { jobId: j.jobId, file: j.file, status: j.status, startedAt: j.startedAt, noteId: j.result?.noteId ?? null }; } catch { return null; } })
      .filter(Boolean).sort((a, b) => b.startedAt.localeCompare(a.startedAt)).slice(0, 20),
  },
  scriptorium_start_recording: (env, a) => cliJson(recordArgs(a), { env }),
  scriptorium_control_recording: async (env, a) => {
    need(a, 'action');
    const target = { id: a.noteId ? String(a.noteId) : undefined };
    if (a.action === 'pause' || a.action === 'resume') return direct(() => setPaused(env, target, a.action === 'pause'));
    if (a.action !== 'stop') throw new ToolError('action must be "pause", "resume" or "stop"');
    const r = await direct(() => stopRecordings(env, target, STOP_WAIT_S * 1000));
    return r.pending.length ? { status: 'finishing', message: 'Recording stopped; the transcript is still being finished. Check again in a minute.' } : r.done.length === 1 ? r.done[0] : r.done;
  },
  scriptorium_list_recordings: recordingStatus,
  scriptorium_list_notes: (env, a) => direct(() => notes.listNotes(env, { search: a.search, limit: a.limit })),
  scriptorium_get_transcript: async (env, a) => {
    need(a, 'noteId');
    const { view, text: all } = await direct(() => notes.transcriptText(env, String(a.noteId), a.format || 'md'));
    const offset = Math.max(0, Number(a.offset) || 0), limit = Math.max(1000, Number(a.maxChars) || DEFAULT_TEXT_LIMIT);
    return {
      __text: all.slice(offset, offset + limit),
      meta: {
        noteId: view.note.id, title: view.note.title, status: view.note.status, segments: view.segments.length, speakerNames: view.speakerNames,
        files: view.files.map(f => ({ type: f.type, path: f.path })), totalChars: all.length, offset, nextOffset: offset + limit < all.length ? offset + limit : null,
      },
    };
  },
  scriptorium_export_transcript: (env, a) => (need(a, 'noteId', 'path'), direct(() => notes.exportNote(env, String(a.noteId), path.resolve(String(a.path)), a.format))),
  scriptorium_rename_speaker: (env, a) => (need(a, 'noteId', 'speaker', 'name'), direct(() => notes.renameSpeaker(env, String(a.noteId), String(a.speaker), String(a.name)))),
  scriptorium_rename_note: (env, a) => (need(a, 'noteId', 'title'), direct(() => notes.renameNote(env, String(a.noteId), String(a.title)))),
  scriptorium_list_devices: env => direct(() => { let apps; try { apps = listApps(env); } catch (e) { apps = { error: e.message }; } return { audio: listDevices(env), apps }; }),
};

async function callTool(env, name, a = {}) {
  if (!Object.hasOwn(HANDLERS, name)) throw new ToolError(`Unknown tool ${name}`);
  return HANDLERS[name](env, a);
}

async function handle(env, { method, params }) {
  if (method === 'initialize') return { protocolVersion: params?.protocolVersion || '2025-06-18', capabilities: { tools: {} }, serverInfo: { name: 'scriptorium', title: 'Scriptorium', version: VERSION }, instructions: INSTRUCTIONS };
  if (method === 'ping') return {};
  if (method === 'tools/list') return { tools: TOOLS };
  if (method === 'tools/call') {
    try {
      const r = await callTool(env, params?.name, params?.arguments || {});
      return { content: r && typeof r === 'object' && '__text' in r ? [{ type: 'text', text: JSON.stringify(r.meta) }, { type: 'text', text: r.__text }] : [{ type: 'text', text: JSON.stringify(r, null, 2) }] };
    } catch (err) { return { content: [{ type: 'text', text: err.message }], isError: true }; }
  }
  throw Object.assign(new Error(`Method not found: ${method}`), { code: -32601 });
}

function serve(opts = {}) {
  const env = resolveEnv(opts), send = m => process.stdout.write(`${JSON.stringify({ jsonrpc: '2.0', ...m })}\n`);
  const rl = readline.createInterface({ input: process.stdin });
  rl.on('line', line => {
    if (!line.trim()) return;
    let msg;
    try { msg = JSON.parse(line); } catch { return send({ id: null, error: { code: -32700, message: 'Parse error' } }); }
    if (msg.id !== undefined && msg.id !== null) handle(env, msg).then(result => send({ id: msg.id, result }), err => send({ id: msg.id, error: { code: err.code || -32603, message: err.message } }));
  });
  return new Promise(resolve => rl.on('close', resolve));
}

module.exports = { serve, TOOLS, callTool, readJob, transcribeArgs, recordArgs, envArgs };

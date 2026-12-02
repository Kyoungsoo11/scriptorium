'use strict';
// Output folder, safe Windows filenames, and collision checks for recordings/transcripts.

const fs = require('node:fs');
const os = require('node:os');
const path = require('node:path');
const childProcess = require('node:child_process');
const { resolveEnv } = require('./env');
const { UsageError } = require('./store');

const NAME_TAKEN_EXIT = 3;
const RESERVED = /^(con|prn|aux|nul|com[0-9¹²³]|lpt[0-9¹²³])$/i;
const PS_DOCS =
  "[Console]::OutputEncoding=[System.Text.UTF8Encoding]::new($false);" +
  "$v=[Microsoft.Win32.Registry]::GetValue('HKEY_CURRENT_USER\\Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\User Shell Folders','Personal','');" +
  "if(-not $v){$v=[Environment]::GetFolderPath('MyDocuments')};if($v){[Console]::Out.Write([Environment]::ExpandEnvironmentVariables([string]$v))}";

class NameTakenError extends UsageError {
  constructor(base, taken, { recording = false } = {}) {
    super(`"${path.basename(base)}" already exists in ${path.dirname(base)} (${taken.join(', ')}); ${recording ? 'a running recording uses it: choose another --title' : 'choose another --title or pass --overwrite'}`);
    this.exitCode = NAME_TAKEN_EXIT;
    this.taken = taken;
  }
}

function documentsDir(opts = {}) {
  const accept = raw => {
    const dir = String(raw || '').trim().replace(/%([^%]+)%/g, (a, k) => process.env[k] ?? a);
    return dir && path.isAbsolute(dir) ? dir : null;
  };
  if (process.platform === 'win32') {
    const execOpts = { encoding: 'utf8', windowsHide: true, stdio: ['ignore', 'pipe', 'ignore'] };
    const core = opts.coreExe !== undefined ? opts.coreExe : resolveEnv(opts).coreExe;
    const tries = [core && fs.existsSync(core) && [core, ['documents-dir']], ['powershell.exe', ['-NoProfile', '-NonInteractive', '-Command', PS_DOCS]]].filter(Boolean);
    for (const [cmd, args] of tries) {
      try { const dir = accept(childProcess.execFileSync(cmd, args, execOpts)); if (dir) return dir; } catch {}
    }
  }
  return path.join(os.homedir(), 'Documents');
}

const outputDir = (opts = {}) => path.resolve(opts['output-dir'] || process.env.SCRIPTORIUM_OUTPUT || path.join(documentsDir(opts), 'Scriptorium'));

function safeFileName(title) {
  const name = [...String(title ?? '').replace(/[\u0000-\u001f\u007f]/g, '').replace(/[<>:"/\\|?*]/g, '_').replace(/\s+/g, ' ').trim()]
    .slice(0, 120).join('').replace(/[. ]+$/, '') || 'Recording';
  return RESERVED.test(name.split('.')[0]) ? `_${name}` : name;
}

function defaultTitle(d = new Date()) {
  const p = n => String(n).padStart(2, '0');
  return `${d.getFullYear()}-${p(d.getMonth() + 1)}-${p(d.getDate())} ${p(d.getHours())}-${p(d.getMinutes())}`;
}

function recordingPaths({ dir, title, audioOut = null, audio = true }) {
  const base = audioOut ? path.resolve(audioOut).replace(/\.wav$/i, '') : path.join(dir, safeFileName(title));
  return { base, wav: audio ? (audioOut ? path.resolve(audioOut) : `${base}.wav`) : null, txt: `${base}.txt` };
}

const textPathFor = (dir, title) => path.join(dir, `${safeFileName(title)}.txt`);
const samePath = (a, b) => path.resolve(a).toLowerCase() === path.resolve(b).toLowerCase();

function scanNames(paths, running = []) {
  const taken = [];
  let recording = false;
  for (const file of [paths.wav, paths.txt].filter(Boolean)) {
    if (running.some(r => [r.audioPath, r.textPath].some(p => p && samePath(p, file)))) { taken.push(`${path.basename(file)} (being recorded now)`); recording = true; }
    else if (fs.existsSync(file)) taken.push(path.basename(file));
  }
  return { taken, recording };
}

const takenNames = (paths, running) => scanNames(paths, running).taken;
function checkNames(paths, running, { overwrite = false } = {}) {
  const { taken, recording } = scanNames(paths, running);
  if (taken.length && (!overwrite || recording)) throw new NameTakenError(paths.base, taken, { recording });
}
const isOwnFile = (file, dirs) => dirs.some(d => path.resolve(file).toLowerCase().startsWith(path.resolve(d).toLowerCase() + path.sep));

module.exports = { NAME_TAKEN_EXIT, NameTakenError, documentsDir, outputDir, safeFileName, defaultTitle, recordingPaths, textPathFor, takenNames, checkNames, isOwnFile };

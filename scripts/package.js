#!/usr/bin/env node
'use strict';
// Builds dist/scriptorium-<ver>-win-x64, .zip, .mcpb, and optional Inno Setup installer.

const fs = require('node:fs');
const path = require('node:path');
const { spawnSync } = require('node:child_process');

const ROOT = path.resolve(__dirname, '..');
const pkg = require(path.join(ROOT, 'package.json'));
const verCheck = require('./sync-version').syncVersions({ root: ROOT, check: true });
if (verCheck.changed.length) { console.error(`Version mismatch (${verCheck.version}): ${verCheck.changed.join(', ')}. Run "npm run version:sync".`); process.exit(1); }

const args = process.argv.slice(2);
const build = args.includes('--build') ? args[args.indexOf('--build') + 1] : 'cpu';
const name = `scriptorium-${pkg.version}-win-x64${build === 'vulkan' ? '-gpu' : ''}`;
const OUT = path.join(ROOT, 'dist', name), nativeSrc = path.join(ROOT, 'build', `whisper-${build}`, 'bin');

const need = f => (fs.existsSync(f) ? f : (console.error(`missing: ${f}`), process.exit(1)));
const copy = (s, d) => { fs.mkdirSync(path.dirname(d), { recursive: true }); fs.copyFileSync(s, d); };
const copyDir = (s, d) => fs.cpSync(s, d, { recursive: true });
const run = (exe, a) => { const r = spawnSync(exe, a, { stdio: 'inherit' }); if (r.status !== 0) process.exit(r.status ?? 1); };

fs.rmSync(OUT, { recursive: true, force: true });
fs.mkdirSync(OUT, { recursive: true });

for (const d of ['src', 'bin']) copyDir(path.join(ROOT, d), path.join(OUT, 'app', d));
fs.writeFileSync(path.join(OUT, 'app', 'package.json'), `${JSON.stringify({ ...pkg, scripts: undefined, devDependencies: undefined }, null, 2)}\n`);
for (const m of ['sherpa-onnx-node', 'sherpa-onnx-win-x64']) copyDir(need(path.join(ROOT, 'node_modules', m)), path.join(OUT, 'app', 'node_modules', m));
copy(process.execPath, path.join(OUT, 'runtime', 'node.exe'));
copy(need(path.join(ROOT, 'build', 'app', 'Scriptorium.exe')), path.join(OUT, 'Scriptorium.exe'));

need(path.join(nativeSrc, 'scriptorium-core.exe'));
for (const f of fs.readdirSync(nativeSrc)) if (f === 'scriptorium-core.exe' || /^(whisper|ggml.*)\.dll$/i.test(f)) copy(path.join(nativeSrc, f), path.join(OUT, 'native', f));

const vswhere = path.join(process.env['ProgramFiles(x86)'] || 'C:\\Program Files (x86)', 'Microsoft Visual Studio', 'Installer', 'vswhere.exe');
const vsOut = fs.existsSync(vswhere) ? spawnSync(vswhere, ['-latest', '-products', '*', '-requires', 'Microsoft.VisualStudio.Component.VC.Tools.x86.x64', '-property', 'installationPath'], { encoding: 'utf8', windowsHide: true }) : null;
const vsPath = vsOut?.status === 0 && vsOut.stdout.trim() && fs.existsSync(vsOut.stdout.trim()) ? vsOut.stdout.trim() : 'C:\\Program Files (x86)\\Microsoft Visual Studio\\2022\\BuildTools';
const redistRoot = path.join(vsPath, 'VC', 'Redist', 'MSVC');
const redistVer = fs.readdirSync(need(redistRoot)).filter(v => /^\d+\.\d+\.\d+$/.test(v) && fs.existsSync(path.join(redistRoot, v, 'x64', 'Microsoft.VC143.CRT'))).sort((a, b) => a.localeCompare(b, undefined, { numeric: true })).pop();
for (const [dest, dirs] of [
  [path.join(OUT, 'native'), ['Microsoft.VC143.CRT']],
  [path.join(OUT, 'app', 'node_modules', 'sherpa-onnx-win-x64'), ['Microsoft.VC143.CRT', 'Microsoft.VC143.OpenMP']],
]) {
  for (const d of dirs) for (const f of fs.readdirSync(need(path.join(redistRoot, redistVer, 'x64', d)))) copy(path.join(redistRoot, redistVer, 'x64', d, f), path.join(dest, f));
}
console.log(`VC++ runtime ${redistVer} bundled`);

const { MODEL_FILES, WHISPER_FAST_MODEL } = require(path.join(ROOT, 'src', 'env.js'));
const fastWhisper = path.join(ROOT, 'models', WHISPER_FAST_MODEL);
for (const [key, f] of Object.entries(MODEL_FILES)) {
  const src = key === 'whisper' && fs.existsSync(fastWhisper) ? fastWhisper : need(path.join(ROOT, 'models', f));
  copy(src, path.join(OUT, 'models', path.basename(src)));
}
fs.writeFileSync(path.join(OUT, 'scriptorium.cmd'), '@echo off\r\n"%~dp0runtime\\node.exe" "%~dp0app\\bin\\scriptorium.js" %*\r\n');
for (const f of ['README.md', 'LICENSE']) copy(path.join(ROOT, f), path.join(OUT, f));
const L = path.join(OUT, 'LICENSES');
copy(need(path.join(ROOT, 'vendor', 'whisper.cpp', 'LICENSE')), path.join(L, 'whisper.cpp-ggml-MIT.txt'));
copyDir(path.join(ROOT, 'licenses'), L);
copy(path.join(ROOT, 'THIRD_PARTY_NOTICES.md'), path.join(L, 'THIRD_PARTY_NOTICES.md'));

const { TOOLS } = require(path.join(ROOT, 'src', 'mcp.js'));
const repo = 'https://github.com/Kyoungsoo11/scriptorium';
const manifest = {
  manifest_version: '0.3', name: 'scriptorium', display_name: 'Scriptorium', version: pkg.version,
  description: 'Offline lecture and meeting transcription: audio/video files and live recording, with optional speaker separation.',
  long_description: 'Transcribes audio/video files and live recordings locally with whisper.cpp, optional speaker separation, searchable notes, and subtitle/Markdown export. Fully offline.',
  author: { name: 'Kim Kyoungsoo', url: 'https://github.com/Kyoungsoo11' }, repository: { type: 'git', url: repo },
  homepage: repo, documentation: `${repo}#readme`, license: 'MIT',
  keywords: ['transcription', 'speech-to-text', 'whisper', 'lecture', 'meeting', 'subtitles', 'offline'],
  server: { type: 'binary', entry_point: 'runtime/node.exe', mcp_config: { command: '${__dirname}/runtime/node.exe', args: ['${__dirname}/app/bin/scriptorium.js', 'mcp'] } },
  tools: TOOLS.map(t => ({ name: t.name, description: t.description })), compatibility: { platforms: ['win32'] },
};
fs.writeFileSync(path.join(OUT, 'manifest.json'), `${JSON.stringify(manifest, null, 2)}\n`);

const dirSize = d => fs.readdirSync(d, { withFileTypes: true }).reduce((s, e) => s + (e.isDirectory() ? dirSize(path.join(d, e.name)) : fs.statSync(path.join(d, e.name)).size), 0);
console.log(`folder: ${OUT} (${(dirSize(OUT) / 1e6).toFixed(0)} MB)`);

if (!args.includes('--no-zip')) {
  const tar = path.join(process.env.SystemRoot || 'C:\\Windows', 'System32', 'tar.exe');
  for (const [p, a] of [[`${OUT}.zip`, ['-a', '-c', '-f', `${OUT}.zip`, '-C', path.dirname(OUT), name]], [path.join(ROOT, 'dist', `scriptorium-${pkg.version}.mcpb`), ['--format', 'zip', '-c', '-f', path.join(ROOT, 'dist', `scriptorium-${pkg.version}.mcpb`), '-C', OUT, ...fs.readdirSync(OUT)]]]) {
    fs.rmSync(p, { force: true }); run(tar, a);
    console.log(`${path.extname(p).slice(1)}: ${p} (${(fs.statSync(p).size / 1e6).toFixed(0)} MB)`);
  }
}

if (args.includes('--installer')) {
  const iscc = [process.env.ISCC, path.join(process.env.LOCALAPPDATA || '', 'Programs', 'Inno Setup 6', 'ISCC.exe'), 'C:\\Program Files (x86)\\Inno Setup 6\\ISCC.exe', 'C:\\Program Files\\Inno Setup 6\\ISCC.exe'].find(f => f && fs.existsSync(f));
  if (!iscc) { console.error('Inno Setup 6 not found (set ISCC to ISCC.exe)'); process.exit(1); }
  run(iscc, ['/Qp', `/DAppVersion=${pkg.version}`, `/DSourceDir=${OUT}`, `/DOutputDir=${path.join(ROOT, 'dist')}`, path.join(ROOT, 'installer', 'scriptorium.iss')]);
  const setup = path.join(ROOT, 'dist', `scriptorium-${pkg.version}-setup.exe`);
  console.log(`installer: ${setup} (${(fs.statSync(setup).size / 1e6).toFixed(0)} MB)`);
}

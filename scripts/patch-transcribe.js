'use strict';
// Applies idempotent memory-reduction patch to vendor/transcribe.cpp before CMake build:
// - ggml-backend.cpp: cap ggml_sched_max_splits to 8 when n_backends == 1
//   (with cohere_v2's 32768-node scheduler this saves ~780 MiB of private virtual commit).

const fs = require('node:fs');
const path = require('node:path');

const ROOT = path.resolve(__dirname, '..');
const MARKER_GGML = '/* scriptorium:single-backend-splits */';

function patchFile(relPath, marker, apply) {
  const file = path.join(ROOT, relPath);
  if (!fs.existsSync(file)) throw new Error(`Missing ${file}`);
  const src = fs.readFileSync(file, 'utf8');
  if (src.includes(marker)) {
    console.log(`[patch-transcribe] already applied: ${relPath}`);
    return;
  }
  const next = apply(src);
  if (next === src) throw new Error(`[patch-transcribe] no changes made to ${relPath}`);
  fs.writeFileSync(file, next, 'utf8');
  console.log(`[patch-transcribe] patched: ${relPath}`);
}

function replaceExact(src, target, replacement, label) {
  const crlf = src.includes('\r\n');
  const norm = s => (crlf ? s.replace(/\r?\n/g, '\r\n') : s.replace(/\r?\n/g, '\n'));
  const t = norm(target), r = norm(replacement);
  const first = src.indexOf(t);
  if (first === -1) throw new Error(`[patch-transcribe] target not found for ${label}`);
  if (src.lastIndexOf(t) !== first) throw new Error(`[patch-transcribe] ambiguous target for ${label}`);
  return src.replace(t, () => r);
}

patchFile(path.join('vendor', 'transcribe.cpp', 'ggml', 'src', 'ggml-backend.cpp'), MARKER_GGML, src =>
  replaceExact(
    src,
    '    const size_t ggml_sched_max_splits = graph_size; // at most there is one split for each node in the graph',
    `    const size_t ggml_sched_max_splits = (n_backends == 1) ? 8 : graph_size; ${MARKER_GGML}`,
    'ggml_sched_max_splits',
  ),
);

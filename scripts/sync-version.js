#!/usr/bin/env node
'use strict';
// Keeps native .rc files and app manifest version aligned with package.json.

const fs = require('node:fs');
const path = require('node:path');
const ROOT = path.resolve(__dirname, '..');

function parseSemver(version) {
  const m = /^(\d+)\.(\d+)\.(\d+)(?:-.+)?$/.exec(String(version).trim());
  if (!m) throw new Error(`Invalid semver version: "${version}"`);
  return { major: +m[1], minor: +m[2], patch: +m[3], text: `${m[1]}.${m[2]}.${m[3]}` };
}

const updateRc = (c, v) => c
  .replace(/^((?:FILE|PRODUCT)VERSION\s+)\d+,\d+,\d+,\d+/gm, `$1${v.major},${v.minor},${v.patch},0`)
  .replace(/(VALUE\s+"(?:File|Product)Version",\s*")[^"]+(")/g, `$1${v.text}$2`);

const updateManifest = (c, v) => c.replace(/(<assemblyIdentity\b[^>]*\bname="Scriptorium\.App"[^>]*\bversion=")[^"]+(")/, `$1${v.text}.0$2`);

const TARGETS = [
  [path.join('native', 'scriptorium-app.rc'), updateRc],
  [path.join('native', 'scriptorium-core.rc'), updateRc],
  [path.join('native', 'scriptorium-app.manifest'), updateManifest],
];

function syncVersions({ root = ROOT, check = false } = {}) {
  const v = parseSemver(JSON.parse(fs.readFileSync(path.join(root, 'package.json'), 'utf8')).version), changed = [];
  for (const [rel, fn] of TARGETS) {
    const file = path.join(root, rel), before = fs.readFileSync(file, 'utf8'), after = fn(before, v);
    if (after !== before) { changed.push(rel); if (!check) fs.writeFileSync(file, after, 'utf8'); }
  }
  return { version: v.text, changed };
}

if (require.main === module) {
  const check = process.argv.includes('--check'), { version, changed } = syncVersions({ check });
  if (check && changed.length) { console.error(`Version mismatch (${version}): ${changed.join(', ')}\nRun "npm run version:sync".`); process.exit(1); }
  console.log(check ? `Version OK (${version})` : changed.length ? `Synchronized to ${version}: ${changed.join(', ')}` : `Already in sync (${version})`);
}

module.exports = { syncVersions, parseSemver, updateRc, updateManifest };

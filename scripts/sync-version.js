#!/usr/bin/env node
'use strict';
// Keeps native version resources and manifest in sync with package.json's version (the single
// source of truth).
//
// Usage:
//   node scripts/sync-version.js          update files to match package.json
//   node scripts/sync-version.js --check  exit 1 if any file is out of sync

const fs = require('node:fs');
const path = require('node:path');

const ROOT = path.resolve(__dirname, '..');

function parseSemver(version) {
  const m = /^(\d+)\.(\d+)\.(\d+)(?:-.+)?$/.exec(String(version).trim());
  if (!m) throw new Error(`Invalid semver version: "${version}"`);
  return { major: Number(m[1]), minor: Number(m[2]), patch: Number(m[3]), text: `${m[1]}.${m[2]}.${m[3]}` };
}

function updateRc(content, v) {
  const comma = `${v.major},${v.minor},${v.patch},0`;
  return content
    .replace(/^(FILEVERSION\s+)\d+,\d+,\d+,\d+/m, `$1${comma}`)
    .replace(/^(PRODUCTVERSION\s+)\d+,\d+,\d+,\d+/m, `$1${comma}`)
    .replace(/(VALUE\s+"FileVersion",\s*")[^"]+(")/g, `$1${v.text}$2`)
    .replace(/(VALUE\s+"ProductVersion",\s*")[^"]+(")/g, `$1${v.text}$2`);
}

function updateManifest(content, v) {
  return content.replace(
    /(<assemblyIdentity\b[^>]*\bname="Scriptorium\.App"[^>]*\bversion=")[^"]+(")/,
    `$1${v.text}.0$2`,
  );
}

const TARGETS = [
  { rel: path.join('native', 'scriptorium-app.rc'), transform: updateRc },
  { rel: path.join('native', 'scriptorium-core.rc'), transform: updateRc },
  { rel: path.join('native', 'scriptorium-app.manifest'), transform: updateManifest },
];

function syncVersions({ root = ROOT, check = false } = {}) {
  const pkg = JSON.parse(fs.readFileSync(path.join(root, 'package.json'), 'utf8'));
  const v = parseSemver(pkg.version);
  const changed = [];
  for (const { rel, transform } of TARGETS) {
    const file = path.join(root, rel);
    const before = fs.readFileSync(file, 'utf8');
    const after = transform(before, v);
    if (after !== before) {
      changed.push(rel);
      if (!check) fs.writeFileSync(file, after, 'utf8');
    }
  }
  return { version: v.text, changed };
}

if (require.main === module) {
  const check = process.argv.includes('--check');
  const { version, changed } = syncVersions({ check });
  if (check) {
    if (changed.length) {
      console.error(`Version mismatch (expected ${version} from package.json):`);
      for (const f of changed) console.error(`  - ${f}`);
      console.error('Run "npm run version:sync" to synchronize.');
      process.exit(1);
    }
    console.log(`Version OK (${version})`);
  } else if (changed.length) {
    console.log(`Synchronized to ${version}: ${changed.join(', ')}`);
  } else {
    console.log(`Already in sync (${version})`);
  }
}

module.exports = { syncVersions, parseSemver, updateRc, updateManifest };

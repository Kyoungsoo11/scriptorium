'use strict';
// Minimal CLI option & duration parser.

const { UsageError } = require('./store');

function walkArgs(argv, onOpt, onPos, onEnd) {
  for (let i = 0; i < argv.length; i++) {
    const arg = argv[i];
    if (arg === '--') return onEnd(argv.slice(i));
    if (!arg.startsWith('--') || arg === '-') { onPos(arg); continue; }
    const [key, inline] = arg.slice(2).split(/=(.*)/s);
    if (onOpt(arg, key, inline, () => argv[++i], i + 1 < argv.length) === false) break;
  }
}

function parseArgs(argv, spec) {
  const booleans = new Set(spec.booleans || []), values = new Set(spec.values || []);
  const opts = {}, positionals = [];
  walkArgs(
    argv,
    (_arg, key, inline, next) => {
      if (booleans.has(key)) opts[key] = inline === undefined ? true : !/^(false|0|no)$/i.test(inline);
      else if (key.startsWith('no-') && booleans.has(key.slice(3))) opts[key.slice(3)] = false;
      else if (values.has(key)) {
        const val = inline !== undefined ? inline : next();
        if (val === undefined) throw new UsageError(`--${key} needs a value`);
        opts[key] = val;
      } else throw new UsageError(`Unknown option --${key}`);
    },
    arg => positionals.push(arg),
    rest => positionals.push(...rest.slice(1)),
  );
  return { opts, positionals };
}

function stripFlags(argv, flags, valueOptions = []) {
  const drop = new Set(flags), values = new Set(valueOptions), out = [];
  walkArgs(
    argv,
    (arg, key, inline, next, hasNext) => {
      if (drop.has(key) || (key.startsWith('no-') && drop.has(key.slice(3)))) return;
      out.push(arg);
      if (inline === undefined && values.has(key) && hasNext) out.push(next());
    },
    arg => out.push(arg),
    rest => out.push(...rest),
  );
  return out;
}

function parseDuration(text) {
  const s = String(text).trim();
  if (/^\d+(\.\d+)?$/.test(s)) return Number(s);
  if (/^\d+(:\d{1,2}){1,2}$/.test(s)) return s.split(':').reduce((a, p) => a * 60 + Number(p), 0);
  const m = /^(?:(\d+(?:\.\d+)?)h)?(?:(\d+(?:\.\d+)?)m)?(?:(\d+(?:\.\d+)?)s)?$/i.exec(s);
  if (!m || !(m[1] || m[2] || m[3])) throw new UsageError(`Bad duration "${text}" (e.g. 90s, 15m, 1h30m)`);
  return Number(m[1] || 0) * 3600 + Number(m[2] || 0) * 60 + Number(m[3] || 0);
}

module.exports = { parseArgs, stripFlags, parseDuration };

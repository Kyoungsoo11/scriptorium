'use strict';
// Non-interactive CLI dispatcher: JSON result on stdout, progress on stderr; exit 0/1/2/3.

const { resolveEnv } = require('./env');
const { UsageError } = require('./store');
const { parseArgs } = require('./args');
const { GLOBAL_VALUES, GLOBAL_BOOLEANS, TRANSCRIBE_VALUES, TRANSCRIBE_BOOLEANS, RECORD_VALUES, RECORD_BOOLEANS, printJson } = require('./commands/common');
const { cmdTranscribe } = require('./commands/transcribe');
const { cmdRecord, cmdStop, setPaused, recordingStatus } = require('./commands/record');
const { cmdNotes, cmdSpeakers } = require('./commands/notes');
const { cmdClean } = require('./commands/clean');
const { withTrayApp, cmdApp, cmdDevices, cmdDoctor, VERSION } = require('./commands/setup');

const HELP = `Scriptorium ${VERSION} - offline lecture/meeting transcription
Usage: scriptorium <command> [options]

Commands:
  transcribe <file...>                         transcribe audio/video files
  record                                       record mic + system audio live
  stop|pause|resume [--id <id>] [--all]        control running recordings (--no-wait, --timeout)
  status | app | devices | doctor              status, tray app, devices/apps, self-check
  notes list|show|export|rename|delete         manage notes (--search, --limit, --format, --out, --keep-files)
  speakers rename <noteId> <SPEAKER_00> <name> name a speaker and rewrite .txt
  clean [recordings|run|all] [--dry-run]       inspect or clean idle recordings/run files
  setup-claude [--remove [--if-own]] [--dry-run] [--config <file>] | mcp

Options:
  Shared: --lang <code|auto> (ko) --diarize --speakers <n> --prompt <t> --backend <auto|cpu|gpu>
          --gpu <idx> --threads <n> --beam <n> --vad-threshold <0-1> --title <t> --output-dir <d>
          --overwrite --no-text --no-save --format <json|srt|vtt|txt|md|timed> --out <f> --stream
  Record: --duration <t> --mic <id|default|none> --output-device <id|default> --no-system
          --app <exe|pid> --audio-out <f.wav> --no-audio --detach
  Global: --data-dir <d> --models-dir <d> --whisper-model <f> --quiet
`;

const COMMANDS = {
  transcribe: { values: TRANSCRIBE_VALUES, booleans: TRANSCRIBE_BOOLEANS, run: (env, opts, pos) => withTrayApp(env, () => cmdTranscribe(env, opts, pos)) },
  record: { values: RECORD_VALUES, booleans: RECORD_BOOLEANS, run: (env, opts, _p, rest) => (opts.detach ? cmdRecord(env, opts, rest) : withTrayApp(env, () => cmdRecord(env, opts, rest))) },
  stop: { values: ['id', 'timeout'], booleans: ['wait', 'all'], run: (env, opts) => cmdStop(env, opts) },
  pause: { values: ['id'], booleans: ['all'], run: async (env, opts) => printJson(await setPaused(env, opts, true)) },
  resume: { values: ['id'], booleans: ['all'], run: async (env, opts) => printJson(await setPaused(env, opts, false)) },
  status: { run: env => printJson(recordingStatus(env)) },
  notes: { values: ['search', 'limit', 'format', 'out', 'output-dir'], booleans: ['keep-files', 'keep-audio'], run: cmdNotes },
  speakers: { run: cmdSpeakers },
  clean: { booleans: ['dry-run'], run: cmdClean },
  app: { run: cmdApp },
  devices: { run: cmdDevices },
  doctor: { values: ['output-dir'], run: cmdDoctor },
  'setup-claude': {
    values: ['config'], booleans: ['remove', 'if-own', 'dry-run'],
    run: (env, opts) => printJson(require('./claude').setupClaude(env, { configPath: opts.config, remove: opts.remove, ifOwn: opts['if-own'], dryRun: opts['dry-run'] })),
  },
  mcp: { run: (_env, opts) => require('./mcp').serve(opts) },
};

async function main(argv = process.argv.slice(2)) {
  const [command, ...rest] = argv;
  if (!command || ['help', '--help', '-h'].includes(command)) return process.stdout.write(HELP);
  if (command === 'version' || command === '--version') return process.stdout.write(`${VERSION}\n`);
  try {
    const spec = COMMANDS[command];
    if (!spec) throw new UsageError(`Unknown command "${command}"`);
    const { opts, positionals } = parseArgs(rest, { values: [...GLOBAL_VALUES, ...(spec.values || [])], booleans: [...GLOBAL_BOOLEANS, ...(spec.booleans || [])] });
    if (opts.help) return process.stdout.write(HELP);
    await spec.run(resolveEnv(opts), opts, positionals, rest);
  } catch (err) {
    const usage = err instanceof UsageError;
    process.stderr.write(`scriptorium: ${err.message}\n${usage ? 'Run "scriptorium help" for usage.\n' : ''}`);
    process.exitCode = err.exitCode ?? (usage ? 2 : 1);
  }
}

module.exports = { main };

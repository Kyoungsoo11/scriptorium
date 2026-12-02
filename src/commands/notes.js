'use strict';
// `notes ...` and `speakers rename` data operations (shared by CLI and MCP).

const fs = require('node:fs');
const path = require('node:path');
const { UsageError } = require('../store');
const { render, fromAltEntries } = require('../format');
const { outputDir, isOwnFile } = require('../output');
const { printJson, withStore, formatFor, runningRecordings } = require('./common');

function noteView(store, id) {
  const note = store.getNote(id), components = store.getComponents(id);
  const transcript = components.find(c => c.component_type === 'transcript');
  return {
    note, speakerNames: transcript?.metadata?.speakerNames ?? {},
    files: components.filter(c => c.file_path).map(c => ({ type: c.component_type, path: c.file_path, ...c.metadata })),
    segments: transcript ? fromAltEntries(JSON.parse(transcript.content_text || '[]')) : [],
  };
}

const listNotes = (env, { search, limit = 50 } = {}) => withStore(env, s => s.listNotes({ search, limit: Number(limit) || 50 }));
const getNote = (env, id) => withStore(env, s => noteView(s, id));
const renameNote = (env, id, title) => withStore(env, s => s.updateNote(id, { title }));
const transcriptText = (env, id, format = 'md') =>
  withStore(env, s => { const view = noteView(s, id); return { view, text: render(view.segments, format, { speakerNames: view.speakerNames, title: view.note.title }) }; });

function exportNote(env, id, out, format) {
  const fmt = format || formatFor({}, out), { view, text } = transcriptText(env, id, fmt);
  fs.mkdirSync(path.dirname(path.resolve(out)), { recursive: true });
  fs.writeFileSync(out, text);
  return { saved: path.resolve(out), format: fmt, segments: view.segments.length };
}

function rewriteTextFiles(store, noteId) {
  const view = noteView(store, noteId), written = [];
  for (const c of store.getComponents(noteId)) {
    if (c.component_type !== 'text' || !c.file_path || !fs.existsSync(c.file_path)) continue;
    fs.writeFileSync(c.file_path, render(view.segments, c.metadata?.format || 'timed', { speakerNames: view.speakerNames }));
    written.push(c.file_path);
  }
  return written;
}

function renameSpeaker(env, noteId, speaker, name) {
  return withStore(env, store => {
    const t = store.getTranscript(noteId);
    if (!t) throw new UsageError(`Note ${noteId} has no transcript`);
    const speakerNames = { ...t.metadata?.speakerNames, [speaker]: name };
    store.updateComponent(t.id, { metadata: { ...t.metadata, speakerNames } });
    return { noteId, speakerNames, rewritten: rewriteTextFiles(store, noteId) };
  });
}

function deleteNote(env, id, { keepFiles = false, opts = {} } = {}) {
  if (env?.runDir && runningRecordings(env).some(r => r.noteId === id)) throw new UsageError(`Note ${id} is currently recording; stop the recording before deleting it`);
  return withStore(env, store => {
    const own = [env.recordingsDir, outputDir(opts)];
    const files = store.deleteNote(id), removed = keepFiles ? [] : files.filter(f => isOwnFile(f, own) && fs.existsSync(f));
    removed.forEach(f => fs.rmSync(f, { force: true }));
    return { deleted: id, removedFiles: removed };
  });
}

function cmdNotes(env, opts, [sub, id, arg]) {
  if (sub === 'list') return printJson(listNotes(env, { search: opts.search, limit: opts.limit }));
  if (sub === 'show') {
    if (!id) throw new UsageError('notes show needs a note id');
    return opts.out ? printJson(exportNote(env, id, opts.out, opts.format)) : opts.format ? process.stdout.write(transcriptText(env, id, opts.format).text) : printJson(getNote(env, id));
  }
  if (sub === 'export') {
    if (!id) throw new UsageError('notes export needs a note id');
    if (!opts.out) throw new UsageError('notes export needs --out <file>');
    return printJson(exportNote(env, id, opts.out, opts.format));
  }
  if (sub === 'rename') { if (!id || arg === undefined) throw new UsageError('notes rename <noteId> <title>'); return printJson(renameNote(env, id, arg)); }
  if (sub === 'delete') { if (!id) throw new UsageError('notes delete <noteId>'); return printJson(deleteNote(env, id, { keepFiles: opts['keep-audio'] || opts['keep-files'], opts })); }
  throw new UsageError('notes list|show|export|rename|delete');
}

function cmdSpeakers(env, _opts, [sub, noteId, speaker, name]) {
  if (sub !== 'rename' || !noteId || !speaker || name === undefined) throw new UsageError('speakers rename <noteId> <SPEAKER_00> <name>');
  printJson(renameSpeaker(env, noteId, speaker, name));
}

module.exports = { noteView, listNotes, getNote, transcriptText, exportNote, renameNote, renameSpeaker, deleteNote, rewriteTextFiles, cmdNotes, cmdSpeakers };

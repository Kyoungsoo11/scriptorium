'use strict';
// Local note store. Mirrors the parts of Alt's schema that transcription touches
// (lecture_notes, note_components) without any sync columns: nothing leaves this machine.
// The folders table and lecture_notes.folder_id stay in the schema so databases made before 0.6
// (which had folders) open unchanged; nothing reads or writes them any more.
//
// A transcript component's content_text uses Alt's format: a JSON array of entries, each
// { speaker, segments: [{ start, end, text, speaker }] } with times in ms from the recording start.
// Speaker display names live in the component's metadata.speakerNames.

const fs = require('node:fs');
const path = require('node:path');
const crypto = require('node:crypto');
const { DatabaseSync } = require('node:sqlite');
const { fromAltEntries } = require('./format');

const SCHEMA = `
CREATE TABLE IF NOT EXISTS folders (
  id TEXT PRIMARY KEY,
  name TEXT NOT NULL,
  parent_id TEXT REFERENCES folders(id) ON DELETE SET NULL,
  created_at TEXT NOT NULL
);
CREATE TABLE IF NOT EXISTS lecture_notes (
  id TEXT PRIMARY KEY,
  title TEXT NOT NULL,
  folder_id TEXT REFERENCES folders(id) ON DELETE SET NULL,
  lecture_date TEXT NOT NULL,
  type TEXT NOT NULL,
  status TEXT NOT NULL,
  source_path TEXT,
  created_at TEXT NOT NULL,
  updated_at TEXT NOT NULL
);
CREATE TABLE IF NOT EXISTS note_components (
  id TEXT PRIMARY KEY,
  note_id TEXT NOT NULL REFERENCES lecture_notes(id) ON DELETE CASCADE,
  component_type TEXT NOT NULL,
  title TEXT NOT NULL,
  content_text TEXT,
  metadata TEXT,
  file_path TEXT,
  created_at TEXT NOT NULL,
  updated_at TEXT NOT NULL
);
CREATE INDEX IF NOT EXISTS idx_notes_folder ON lecture_notes(folder_id);
CREATE INDEX IF NOT EXISTS idx_components_note ON note_components(note_id);
CREATE VIRTUAL TABLE IF NOT EXISTS note_search_fts USING fts5(
  note_id UNINDEXED,
  title,
  transcript_text,
  tokenize = 'trigram'
);
`;

const now = () => new Date().toISOString();
const newId = () => crypto.randomUUID();

/** Extracts plain spoken text from a transcript component's Alt JSON content_text. */
function extractTranscriptText(contentText) {
  if (!contentText) return '';
  try {
    const parsed = JSON.parse(contentText);
    if (Array.isArray(parsed)) {
      return fromAltEntries(parsed)
        .map(s => [s.text, s.translatedText].filter(Boolean).join(' ').trim())
        .filter(Boolean)
        .join('\n');
    }
  } catch {
    // non-JSON fallback
  }
  return String(contentText);
}

function escapeLike(s) {
  return s.replace(/[\\%_]/g, '\\$&');
}

function quoteFts(token) {
  return `"${token.replace(/"/g, '""')}"`;
}

class Store {
  constructor(dbPath) {
    fs.mkdirSync(path.dirname(dbPath), { recursive: true });
    this.db = new DatabaseSync(dbPath);
    this.db.exec('PRAGMA journal_mode = WAL; PRAGMA foreign_keys = ON; PRAGMA busy_timeout = 5000;');
    this.db.exec(SCHEMA);
    this.backfillSearchIndex();
  }

  close() {
    this.db.close();
  }

  /** Populates note_search_fts for databases created before FTS5 was introduced. */
  backfillSearchIndex() {
    const missing = this.db
      .prepare(
        `SELECT n.id, n.title,
           (SELECT c.content_text FROM note_components c
            WHERE c.note_id = n.id AND c.component_type = 'transcript'
            ORDER BY c.created_at LIMIT 1) AS content_text
         FROM lecture_notes n
         WHERE NOT EXISTS (SELECT 1 FROM note_search_fts f WHERE f.note_id = n.id)`,
      )
      .all();
    if (!missing.length) return;
    const insert = this.db.prepare('INSERT INTO note_search_fts (note_id, title, transcript_text) VALUES (?, ?, ?)');
    this.db.exec('BEGIN');
    try {
      for (const r of missing) insert.run(r.id, r.title, extractTranscriptText(r.content_text));
      this.db.exec('COMMIT');
    } catch (e) {
      this.db.exec('ROLLBACK');
      throw e;
    }
  }

  /** Keeps note_search_fts in sync for one note (plain transcript text only, no JSON keys). */
  syncSearchIndex(noteId, title = undefined, contentText = undefined) {
    const t =
      title !== undefined
        ? title
        : this.db.prepare('SELECT title FROM lecture_notes WHERE id = ?').get(noteId)?.title;
    if (t === undefined) return;
    const raw =
      contentText !== undefined
        ? contentText
        : this.db
            .prepare(
              "SELECT content_text FROM note_components WHERE note_id = ? AND component_type = 'transcript' ORDER BY created_at LIMIT 1",
            )
            .get(noteId)?.content_text ?? null;
    this.db.prepare('DELETE FROM note_search_fts WHERE note_id = ?').run(noteId);
    this.db
      .prepare('INSERT INTO note_search_fts (note_id, title, transcript_text) VALUES (?, ?, ?)')
      .run(noteId, t, extractTranscriptText(raw));
  }

  // ---- notes ---------------------------------------------------------------

  createNote({ title, type, status = 'processing', sourcePath = null, lectureDate }) {
    const t = now();
    const row = {
      id: newId(),
      title,
      folder_id: null,
      lecture_date: lectureDate || t,
      type,
      status,
      source_path: sourcePath,
      created_at: t,
      updated_at: t,
    };
    this.db
      .prepare(
        `INSERT INTO lecture_notes (id, title, folder_id, lecture_date, type, status, source_path, created_at, updated_at)
         VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?)`,
      )
      .run(...Object.values(row));
    this.syncSearchIndex(row.id, row.title, null);
    return noteRow(row);
  }

  getNote(id) {
    const row = this.db.prepare('SELECT * FROM lecture_notes WHERE id = ?').get(id);
    if (!row) throw new UsageError(`No note ${id}`);
    return noteRow(row);
  }

  listNotes({ search, limit = 50 } = {}) {
    const q = typeof search === 'string' ? search.trim() : '';
    if (!q) {
      return this.db
        .prepare('SELECT n.* FROM lecture_notes n ORDER BY n.lecture_date DESC LIMIT ?')
        .all(limit)
        .map(noteRow);
    }
    const tokens = q.split(/\s+/).filter(Boolean);
    const ftsTokens = tokens.filter(t => Array.from(t).length >= 3);
    const shortTokens = tokens.filter(t => Array.from(t).length < 3);
    const conds = [];
    const args = [];
    if (ftsTokens.length) {
      conds.push('f.note_search_fts MATCH ?');
      args.push(ftsTokens.map(quoteFts).join(' '));
    }
    for (const tok of shortTokens) {
      const pat = `%${escapeLike(tok)}%`;
      conds.push("(f.title LIKE ? ESCAPE '\\' OR f.transcript_text LIKE ? ESCAPE '\\')");
      args.push(pat, pat);
    }
    const sql = `SELECT n.* FROM lecture_notes n
                 JOIN note_search_fts f ON f.note_id = n.id
                 WHERE ${conds.join(' AND ')}
                 ORDER BY n.lecture_date DESC LIMIT ?`;
    return this.db.prepare(sql).all(...args, limit).map(noteRow);
  }

  updateNote(id, changes) {
    this.getNote(id);
    const allowed = ['title', 'status', 'lecture_date'];
    const keys = Object.keys(changes).filter(k => allowed.includes(k));
    if (keys.length === 0) return this.getNote(id);
    const sets = keys.map(k => `${k} = ?`).join(', ');
    this.db
      .prepare(`UPDATE lecture_notes SET ${sets}, updated_at = ? WHERE id = ?`)
      .run(...keys.map(k => changes[k]), now(), id);
    if (keys.includes('title')) this.syncSearchIndex(id, changes.title);
    return this.getNote(id);
  }

  /** Deletes the note and its components; returns files the caller may remove. */
  deleteNote(id) {
    this.getNote(id);
    const files = this.getComponents(id)
      .map(c => c.file_path)
      .filter(Boolean);
    this.db.prepare('DELETE FROM note_search_fts WHERE note_id = ?').run(id);
    this.db.prepare('DELETE FROM lecture_notes WHERE id = ?').run(id);
    return files;
  }

  // ---- components ----------------------------------------------------------

  addComponent({ noteId, type, title, contentText = null, metadata = null, filePath = null }) {
    const t = now();
    const row = {
      id: newId(),
      note_id: noteId,
      component_type: type,
      title,
      content_text: contentText,
      metadata: metadata ? JSON.stringify(metadata) : null,
      file_path: filePath,
      created_at: t,
      updated_at: t,
    };
    this.db
      .prepare(
        `INSERT INTO note_components (id, note_id, component_type, title, content_text, metadata, file_path, created_at, updated_at)
         VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?)`,
      )
      .run(...Object.values(row));
    if (type === 'transcript') this.syncSearchIndex(noteId, undefined, contentText);
    return this.decode(row);
  }

  updateComponent(id, { contentText, metadata }) {
    const sets = [];
    const args = [];
    if (contentText !== undefined) {
      sets.push('content_text = ?');
      args.push(contentText);
    }
    if (metadata !== undefined) {
      sets.push('metadata = ?');
      args.push(JSON.stringify(metadata));
    }
    if (sets.length === 0) return;
    this.db
      .prepare(`UPDATE note_components SET ${sets.join(', ')}, updated_at = ? WHERE id = ?`)
      .run(...args, now(), id);
    if (contentText !== undefined) {
      const comp = this.db.prepare('SELECT note_id, component_type FROM note_components WHERE id = ?').get(id);
      if (comp && comp.component_type === 'transcript') this.syncSearchIndex(comp.note_id, undefined, contentText);
    }
  }

  getComponents(noteId) {
    return this.db
      .prepare('SELECT * FROM note_components WHERE note_id = ? ORDER BY created_at')
      .all(noteId)
      .map(r => this.decode(plain(r)));
  }

  getTranscript(noteId) {
    const row = this.db
      .prepare(
        "SELECT * FROM note_components WHERE note_id = ? AND component_type = 'transcript' ORDER BY created_at LIMIT 1",
      )
      .get(noteId);
    return row ? this.decode(plain(row)) : null;
  }

  decode(row) {
    return { ...row, metadata: row.metadata ? JSON.parse(row.metadata) : null };
  }
}

/** node:sqlite returns null-prototype rows; JSON output wants plain objects. */
function plain(row) {
  return row ? { ...row } : row;
}

/** A note row without the unused folder_id column. */
function noteRow(row) {
  const { folder_id, ...note } = plain(row);
  return note;
}

class UsageError extends Error {}

module.exports = { Store, UsageError };

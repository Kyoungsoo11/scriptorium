'use strict';
// Local SQLite note store with FTS5 trigram search over titles and plain transcript text.

const fs = require('node:fs');
const path = require('node:path');
const crypto = require('node:crypto');
const { DatabaseSync } = require('node:sqlite');
const { fromAltEntries } = require('./format');

const SCHEMA = `
PRAGMA journal_mode = WAL; PRAGMA foreign_keys = ON; PRAGMA busy_timeout = 5000;
CREATE TABLE IF NOT EXISTS folders (id TEXT PRIMARY KEY, name TEXT NOT NULL, parent_id TEXT REFERENCES folders(id) ON DELETE SET NULL, created_at TEXT NOT NULL);
CREATE TABLE IF NOT EXISTS lecture_notes (id TEXT PRIMARY KEY, title TEXT NOT NULL, folder_id TEXT REFERENCES folders(id) ON DELETE SET NULL, lecture_date TEXT NOT NULL, type TEXT NOT NULL, status TEXT NOT NULL, source_path TEXT, created_at TEXT NOT NULL, updated_at TEXT NOT NULL);
CREATE TABLE IF NOT EXISTS note_components (id TEXT PRIMARY KEY, note_id TEXT NOT NULL REFERENCES lecture_notes(id) ON DELETE CASCADE, component_type TEXT NOT NULL, title TEXT NOT NULL, content_text TEXT, metadata TEXT, file_path TEXT, created_at TEXT NOT NULL, updated_at TEXT NOT NULL);
CREATE INDEX IF NOT EXISTS idx_notes_folder ON lecture_notes(folder_id);
CREATE INDEX IF NOT EXISTS idx_components_note ON note_components(note_id);
CREATE VIRTUAL TABLE IF NOT EXISTS note_search_fts USING fts5(note_id UNINDEXED, title, transcript_text, tokenize = 'trigram');`;

const now = () => new Date().toISOString();
const noteRow = row => { const { folder_id, ...note } = { ...row }; return note; };

function extractTranscriptText(contentText) {
  if (!contentText) return '';
  try {
    const parsed = JSON.parse(contentText);
    if (Array.isArray(parsed)) return fromAltEntries(parsed).map(s => [s.text, s.translatedText].filter(Boolean).join(' ').trim()).filter(Boolean).join('\n');
  } catch {}
  return String(contentText);
}

class Store {
  constructor(dbPath) {
    fs.mkdirSync(path.dirname(dbPath), { recursive: true });
    this.db = new DatabaseSync(dbPath);
    this.db.exec(SCHEMA);
    this.backfillSearchIndex();
  }
  close() { this.db.close(); }
  q(sql) { return this.db.prepare(sql); }
  decode(row) { return { ...row, metadata: row.metadata ? JSON.parse(row.metadata) : null }; }

  backfillSearchIndex() {
    const stale = this.q(
      `SELECT n.id, n.title,
              EXISTS (SELECT 1 FROM note_search_fts f WHERE f.note_id = n.id) AS indexed,
              (SELECT c.content_text FROM note_components c WHERE c.note_id = n.id AND c.component_type = 'transcript' ORDER BY c.created_at LIMIT 1) AS content_text
       FROM lecture_notes n
       WHERE NOT EXISTS (SELECT 1 FROM note_search_fts f WHERE f.note_id = n.id)
          OR (EXISTS (SELECT 1 FROM note_search_fts f WHERE f.note_id = n.id AND f.transcript_text = '')
              AND EXISTS (SELECT 1 FROM note_components c WHERE c.note_id = n.id AND c.component_type = 'transcript' AND COALESCE(c.content_text, '') NOT IN ('', '[]')))`,
    ).all();
    const rows = stale.map(r => ({ id: r.id, title: r.title, indexed: r.indexed, text: extractTranscriptText(r.content_text) }))
      .filter(r => !r.indexed || r.text);
    if (!rows.length) return;
    const del = this.q('DELETE FROM note_search_fts WHERE note_id = ?');
    const ins = this.q('INSERT INTO note_search_fts (note_id, title, transcript_text) VALUES (?, ?, ?)');
    this.db.exec('BEGIN');
    try { for (const r of rows) { if (r.indexed) del.run(r.id); ins.run(r.id, r.title, r.text); } this.db.exec('COMMIT'); }
    catch (e) { this.db.exec('ROLLBACK'); throw e; }
  }

  syncSearchIndex(noteId, title, contentText) {
    const t = title !== undefined ? title : this.q('SELECT title FROM lecture_notes WHERE id = ?').get(noteId)?.title;
    if (t === undefined) return;
    const raw = contentText !== undefined ? contentText : this.q("SELECT content_text FROM note_components WHERE note_id = ? AND component_type = 'transcript' ORDER BY created_at LIMIT 1").get(noteId)?.content_text ?? null;
    this.q('DELETE FROM note_search_fts WHERE note_id = ?').run(noteId);
    this.q('INSERT INTO note_search_fts (note_id, title, transcript_text) VALUES (?, ?, ?)').run(noteId, t, extractTranscriptText(raw));
  }

  createNote({ title, type, status = 'processing', sourcePath = null, lectureDate }) {
    const t = now();
    const row = { id: crypto.randomUUID(), title, folder_id: null, lecture_date: lectureDate || t, type, status, source_path: sourcePath, created_at: t, updated_at: t };
    this.q('INSERT INTO lecture_notes (id, title, folder_id, lecture_date, type, status, source_path, created_at, updated_at) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?)').run(...Object.values(row));
    this.syncSearchIndex(row.id, row.title, null);
    return noteRow(row);
  }

  getNote(id) {
    const row = this.q('SELECT * FROM lecture_notes WHERE id = ?').get(id);
    if (!row) throw new UsageError(`No note ${id}`);
    return noteRow(row);
  }

  listNotes({ search, limit = 50 } = {}) {
    const q = typeof search === 'string' ? search.trim() : '';
    if (!q) return this.q('SELECT * FROM lecture_notes ORDER BY lecture_date DESC LIMIT ?').all(limit).map(noteRow);
    const tokens = q.split(/\s+/).filter(Boolean);
    const fts = tokens.filter(t => Array.from(t).length >= 3), short = tokens.filter(t => Array.from(t).length < 3);
    const conds = [], args = [];
    if (fts.length) { conds.push('f.note_search_fts MATCH ?'); args.push(fts.map(t => `"${t.replace(/"/g, '""')}"`).join(' ')); }
    for (const tok of short) { const pat = `%${tok.replace(/[\\%_]/g, '\\$&')}%`; conds.push("(f.title LIKE ? ESCAPE '\\' OR f.transcript_text LIKE ? ESCAPE '\\')"); args.push(pat, pat); }
    return this.q(`SELECT n.* FROM lecture_notes n JOIN note_search_fts f ON f.note_id = n.id WHERE ${conds.join(' AND ')} ORDER BY n.lecture_date DESC LIMIT ?`).all(...args, limit).map(noteRow);
  }

  updateNote(id, changes) {
    this.getNote(id);
    const keys = Object.keys(changes).filter(k => ['title', 'status', 'lecture_date'].includes(k));
    if (!keys.length) return this.getNote(id);
    this.q(`UPDATE lecture_notes SET ${keys.map(k => `${k} = ?`).join(', ')}, updated_at = ? WHERE id = ?`).run(...keys.map(k => changes[k]), now(), id);
    if (keys.includes('title')) this.syncSearchIndex(id, changes.title);
    return this.getNote(id);
  }

  deleteNote(id) {
    this.getNote(id);
    const files = this.getComponents(id).map(c => c.file_path).filter(Boolean);
    this.q('DELETE FROM note_search_fts WHERE note_id = ?').run(id);
    this.q('DELETE FROM lecture_notes WHERE id = ?').run(id);
    return files;
  }

  addComponent({ noteId, type, title, contentText = null, metadata = null, filePath = null }) {
    const t = now();
    const row = { id: crypto.randomUUID(), note_id: noteId, component_type: type, title, content_text: contentText, metadata: metadata ? JSON.stringify(metadata) : null, file_path: filePath, created_at: t, updated_at: t };
    this.q('INSERT INTO note_components (id, note_id, component_type, title, content_text, metadata, file_path, created_at, updated_at) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?)').run(...Object.values(row));
    if (type === 'transcript') this.syncSearchIndex(noteId, undefined, contentText);
    return this.decode(row);
  }

  updateComponent(id, { contentText, metadata, syncSearch = true }) {
    const sets = [], args = [];
    if (contentText !== undefined) { sets.push('content_text = ?'); args.push(contentText); }
    if (metadata !== undefined) { sets.push('metadata = ?'); args.push(JSON.stringify(metadata)); }
    if (!sets.length) return;
    this.q(`UPDATE note_components SET ${sets.join(', ')}, updated_at = ? WHERE id = ?`).run(...args, now(), id);
    if (contentText !== undefined && syncSearch) {
      const comp = this.q('SELECT note_id, component_type FROM note_components WHERE id = ?').get(id);
      if (comp?.component_type === 'transcript') this.syncSearchIndex(comp.note_id, undefined, contentText);
    }
  }

  getComponents(noteId) { return this.q('SELECT * FROM note_components WHERE note_id = ? ORDER BY created_at').all(noteId).map(r => this.decode({ ...r })); }
  getTranscript(noteId) {
    const row = this.q("SELECT * FROM note_components WHERE note_id = ? AND component_type = 'transcript' ORDER BY created_at LIMIT 1").get(noteId);
    return row ? this.decode({ ...row }) : null;
  }
}

class UsageError extends Error {}

module.exports = { Store, UsageError };

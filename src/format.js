'use strict';
// Transcript conversions between flat segments, Alt entries, and export formats.

const FORMATS = ['json', 'srt', 'vtt', 'txt', 'md', 'timed'];
const pad = (n, w = 2) => String(n).padStart(w, '0');
const label = (s, names) => (s.speaker ? names?.[s.speaker] || s.speaker : null);

const toAltEntries = segments => segments.map(s => ({
  ...(s.speaker && { speaker: s.speaker }),
  segments: [{ start: s.start, end: s.end, text: s.text, ...(s.speaker && { speaker: s.speaker }) }],
}));

function fromAltEntries(entries) {
  const out = [];
  entries.forEach((entry, i) => {
    if (Array.isArray(entry.segments)) {
      for (const s of entry.segments) {
        out.push({ start: s.start, end: s.end, speaker: s.speaker || entry.speaker, text: s.text, ...(s.translatedText && { translatedText: s.translatedText }) });
      }
    } else if (typeof entry.originalText === 'string') {
      const start = entry.relativeStart ?? 0;
      out.push({ start, end: entries[i + 1]?.relativeStart ?? start + 3000, speaker: entry.speaker, text: entry.originalText });
    }
  });
  return out;
}

function clock(ms, sep) {
  const t = Math.max(0, Math.round(ms));
  return `${pad(Math.floor(t / 3600000))}:${pad(Math.floor((t % 3600000) / 60000))}:${pad(Math.floor((t % 60000) / 1000))}${sep}${pad(t % 1000, 3)}`;
}

function shortClock(ms) {
  const t = Math.floor(ms / 1000), h = Math.floor(t / 3600);
  return `${h ? `${h}:` : ''}${pad(Math.floor((t % 3600) / 60))}:${pad(t % 60)}`;
}

function render(segments, fmt, { speakerNames = {}, title = 'Transcript' } = {}) {
  if (fmt === 'srt') return segments.map((s, i) => `${i + 1}\n${clock(s.start, ',')} --> ${clock(s.end, ',')}\n${label(s, speakerNames) ? `[${label(s, speakerNames)}] ` : ''}${s.text}\n`).join('\n');
  if (fmt === 'vtt') return `WEBVTT\n\n${segments.map(s => `${clock(s.start, '.')} --> ${clock(s.end, '.')}\n${label(s, speakerNames) ? `<v ${label(s, speakerNames)}>` : ''}${s.text}\n`).join('\n')}`;
  if (fmt === 'txt') return `${segments.map(s => s.text).join('\n')}\n`;
  if (fmt === 'json') return `${JSON.stringify(segments, null, 2)}\n`;
  if (fmt === 'timed') {
    const many = new Set(segments.map(s => s.speaker).filter(Boolean)).size > 1;
    const blocks = segments.map(s => `(${shortClock(s.start)})${many && label(s, speakerNames) ? ` ${label(s, speakerNames)}` : ''}\n${s.text.trim()}`);
    return blocks.length ? `${blocks.join('\n\n')}\n` : '';
  }
  if (fmt === 'md') {
    const lines = [`# ${title}`, ''];
    let prev = null, buf = [];
    const flush = () => { if (buf.length) { lines.push(buf.join(' '), ''); buf = []; } };
    for (const s of segments) {
      const who = label(s, speakerNames);
      if (!who || who !== prev) { flush(); lines.push(who ? `**${who}** (${shortClock(s.start)})` : `(${shortClock(s.start)})`); }
      buf.push(s.text.trim());
      prev = who;
    }
    flush();
    return `${lines.join('\n').trimEnd()}\n`;
  }
  throw new Error(`Unknown format ${fmt} (${FORMATS.join(', ')})`);
}

module.exports = { toAltEntries, fromAltEntries, render, clock, FORMATS };

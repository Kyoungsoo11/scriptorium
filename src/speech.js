'use strict';
// Silero VAD, <=28 s chunk packing, hallucination/missed-speech filtering, and speaker diarization.

const SR = 16000, GAP = SR, MAX_CHUNK = SR * 28, PAD = Math.round(SR * 0.3), MIN_MISSED = Math.round(SR * 1.5), SLACK = Math.round(SR * 0.4);
const HALLUCINATION =
  /^(thank you( (very much|so much|for watching))?|thanks( for watching)?|we'?ll be right back|i don'?t know|bye( bye)?|you|gracias|merci|danke|시청해 ?주셔서 감사합니다|구독과 좋아요.*|MBC 뉴스.*|자막.*제공.*)[\s.!?,~…]*$/i;

let sherpa = null;
const sherpaMod = () => (sherpa ||= require('sherpa-onnx-node'));
const textLength = t => (t || '').replace(/[\s.,?!~…'"]/g, '').length;
const isHallucination = text => HALLUCINATION.test(text.trim()) || textLength(text) === 0;
const isSparse = s => (s.end - s.start) / 1000 >= 4 && textLength(s.text) / ((s.end - s.start) / 1000) < 1.5;

function concat(arrays) {
  const out = new Float32Array(arrays.reduce((s, a) => s + a.length, 0));
  let off = 0;
  for (let i = 0; i < arrays.length; i++) {
    const a = arrays[i];
    if (a instanceof Int16Array) {
      for (let j = 0; j < a.length; j++) out[off + j] = a[j] / 32768;
    } else {
      out.set(a, off);
    }
    off += a.length;
  }
  return out;
}

function floatToInt16(samples) {
  const out = new Int16Array(samples.length);
  for (let i = 0; i < samples.length; i++) {
    const v = Math.max(-1, Math.min(1, samples[i]));
    out[i] = Math.round(v < 0 ? v * 0x8000 : v * 0x7fff);
  }
  return out;
}

class SpeechDetector {
  constructor(env, { threshold } = {}) {
    const raw = process.env.SCRIPTORIUM_VAD_THRESHOLD;
    const envT = raw !== undefined && raw !== '' ? Number(raw) : undefined;
    threshold = threshold ?? (Number.isFinite(envT) ? envT : 0.15);
    this.windowSize = 512;
    this.vad = new (sherpaMod().Vad)({
      sileroVad: { model: env.vadModel, threshold, minSilenceDuration: 0.5, minSpeechDuration: 0.25, maxSpeechDuration: 20, windowSize: 512 },
      sampleRate: SR, numThreads: 1, debug: false,
    }, 60);
    Object.assign(this, { pending: new Float32Array(0), hist: [], histStart: 0, total: 0, lastEnd: 0 });
  }
  slice(s, e) {
    const out = new Float32Array(Math.max(0, e - s));
    let pos = this.histStart;
    for (const h of this.hist) {
      const a = Math.max(s, pos), b = Math.min(e, pos + h.length);
      if (b > a) out.set(h.subarray(a - pos, b - pos), a - s);
      if ((pos += h.length) >= e) break;
    }
    return out;
  }
  push(samples) {
    this.hist.push(samples); this.total += samples.length;
    while (this.hist.length > 1 && this.histStart + this.hist[0].length < this.total - 90 * SR) this.histStart += this.hist.shift().length;
    const buf = this.pending.length ? concat([this.pending, samples]) : samples;
    let off = 0;
    for (; off + this.windowSize <= buf.length; off += this.windowSize) this.vad.acceptWaveform(buf.subarray(off, off + this.windowSize));
    this.pending = buf.slice(off);
    return this.drain();
  }
  flush() {
    if (this.pending.length) {
      const last = new Float32Array(this.windowSize);
      last.set(this.pending);
      this.vad.acceptWaveform(last);
      this.pending = new Float32Array(0);
    }
    this.vad.flush();
    return this.drain();
  }
  get speaking() { return this.vad.isDetected(); }
  drain() {
    const out = [];
    while (!this.vad.isEmpty()) {
      const seg = this.vad.front(false);
      const s = Math.max(seg.start - PAD, this.lastEnd, this.histStart);
      const e = Math.min(seg.start + seg.samples.length + PAD, this.total);
      if (e > s) { out.push({ start: s, samples: this.slice(s, e) }); this.lastEnd = e; }
      this.vad.pop();
    }
    return out;
  }
}

class ChunkPacker {
  constructor() { this.reset(); }
  reset() { Object.assign(this, { parts: [], pieces: [], length: 0, firstAddedAt: 0 }); }
  get speechSeconds() { return this.pieces.reduce((s, p) => s + p.length, 0) / SR; }
  add({ start, samples }) {
    const out = [];
    while (samples.length > 0) {
      const room = MAX_CHUNK - this.length - (this.pieces.length ? GAP : 0);
      if (room < SR && this.pieces.length) { out.push(this.take()); continue; }
      const n = Math.min(samples.length, Math.max(room, SR));
      if (this.pieces.length) { this.parts.push(new Float32Array(GAP)); this.length += GAP; } else this.firstAddedAt = Date.now();
      this.pieces.push({ chunkStart: this.length, origStart: start, length: n });
      this.parts.push(samples.subarray(0, n));
      this.length += n; start += n; samples = samples.subarray(n);
    }
    return out;
  }
  take() {
    if (!this.pieces.length) return null;
    const chunk = { audio: concat(this.parts), pieces: this.pieces };
    this.reset();
    return chunk;
  }
}

function toOriginalMs(pieces, chunkMs, edge) {
  const pos = (chunkMs / 1000) * SR;
  for (let i = 0; i < pieces.length; i++) {
    const p = pieces[i];
    if (pos < p.chunkStart) return Math.round(((edge === 'end' && i > 0 ? pieces[i - 1].origStart + pieces[i - 1].length : p.origStart) / SR) * 1000);
    if (pos <= p.chunkStart + p.length) return Math.round(((p.origStart + (pos - p.chunkStart)) / SR) * 1000);
  }
  const last = pieces[pieces.length - 1];
  return Math.round(((last.origStart + last.length) / SR) * 1000);
}

function quietShare(audio, startMs, endMs) {
  const frame = Math.round(SR * 0.05), from = Math.max(0, Math.floor((startMs / 1000) * SR)), to = Math.min(audio.length, Math.ceil((endMs / 1000) * SR));
  let quiet = 0, frames = 0;
  for (let i = from; i + frame <= to; i += frame) {
    let sum = 0;
    for (let j = i; j < i + frame; j++) sum += audio[j] * audio[j];
    if (Math.sqrt(sum / frame) < 0.002) quiet++;
    frames++;
  }
  return frames ? quiet / frames : 0;
}

function mapSegments(reply, pieces, audio = null) {
  return (reply.segments || [])
    .filter(s => !audio || quietShare(audio, s.start, s.end) <= 0.8)
    .map(s => { const start = toOriginalMs(pieces, s.start, 'start'); return { start, end: Math.max(start, toOriginalMs(pieces, s.end, 'end')), text: (s.text || '').trim(), noSpeech: s.noSpeech }; })
    .filter(s => s.text && !(s.noSpeech > 0.8 && s.text.length < 30) && s.end - s.start >= 150 && !isHallucination(s.text));
}

const keepRetrySegment = (seg, replyLang, mainLang) =>
  !mainLang || mainLang === 'auto' || !replyLang || replyLang === mainLang || seg.text.split(/\s+/).filter(w => /[\p{L}\p{N}]/u.test(w)).length >= 3;

function uncoveredChunks(chunk, reply) {
  const texts = (reply.segments || []).filter(s => (s.text || '').trim());
  const covered = texts.map(s => (s.tokStart >= 0 && s.tokEnd > s.tokStart ? [s.tokStart, s.tokEnd] : [s.start, s.end]))
    .map(([a, b]) => [(a / 1000) * SR - SLACK, (b / 1000) * SR + SLACK]).sort((x, y) => x[0] - y[0]);
  const missing = [];
  for (const p of chunk.pieces) {
    let cur = p.chunkStart, end = p.chunkStart + p.length;
    for (const [a, b] of covered) {
      if (b <= cur) continue;
      if (a >= end) break;
      if (a - cur >= MIN_MISSED) missing.push({ p, from: cur, to: Math.floor(a) });
      cur = Math.max(cur, Math.ceil(b));
    }
    if (end - cur >= MIN_MISSED) missing.push({ p, from: cur, to: end });
  }
  for (const s of texts) {
    if (!isSparse(s)) continue;
    const a = (s.start / 1000) * SR, b = (s.end / 1000) * SR;
    for (const p of chunk.pieces) {
      const from = Math.max(a, p.chunkStart), to = Math.min(b, p.chunkStart + p.length);
      if (to - from >= MIN_MISSED && !missing.some(m => m.p === p && m.from < to && m.to > from)) missing.push({ p, from: Math.floor(from), to: Math.ceil(to) });
    }
  }
  if (!missing.length) return [];
  missing.sort((x, y) => x.from - y.from);
  const packer = new ChunkPacker(), chunks = [];
  for (const { p, from, to } of missing) {
    for (const c of packer.add({ start: p.origStart + (from - p.chunkStart), samples: chunk.audio.subarray(from, to) })) chunks.push({ ...c, retry: true });
  }
  const last = packer.take();
  if (last) chunks.push({ ...last, retry: true });
  return chunks;
}

const uncoveredChunk = (chunk, reply) => uncoveredChunks(chunk, reply)[0] || null;

function isDuplicate(seg, existing) {
  const norm = t => t.replace(/[\s.,?!~…]/g, ''), t = norm(seg.text);
  return !t || existing.some(e => e.end > seg.start - 1000 && e.start < seg.end + 1000 && (norm(e.text).includes(t) || t.includes(norm(e.text))));
}

function nearestSpeaker(mid, turns) {
  return turns.reduce((b, t) => {
    const d = mid < t.start ? t.start - mid : mid > t.end ? mid - t.end : 0;
    return !b || d < b.d ? { d, speaker: t.speaker } : b;
  }, null).speaker;
}

function foldMinorSpeakers(turns) {
  const total = new Map();
  for (const t of turns) total.set(t.speaker, (total.get(t.speaker) || 0) + (t.end - t.start) / 1000);
  const all = [...total.values()].reduce((s, v) => s + v, 0);
  const minor = new Set([...total].filter(([, s]) => s < 20 && s / all < 0.02).map(([k]) => k));
  if (!minor.size || minor.size === total.size) return turns;
  const major = turns.filter(t => !minor.has(t.speaker));
  return turns.map(t => (minor.has(t.speaker) ? { ...t, speaker: nearestSpeaker((t.start + t.end) / 2, major) } : t));
}

function diarize(env, audio, { speakers, threshold = 0.7, threads = 4 } = {}) {
  const sd = new (sherpaMod().OfflineSpeakerDiarization)({
    segmentation: { pyannote: { model: env.segmentationModel }, numThreads: threads, debug: false },
    embedding: { model: env.embeddingModel, numThreads: threads, debug: false },
    clustering: { numClusters: speakers ? Number(speakers) : -1, threshold }, minDurationOn: 0.2, minDurationOff: 0.5,
  });
  const turns = sd.process(audio).map(t => ({ start: Math.round(t.start * 1000), end: Math.round(t.end * 1000), speaker: `SPEAKER_${String(t.speaker).padStart(2, '0')}` }));
  return speakers ? turns : foldMinorSpeakers(turns);
}

function assignSpeakers(segments, turns) {
  if (!turns.length) return segments;
  const order = new Map();
  return segments.map(s => {
    const score = new Map();
    for (const t of turns) {
      const ov = Math.min(s.end, t.end) - Math.max(s.start, t.start);
      if (ov > 0) score.set(t.speaker, (score.get(t.speaker) || 0) + ov);
    }
    const spk = [...score].sort((a, b) => b[1] - a[1])[0]?.[0] || nearestSpeaker((s.start + s.end) / 2, turns);
    if (!order.has(spk)) order.set(spk, `SPEAKER_${String(order.size).padStart(2, '0')}`);
    return { ...s, speaker: order.get(spk) };
  });
}

module.exports = {
  SR, SpeechDetector, ChunkPacker, toOriginalMs, mapSegments, quietShare, uncoveredChunk, uncoveredChunks,
  isDuplicate, isSparse, isHallucination, keepRetrySegment, diarize, foldMinorSpeakers, assignSpeakers, concat, floatToInt16, MAX_CHUNK,
};

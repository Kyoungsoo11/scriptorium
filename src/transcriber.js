'use strict';
// Shared transcription pipeline (VAD -> <=28 s packed chunks -> Transcribe 2 Nano -> optional diarization).

const fs = require('node:fs');
const { Whisper } = require('./native');
const speech = require('./speech');
const { SR, SpeechDetector, ChunkPacker, mapSegments, uncoveredChunks, isDuplicate, isSparse, keepRetrySegment, assignSpeakers, concat, floatToInt16 } = speech;
const { toAltEntries, render } = require('./format');
const { RETRY_CODES } = require('./activity');

function waitProcessExit(proc, timeoutMs = 2000) {
  if (!proc || proc.exitCode !== null || proc.signalCode !== null || typeof proc.once !== 'function') return Promise.resolve();
  return new Promise(resolve => {
    const done = () => { clearTimeout(t); proc.off?.('close', done); resolve(); };
    const t = setTimeout(() => { try { if (proc.exitCode === null && proc.signalCode === null) proc.kill?.(); } catch {} done(); }, timeoutMs);
    t.unref?.();
    proc.once('close', done);
  });
}

class TranscriptionRun {
  constructor({ env, store, note, options, log, onEvent, textPath = null, loadAudio = null }) {
    Object.assign(this, {
      env, store, noteSpec: note, options, log, onEvent: onEvent || (() => {}), textPath, loadAudio,
      live: note.type === 'recording', segments: [], sent: [], audio: [], fedSamples: 0, inFlight: new Set(), lastSave: 0,
    });
  }

  async start() {
    const o = this.options;
    this.whisper = new Whisper(this.env, { language: o.language || 'auto', threads: o.threads, style: o.style, beam: o.beam, prompt: o.prompt, useGpu: o.useGpu !== false, gpu: o.gpu, onStatus: this.log });
    this.log('loading speech recognizer');
    const ready = await this.whisper.start();
    if (this.error) throw this.error;
    this.backend = (ready.backend === 'vulkan' || /VULKAN = 1|Vulkan/i.test(ready.system || '')) && o.useGpu !== false ? 'vulkan' : 'cpu';
    this.detector = new SpeechDetector(this.env, { threshold: o.vadThreshold });
    this.packer = new ChunkPacker();
    if (this.store) {
      this.note = this.store.createNote({ title: this.noteSpec.title, type: this.noteSpec.type, sourcePath: this.noteSpec.sourcePath ?? null, status: this.live ? 'recording' : 'processing' });
      this.transcript = this.store.addComponent({ noteId: this.note.id, type: 'transcript', title: 'Transcript', contentText: '[]', metadata: { speakerNames: {}, language: o.language || 'auto', backend: this.backend } });
    }
    if (this.live) this.liveTimer = setInterval(() => this.liveFlush(), 500);
    this.onEvent({ event: 'started', noteId: this.note?.id ?? null, backend: this.backend });
  }

  async feed(samples) {
    if (this.error) throw this.error;
    this.fedSamples += samples.length;
    if (this.separates && !this.loadAudio) this.audio.push(floatToInt16(samples));
    for (const r of this.detector.push(samples)) for (const c of this.packer.add(r)) this.submit(c);
    while (!this.live && this.inFlight.size >= 2) { await Promise.race(this.inFlight); if (this.error) throw this.error; }
  }

  liveFlush() {
    const s = this.packer.speechSeconds;
    if (s && !this.error && (s >= 25 || (!this.detector.speaking && s >= 16) || Date.now() - this.packer.firstAddedAt >= 30000)) this.submit(this.packer.take());
  }

  submit(chunk) {
    if (!chunk || this.error) return;
    const job = this.whisper.transcribe(chunk.audio, chunk.retry ? { language: 'auto' } : {})
      .then(reply => {
        let segs = mapSegments(reply, chunk.pieces, chunk.audio);
        if (chunk.retry) {
          segs = segs.filter(s => !isDuplicate(s, this.segments) && keepRetrySegment(s, reply.lang, this.options.language || this.language));
          this.segments = this.segments.map(e => {
            const inside = segs.filter(r => r.start >= e.start && r.end <= e.end);
            return inside.length && isSparse(e) ? { ...e, start: Math.min(e.end, Math.max(...inside.map(r => r.end))) } : e;
          });
        }
        this.segments = [...this.segments, ...segs].sort((a, b) => a.start - b.start);
        if (!chunk.retry) {
          this.language = reply.lang || this.language;
          for (const m of uncoveredChunks(chunk, reply)) { this.retries = (this.retries || 0) + m.pieces.length; this.submit(m); }
        }
        this.emitChanges();
        if ((this.store || this.textPath) && Date.now() - this.lastSave > 2000) this.save();
      })
      .catch(err => { this.error ||= err; })
      .finally(() => this.inFlight.delete(job));
    this.inFlight.add(job);
  }

  get separates() { return Boolean(this.options.diarize) && this.options.speakers !== 1; }
  get fedSeconds() { return this.fedSamples / SR; }
  get transcribedSeconds() { return this.segments.length ? this.segments.at(-1).end / 1000 : 0; }
  publicSegments() { return this.segments.map(({ noSpeech, ...s }) => s); }

  emitChanges() {
    const view = this.publicSegments();
    view.forEach((s, index) => {
      const json = JSON.stringify(s);
      if (this.sent[index] === json) return;
      this.onEvent({ event: index < this.sent.length ? 'update' : 'segment', index, ...s });
      this.sent[index] = json;
    });
    for (let index = view.length; index < this.sent.length; index++) this.onEvent({ event: 'remove', index });
    this.sent.length = view.length;
  }

  save(final = false, { syncSearch = final } = {}) {
    this.lastSave = Date.now();
    this.writeText();
    if (!this.store || !this.transcript) return;
    this.store.updateComponent(this.transcript.id, { contentText: JSON.stringify(toAltEntries(this.publicSegments())), syncSearch });
    if (final) this.store.updateNote(this.note.id, { status: 'completed' });
  }

  writeText() {
    if (!this.textPath) return;
    const content = render(this.publicSegments(), 'timed'), tmp = `${this.textPath}.${process.pid}.tmp`;
    try {
      fs.writeFileSync(tmp, content);
      try { fs.renameSync(tmp, this.textPath); }
      catch (e) { try { fs.rmSync(tmp, { force: true }); } catch {} if (!RETRY_CODES.has(e.code)) throw e; fs.writeFileSync(this.textPath, content); }
      this.textWarned = false;
    } catch (e) {
      try { fs.rmSync(tmp, { force: true }); } catch {}
      if (!this.textWarned) this.log(`warning: could not write ${this.textPath}: ${e.message}`);
      this.textWarned = true;
    }
  }

  attachFile(type, filePath, metadata, title = type === 'text' ? 'Transcript' : 'Recording') {
    return this.store && this.note ? this.store.addComponent({ noteId: this.note.id, type, title, filePath, metadata }) : null;
  }

  async finish() {
    clearInterval(this.liveTimer);
    for (const r of this.detector.flush()) for (const c of this.packer.add(r)) this.submit(c);
    this.submit(this.packer.take());
    while (this.inFlight.size) await Promise.race(this.inFlight);
    if (this.error) throw this.error;
    this.close();

    let speakers = [];
    if (this.options.diarize && this.options.speakers === 1 && this.segments.length) {
      this.segments = this.segments.map(s => ({ ...s, speaker: 'SPEAKER_00' }));
      speakers = ['SPEAKER_00'];
      this.emitChanges();
    } else if (this.separates && this.segments.length) {
      if (this.whisper?.proc?.exitCode === null) await waitProcessExit(this.whisper.proc, 2000);
      if (this.error) throw this.error;
      this.log('separating speakers');
      const t0 = Date.now();
      let fullAudio = this.loadAudio ? await this.loadAudio() : concat(this.audio);
      this.audio = [];
      const turns = speech.diarize(this.env, fullAudio, { speakers: this.options.speakers, threads: this.options.threads || 4 });
      fullAudio = null;
      this.segments = assignSpeakers(this.segments, turns);
      speakers = [...new Set(this.segments.map(s => s.speaker))];
      this.log(`speakers: ${speakers.length} (${((Date.now() - t0) / 1000).toFixed(1)} s)`);
      this.emitChanges();
    }
    this.audio = [];
    if (this.error) throw this.error;
    this.save(true);
    if (this.store && this.transcript) this.store.updateComponent(this.transcript.id, { metadata: { ...this.transcript.metadata, language: this.language || this.options.language || 'auto' } });
    return {
      noteId: this.note?.id ?? null, title: this.noteSpec.title, backend: this.backend, language: this.language ?? null,
      audioSeconds: Math.round(this.fedSeconds * 100) / 100, retriedPieces: this.retries || 0, speakers, segments: this.publicSegments(),
    };
  }

  abort(err = new Error('interrupted')) { clearInterval(this.liveTimer); this.error ||= err; this.whisper?.close({ force: true }); }
  async fail(err) {
    clearInterval(this.liveTimer); this.audio = [];
    try { this.save(false, { syncSearch: true }); if (this.textPath && !this.segments.length) fs.rmSync(this.textPath, { force: true }); if (this.store && this.note) this.store.updateNote(this.note.id, { status: 'failed' }); } catch {}
    this.close();
    return err;
  }
  close() { this.whisper?.close(); }
}

module.exports = { TranscriptionRun };

'use strict';
// Streaming 16-bit mono PCM WAV writer (16 kHz) and RMS helper.

const fs = require('node:fs');
const SAMPLE_RATE = 16000;
const HEADER_PATCH_BYTES = SAMPLE_RATE * 2 * 10;

function header(dataBytes) {
  const h = Buffer.alloc(44);
  h.write('RIFF', 0); h.writeUInt32LE(36 + dataBytes, 4); h.write('WAVEfmt ', 8);
  h.writeUInt32LE(16, 16); h.writeUInt16LE(1, 20); h.writeUInt16LE(1, 22);
  h.writeUInt32LE(SAMPLE_RATE, 24); h.writeUInt32LE(SAMPLE_RATE * 2, 28);
  h.writeUInt16LE(2, 32); h.writeUInt16LE(16, 34); h.write('data', 36); h.writeUInt32LE(dataBytes, 40);
  return h;
}

class WavWriter {
  constructor(file, { headerPatchBytes = HEADER_PATCH_BYTES } = {}) {
    Object.assign(this, { file, fd: fs.openSync(file, 'w'), bytes: 0, lastPatchedBytes: 0, headerPatchBytes, buf: Buffer.alloc(0) });
    fs.writeSync(this.fd, header(0), 0, 44, 0);
  }
  write(samples) {
    if (this.fd === null) throw new Error('WavWriter is closed');
    if (!samples.length) return;
    const need = samples.length * 2;
    if (this.buf.length < need) this.buf = Buffer.allocUnsafe(need);
    const buf = this.buf;
    for (let i = 0; i < samples.length; i++) {
      const v = Math.max(-1, Math.min(1, samples[i]));
      buf.writeInt16LE(Math.round(v < 0 ? v * 0x8000 : v * 0x7fff), i * 2);
    }
    fs.writeSync(this.fd, buf, 0, need, 44 + this.bytes);
    this.bytes += need;
    if (this.bytes - this.lastPatchedBytes >= this.headerPatchBytes) this.flushHeader();
  }
  flushHeader() {
    if (this.fd === null) return;
    fs.writeSync(this.fd, header(this.bytes), 0, 44, 0);
    this.lastPatchedBytes = this.bytes;
  }
  close() {
    const res = { path: this.file, seconds: this.bytes / 2 / SAMPLE_RATE };
    if (this.fd === null) return res;
    try { this.flushHeader(); return res; } finally { fs.closeSync(this.fd); this.fd = null; this.buf = Buffer.alloc(0); }
  }
}

function readWavMonoFloat(file) {
  const fd = fs.openSync(file, 'r');
  try {
    const size = fs.fstatSync(fd).size;
    if (size < 44) return new Float32Array(0);
    const hdr = Buffer.allocUnsafe(12);
    if (fs.readSync(fd, hdr, 0, 12, 0) < 12 || hdr.toString('ascii', 0, 4) !== 'RIFF' || hdr.toString('ascii', 8, 12) !== 'WAVE') {
      throw new Error(`Invalid WAV file: ${file}`);
    }
    let pos = 12, dataStart = -1, dataBytes = 0;
    const ch = Buffer.allocUnsafe(8);
    while (pos + 8 <= size) {
      if (fs.readSync(fd, ch, 0, 8, pos) < 8) break;
      const id = ch.toString('ascii', 0, 4), len = ch.readUInt32LE(4);
      pos += 8;
      if (id === 'fmt ' && len >= 16) {
        const fmt = Buffer.allocUnsafe(16);
        if (fs.readSync(fd, fmt, 0, 16, pos) < 16) break;
        if (fmt.readUInt16LE(0) !== 1 || fmt.readUInt16LE(2) !== 1 || fmt.readUInt16LE(14) !== 16) {
          throw new Error(`Unsupported WAV format (expected 16-bit mono PCM): ${file}`);
        }
      } else if (id === 'data') {
        dataStart = pos;
        dataBytes = Math.min(len || (size - pos), Math.max(0, size - pos));
        break;
      }
      pos += len + (len & 1);
    }
    if (dataStart < 0) return new Float32Array(0);
    const n = Math.floor(dataBytes / 2);
    const out = new Float32Array(n);
    const chunk = Buffer.allocUnsafe(Math.min(65536, Math.max(2, n * 2)));
    let cur = dataStart, outIdx = 0;
    while (outIdx < n) {
      const want = Math.min(chunk.length, (n - outIdx) * 2);
      const got = fs.readSync(fd, chunk, 0, want, cur);
      if (got < 2) break;
      const samples = got >> 1;
      for (let i = 0; i < samples; i++) out[outIdx++] = chunk.readInt16LE(i * 2) / 32768;
      cur += samples * 2;
    }
    return outIdx === n ? out : out.subarray(0, outIdx);
  } finally { fs.closeSync(fd); }
}

function rms(samples) {
  let s = 0;
  for (let i = 0; i < samples.length; i++) s += samples[i] * samples[i];
  return Math.sqrt(s / Math.max(1, samples.length));
}

module.exports = { SAMPLE_RATE, HEADER_PATCH_BYTES, WavWriter, readWavMonoFloat, rms };

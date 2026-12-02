'use strict';
// Path resolution for packaged (dist/) and development layouts.

const fs = require('node:fs');
const path = require('node:path');
const os = require('node:os');

const APP_DIR = path.resolve(__dirname, '..');
const PACKAGED = path.basename(APP_DIR) === 'app' && fs.existsSync(path.join(APP_DIR, '..', 'native'));
const ROOT = PACKAGED ? path.resolve(APP_DIR, '..') : APP_DIR;
const MODEL_FILES = {
  whisper: 'ggml-large-v3-turbo-q5_0.bin',
  vad: 'silero_vad.onnx',
  segmentation: 'pyannote-segmentation-3.0.onnx',
  embedding: '3dspeaker_eres2net_base_16k.onnx',
};
const WHISPER_FAST_MODEL = 'ggml-large-v3-turbo-q4_k.bin';

function nativeDir(opts) {
  if (opts.native || process.env.SCRIPTORIUM_NATIVE) return path.resolve(opts.native || process.env.SCRIPTORIUM_NATIVE);
  if (PACKAGED) return path.join(ROOT, 'native');
  const builds = (opts.backend === 'cpu' ? ['cpu', 'vulkan'] : ['vulkan', 'cpu']).map(m => path.join(ROOT, 'build', `whisper-${m}`, 'bin'));
  return builds.find(d => fs.existsSync(path.join(d, 'scriptorium-core.exe'))) || builds[0];
}

function defaultWhisperModel(modelsDir) {
  const fast = path.join(modelsDir, WHISPER_FAST_MODEL);
  return fs.existsSync(fast) ? fast : path.join(modelsDir, MODEL_FILES.whisper);
}

function resolveEnv(opts = {}) {
  const modelsDir = path.resolve(opts['models-dir'] || process.env.SCRIPTORIUM_MODELS || path.join(ROOT, 'models'));
  const dataDir = path.resolve(opts['data-dir'] || process.env.SCRIPTORIUM_HOME || path.join(os.homedir(), '.scriptorium'));
  const native = nativeDir(opts);
  const appExe = process.env.SCRIPTORIUM_APP ? path.resolve(process.env.SCRIPTORIUM_APP)
    : PACKAGED ? path.join(ROOT, 'Scriptorium.exe') : path.join(ROOT, 'build', 'app', 'Scriptorium.exe');
  return {
    dataDir, dbPath: path.join(dataDir, 'scriptorium.db'), recordingsDir: path.join(dataDir, 'recordings'),
    runDir: path.join(dataDir, 'run'), cacheDir: path.join(dataDir, 'cache'), nativeDir: native, coreExe: path.join(native, 'scriptorium-core.exe'),
    appExe, gpuBuild: fs.existsSync(path.join(native, 'ggml-vulkan.dll')), modelsDir,
    whisperModel: opts['whisper-model'] ? path.resolve(opts['whisper-model']) : defaultWhisperModel(modelsDir),
    vadModel: path.join(modelsDir, MODEL_FILES.vad), segmentationModel: path.join(modelsDir, MODEL_FILES.segmentation),
    embeddingModel: path.join(modelsDir, MODEL_FILES.embedding),
  };
}

function checkRequired(env, { diarize = false, speakers } = {}) {
  const req = [['native helper', env.coreExe], ['whisper model', env.whisperModel], ['VAD model', env.vadModel]];
  if (diarize && speakers !== 1) req.push(['speaker segmentation model', env.segmentationModel], ['speaker embedding model', env.embeddingModel]);
  return req.map(([name, file]) => ({ name, path: file, ok: fs.existsSync(file) }));
}

module.exports = { resolveEnv, checkRequired, MODEL_FILES, WHISPER_FAST_MODEL };

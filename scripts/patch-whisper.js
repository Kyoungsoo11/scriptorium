'use strict';
// Applies idempotent memory-reduction patches to vendor/whisper.cpp (v1.9.5) before CMake build:
// 1. ggml-backend.cpp: cap ggml_sched_max_splits to 8 when n_backends == 1 (saves ~78.8 MiB per scheduler).
// 2. whisper.cpp: reserve state->logits for WHISPER_MAX_DECODERS instead of n_text_ctx (saves ~87 MiB).
// 3. whisper.cpp: fuse conv+encode+cross and share one scheduler with decode when internal encoder is used
//    (eliminates 3 extra schedulers and ~135 MiB of duplicate compute buffers).

const fs = require('node:fs');
const path = require('node:path');

const ROOT = path.resolve(__dirname, '..');
const MARKER_GGML = '/* scriptorium:single-backend-splits */';
const MARKER_WHISPER = '/* scriptorium:shared-sched */';

function patchFile(relPath, marker, apply) {
  const file = path.join(ROOT, relPath);
  if (!fs.existsSync(file)) throw new Error(`Missing ${file}`);
  const src = fs.readFileSync(file, 'utf8');
  if (src.includes(marker)) {
    console.log(`[patch-whisper] already applied: ${relPath}`);
    return;
  }
  const next = apply(src);
  if (next === src) throw new Error(`[patch-whisper] no changes made to ${relPath}`);
  fs.writeFileSync(file, next, 'utf8');
  console.log(`[patch-whisper] patched: ${relPath}`);
}

function replaceExact(src, target, replacement, label) {
  const crlf = src.includes('\r\n');
  const norm = s => (crlf ? s.replace(/\r?\n/g, '\r\n') : s.replace(/\r?\n/g, '\n'));
  const t = norm(target), r = norm(replacement);
  const first = src.indexOf(t);
  if (first === -1) throw new Error(`[patch-whisper] target not found for ${label}`);
  if (src.lastIndexOf(t) !== first) throw new Error(`[patch-whisper] ambiguous target for ${label}`);
  return src.replace(t, () => r);
}

// 1. Patch ggml/src/ggml-backend.cpp: single-backend scheduler does not need graph_size split copies
patchFile(path.join('vendor', 'whisper.cpp', 'ggml', 'src', 'ggml-backend.cpp'), MARKER_GGML, src =>
  replaceExact(
    src,
    '    const size_t ggml_sched_max_splits = graph_size; // at most there is one split for each node in the graph',
    `    const size_t ggml_sched_max_splits = (n_backends == 1) ? 8 : graph_size; ${MARKER_GGML}`,
    'ggml_sched_max_splits',
  ),
);

// 2. Patch src/whisper.cpp: lazy logits reserve + fused conv/encode/cross + shared decode scheduler
patchFile(path.join('vendor', 'whisper.cpp', 'src', 'whisper.cpp'), MARKER_WHISPER, src => {
  let out = src;

  // 2a. Ensure sched.meta uses ggml_graph_overhead_custom(WHISPER_MAX_NODES, false)
  out = replaceExact(
    out,
    '    meta.resize(ggml_tensor_overhead()*WHISPER_MAX_NODES + ggml_graph_overhead());',
    `    meta.resize(ggml_tensor_overhead()*WHISPER_MAX_NODES + ggml_graph_overhead_custom(WHISPER_MAX_NODES, false)); ${MARKER_WHISPER}`,
    'sched meta size',
  );

  // 2b. Fuse conv + encode + cross into whisper_build_graph_encoder when no external encoder/cross is active
  out = replaceExact(
    out,
    `    struct ggml_tensor * cur = ggml_view_tensor(ctx0, wstate.embd_conv);`,
    `    const bool fused_encode = !whisper_encode_external(wstate) && !whisper_cross_external(wstate);
    struct ggml_tensor * cur = nullptr;
    if (fused_encode) {
        struct ggml_tensor * mel = ggml_new_tensor_2d(ctx0, GGML_TYPE_F32, 2*n_ctx, hparams.n_mels);
        ggml_set_name(mel, "mel");
        ggml_set_input(mel);
        cur = ggml_conv_1d_ph(ctx0, model.e_conv_1_w, mel, 1, 1);
        cur = ggml_add(ctx0, cur, model.e_conv_1_b);
        cur = ggml_gelu(ctx0, cur);
        cur = ggml_conv_1d_ph(ctx0, model.e_conv_2_w, cur, 2, 1);
        cur = ggml_add(ctx0, cur, model.e_conv_2_b);
        cur = ggml_gelu(ctx0, cur);
    } else {
        cur = ggml_view_tensor(ctx0, wstate.embd_conv);
    }`,
    'fused conv in encoder',
  );

  out = replaceExact(
    out,
    `    ggml_build_forward_expand(gf, cur);

    wstate.embd_enc = cur;`,
    `    if (fused_encode) {
        const float Kscale = pow(float(n_state_head), -0.25);
        for (int il = 0; il < model.hparams.n_text_layer; ++il) {
            auto & layer = model.layers_decoder[il];
            struct ggml_tensor * Kcross = ggml_mul_mat(ctx0, layer.cross_attn_k_w, cur);
            Kcross = ggml_scale(ctx0, Kcross, Kscale);
            struct ggml_tensor * Vcross = ggml_mul_mat(ctx0, layer.cross_attn_v_w, cur);
            Vcross = ggml_add(ctx0, Vcross, layer.cross_attn_v_b);
            struct ggml_tensor * k;
            struct ggml_tensor * v;
            if (wctx.params.flash_attn) {
                k = ggml_view_1d(ctx0, wstate.kv_cross.k, n_state*n_ctx,
                        (ggml_element_size(wstate.kv_cross.k)*n_state)*(il*n_ctx_pad));
                v = ggml_view_1d(ctx0, wstate.kv_cross.v, n_state*n_ctx,
                        (ggml_element_size(wstate.kv_cross.v)*n_state)*(il*n_ctx_pad));
            } else {
                Vcross = ggml_transpose(ctx0, ggml_reshape_2d(ctx0, Vcross, n_state, n_ctx));
                k = ggml_view_1d(ctx0, wstate.kv_cross.k, n_state*n_ctx,
                        (ggml_element_size(wstate.kv_cross.k)*n_state)*(il*n_ctx));
                v = ggml_view_2d(ctx0, wstate.kv_cross.v, n_ctx, n_state,
                        (   n_ctx)*ggml_element_size(wstate.kv_cross.v),
                        (il*n_ctx)*ggml_element_size(wstate.kv_cross.v)*n_state);
            }
            ggml_build_forward_expand(gf, ggml_cpy(ctx0, Kcross, k));
            ggml_build_forward_expand(gf, ggml_cpy(ctx0, Vcross, v));
        }
    } else {
        ggml_build_forward_expand(gf, cur);
    }

    wstate.embd_enc = cur;`,
    'fused cross in encoder',
  );

  // 2c. In whisper_encode_internal, run single fused pass when !external
  out = replaceExact(
    out,
    `    // conv
    {
        auto & sched = wstate.sched_conv.sched;`,
    `    if (!whisper_encode_external(wstate) && !whisper_cross_external(wstate)) {
        auto & sched = wstate.sched_encode.sched;
        ggml_cgraph * gf = whisper_build_graph_encoder(wctx, wstate);
        if (!ggml_backend_sched_alloc_graph(sched, gf)) {
            return false;
        }
        struct ggml_tensor * mel = ggml_graph_get_tensor(gf, "mel");
        {
            const auto & mel_inp = wstate.mel;
            const int n_ctx = wstate.exp_n_audio_ctx > 0 ? wstate.exp_n_audio_ctx : wctx.model.hparams.n_audio_ctx;
            assert(mel->type == GGML_TYPE_F32);
            assert(mel_inp.n_mel == wctx.model.hparams.n_mels);
            wstate.inp_mel.resize(ggml_nelements(mel));
            float * dst = wstate.inp_mel.data();
            memset(dst, 0, ggml_nbytes(mel));
            const int i0 = std::min(mel_offset,           mel_inp.n_len);
            const int i1 = std::min(mel_offset + 2*n_ctx, mel_inp.n_len);
            for (int j = 0; j < mel_inp.n_mel; ++j) {
                for (int i = i0; i < i1; ++i) {
                    dst[j*2*n_ctx + (i - i0)] = mel_inp.data[j*mel_inp.n_len + i];
                }
            }
            ggml_backend_tensor_set(mel, wstate.inp_mel.data(), 0, ggml_nelements(mel)*sizeof(float));
        }
        if (!ggml_graph_compute_helper(sched, gf, n_threads)) {
            return false;
        }
        wstate.t_encode_us += ggml_time_us() - t_start_us;
        wstate.n_encode++;
        return !(abort_callback && abort_callback(abort_callback_data));
    }

    // conv
    {
        auto & sched = wstate.sched_conv.sched;`,
    'fused encode_internal',
  );

  // 2d. Decoder shares sched_encode when sched_decode is not separately allocated
  out = replaceExact(
    out,
    `    struct ggml_init_params params = {
        /*.mem_size   =*/ wstate.sched_decode.meta.size(),
        /*.mem_buffer =*/ wstate.sched_decode.meta.data(),
        /*.no_alloc   =*/ true,
    };`,
    `    auto & dec_sched = wstate.sched_decode.sched ? wstate.sched_decode : wstate.sched_encode;
    struct ggml_init_params params = {
        /*.mem_size   =*/ dec_sched.meta.size(),
        /*.mem_buffer =*/ dec_sched.meta.data(),
        /*.no_alloc   =*/ true,
    };`,
    'decoder meta share',
  );

  out = replaceExact(
    out,
    `    // decoder
    {
        auto & sched = wstate.sched_decode.sched;`,
    `    // decoder
    {
        auto & sched = wstate.sched_decode.sched ? wstate.sched_decode.sched : wstate.sched_encode.sched;`,
    'decoder sched share',
  );

  // 2e. Lazy logits reservation & single shared scheduler initialization in whisper_init_state
  out = replaceExact(
    out,
    `    state->logits.reserve(ctx->vocab.n_vocab * ctx->model.hparams.n_text_ctx);`,
    `    state->logits.reserve(ctx->vocab.n_vocab * WHISPER_MAX_DECODERS);`,
    'logits reserve',
  );

  out = replaceExact(
    out,
    `    // conv allocator
    {
        bool ok = whisper_sched_graph_init(state->sched_conv, state->backends,
                [&]() {
                    return whisper_build_graph_conv(*ctx, *state);
                });

        if (!ok) {
            WHISPER_LOG_ERROR("%s: failed to init conv allocator\\n", __func__);
            whisper_free_state(state);
            return nullptr;
        }

        WHISPER_LOG_INFO("%s: compute buffer (conv)   = %7.2f MB\\n", __func__, whisper_sched_size(state->sched_conv) / 1e6);
    }

    // encoder allocator
    if (!whisper_encode_external(*state)) {
        bool ok = whisper_sched_graph_init(state->sched_encode, state->backends,
                [&]() {
                    return whisper_build_graph_encoder(*ctx, *state);
                });

        if (!ok) {
            WHISPER_LOG_ERROR("%s: failed to init encoder allocator\\n", __func__);
            whisper_free_state(state);
            return nullptr;
        }

        WHISPER_LOG_INFO("%s: compute buffer (encode) = %7.2f MB\\n", __func__, whisper_sched_size(state->sched_encode) / 1e6);
    }

    // cross allocator
    if (!whisper_cross_external(*state)) {
        bool ok = whisper_sched_graph_init(state->sched_cross, state->backends,
                [&]() {
                    return whisper_build_graph_cross(*ctx, *state);
                });

        if (!ok) {
            WHISPER_LOG_ERROR("%s: failed to init cross allocator\\n", __func__);
            whisper_free_state(state);
            return nullptr;
        }

        WHISPER_LOG_INFO("%s: compute buffer (cross)  = %7.2f MB\\n", __func__, whisper_sched_size(state->sched_cross) / 1e6);
    }

    // decoder allocator
    {
        bool ok = whisper_sched_graph_init(state->sched_decode, state->backends,
                [&]() {
                    const auto & hparams = ctx->model.hparams;

                    // TODO: make sure this is the worst-case scenario
                    const int n_tokens = hparams.n_text_ctx;
                    const int n_past   = 0;

                    whisper_batch_prep_legacy(state->batch, nullptr, n_tokens, n_past, 0);

                    return whisper_build_graph_decoder(*ctx, *state, state->batch, ctx->params.dtw_token_timestamps, true);
                });

        if (!ok) {
            WHISPER_LOG_ERROR("%s: failed to init decoder allocator\\n", __func__);
            whisper_free_state(state);
            return nullptr;
        }

        WHISPER_LOG_INFO("%s: compute buffer (decode) = %7.2f MB\\n", __func__, whisper_sched_size(state->sched_decode) / 1e6);
    }`,
    `    const bool shared_sched = !whisper_encode_external(*state) && !whisper_cross_external(*state);

    // conv allocator (only needed when using external encoder/cross)
    if (!shared_sched) {
        bool ok = whisper_sched_graph_init(state->sched_conv, state->backends,
                [&]() {
                    return whisper_build_graph_conv(*ctx, *state);
                });

        if (!ok) {
            WHISPER_LOG_ERROR("%s: failed to init conv allocator\\n", __func__);
            whisper_free_state(state);
            return nullptr;
        }

        WHISPER_LOG_INFO("%s: compute buffer (conv)   = %7.2f MB\\n", __func__, whisper_sched_size(state->sched_conv) / 1e6);
    }

    // encoder allocator (shared across conv + encode + cross + decode when internal)
    if (!whisper_encode_external(*state)) {
        bool ok = whisper_sched_graph_init(state->sched_encode, state->backends,
                [&]() {
                    return whisper_build_graph_encoder(*ctx, *state);
                });

        if (!ok) {
            WHISPER_LOG_ERROR("%s: failed to init encoder allocator\\n", __func__);
            whisper_free_state(state);
            return nullptr;
        }

        WHISPER_LOG_INFO("%s: compute buffer (shared) = %7.2f MB\\n", __func__, whisper_sched_size(state->sched_encode) / 1e6);
    }

    // cross allocator (only needed when external encoder is used)
    if (!shared_sched && !whisper_cross_external(*state)) {
        bool ok = whisper_sched_graph_init(state->sched_cross, state->backends,
                [&]() {
                    return whisper_build_graph_cross(*ctx, *state);
                });

        if (!ok) {
            WHISPER_LOG_ERROR("%s: failed to init cross allocator\\n", __func__);
            whisper_free_state(state);
            return nullptr;
        }

        WHISPER_LOG_INFO("%s: compute buffer (cross)  = %7.2f MB\\n", __func__, whisper_sched_size(state->sched_cross) / 1e6);
    }

    // decoder allocator (only needed when not sharing sched_encode)
    if (!shared_sched) {
        bool ok = whisper_sched_graph_init(state->sched_decode, state->backends,
                [&]() {
                    const int n_tokens = 16;
                    const int n_past   = 0;

                    whisper_batch_prep_legacy(state->batch, nullptr, n_tokens, n_past, 0);

                    return whisper_build_graph_decoder(*ctx, *state, state->batch, ctx->params.dtw_token_timestamps, true);
                });

        if (!ok) {
            WHISPER_LOG_ERROR("%s: failed to init decoder allocator\\n", __func__);
            whisper_free_state(state);
            return nullptr;
        }

        WHISPER_LOG_INFO("%s: compute buffer (decode) = %7.2f MB\\n", __func__, whisper_sched_size(state->sched_decode) / 1e6);
    }`,
    'whisper_init_state sched init',
  );

  return out;
});

# Vendored libwebp (decoder subset)

Source: https://github.com/webmproject/libwebp, tag `v1.5.0`
(archive `refs/tags/v1.5.0.tar.gz`). One local change: `src/utils/utils.c`
calls `WebPAllocHookNote(ptr, size)` after every `WebPSafeMalloc` /
`WebPSafeCalloc` (ptr is NULL on failure) and `WebPAllocHookFree(ptr)` in
`WebPSafeFree`, only when `WEBP_ALLOC_HOOKS` is defined (`library.json` does).
The firmware (`esp32/src/anim.cpp`) implements them to measure decoder memory
and to report a decode that failed for lack of memory as such. Re-apply it
when updating.

Only the files that `makefile.unix` lists for `DEC_OBJS`, `DEMUX_OBJS`,
`DSP_DEC_OBJS` and `UTILS_DEC_OBJS` were copied, minus the SSE/NEON/MIPS/MSA
variants (the ESP32 is Xtensa; those files compile to nothing there anyway),
plus the headers they include. `src/enc/histogram_enc.h` and
`src/enc/backward_references_enc.h` are header-only dependencies of
`src/dsp/lossless.h`; no encoder code is compiled.

`src/webp/config.h` is intentionally absent: it is only included when
`HAVE_CONFIG_H` is defined, which this build never does.

License: BSD-3-Clause (see `COPYING`) with the patent grant in `PATENTS`.

To update: download a newer tag, rerun the same file selection, and check
that `grep -rh '#include "src/' src` resolves to files that exist here.

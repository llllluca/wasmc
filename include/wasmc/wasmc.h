/*
 * wasmc - WebAssembly to 32-bit RISC-V on-device AOT compiler WAMR compatible
 * Copyright (C) 2025-2026  Luca Orlandello
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
/*
 * wasmc/wasmc.h - The wasmc library: WASM 1.0 module -> WAMR AOT file for
 * RV32IMC.
 *
 * One call, wasmc_compile(), decodes, validates and compiles a module into
 * a WAMR AOT file (format version 5) with RV32IMC soft-float code.
 *
 * The library allocates nothing itself: it asks the caller for memory,
 * through the callbacks of a struct wasmc_allocator, as it goes, and only
 * as much as it needs. The caller decides where the memory comes from: the
 * heap, or one static buffer with the optional ready-made allocator of
 * wasmc/static_alloc.h (wasmc_static_allocator()). Besides it, the
 * library uses about 1.6 KB of C stack (no recursion) and has no global
 * state, so calls with different allocators may run concurrently.
 */
#ifndef WASMC_H_INCLUDED
#define WASMC_H_INCLUDED

#include "wasmc/error.h"
#include <stdint.h>

/*
 * Compilation options: the @flags of wasmc_compile(), a bitmap of
 * WASMC_OPT_*; 0 means the defaults: every runtime check enabled, nothing
 * printed.
 *
 * %WASMC_OPT_NO_BOUNDS_CHECKS, %WASMC_OPT_NO_AUX_STACK_CHECK,
 * %WASMC_OPT_LONG_BRANCHES, %WASMC_OPT_NO_RVC, %WASMC_OPT_STRESS_REGS and
 * %WASMC_OPT_NO_FWD_CJUMPS change the generated code.
 * %WASMC_OPT_DUMP_IR, %WASMC_OPT_STATS and %WASMC_OPT_RVC_STATS are host
 * debugging aids: they work only in builds with -DIR_ENABLE_DUMP, and are
 * silently ignored in the others.
 */

/** define WASMC_OPT_NO_BOUNDS_CHECKS - No software memory bounds checks. */
#define WASMC_OPT_NO_BOUNDS_CHECKS (1U << 0)

/**
 * define WASMC_OPT_NO_AUX_STACK_CHECK - No __stack_pointer
 * overflow/underflow check.
 */
#define WASMC_OPT_NO_AUX_STACK_CHECK (1U << 1)

/**
 * define WASMC_OPT_LONG_BRANCHES - Always use the long branch forms
 * (testing).
 */
#define WASMC_OPT_LONG_BRANCHES (1U << 2)

/**
 * define WASMC_OPT_DUMP_IR - Print the IR of every function to stdout
 * (-DIR_ENABLE_DUMP).
 */
#define WASMC_OPT_DUMP_IR (1U << 3)

/**
 * define WASMC_OPT_STATS - Print a table of the sizes of every function to
 * stdout: measured vs actual IR sizes, and the work memory it took
 * (-DIR_ENABLE_DUMP).
 */
#define WASMC_OPT_STATS (1U << 4)

/**
 * define WASMC_OPT_NO_RVC - No compressed instructions: RV32IM code instead
 * of RV32IMC, for cores without the C extension.
 */
#define WASMC_OPT_NO_RVC (1U << 5)

/**
 * define WASMC_OPT_RVC_STATS - Print to stdout why instructions were not
 * compressed: by kind and reason, and the registers that kept them 32-bit
 * (-DIR_ENABLE_DUMP).
 */
#define WASMC_OPT_RVC_STATS (1U << 6)

/**
 * define WASMC_OPT_STRESS_REGS - Allocate from very few registers, the a0-a5
 * pairs swapped (testing): many spills, many values in the registers that
 * the calls and some sequences overwrite, and 64-bit results in a1:a0.
 * Correct but slower code.
 */
#define WASMC_OPT_STRESS_REGS (1U << 7)

/**
 * define WASMC_OPT_NO_FWD_CJUMPS - Compress only the jumps and branches to
 * targets already emitted (testing, diagnostics). The forward ones rely on
 * the sizing pass being an upper bound of the real one; should a change
 * ever break that, a function would fail with %WASMC_ERR_CODE_TOO_LARGE
 * (never compile wrong), and this option tells whether that is the cause.
 */
#define WASMC_OPT_NO_FWD_CJUMPS (1U << 8)

/**
 * typedef wasmc_resize_fn - One region of a struct wasmc_allocator.
 * @ctx: &wasmc_allocator.ctx.
 * @ptr: the block, or NULL to allocate one.
 * @old_size: bytes of @ptr, as last allocated or resized; 0 if @ptr is NULL.
 * @new_size: bytes wanted; 0 to free @ptr.
 *
 * One function allocates, resizes and frees, as realloc() does:
 *
 *   ptr NULL          allocate @new_size bytes (@new_size > 0)
 *   new_size 0        free @ptr; the return value is ignored
 *   otherwise         resize @ptr to @new_size bytes (@new_size != @old_size),
 *                     keeping its first min(@old_size, @new_size) bytes
 *
 * Return: the block, 8-byte aligned; or NULL if the call did not happen,
 * which leaves the block as it was. On success the block is @new_size bytes
 * from then on, and is freed with that size.
 */
typedef void *(*wasmc_resize_fn)(void *ctx, void *ptr, uint32_t old_size,
                                 uint32_t new_size);

/**
 * struct wasmc_allocator - The memory a compilation asks its caller for.
 * @ctx: passed back to every callback.
 * @work: the work region: resizing may move a block.
 * @aux: the aux region: a block never moves. Growing returns @ptr or NULL;
 *     an allocator that cannot grow in place always returns NULL. Aux
 *     blocks are never shrunk.
 * @out: the output region, one block that holds the AOT file: resizing may
 *     move it. It is never resized while an aux block is live.
 * @flags: a bitmap of %WASMC_ALLOC_* options, 0 for none.
 *
 * The library takes all its memory from three regions. Work and aux are
 * stacks of blocks: only the most recently allocated block still live is
 * resized or freed. Out is not a stack: it is a single block that grows
 * and shrinks any number of times.
 *
 *   work  the compiler's working memory: the stacks used to validate the
 *         module, the data of the function being compiled (freed before
 *         the next one starts), and the tables kept until the whole
 *         module is written.
 *   aux   the scratch of the function being built, apart from the work
 *         stack because the IR keeps growing on top of that meanwhile.
 *         The compiler holds raw pointers into it, so it cannot move;
 *         growing it in place only saves memory: on NULL the library
 *         chains a new block instead.
 *   out   the AOT file, one block. It grows while the code is written,
 *         is shrunk to fit at the end, and on success is handed to the
 *         caller (&wasmc_result.out). The library never resizes it while
 *         an aux block is live, so an allocator may place the aux blocks
 *         right after it in memory: by the time it needs to grow, they
 *         are gone (wasmc_static_allocator(), in
 *         wasmc/static_alloc.h, does this).
 *
 * Every work and aux block is freed before wasmc_compile() returns, also
 * on failure.
 */
typedef struct {
    void *ctx;
    wasmc_resize_fn work;
    wasmc_resize_fn aux;
    wasmc_resize_fn out;
    uint32_t flags;
} wasmc_allocator;

/**
 * define WASMC_ALLOC_OUT_IN_PLACE - &wasmc_allocator.flags: out() grows the
 * output block in place, and never moves it.
 *
 * Without it, before compiling a large function the library grows the
 * output block by an estimate of the function's code, while little work
 * memory is live: a resize that moves the block holds two copies of it
 * for a moment, and that is cheaper then than at the end of the function.
 * With it, the library grows the output only as the code needs it: there
 * is no copy to avoid, and an estimate too large would only take memory
 * that the work blocks may need (the output and the work blocks share one
 * buffer in wasmc_static_allocator(), which sets it).
 */
#define WASMC_ALLOC_OUT_IN_PLACE (1U << 0)

/**
 * define WASMC_NO_FUNC - &wasmc_result.func_index when the error is not
 * about a function.
 */
#define WASMC_NO_FUNC 0xFFFFFFFFu

/**
 * struct wasmc_result - Outcome of wasmc_compile().
 * @out: the AOT file, the output block of the allocator; NULL on failure.
 * @out_size: bytes of the AOT file; 0 on failure.
 * @out_cap: bytes of the output block, to free it with the allocator's
 *           out(); it is @out_size, unless out() could not shrink it.
 * @work_peak: the most bytes of work and aux blocks live at once, also on
 *             failure.
 * @func_index: function being compiled when the error occurred, or
 *              %WASMC_NO_FUNC if the error is not about a function.
 *
 * Filled by wasmc_compile(), also on failure.
 */
typedef struct {
    void *out;
    uint32_t out_size;
    uint32_t out_cap;
    uint32_t work_peak;
    uint32_t func_index;
} wasmc_result;

/**
 * wasmc_compile() - Compile a WASM module into a WAMR AOT file.
 * @wasm: the WASM module.
 * @wasm_len: length of @wasm in bytes.
 * @mem: the memory: where the work blocks and the AOT file go.
 * @flags: a bitmap of %WASMC_OPT_* options, 0 for the defaults.
 * @res: filled with the result, also on failure; may be NULL.
 *
 * Decodes, validates and compiles the module in [@wasm, @wasm + @wasm_len)
 * into a WAMR AOT file (format version 5) with RV32IMC code (RV32IM with
 * %WASMC_OPT_NO_RVC), in one pass.
 *
 * The work blocks hold the validator's stacks, then the data of one
 * function at a time and the data the AOT writer keeps for the whole
 * module; the aux blocks the scratch of the function being built. All of
 * them are freed before the call returns. The AOT file grows
 * in the output block, which on success is the caller's (@res->out, to free
 * with @mem->out(@mem->ctx, @res->out, @res->out_cap, 0) when the allocator
 * needs it), and on failure is already freed.
 *
 * Return: %WASMC_OK, or the first %WASMC_ERR_* encountered:
 * %WASMC_ERR_OUT_OF_MEMORY if an allocation failed; %WASMC_ERR_INVALID_ARG
 * if @wasm or @mem, or one of @mem's callbacks, is NULL.
 */
wasmc_err_t wasmc_compile(const uint8_t *wasm, uint32_t wasm_len,
                          const wasmc_allocator *mem, uint32_t flags,
                          wasmc_result *res);

#endif /* WASMC_H_INCLUDED */

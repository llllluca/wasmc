/*
 * wasmc - WebAssembly to 32-bit RISC-V on-device AOT compiler WAMR compatible
 * Copyright (C) 2025-2026  Luca Orlandello
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "wasmc/wasmc.h"
#include "aotw.h"
#include "compile.h"
#include "emit.h"
#include "ir.h"
#include "measure.h"
#include "rvc_stats.h"
#include "wasm_decode.h"
#include "wasmc/error.h"
#include <limits.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* the output reserved for a function's code before it is compiled, as a
 * fraction of its body size (aotw_reserve()), for bodies of at least
 * PRESIZE_MIN_BODY bytes */
#define PRESIZE_NUM 5U
#define PRESIZE_DEN 2U
#define PRESIZE_MIN_BODY 8192U

#ifdef IR_ENABLE_DUMP
#include <stdio.h>
#include <string.h>
#endif

/* the first size of the validator's stacks; doubled while they overflow */
#define VALIDATOR_MIN 256U

/**
 * struct wc_run - The state of one wasmc_compile() run.
 * @module: the module.
 * @flags: the options, a bitmap of WASMC_OPT_*.
 * @res: the result.
 * @user: the caller's allocator.
 * @mem: what the compiler allocates from: @user, counting the work bytes
 *     (aux blocks included).
 * @work_live: work bytes live now.
 * @work_peak: the most work bytes live at once.
 * @func_peak: the most work bytes live at once in the current function.
 * @caps: the validator's stack high-water marks.
 * @writer: the AOT writer.
 * @stats_head: --stats: the table's header is printed.
 * @stats_rows: --stats: the rows printed.
 * @stats_sum: --stats: the column totals (scratch and work: the largest).
 */
typedef struct {
    const wdec_module_t *module;
    uint32_t flags;
    wasmc_result *res;
    const wasmc_allocator *user;
    wasmc_allocator mem;
    uint32_t work_live;
    uint32_t work_peak;
    uint32_t func_peak;
    wdec_stack_depth caps;
    aotw_t *writer;
    bool presize; /* aotw_reserve() before each function (not OUT_IN_PLACE) */
#ifdef IR_ENABLE_DUMP
    bool stats_head;
    uint32_t stats_rows;
    struct {
        uint32_t body, blocks[2], edges[2], insns[2], phis[2], grows;
        uint32_t scratch, work;
    } stats_sum;
#endif
} wc_run;

/**
 * struct ir_build - The IR of one function and how it was sized.
 * @func: the IR.
 * @lim: its limits.
 */
typedef struct {
    ir_func func;
    ir_limits lim;
} ir_build;

/* ------------------------------------------------------------------------ */
/* Memory: the caller's allocator, counting the work bytes                  */
/* ------------------------------------------------------------------------ */

static void count_more(wc_run *run, uint32_t size)
{
    run->work_live += size;
    if (run->work_live > run->work_peak) {
        run->work_peak = run->work_live;
    }
    if (run->work_live > run->func_peak) {
        run->func_peak = run->work_live;
    }
}

/* calls `resize` of the caller's allocator, and counts the bytes it took
 * or gave back */
/* NOLINTNEXTLINE(bugprone-easily-swappable-parameters) */
static void *count(wc_run *run, wasmc_resize_fn resize, void *ptr,
                   uint32_t old_size, uint32_t new_size)
{
    void *block = resize(run->user->ctx, ptr, old_size, new_size);
    if (!new_size) {
        run->work_live -= old_size;
    } else if (block && new_size > old_size) {
        count_more(run, new_size - old_size);
    } else if (block) {
        run->work_live -= old_size - new_size;
    }
    return block;
}

/* NOLINTNEXTLINE(bugprone-easily-swappable-parameters) */
static void *count_work(void *ctx, void *ptr, uint32_t old_size,
                        uint32_t new_size)
{
    wc_run *run = ctx;
    return count(run, run->user->work, ptr, old_size, new_size);
}

/* NOLINTNEXTLINE(bugprone-easily-swappable-parameters) */
static void *count_aux(void *ctx, void *ptr, uint32_t old_size,
                       uint32_t new_size)
{
    wc_run *run = ctx;
    return count(run, run->user->aux, ptr, old_size, new_size);
}

/* NOLINTNEXTLINE(bugprone-easily-swappable-parameters) */
static void *pass_out(void *ctx, void *ptr, uint32_t old_size,
                      uint32_t new_size)
{
    const wc_run *run = ctx;
    return run->user->out(run->user->ctx, ptr, old_size, new_size);
}

static void *work_alloc(wc_run *run, uint32_t size)
{
    return run->mem.work(run->mem.ctx, NULL, 0, size);
}

static void work_free(wc_run *run, void *ptr, uint32_t size)
{
    run->mem.work(run->mem.ctx, ptr, size, 0);
}

/* ------------------------------------------------------------------------ */
/* Validation                                                               */
/* ------------------------------------------------------------------------ */

/* Validates the whole module (wcompile_func() requires it). Its stacks'
 * needs are known only once it completes: it starts with VALIDATOR_MIN
 * bytes, and validates again with twice as many while they overflow. */
static wasmc_err_t validate_module(wc_run *run)
{
    uint32_t size = VALIDATOR_MIN;
    for (;;) {
        uint8_t *stacks = work_alloc(run, size);
        if (!stacks) {
            return WASMC_ERR_OUT_OF_MEMORY;
        }
        wdec_validator_t validator;
        wdec_validator_init(&validator, stacks, size);
        wasmc_err_t err =
            wdec_validate(run->module, &validator, &run->res->func_index);
        work_free(run, stacks, size);
        if ((err == WASMC_ERR_OPD_STACK_OVERFLOW ||
             err == WASMC_ERR_CTRL_STACK_OVERFLOW) &&
            size <= UINT32_MAX / 2U) {
            size *= 2U;
            continue;
        }
        if (!err) {
            run->res->func_index = WASMC_NO_FUNC;
            /* they bound every function's stack depths, so they are the
             * exact capacities the compiler needs */
            run->caps = wdec_validator_max_depth(&validator);
        }
        return err;
    }
}

/* ------------------------------------------------------------------------ */
/* One function                                                             */
/* ------------------------------------------------------------------------ */

/* Measures the function before its IR is built (wmeasure_func()): upper
 * bounds of its blocks, edges and instruction slots, which the IR
 * cannot exceed, and a first capacity of the phi region, only an estimate:
 * the region grows while the IR is built. Fails with WASMC_ERR_IR_* if a
 * bound does not fit the IR's 16-bit ids. The pre-pass's temporary memory
 * (a bitmap of the locals, a byte per control frame) is a work block of its
 * own, freed before it returns. */
static wasmc_err_t measure_func(wc_run *run, const wdec_func_t *func,
                                const wdec_functype_t *ftype, wmeasure_t *meas)
{
    /* (wmeasure_func() rejects more than UINT16_MAX locals before it uses
     * the memory) */
    uint32_t nlocals = ftype->param_count + func->local_count;
    if (nlocals < func->local_count || nlocals > UINT16_MAX) {
        nlocals = UINT16_MAX;
    }
    const uint32_t size =
        (nlocals / CHAR_BIT) + 1U + run->caps.ctrl + 2U + WMEASURE_CONST_TMP;
    uint8_t *tmp = work_alloc(run, size);
    if (!tmp) {
        return WASMC_ERR_OUT_OF_MEMORY;
    }
    wasmc_err_t err =
        wmeasure_func(run->module, func, ftype, run->caps, tmp, size, meas);
    work_free(run, tmp, size);
    if (err) {
        return err;
    }
    if (meas->blocks >= IR_NIL) {
        return WASMC_ERR_IR_BLOCKS;
    }
    if (meas->edges >= IR_NIL) {
        return WASMC_ERR_IR_EDGES;
    }
    if (meas->insn_slots >= IR_MAX_SLOTS) {
        return WASMC_ERR_IR_SLOTS;
    }
    return WASMC_OK;
}

/* The IR limits of the function, from its measurements. */
static ir_limits func_limits(const wmeasure_t *meas)
{
    uint32_t phi = meas->phi_slots;
    if (meas->insn_slots + phi >= IR_MAX_SLOTS) {
        phi = IR_MAX_SLOTS - 1U - meas->insn_slots;
    }
    ir_limits lim;
    lim.insn_slots = (uint16_t)meas->insn_slots;
    lim.phi_slots = (uint16_t)phi;
    lim.max_blocks = (uint16_t)meas->blocks;
    lim.max_edges = (uint16_t)(meas->edges ? meas->edges : 1);
    return lim;
}

#ifdef IR_ENABLE_DUMP
/* --stats: the widths of the function table's columns, and of its three
 * groups (wasm: 3 numbers, IR: 5 pairs, work: 2 numbers) */
enum {
    ST_W_FUNC = 5,
    ST_W_NUM = 7,
    ST_W_PAIR = 7,
    ST_W_WASM = (3 * ST_W_NUM) + 2,
    ST_W_IR = (5 * ST_W_PAIR) + 4,
    ST_W_WORK = (2 * ST_W_NUM) + 1,
    ST_W_ALL = ST_W_FUNC + 2 + ST_W_WASM + 2 + ST_W_IR + 2 + ST_W_WORK,
};

/* --stats: one IR column of the table: "used" if it is all that was
 * reserved, else "used/reserved" */
static void print_pair(uint32_t used, uint32_t reserved)
{
    char pair[sizeof "4294967295/4294967295"];
    if (used == reserved) {
        snprintf(pair, sizeof pair, "%u", used);
    } else {
        snprintf(pair, sizeof pair, "%u/%u", used, reserved);
    }
    printf(" %*s", ST_W_PAIR, pair);
}

static void print_dashes(unsigned width)
{
    for (unsigned i = 0; i < width; i++) {
        putchar('-');
    }
}

/* --stats: a group's title over its columns, "  -- title -----" */
static void print_group(const char *title, unsigned width)
{
    printf("  -- %s ", title);
    print_dashes(width - 4U - (unsigned)strlen(title));
}

static void print_rule(void)
{
    printf("  ");
    print_dashes(ST_W_ALL);
    printf("\n");
}

/* --stats: a section title, "== Title =====...", 80 columns wide */
static void print_title(const char *title)
{
    static const char bar[] = "================================================"
                              "================================";
    const int pad = 80 - 4 - (int)strlen(title);
    printf("== %s %.*s\n\n", title, pad > 0 ? pad : 0, bar);
}

/* --stats: the header of the function table */
static void print_stats_head(void)
{
    static const char *const legend[] = {
        "  One row per compiled function. Sizes in bytes.",
        "",
        "  func         function index (imported functions come first)",
        "",
        "  wasm: the function in the module",
        "    body       code size",
        "    locals     parameters + declared locals",
        "    written    locals assigned by local.set / local.tee",
        "",
        "  IR: the SSA form the compiler builds from it",
        "    blocks     basic blocks",
        "    edges      jumps between blocks",
        "    insns      instruction slots",
        "    phis       phi slots",
        "    grows      times the phi slots ran out and were enlarged",
        "    \"6/18\": 6 used of 18 reserved (shown only when they differ)",
        "",
        "  work: compiler memory (the AOT file not counted)",
        "    scratch    peak of the IR's temporary tables",
        "    peak       peak of all work memory, scratch included",
        "",
        "  total        sums; for scratch and peak, the largest",
    };
    print_title("Functions");
    for (size_t i = 0; i < sizeof legend / sizeof legend[0]; i++) {
        printf("%s\n", legend[i]);
    }
    printf("\n");
    printf("  %*s", ST_W_FUNC, "");
    print_group("wasm", ST_W_WASM);
    print_group("IR", ST_W_IR);
    print_group("work", ST_W_WORK);
    printf("\n");
    printf("  %*s  %*s %*s %*s  %*s %*s %*s %*s %*s  %*s %*s\n", ST_W_FUNC,
           "func", ST_W_NUM, "body", ST_W_NUM, "locals", ST_W_NUM, "written",
           ST_W_PAIR, "blocks", ST_W_PAIR, "edges", ST_W_PAIR, "insns",
           ST_W_PAIR, "phis", ST_W_PAIR, "grows", ST_W_NUM, "scratch", ST_W_NUM,
           "peak");
    print_rule();
}

/* --stats: the table row of the compiled function, measured vs actual
 * sizes, and the most work memory live while it was compiled. The header
 * comes before the first row. */
static void print_stats(wc_run *run, uint32_t funcidx, const wmeasure_t *meas,
                        const ir_build *build)
{
    const ir_func *func = &build->func;
    const uint32_t phis =
        (uint32_t)(func->slots.phi_top - func->slots.phi_base);
    const uint32_t phis_res =
        (uint32_t)(func->slots.max - func->slots.phi_base);
    if (!run->stats_head) {
        run->stats_head = true;
        print_stats_head();
    }
    printf("  %*u  %*u %*u %*u ", ST_W_FUNC, funcidx, ST_W_NUM, meas->body_size,
           ST_W_NUM, meas->nlocals, ST_W_NUM, meas->nwritten);
    print_pair(func->nblocks, meas->blocks);
    print_pair(func->nedges, meas->edges);
    print_pair(func->slots.ninsn, meas->insn_slots);
    print_pair(phis, phis_res);
    printf(" %*u  %*u %*u\n", ST_W_PAIR, func->slots.phi_grows, ST_W_NUM,
           func->scratch.peak, ST_W_NUM, run->func_peak);

    run->stats_rows++;
    run->stats_sum.body += meas->body_size;
    run->stats_sum.blocks[0] += func->nblocks;
    run->stats_sum.blocks[1] += meas->blocks;
    run->stats_sum.edges[0] += func->nedges;
    run->stats_sum.edges[1] += meas->edges;
    run->stats_sum.insns[0] += func->slots.ninsn;
    run->stats_sum.insns[1] += meas->insn_slots;
    run->stats_sum.phis[0] += phis;
    run->stats_sum.phis[1] += phis_res;
    run->stats_sum.grows += func->slots.phi_grows;
    if (func->scratch.peak > run->stats_sum.scratch) {
        run->stats_sum.scratch = func->scratch.peak;
    }
    if (run->func_peak > run->stats_sum.work) {
        run->stats_sum.work = run->func_peak;
    }
}

/* --stats: the totals under the function table (sums; the work columns:
 * the largest), if it has more than one row */
static void print_stats_total(const wc_run *run)
{
    if (run->stats_rows < 2U) {
        return;
    }
    print_rule();
    printf("  %*s  %*u %*s %*s ", ST_W_FUNC, "total", ST_W_NUM,
           run->stats_sum.body, ST_W_NUM, "", ST_W_NUM, "");
    print_pair(run->stats_sum.blocks[0], run->stats_sum.blocks[1]);
    print_pair(run->stats_sum.edges[0], run->stats_sum.edges[1]);
    print_pair(run->stats_sum.insns[0], run->stats_sum.insns[1]);
    print_pair(run->stats_sum.phis[0], run->stats_sum.phis[1]);
    printf(" %*u  %*u %*u\n", ST_W_PAIR, run->stats_sum.grows, ST_W_NUM,
           run->stats_sum.scratch, ST_W_NUM, run->stats_sum.work);
}

/* --dump-ir: the IR of the function, a blank line after all but the last */
static void print_dump(const ir_build *build, uint32_t funcidx, bool last)
{
    printf("=== Function %u ===\n", funcidx);
    ir_dump(&build->func, stdout);
    if (!last) {
        printf("\n");
    }
}
#endif

/* Compiles the defined function `func`, number `funcidx`; `last` if it is
 * the module's last: measures it, builds its IR, sized from the
 * measurements, and emits its code. The IR (whose phi region grows as
 * needed) is freed before it returns; an error after ir_init() jumps to
 * `error`, which frees it. */
static wasmc_err_t compile_function(wc_run *run, uint32_t funcidx,
                                    const wdec_func_t *func, bool last)
{
    wmeasure_t meas = { 0 };
    wdec_functype_t ftype;
    ir_build build;
    run->res->func_index = funcidx;
    /* the output buffer grows for this function's code now, while none of
     * its work memory is live: a heap's realloc that moves it holds both
     * copies for a moment, and at the end of a large function that would be
     * on top of its work memory (nsichneu's main function: 54 + 61 KB of
     * output next to 100 KB of work). Its code is typically 2-2.5 times its
     * body; a short estimate only brings back growth on demand. Only for
     * large bodies: a small function's work memory is small, so a move
     * during it costs little, and reserving ahead for every function made
     * the peak higher for 36 of 176 modules (switch2 +6.8 KB) and lower
     * for none but the large ones. Not for an allocator with
     * WASMC_ALLOC_OUT_IN_PLACE (wasmc_static_allocator()): its output
     * never moves, and an estimate too large would take room from the
     * work blocks. */
    const uint64_t body = (uint64_t)(func->body_end - func->body);
    if (run->presize && body >= PRESIZE_MIN_BODY) {
        aotw_reserve(run->writer, (uint32_t)(body * PRESIZE_NUM / PRESIZE_DEN));
    }
    run->func_peak = run->work_live;
    wasmc_err_t err = wdec_get_type(run->module, func->typeidx, &ftype);
    if (err) {
        return err;
    }
    err = measure_func(run, func, &ftype, &meas);
    if (err) {
        return err;
    }
    build.lim = func_limits(&meas);
    err = ir_init(&build.func, &build.lim, &run->mem);
    if (err) {
        return err; /* (nothing stays allocated) */
    }

    err = wcompile_func(run->module, func, &ftype, &build.func, run->caps);
    if (err) {
        goto error;
    }
#ifdef IR_ENABLE_DUMP
    if (run->flags & WASMC_OPT_DUMP_IR) {
        print_dump(&build, funcidx, last);
    }
#else
    (void)last;
#endif
    err = emit_func(&build.func, run->module, funcidx, &ftype, run->writer,
                    run->flags);
    if (err) {
        goto error;
    }
#ifdef IR_ENABLE_DUMP
    if (run->flags & WASMC_OPT_STATS) {
        print_stats(run, funcidx, &meas, &build);
    }
#endif
    ir_free(&build.func);
    return WASMC_OK;

error:
    ir_free(&build.func);
    return err;
}

/* ------------------------------------------------------------------------ */
/* The module                                                               */
/* ------------------------------------------------------------------------ */

/* Writes the AOT file: the data the writer keeps for the whole module
 * (function offsets, global offsets, canonical type indices) is a work
 * block under every function's. On success the output block is in res;
 * every error jumps to `error`, which frees it (aotw_abort()). Both free
 * the module data. */
static wasmc_err_t compile_module(wc_run *run)
{
    /* the writer's bookkeeping, not part of the file: offsets and indices.
     * It lives from aotw_begin() to aotw_end(), across out() calls, so
     * it cannot be an aux block: a work block, the oldest, it never grows */
    const uint32_t mod = aotw_module_data_size(run->module);
    void *data = mod ? work_alloc(run, mod) : NULL;
    if (mod && !data) {
        return WASMC_ERR_OUT_OF_MEMORY;
    }
    const uint32_t nfunc = wdec_func_count(run->module);
    uint32_t funcidx = wdec_imported_func_count(run->module);
    wdec_func_iter_t func_it;
    wdec_func_t func;
    uint32_t out_size = 0;
    aotw_t writer;
#ifdef IR_ENABLE_DUMP
    rvc_stats rvc_counts = { 0 }; /* --stats */
#endif
    run->writer = &writer;
    wasmc_err_t err = aotw_begin(&writer, run->module, &run->mem, data,
                                 !(run->flags & WASMC_OPT_NO_RVC));
    if (err) {
        goto error;
    }
#ifdef IR_ENABLE_DUMP
    if (run->flags & WASMC_OPT_STATS) {
        writer.stats = &rvc_counts;
    }
#endif

    WDEC_FOR_EACH_FUNC(func_it, func, run->module) {
        err = compile_function(run, funcidx, &func, funcidx == nfunc - 1);
        if (err) {
            goto error;
        }
        funcidx++;
    }
    err = wdec_func_iter_err(&func_it);
    if (err) {
        goto error;
    }

    run->res->func_index = WASMC_NO_FUNC;
    err = aotw_end(&writer, &out_size);
    if (err) {
        goto error;
    }
#ifdef IR_ENABLE_DUMP
    if (writer.stats) {
        print_stats_total(run);
        rvc_stats_print(writer.stats);
    }
#endif
    run->writer = NULL;
    if (mod) {
        work_free(run, data, mod);
    }
    run->res->out = writer.buf;
    run->res->out_size = out_size;
    run->res->out_cap = writer.cap;
    return WASMC_OK;

error:
    run->writer = NULL;
    if (mod) {
        work_free(run, data, mod);
    }
    aotw_abort(&writer);
    return err;
}

wasmc_err_t wasmc_compile(const uint8_t *wasm, uint32_t wasm_len,
                          const wasmc_allocator *mem, uint32_t flags,
                          wasmc_result *res)
{
    wasmc_result dummy;
    wdec_module_t module;

    if (!res) {
        res = &dummy;
    }
    res->out = NULL;
    res->out_size = 0;
    res->out_cap = 0;
    res->work_peak = 0;
    res->func_index = WASMC_NO_FUNC;

    if (!wasm || !mem || !mem->work || !mem->aux || !mem->out) {
        return WASMC_ERR_INVALID_ARG;
    }
    wasmc_err_t err = wdec_decode(&module, wasm, wasm_len);
    if (err) {
        return err;
    }
    wc_run run = {
        .module = &module,
        .flags = flags,
        .res = res,
        .user = mem,
        .presize = !(mem->flags & WASMC_ALLOC_OUT_IN_PLACE),
    };
    run.mem.ctx = &run;
    run.mem.work = count_work;
    run.mem.aux = count_aux;
    run.mem.out = pass_out;
    run.mem.flags = mem->flags;

    err = validate_module(&run);
    if (err) {
        res->work_peak = run.work_peak;
        return err;
    }

    err = compile_module(&run);
    res->work_peak = run.work_peak;
    return err;
}

/*
 * wasmc - WebAssembly to 32-bit RISC-V on-device AOT compiler WAMR compatible
 * Copyright (C) 2025-2026  Luca Orlandello
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
/* ir.c - see ir.h */
#include "ir.h"
#include "wasmc/error.h"
#include "wasmc/wasmc.h"

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#ifdef IR_ENABLE_DUMP
#include <stdio.h>
#endif

/* ------------------------------------------------------------------------ */
/* Op info table                                                            */
/* ------------------------------------------------------------------------ */

#define IR_X_INFO(id, name, attr, mask) \
    [IR_OP_##id] = (uint8_t)((mask) | ((attr) << IR_INFO_VMASK_BITS)),
const uint8_t ir_op_info[IR_OP__COUNT] = { IR_OPCODES(IR_X_INFO) };
#undef IR_X_INFO

/* ------------------------------------------------------------------------ */
/* Internal helpers                                                         */
/* ------------------------------------------------------------------------ */

#define SLOT_SIZE sizeof(ir_insn)
#define MEM_ALIGN 8 /* of the arena and of the scratch chunks */

/**
 * define SLOTS_MAX - Largest size of the slot array, in slots.
 *
 * The slot ids are 0..IR_MAX_SLOTS - 2, so the array never has more slots.
 */
#define SLOTS_MAX (IR_MAX_SLOTS - 1U)

/**
 * define PHI_GROW_MIN - Fewest phi slots added each time the phi region grows.
 */
#define PHI_GROW_MIN 16U

/**
 * define CHUNK_MIN - Size of the smallest scratch chunk, header included.
 *
 * Each next chunk is twice the previous, up to CHUNK_MAX.
 * ir_scratch_reserve() makes chunks of the exact size instead.
 */
#define CHUNK_MIN 256U

/**
 * define CHUNK_MAX - Size of the largest doubled scratch chunk.
 *
 * It bounds the bytes left unused at the end of a chunk; a larger
 * allocation gets a chunk of its own size.
 */
#define CHUNK_MAX 4096U

/**
 * struct ir_chunk - Header of a scratch chunk, at its start.
 * @prev: the chunk below, or NULL if none.
 * @prev_scratch: the chunk below's memory, or NULL.
 * @prev_cap: its capacity.
 * @prev_used: the bytes used in it when this chunk was allocated.
 * @size: bytes of this chunk, header included, as allocated.
 * @aux: it is an aux block (wasmc_allocator.aux), not a work block.
 * @exact: it was made for ir_scratch_reserve(), of the exact size.
 */
struct ir_chunk {
    struct ir_chunk *prev;
    uint8_t *prev_scratch;
    uint32_t prev_cap;
    uint32_t prev_used;
    uint32_t size;
    bool aux;
    bool exact;
};

/**
 * set_err() - Record an error of the IR.
 * @func: the IR.
 * @err: the error.
 *
 * Only the first error is kept: once func->err is set, later ones are
 * dropped, and every builder call becomes a no-op.
 */
static void set_err(ir_func *func, wasmc_err_t err)
{
    if (func->err == WASMC_OK) {
        func->err = (uint8_t)err;
    }
}

/**
 * align_up() - Round a size up to an alignment.
 * @val: the size.
 * @alignment: the alignment, a power of two.
 *
 * Return: @val rounded up to a multiple of @alignment.
 */
static size_t align_up(size_t val, size_t alignment)
{
    return (val + alignment - 1) & ~(alignment - 1);
}

/**
 * alloc_up() - Reserve slots in the low (instruction) region.
 * @func: the IR.
 * @n: number of contiguous slots.
 *
 * The low region grows up from slot 0 and may not reach the phi region,
 * which starts at func->slots.phi_base.
 *
 * Return: the first slot, or IR_NIL on an earlier error or if the region
 * is full (%WASMC_ERR_IR_SLOTS).
 */
static ir_ref alloc_up(ir_func *func, unsigned n)
{
    if (func->err) {
        return IR_NIL;
    }
    if ((unsigned)func->slots.ninsn + n > func->slots.phi_base) {
        set_err(func, WASMC_ERR_IR_SLOTS);
        return IR_NIL;
    }
    ir_ref ref = func->slots.ninsn;
    func->slots.ninsn = (uint16_t)(func->slots.ninsn + n);
    return ref;
}

/**
 * grow_phis() - Enlarge the slot array for the phi region.
 * @func: the IR.
 * @n: phi slots that must fit above func->slots.phi_top.
 *
 * The array grows by half the capacity of the phi region, at least
 * PHI_GROW_MIN slots and at most up to SLOTS_MAX. It is the newest work
 * block until the IR is finalized, so wasmc_allocator.work can resize it;
 * it may move, so func->insn must be re-read.
 *
 * Return: true on success; false with func->err set to
 * %WASMC_ERR_IR_STATE (IR already finalized), %WASMC_ERR_IR_SLOTS (more
 * than SLOTS_MAX slots) or %WASMC_ERR_OUT_OF_MEMORY.
 */
static bool grow_phis(ir_func *func, unsigned n)
{
    const unsigned need = (unsigned)func->slots.phi_top + n;
    if (func->build.finalized || need > SLOTS_MAX) {
        set_err(func, func->build.finalized ? WASMC_ERR_IR_STATE :
                                              WASMC_ERR_IR_SLOTS);
        return false;
    }
    const unsigned cap = (unsigned)func->slots.max - func->slots.phi_base;
    unsigned slots =
        func->slots.max + (cap / 2U > PHI_GROW_MIN ? cap / 2U : PHI_GROW_MIN);
    if (slots < need) {
        slots = need;
    }
    if (slots > SLOTS_MAX) {
        slots = SLOTS_MAX;
    }
    ir_insn *insn = func->mem->work(func->mem->ctx, func->insn,
                                    (uint32_t)(func->slots.max * SLOT_SIZE),
                                    (uint32_t)(slots * SLOT_SIZE));
    if (!insn) {
        set_err(func, WASMC_ERR_OUT_OF_MEMORY);
        return false;
    }
    func->insn = insn;
    func->slots.max = (uint16_t)slots;
    func->slots.phi_grows++;
    return true;
}

/**
 * alloc_phi() - Reserve slots in the phi region.
 * @func: the IR.
 * @n: number of contiguous slots.
 *
 * Grows the slot array if needed (grow_phis()), which may move it.
 *
 * Return: the lowest slot, or IR_NIL on error.
 */
static ir_ref alloc_phi(ir_func *func, unsigned n)
{
    if (func->err) {
        return IR_NIL;
    }
    if ((unsigned)func->slots.phi_top + n > func->slots.max &&
        !grow_phis(func, n)) {
        return IR_NIL;
    }
    ir_ref ref = func->slots.phi_top;
    func->slots.phi_top = (uint16_t)(func->slots.phi_top + n);
    return ref;
}

/**
 * alloc_in_block() - Reserve slots for an instruction in the open block.
 * @func: the IR.
 * @n: slots of the instruction, header and ext slots.
 *
 * Return: the first slot, or IR_NIL on error: %WASMC_ERR_IR_STATE if no
 * block is open or it already has its terminator, else as alloc_up().
 */
static ir_ref alloc_in_block(ir_func *func, unsigned n)
{
    if (func->err) {
        return IR_NIL;
    }
    if (func->build.cur == IR_NIL || func->build.terminated) {
        set_err(func, WASMC_ERR_IR_STATE);
        return IR_NIL;
    }
    return alloc_up(func, n);
}

/*
 * Packed lists: call arguments, br_table targets and phi arguments are
 * u16 entries stored PACK_PER_SLOT to an ext slot, entry i in slot
 * i / PACK_PER_SLOT at bit IR_OPND_BITS * (i % PACK_PER_SLOT).
 */
enum { PACK_PER_SLOT = 4 };

/**
 * pack_shift() - Bit offset of a packed entry in its slot.
 * @idx: index of the entry in the list.
 *
 * Return: the shift of entry @idx.
 */
static unsigned pack_shift(unsigned idx)
{
    return (idx % PACK_PER_SLOT) * IR_OPND_BITS;
}

/**
 * pack_set() - Store a packed entry.
 * @base: first slot of the list.
 * @idx: index of the entry.
 * @val: its new value.
 */
static void pack_set(ir_insn *base, unsigned idx, uint16_t val)
{
    const ir_insn mask = (ir_insn)UINT16_MAX << pack_shift(idx);
    ir_insn *slot = &base[idx / PACK_PER_SLOT];
    *slot = (*slot & ~mask) | ((ir_insn)val << pack_shift(idx));
}

/**
 * pack_get() - Load a packed entry.
 * @base: first slot of the list.
 * @idx: index of the entry.
 *
 * Return: the value of entry @idx.
 */
static uint16_t pack_get(const ir_insn *base, unsigned idx)
{
    return (uint16_t)(base[idx / PACK_PER_SLOT] >> pack_shift(idx));
}

/**
 * pack_slots() - Slots taken by a packed list.
 * @n: number of entries.
 *
 * Return: the ext slots that hold @n entries.
 */
static unsigned pack_slots(unsigned n)
{
    return (n + PACK_PER_SLOT - 1U) / PACK_PER_SLOT;
}

/**
 * pack_fill_nil() - Set every entry of a packed list to IR_NIL.
 * @base: first slot of the list.
 * @nslots: slots of the list.
 *
 * An entry left unset reads as IR_NIL, so an incomplete list can be told
 * apart (ir_phi_try_trivial()).
 */
static void pack_fill_nil(ir_insn *base, unsigned nslots)
{
    for (unsigned i = 0; i < nslots; i++) {
        base[i] = ~(ir_insn)0;
    }
}

/**
 * is_mem_op() - Whether an opcode is a load or a store.
 * @opcode: the IR_OP_* opcode.
 *
 * Return: nonzero for IR_OP_LOAD..IR_OP_STORE32, which may take a wide
 * offset in an ext slot (%IR_FL_WIDE).
 */
static int is_mem_op(unsigned opcode)
{
    return opcode >= IR_OP_LOAD && opcode <= IR_OP_STORE32;
}

/* ------------------------------------------------------------------------ */
/* Lifecycle                                                                */
/* ------------------------------------------------------------------------ */

/**
 * ir_init() - Allocate the IR of one function.
 * @func: the IR to set up; zeroed first.
 * @lim: capacities: blocks, edges, instruction and phi slots.
 * @alloc: the allocator; kept in func->mem until ir_free().
 *
 * Takes two work blocks from @alloc: the blocks/edges/layout arena, then
 * the slot array (@lim->insn_slots + @lim->phi_slots slots), which stays
 * the newest work block while the IR is built, so that the phi region can
 * grow. The scratch starts empty and goes on in chunks (push_chunk()).
 *
 * Return: %WASMC_OK; %WASMC_ERR_IR_MEM if @alloc is NULL or the limits are
 * out of range; %WASMC_ERR_OUT_OF_MEMORY. On failure func->err holds the
 * error and nothing stays allocated.
 */
wasmc_err_t ir_init(ir_func *func, const ir_limits *lim,
                    const wasmc_allocator *alloc)
{
    /* arena layout: blocks | edges | layout; the slot array is apart */
    memset(func, 0, sizeof *func);
    const uint32_t slots = (uint32_t)lim->insn_slots + lim->phi_slots;
    if (!alloc || lim->max_blocks >= IR_NIL || lim->max_edges >= IR_NIL ||
        slots == 0 || slots > SLOTS_MAX) {
        func->err = WASMC_ERR_IR_MEM;
        return WASMC_ERR_IR_MEM;
    }
    size_t size = (size_t)lim->max_blocks * sizeof(ir_block);
    size += (size_t)lim->max_edges * sizeof(ir_edge);
    size += (size_t)lim->max_blocks * sizeof(uint16_t);
    size = align_up(size ? size : 1U, MEM_ALIGN);
    func->mem = alloc;
    func->arena.base = alloc->work(alloc->ctx, NULL, 0, (uint32_t)size);
    if (!func->arena.base) {
        func->err = WASMC_ERR_OUT_OF_MEMORY;
        return WASMC_ERR_OUT_OF_MEMORY;
    }
    func->arena.size = (uint32_t)size;
    func->insn =
        alloc->work(alloc->ctx, NULL, 0, (uint32_t)(slots * SLOT_SIZE));
    if (!func->insn) {
        ir_free(func);
        func->err = WASMC_ERR_OUT_OF_MEMORY;
        return WASMC_ERR_OUT_OF_MEMORY;
    }
    uint8_t *ptr = (uint8_t *)func->arena.base;
    func->blocks = (ir_block *)ptr;
    ptr += (size_t)lim->max_blocks * sizeof(ir_block);
    func->edges = (ir_edge *)ptr;
    ptr += (size_t)lim->max_edges * sizeof(ir_edge);
    func->layout = (uint16_t *)ptr;
    func->slots.max = (uint16_t)slots;
    func->arena.max_blocks = lim->max_blocks;
    func->arena.max_edges = lim->max_edges;
    func->slots.phi_base = lim->insn_slots;
    func->slots.phi_top = lim->insn_slots;
    func->build.cur = IR_NIL;
    return WASMC_OK;
}

/**
 * ir_free() - Free the IR.
 * @func: the IR.
 *
 * Frees the scratch chunks, the slot array and the arena. Safe after a
 * failed ir_init(), and when called again.
 */
void ir_free(ir_func *func)
{
    const wasmc_allocator *mem = func->mem;
    if (!mem) {
        return;
    }
    ir_scratch_release(func, 0);
    if (func->insn) {
        mem->work(mem->ctx, func->insn, (uint32_t)(func->slots.max * SLOT_SIZE),
                  0);
        func->insn = NULL;
    }
    if (func->arena.base) {
        mem->work(mem->ctx, func->arena.base, func->arena.size, 0);
        func->arena.base = NULL;
    }
}

/**
 * push_chunk() - Go on with the scratch in a new chunk.
 * @func: the IR.
 * @layout: the allocation the chunk must hold.
 * @exact: make the chunk just large enough for @layout.
 *
 * The chunk is twice the current one, or CHUNK_MIN after none or after an
 * exact one, at most CHUNK_MAX, or more if @layout needs it. If @exact,
 * or if that size cannot be allocated, it is just enough for @layout.
 * Before ir_finalize() it is an aux block, since the slot array must stay
 * the newest work block; after it, a work block.
 *
 * Return: true on success, false with %WASMC_ERR_OUT_OF_MEMORY.
 */
static bool push_chunk(ir_func *func, ir_layout layout, bool exact)
{
    const size_t header = align_up(sizeof(struct ir_chunk), MEM_ALIGN);
    const uint64_t want = header + ir_scratch_end(0, layout);
    uint64_t size = func->scratch.chunk && !func->scratch.chunk->exact ?
                        2U * (uint64_t)func->scratch.chunk->size :
                        CHUNK_MIN;
    if (size > CHUNK_MAX) {
        size = CHUNK_MAX;
    }
    if (size < want || exact) {
        size = want;
    }
    /* while the slot array may grow, it must stay the newest work block */
    const bool aux = !func->build.finalized;
    const wasmc_resize_fn alloc = aux ? func->mem->aux : func->mem->work;
    struct ir_chunk *chunk = NULL;
    if (size <= UINT32_MAX) {
        chunk = alloc(func->mem->ctx, NULL, 0, (uint32_t)size);
        if (!chunk && size > want) {
            size = want;
            chunk = alloc(func->mem->ctx, NULL, 0, (uint32_t)size);
        }
    }
    if (!chunk) {
        set_err(func, WASMC_ERR_OUT_OF_MEMORY);
        return false;
    }
    chunk->prev = func->scratch.chunk;
    chunk->prev_scratch = func->scratch.buf;
    chunk->prev_cap = func->scratch.cap;
    chunk->prev_used = func->scratch.used;
    chunk->size = (uint32_t)size;
    chunk->aux = aux;
    chunk->exact = exact;
    func->scratch.chunk = chunk;
    func->scratch.base += func->scratch.used;
    func->scratch.buf = (uint8_t *)chunk + header;
    func->scratch.cap = (uint32_t)(size - header);
    func->scratch.used = 0;
    return true;
}

/**
 * extend_chunk() - Enlarge the current scratch chunk in place.
 * @func: the IR.
 * @end: scratch bytes the chunk must hold.
 *
 * Only an aux block can grow in place (wasmc_allocator.aux never moves
 * one); func->err is left untouched on failure.
 *
 * Return: true if the chunk now holds @end bytes, false otherwise.
 */
static bool extend_chunk(ir_func *func, uint64_t end)
{
    struct ir_chunk *chunk = func->scratch.chunk;
    if (!chunk || !chunk->aux) {
        return false;
    }
    const uint64_t added =
        align_up((size_t)(end - func->scratch.cap), MEM_ALIGN);
    const uint64_t size = (uint64_t)chunk->size + added;
    if (size > UINT32_MAX ||
        !func->mem->aux(func->mem->ctx, chunk, chunk->size, (uint32_t)size)) {
        return false;
    }
    chunk->size = (uint32_t)size;
    func->scratch.cap += (uint32_t)added;
    return true;
}

/**
 * ir_scratch_alloc() - Allocate from the scratch.
 * @func: the IR.
 * @layout: size and alignment of the allocation (alignment up to MEM_ALIGN).
 *
 * Takes the allocation from the current chunk, else enlarges that chunk in
 * place (extend_chunk()), else goes on in a new one (push_chunk()). Updates
 * func->scratch.peak.
 *
 * Return: the memory, or NULL with func->err set: the IR's earlier error,
 * or %WASMC_ERR_OUT_OF_MEMORY if no chunk could be allocated.
 */
void *ir_scratch_alloc(ir_func *func, ir_layout layout)
{
    if (func->err) {
        return NULL;
    }
    uint64_t end = ir_scratch_end(func->scratch.used, layout);
    if ((end > func->scratch.cap || !func->scratch.buf) &&
        !extend_chunk(func, end)) {
        if (!push_chunk(func, layout, false)) {
            return NULL;
        }
        end = ir_scratch_end(0, layout);
    }
    func->scratch.used = (uint32_t)end;
    if (ir_scratch_mark(func) > func->scratch.peak) {
        func->scratch.peak = ir_scratch_mark(func);
    }
    return func->scratch.buf + (end - layout.size);
}

/**
 * ir_scratch_reserve() - Make room for the next scratch allocations.
 * @func: the IR.
 * @bytes: scratch the next allocations will take, padding included, as
 *     ir_scratch_end() counts it.
 *
 * A hint: if the current chunk is short of @bytes, it is enlarged in place
 * or followed by one of the exact size, so that the allocations share one
 * chunk rather than leave unused bytes at the end of smaller ones. A wrong
 * count only costs memory. On failure func->err is set, as for
 * ir_scratch_alloc().
 */
void ir_scratch_reserve(ir_func *func, uint32_t bytes)
{
    if (func->err || !bytes ||
        (func->scratch.buf &&
         func->scratch.cap - func->scratch.used >= bytes)) {
        return;
    }
    if (!extend_chunk(func, (uint64_t)func->scratch.used + bytes)) {
        push_chunk(func, (ir_layout){ .size = bytes, .align = 1 }, true);
    }
}

/**
 * ir_scratch_release() - Free the scratch back to a mark.
 * @func: the IR.
 * @mark: an earlier ir_scratch_mark(); 0 frees all the scratch.
 *
 * Frees what was allocated since @mark, and the chunks that held it.
 */
void ir_scratch_release(ir_func *func, uint32_t mark)
{
    /* a chunk that starts at or above `mark` holds nothing from before
     * it, so it is freed: also an empty one made by ir_scratch_reserve(),
     * whose reservation is then lost */
    while (func->scratch.chunk && mark <= func->scratch.base) {
        struct ir_chunk *chunk = func->scratch.chunk;
        func->scratch.chunk = chunk->prev;
        func->scratch.buf = chunk->prev_scratch;
        func->scratch.cap = chunk->prev_cap;
        func->scratch.base -= chunk->prev_used;
        const wasmc_resize_fn resize = chunk->aux ? func->mem->aux :
                                                    func->mem->work;
        resize(func->mem->ctx, chunk, chunk->size, 0);
    }
    func->scratch.used = mark - func->scratch.base;
}

/* ------------------------------------------------------------------------ */
/* Blocks                                                                   */
/* ------------------------------------------------------------------------ */

/**
 * ir_block_new() - Create a block.
 * @func: the IR.
 *
 * The block is a label: it may be branched to before it is begun.
 *
 * Return: the block, or IR_NIL on error (%WASMC_ERR_IR_BLOCKS if
 * @func's blocks are exhausted).
 */
ir_blk ir_block_new(ir_func *func)
{
    if (func->err) {
        return IR_NIL;
    }
    if (func->nblocks >= func->arena.max_blocks) {
        set_err(func, WASMC_ERR_IR_BLOCKS);
        return IR_NIL;
    }
    ir_blk ident = func->nblocks++;
    ir_block *block = &func->blocks[ident];
    block->first = block->end = block->term = block->phi_head =
        block->pred_head = IR_NIL;
    block->npreds = 0;
    return ident;
}

/**
 * ir_block_end() - Close the open block.
 * @func: the IR.
 *
 * Records where the block's body ends. Does nothing if no block is open.
 * A block left without a terminator is caught by ir_finalize().
 */
void ir_block_end(ir_func *func)
{
    if (func->build.cur == IR_NIL) {
        return;
    }
    func->blocks[func->build.cur].end = func->slots.ninsn;
    func->build.cur = IR_NIL;
    func->build.terminated = 0;
}

/**
 * ir_block_begin() - Start emitting into a block.
 * @func: the IR.
 * @blk: the block, from ir_block_new().
 *
 * Closes the open block, if any. Blocks are laid out in the order they are
 * begun. Sets %WASMC_ERR_IR_STATE if @blk does not exist or was already
 * begun.
 */
void ir_block_begin(ir_func *func, ir_blk blk)
{
    if (func->err) {
        return;
    }
    ir_block_end(func);
    if (blk >= func->nblocks || func->blocks[blk].first != IR_NIL ||
        func->nlayout >= func->arena.max_blocks) {
        set_err(func, WASMC_ERR_IR_STATE);
        return;
    }
    func->layout[func->nlayout++] = blk;
    func->blocks[blk].first = func->slots.ninsn;
    func->build.cur = blk;
    func->build.terminated = 0;
}

/**
 * add_edge() - Add a CFG edge from the current block.
 * @func: the IR.
 * @dest: the successor.
 *
 * Called by the terminators, once the current block is terminated. The
 * edge goes to the head of @dest's predecessor chain.
 * Sets %WASMC_ERR_IR_STATE if @dest does not exist, %WASMC_ERR_IR_EDGES if
 * the edges are exhausted.
 */
static void add_edge(ir_func *func, ir_blk dest)
{
    if (func->err) {
        return;
    }
    if (dest >= func->nblocks) {
        set_err(func, WASMC_ERR_IR_STATE);
        return;
    }
    if (func->nedges >= func->arena.max_edges) {
        set_err(func, WASMC_ERR_IR_EDGES);
        return;
    }
    uint16_t edge = func->nedges++;
    func->edges[edge].from = func->build.cur;
    func->edges[edge].next = func->blocks[dest].pred_head;
    func->blocks[dest].pred_head = edge;
    func->blocks[dest].npreds++;
}

/* ------------------------------------------------------------------------ */
/* Emission                                                                 */
/* ------------------------------------------------------------------------ */

/**
 * emit1() - Emit a one-slot instruction in the open block.
 * @func: the IR.
 * @insn: the instruction.
 *
 * Return: its slot, or IR_NIL on error.
 */
static ir_ref emit1(ir_func *func, ir_insn insn)
{
    ir_ref ref = alloc_in_block(func, 1);
    if (ref != IR_NIL) {
        func->insn[ref] = insn;
    }
    return ref;
}

/**
 * emit_term() - Emit the terminator of the open block.
 * @func: the IR.
 * @insn: its header.
 *
 * Reserves ir_insn_len(@insn) slots: the ext slots of a br_table are left
 * for the caller to fill. The block is then terminated.
 *
 * Return: the slot of the header, or IR_NIL on error.
 */
static ir_ref emit_term(ir_func *func, ir_insn insn)
{
    ir_ref ref = alloc_in_block(func, ir_insn_len(insn));
    if (ref == IR_NIL) {
        return IR_NIL;
    }
    func->insn[ref] = insn;
    func->blocks[func->build.cur].term = ref;
    func->build.terminated = 1;
    return ref;
}

/**
 * ir_emit_param() - Emit a function parameter.
 * @func: the IR.
 * @type: its IR_T_* type.
 * @index: its index among the parameters.
 *
 * Return: the value, or IR_NIL on error.
 */
ir_ref ir_emit_param(ir_func *func, unsigned type, unsigned index)
{
    return emit1(func, ir_mk(IR_OP_PARAM, type, 0, index, 0, 0));
}

/**
 * emit_const() - Emit a constant, or reuse an equal one.
 * @func: the IR.
 * @head: header of the constant.
 * @bits: the 64 bits of its ext slot, if @wide.
 * @wide: it is a CONST64, with an ext slot.
 * @type: its IR_T_* type, for func->build.const_cache.
 * @val: its value, for func->build.const_cache.
 *
 * An equal constant already emitted in the function is reused if
 * func->build.const_cache has it. Constants have no location (the code generator
 * rematerializes them at each use), so one in any block serves every
 * block. keccak's main function has 1855 i64.const of 47 values, 3710 of
 * its 8019 slots; nsichneu's 3291 i32.const of 12 values over 759 blocks.
 *
 * Return: the constant, or IR_NIL on error.
 */
static ir_ref emit_const(ir_func *func, ir_insn head, uint64_t bits, bool wide,
                         unsigned type, uint64_t val)
{
    if (func->err) {
        return IR_NIL;
    }
    unsigned idx = ir_const_cache_idx(type, val);
    ir_ref ref = func->build.const_cache[idx];
    if (func->build.cur != IR_NIL && !func->build.terminated &&
        ref < func->slots.ninsn && func->insn[ref] == head &&
        (!wide || func->insn[ref + 1] == bits)) {
        return ref;
    }
    ref = alloc_in_block(func, wide ? 2U : 1U);
    if (ref == IR_NIL) {
        return IR_NIL;
    }
    func->insn[ref] = head;
    if (wide) {
        func->insn[ref + 1] = bits;
    }
    func->build.const_cache[idx] = ref;
    return ref;
}

/**
 * ir_emit_const32() - Emit a 32-bit constant.
 * @func: the IR.
 * @type: %IR_T_I32 or %IR_T_F32.
 * @bits: its bits.
 *
 * An equal constant already emitted is returned again (emit_const()).
 *
 * Return: the constant, or IR_NIL on error.
 */
ir_ref ir_emit_const32(ir_func *func, unsigned type, uint32_t bits)
{
    return emit_const(func, ir_const_head(0, type, bits), 0, false, type, bits);
}

/**
 * ir_emit_i64() - Emit an i64 constant.
 * @func: the IR.
 * @bits: its value.
 *
 * An equal constant already emitted is returned again (emit_const()).
 *
 * Return: the constant, or IR_NIL on error.
 */
ir_ref ir_emit_i64(ir_func *func, uint64_t bits)
{
    return emit_const(func, ir_const_head(1, IR_T_I64, 0), bits, true, IR_T_I64,
                      bits);
}

/**
 * ir_emit_f64() - Emit an f64 constant.
 * @func: the IR.
 * @bits: its bits.
 *
 * An equal constant already emitted is returned again (emit_const()).
 *
 * Return: the constant, or IR_NIL on error.
 */
ir_ref ir_emit_f64(ir_func *func, uint64_t bits)
{
    return emit_const(func, ir_const_head(1, IR_T_F64, 0), bits, true, IR_T_F64,
                      bits);
}

/**
 * ir_emit_unary() - Emit a unary or conversion operation.
 * @func: the IR.
 * @opcode: the IR_OP_* opcode.
 * @type: the IR_T_* result type.
 * @op_a: the operand.
 *
 * Return: the value, or IR_NIL on error.
 */
ir_ref ir_emit_unary(ir_func *func, unsigned opcode, unsigned type, ir_ref op_a)
{
    return emit1(func, ir_mk(opcode, type, 0, op_a, 0, 0));
}

/**
 * ir_emit_binary() - Emit a binary operation.
 * @func: the IR.
 * @opcode: the IR_OP_* opcode.
 * @type: the IR_T_* result type.
 * @op_a: the first operand.
 * @op_b: the second operand.
 *
 * Return: the value, or IR_NIL on error.
 */
ir_ref ir_emit_binary(ir_func *func, unsigned opcode, unsigned type,
                      ir_ref op_a, ir_ref op_b)
{
    return emit1(func, ir_mk(opcode, type, 0, op_a, op_b, 0));
}

/**
 * ir_emit_select() - Emit a select.
 * @func: the IR.
 * @type: the IR_T_* result type.
 * @if_true: the value if @cond is nonzero.
 * @if_false: the value if @cond is zero.
 * @cond: the i32 condition.
 *
 * Return: the value, or IR_NIL on error.
 */
ir_ref ir_emit_select(ir_func *func, unsigned type, ir_ref if_true,
                      ir_ref if_false, ir_ref cond)
{
    return emit1(func, ir_mk(IR_OP_SELECT, type, 0, if_true, if_false, cond));
}

/**
 * ir_emit_load() - Emit a load from the linear memory.
 * @func: the IR.
 * @opcode: IR_OP_LOAD..IR_OP_LOAD32_U.
 * @type: the IR_T_* result type (I32, I64, F32 or F64).
 * @addr: the i32 address.
 * @offset: the static offset.
 *
 * An offset above UINT16_MAX goes in an ext slot (%IR_FL_WIDE).
 *
 * Return: the value, or IR_NIL on error (%WASMC_ERR_IR_STATE for an
 * @opcode out of range).
 */
ir_ref ir_emit_load(ir_func *func, unsigned opcode, unsigned type, ir_ref addr,
                    uint32_t offset)
{
    if (opcode < IR_OP_LOAD || opcode > IR_OP_LOAD32_U) {
        set_err(func, WASMC_ERR_IR_STATE);
        return IR_NIL;
    }
    if (offset <= UINT16_MAX) {
        return emit1(func, ir_mk(opcode, type, 0, addr, 0, offset));
    }
    ir_ref ref = alloc_in_block(func, 2);
    if (ref == IR_NIL) {
        return IR_NIL;
    }
    func->insn[ref] = ir_mk(opcode, type, IR_FL_WIDE, addr, 0, 0);
    func->insn[ref + 1] = offset;
    return ref;
}

/**
 * ir_emit_store() - Emit a store to the linear memory.
 * @func: the IR.
 * @opcode: IR_OP_STORE..IR_OP_STORE32.
 * @addr: the i32 address.
 * @value: the value stored; it gives the stored type.
 * @offset: the static offset.
 *
 * An offset above UINT16_MAX goes in an ext slot (%IR_FL_WIDE). Sets
 * %WASMC_ERR_IR_STATE for an @opcode out of range or an invalid @value.
 */
void ir_emit_store(ir_func *func, unsigned opcode, ir_ref addr, ir_ref value,
                   uint32_t offset)
{
    if (func->err) {
        return;
    }
    if (opcode < IR_OP_STORE || opcode > IR_OP_STORE32 ||
        value >= ir_nslots(func)) {
        set_err(func, WASMC_ERR_IR_STATE);
        return;
    }
    unsigned type = ir_ty(func->insn[value]);
    if (offset <= UINT16_MAX) {
        emit1(func, ir_mk(opcode, type, 0, addr, value, offset));
        return;
    }
    ir_ref ref = alloc_in_block(func, 2);
    if (ref == IR_NIL) {
        return;
    }
    func->insn[ref] = ir_mk(opcode, type, IR_FL_WIDE, addr, value, 0);
    func->insn[ref + 1] = offset;
}

/**
 * ir_emit_mem_size() - Emit memory.size.
 * @func: the IR.
 *
 * Return: the i32 size in pages, or IR_NIL on error.
 */
ir_ref ir_emit_mem_size(ir_func *func)
{
    return emit1(func, ir_mk(IR_OP_MEM_SIZE, IR_T_I32, 0, 0, 0, 0));
}

/**
 * ir_emit_mem_grow() - Emit memory.grow.
 * @func: the IR.
 * @delta: the i32 number of pages to add.
 *
 * Return: the i32 result (old size, or -1), or IR_NIL on error.
 */
ir_ref ir_emit_mem_grow(ir_func *func, ir_ref delta)
{
    return emit1(func, ir_mk(IR_OP_MEM_GROW, IR_T_I32, 0, delta, 0, 0));
}

/**
 * ir_emit_global_get() - Emit global.get.
 * @func: the IR.
 * @type: the IR_T_* type of the global.
 * @index: the global index, split over operands b and c (ir_bc32()).
 *
 * Return: the value, or IR_NIL on error.
 */
ir_ref ir_emit_global_get(ir_func *func, unsigned type, uint32_t index)
{
    return emit1(func, ir_mk(IR_OP_GLOBAL_GET, type, 0, 0, ir_lo16(index),
                             ir_hi16(index)));
}

/**
 * ir_emit_global_set() - Emit global.set.
 * @func: the IR.
 * @index: the global index, split over operands b and c (ir_bc32()).
 * @value: the value stored.
 */
void ir_emit_global_set(ir_func *func, uint32_t index, ir_ref value)
{
    emit1(func, ir_mk(IR_OP_GLOBAL_SET, IR_T_VOID, 0, value, ir_lo16(index),
                      ir_hi16(index)));
}

/**
 * ir_emit_call() - Emit a direct call.
 * @func: the IR.
 * @type: the IR_T_* result type, or %IR_T_VOID.
 * @func_index: the callee, split over operands b and c (ir_bc32()).
 * @args: the arguments.
 * @nargs: number of @args, at most UINT16_MAX.
 *
 * The arguments are packed in the ext slots after the header.
 *
 * Return: the call's value (valid, but meaningless as a value, for a void
 * call), or IR_NIL on error (%WASMC_ERR_IR_STATE if @nargs is too large).
 */
ir_ref ir_emit_call(ir_func *func, unsigned type, uint32_t func_index,
                    const ir_ref *args, unsigned nargs)
{
    if (nargs > UINT16_MAX) {
        set_err(func, WASMC_ERR_IR_STATE);
        return IR_NIL;
    }
    unsigned nslots = pack_slots(nargs);
    ir_ref ref = alloc_in_block(func, 1 + nslots);
    if (ref == IR_NIL) {
        return IR_NIL;
    }
    func->insn[ref] = ir_mk(IR_OP_CALL, type, 0, nargs, ir_lo16(func_index),
                            ir_hi16(func_index));
    pack_fill_nil(&func->insn[ref + 1], nslots);
    for (unsigned i = 0; i < nargs; i++) {
        pack_set(&func->insn[ref + 1], i, args[i]);
    }
    return ref;
}

/**
 * ir_emit_call_indirect() - Emit an indirect call through the table.
 * @func: the IR.
 * @type: the IR_T_* result type, or %IR_T_VOID.
 * @type_index: the expected function type.
 * @table_index: the i32 table index of the callee.
 * @args: the arguments.
 * @nargs: number of @args, at most UINT16_MAX.
 *
 * As ir_emit_call(), with @table_index in operand b and @type_index in
 * operand c.
 *
 * Return: the call's value, or IR_NIL on error.
 */
ir_ref ir_emit_call_indirect(ir_func *func, unsigned type, uint16_t type_index,
                             ir_ref table_index, const ir_ref *args,
                             unsigned nargs)
{
    if (nargs > UINT16_MAX) {
        set_err(func, WASMC_ERR_IR_STATE);
        return IR_NIL;
    }
    unsigned nslots = pack_slots(nargs);
    ir_ref ref = alloc_in_block(func, 1 + nslots);
    if (ref == IR_NIL) {
        return IR_NIL;
    }
    func->insn[ref] =
        ir_mk(IR_OP_CALL_INDIRECT, type, 0, nargs, table_index, type_index);
    pack_fill_nil(&func->insn[ref + 1], nslots);
    for (unsigned i = 0; i < nargs; i++) {
        pack_set(&func->insn[ref + 1], i, args[i]);
    }
    return ref;
}

/**
 * ir_emit_br() - Terminate the open block with a branch.
 * @func: the IR.
 * @target: the successor.
 *
 * Registers the CFG edge.
 */
void ir_emit_br(ir_func *func, ir_blk target)
{
    if (emit_term(func, ir_mk(IR_OP_BR, IR_T_VOID, 0, 0, target, 0)) !=
        IR_NIL) {
        add_edge(func, target);
    }
}

/**
 * ir_emit_br_if() - Terminate the open block with a conditional branch.
 * @func: the IR.
 * @cond: the i32 condition.
 * @if_true: the successor if @cond is nonzero.
 * @if_false: the successor if @cond is zero.
 *
 * Registers the two CFG edges, @if_true first.
 */
void ir_emit_br_if(ir_func *func, ir_ref cond, ir_blk if_true, ir_blk if_false)
{
    if (emit_term(func, ir_mk(IR_OP_BR_IF, IR_T_VOID, 0, cond, if_true,
                              if_false)) != IR_NIL) {
        add_edge(func, if_true);
        add_edge(func, if_false);
    }
}

/**
 * ir_emit_br_table() - Terminate the open block with a br_table.
 * @func: the IR.
 * @index: the i32 index.
 * @targets: the successors, the default last.
 * @ntargets: number of @targets, default included: 1..UINT16_MAX + 1.
 *
 * The targets are packed in the ext slots after the header; operand c
 * holds @ntargets - 1. Registers one CFG edge per target, duplicates
 * included. Sets %WASMC_ERR_IR_STATE if @ntargets is out of range.
 */
void ir_emit_br_table(ir_func *func, ir_ref index, const ir_blk *targets,
                      unsigned ntargets)
{
    if (ntargets == 0 || ntargets > UINT16_MAX + 1U) {
        set_err(func, WASMC_ERR_IR_STATE);
        return;
    }
    unsigned nslots = pack_slots(ntargets);
    ir_ref ref = emit_term(func, ir_mk(IR_OP_BR_TABLE, IR_T_VOID, 0, index, 0,
                                       ntargets - 1));
    if (ref == IR_NIL) {
        return;
    }
    pack_fill_nil(&func->insn[ref + 1], nslots);
    for (unsigned i = 0; i < ntargets; i++) {
        pack_set(&func->insn[ref + 1], i, targets[i]);
        add_edge(func, targets[i]);
    }
}

/**
 * ir_emit_return() - Terminate the open block with a return.
 * @func: the IR.
 * @value_or_nil: the returned value, or IR_NIL for none.
 */
void ir_emit_return(ir_func *func, ir_ref value_or_nil)
{
    unsigned type = value_or_nil == IR_NIL ? IR_T_VOID :
                                             ir_ty(func->insn[value_or_nil]);
    emit_term(func, ir_mk(IR_OP_RETURN, type, 0, value_or_nil, 0, 0));
}

/**
 * ir_emit_unreachable() - Terminate the open block with a trap.
 * @func: the IR.
 */
void ir_emit_unreachable(ir_func *func)
{
    emit_term(func, ir_mk(IR_OP_UNREACHABLE, IR_T_VOID, 0, 0, 0, 0));
}

/* ------------------------------------------------------------------------ */
/* Phis                                                                     */
/* ------------------------------------------------------------------------ */

/**
 * ir_phi_new() - Create a phi in a block.
 * @func: the IR.
 * @blk: the block.
 * @type: the IR_T_* type of the phi.
 *
 * The phi takes a slot of the phi region, which may move the slot array,
 * and goes at the head of @blk's phi chain (operand a links the chain).
 * Its arguments are allocated later, by ir_phi_alloc_args(), once @blk is
 * sealed.
 *
 * Return: the phi, or IR_NIL on error (%WASMC_ERR_IR_STATE if @blk does
 * not exist).
 */
ir_ref ir_phi_new(ir_func *func, ir_blk blk, unsigned type)
{
    if (func->err) {
        return IR_NIL;
    }
    if (blk >= func->nblocks) {
        set_err(func, WASMC_ERR_IR_STATE);
        return IR_NIL;
    }
    ir_ref ref = alloc_phi(func, 1);
    if (ref == IR_NIL) {
        return IR_NIL;
    }
    func->insn[ref] =
        ir_mk(IR_OP_PHI, type, 0, func->blocks[blk].phi_head, IR_NIL, 0);
    func->blocks[blk].phi_head = ref;
    return ref;
}

/**
 * ir_phi_alloc_args() - Allocate the arguments of a phi.
 * @func: the IR.
 * @block_phi: the phi and its block, which must be sealed.
 *
 * Allocates one argument per predecessor of the block, all IR_NIL, packed
 * in phi-region slots: operand b of the phi points to them, operand c
 * holds their number. A block without predecessors gets none.
 *
 * Return: %WASMC_OK, or func->err: %WASMC_ERR_IR_STATE if it is not a phi
 * or its arguments are already allocated, else as alloc_phi().
 */
wasmc_err_t ir_phi_alloc_args(ir_func *func, ir_block_phi block_phi)
{
    if (func->err) {
        return (wasmc_err_t)func->err;
    }
    const ir_ref phi = block_phi.phi;
    unsigned count = func->blocks[block_phi.blk].npreds;
    ir_insn phi_insn = func->insn[phi];
    if (ir_op(phi_insn) != IR_OP_PHI || ir_b(phi_insn) != IR_NIL) {
        set_err(func, WASMC_ERR_IR_STATE);
        return (wasmc_err_t)func->err;
    }
    if (count == 0) {
        return WASMC_OK;
    }
    unsigned nslots = pack_slots(count);
    ir_ref base = alloc_phi(func, nslots);
    if (base == IR_NIL) {
        return (wasmc_err_t)func->err;
    }
    pack_fill_nil(&func->insn[base], nslots);
    func->insn[phi] =
        ir_mk(IR_OP_PHI, ir_ty(phi_insn), 0, ir_a(phi_insn), base, count);
    return WASMC_OK;
}

/**
 * ir_phi_set_arg() - Set an argument of a phi.
 * @func: the IR.
 * @slot: the phi and the predecessor index.
 * @value: the value from that predecessor.
 *
 * Sets %WASMC_ERR_IR_STATE if it is not a phi or the index is out of range
 * (or the arguments are not allocated).
 */
void ir_phi_set_arg(ir_func *func, ir_phi_slot slot, ir_ref value)
{
    ir_insn phi_insn = func->insn[slot.phi];
    if (ir_op(phi_insn) != IR_OP_PHI || slot.pred >= ir_c(phi_insn)) {
        set_err(func, WASMC_ERR_IR_STATE);
        return;
    }
    pack_set(&func->insn[ir_b(phi_insn)], slot.pred, value);
}

/**
 * ir_phi_arg() - Get an argument of a phi.
 * @func: the IR.
 * @slot: the phi and the predecessor index.
 *
 * Return: the value from that predecessor; IR_NIL if not set yet, if it is
 * not a phi or if the index is out of range.
 */
ir_ref ir_phi_arg(const ir_func *func, ir_phi_slot slot)
{
    ir_insn phi_insn = func->insn[slot.phi];
    if (ir_op(phi_insn) != IR_OP_PHI || slot.pred >= ir_c(phi_insn)) {
        return IR_NIL;
    }
    return pack_get(&func->insn[ir_b(phi_insn)], slot.pred);
}

/**
 * ir_resolve() - Follow the forwards of a value.
 * @func: the IR.
 * @ref: the value, or IR_NIL.
 *
 * Follows the FWD slots from @ref to the value they lead to, then points
 * each FWD on the way directly at it (path compression).
 *
 * Return: the value at the end of the chain; IR_NIL for IR_NIL.
 */
ir_ref ir_resolve(ir_func *func, ir_ref ref)
{
    if (ref == IR_NIL) {
        return IR_NIL;
    }
    ir_ref cur = ref;
    while (ir_op(func->insn[cur]) == IR_OP_FWD) {
        cur = ir_b(func->insn[cur]);
    }
    /* path compression */
    while (ref != cur) {
        ir_insn insn = func->insn[ref];
        ir_ref next = ir_b(insn);
        func->insn[ref] = ir_mk(IR_OP_FWD, ir_ty(insn), 0, ir_a(insn), cur, 0);
        ref = next;
    }
    return cur;
}

/**
 * ir_phi_try_trivial() - Remove a phi if it is trivial.
 * @func: the IR.
 * @phi: the phi.
 *
 * A phi is trivial if all its arguments, self references aside, are the
 * same value: it becomes a FWD to that value. Operand a (the chain link)
 * is kept, so the block's phi chain stays walkable until ir_phi_simplify()
 * unlinks it.
 *
 * Return: the value that replaces the phi; IR_NIL if it is not a phi, its
 * arguments are incomplete, it has two distinct values, or it only refers
 * to itself (unreachable code: it is kept).
 */
ir_ref ir_phi_try_trivial(ir_func *func, ir_ref phi)
{
    ir_insn phi_insn = func->insn[phi];
    if (ir_op(phi_insn) != IR_OP_PHI || ir_b(phi_insn) == IR_NIL) {
        return IR_NIL; /* not a phi, or args not allocated yet */
    }
    unsigned count = ir_c(phi_insn);
    const ir_insn *args = &func->insn[ir_b(phi_insn)];
    ir_ref same = IR_NIL;
    for (unsigned i = 0; i < count; i++) {
        ir_ref val = pack_get(args, i);
        if (val == IR_NIL) {
            return IR_NIL; /* incomplete */
        }
        val = ir_resolve(func, val);
        if (val == phi || val == same) {
            continue;
        }
        if (same != IR_NIL) {
            return IR_NIL; /* two distinct values: real phi */
        }
        same = val;
    }
    if (same == IR_NIL) {
        return IR_NIL; /* only self references (unreachable): keep */
    }
    /* keep `a` (chain link) so block chains stay walkable until unlinked */
    func->insn[phi] =
        ir_mk(IR_OP_FWD, ir_ty(phi_insn), 0, ir_a(phi_insn), same, 0);
    func->build.nfwd++;
    return same;
}

/**
 * ir_phi_try_trivial_reclaim() - Remove a trivial phi and free its slots.
 * @func: the IR.
 * @phi: the phi, just completed by its creator.
 * @blk: its block.
 *
 * ir_phi_try_trivial() for a phi nothing else refers to yet (other than
 * its own arguments): if it is trivial, and it and its argument slots are
 * still the newest slots of the phi region and it heads @blk's chain, the
 * slots are freed and it is unlinked from @blk.
 *
 * Return: the value that replaces the phi, or IR_NIL if it is kept.
 */
ir_ref ir_phi_try_trivial_reclaim(ir_func *func, ir_ref phi, ir_blk blk)
{
    ir_insn phi_insn = func->insn[phi];
    if (ir_op(phi_insn) != IR_OP_PHI || ir_b(phi_insn) == IR_NIL) {
        return IR_NIL;
    }
    ir_ref base = ir_b(phi_insn);
    unsigned nslots = pack_slots(ir_c(phi_insn));
    ir_ref same = ir_phi_try_trivial(func, phi);
    if (same == IR_NIL) {
        return IR_NIL;
    }
    /* the phi and its arguments are the newest phi-region slots, and the
     * phi heads its block's chain: give them back */
    if (base == phi + 1U && func->slots.phi_top == (unsigned)base + nslots &&
        func->blocks[blk].phi_head == phi) {
        func->blocks[blk].phi_head = ir_a(func->insn[phi]);
        func->slots.phi_top = phi;
        func->build.nfwd--;
    }
    return same;
}

/**
 * ir_phi_simplify() - Remove all trivial phis.
 * @func: the IR.
 *
 * Applies ir_phi_try_trivial() to every phi until nothing changes, which
 * cascades through loops, then unlinks the forwarded phis from the block
 * chains. Called by ir_finalize().
 */
void ir_phi_simplify(ir_func *func)
{
    int changed;
    do {
        changed = 0;
        for (unsigned blk = 0; blk < func->nblocks; blk++) {
            for (ir_ref phi = func->blocks[blk].phi_head; phi != IR_NIL;
                 phi = ir_a(func->insn[phi])) {
                if (ir_op(func->insn[phi]) == IR_OP_PHI &&
                    ir_phi_try_trivial(func, phi) != IR_NIL) {
                    changed = 1;
                }
            }
        }
    } while (changed);

    /* unlink forwarded phis from the chains */
    for (unsigned blk = 0; blk < func->nblocks; blk++) {
        ir_ref head = IR_NIL;
        ir_ref tail = IR_NIL;
        ir_ref phi = func->blocks[blk].phi_head;
        while (phi != IR_NIL) {
            ir_insn insn = func->insn[phi];
            ir_ref next = ir_a(insn);
            if (ir_op(insn) == IR_OP_PHI) {
                if (tail == IR_NIL) {
                    head = phi;
                } else {
                    func->insn[tail] = ir_set_a(func->insn[tail], phi);
                }
                tail = phi;
            }
            phi = next;
        }
        if (tail != IR_NIL) {
            func->insn[tail] = ir_set_a(func->insn[tail], IR_NIL);
        }
        func->blocks[blk].phi_head = head;
    }
}

/* ------------------------------------------------------------------------ */
/* Resolve all + finalize                                                   */
/* ------------------------------------------------------------------------ */

/**
 * struct pack_list - A packed list of refs (call or phi arguments).
 * @base: its first slot.
 * @count: its number of entries.
 */
typedef struct pack_list {
    ir_ref base;
    unsigned count;
} pack_list;

/**
 * resolve_packed() - Resolve the refs of a packed list.
 * @func: the IR.
 * @list: the list.
 *
 * Replaces each entry with ir_resolve() of it.
 */
static void resolve_packed(ir_func *func, pack_list list)
{
    ir_insn *base = &func->insn[list.base];
    for (unsigned i = 0; i < list.count; i++) {
        pack_set(base, i, ir_resolve(func, pack_get(base, i)));
    }
}

/**
 * resolve_phis() - Resolve the arguments of the phis of a block.
 * @func: the IR.
 * @blk: the block.
 *
 * Forwarded phis, and phis whose arguments were never allocated, are
 * skipped.
 */
static void resolve_phis(ir_func *func, const ir_block *blk)
{
    for (ir_ref phi = blk->phi_head; phi != IR_NIL;
         phi = ir_a(func->insn[phi])) {
        ir_insn insn = func->insn[phi];
        if (ir_op(insn) == IR_OP_PHI && ir_b(insn) != IR_NIL) {
            resolve_packed(func, (pack_list){
                                     .base = ir_b(insn),
                                     .count = ir_c(insn),
                                 });
        }
    }
}

/**
 * resolve_operands() - Resolve the value operands of an instruction.
 * @func: the IR.
 * @ref: the instruction.
 *
 * Rewrites the operands of the opcode's operand mask (ir_op_vmask()) and,
 * for a call, its packed arguments.
 */
static void resolve_operands(ir_func *func, ir_ref ref)
{
    ir_insn insn = func->insn[ref];
    unsigned opcode = ir_op(insn);
    unsigned mask = ir_op_vmask(opcode);
    if (mask) {
        unsigned op_a = ir_a(insn);
        unsigned op_b = ir_b(insn);
        unsigned op_c = ir_c(insn);
        if (mask & IR_M_A) {
            op_a = ir_resolve(func, (ir_ref)op_a);
        }
        if (mask & IR_M_B) {
            op_b = ir_resolve(func, (ir_ref)op_b);
        }
        if (mask & IR_M_C) {
            op_c = ir_resolve(func, (ir_ref)op_c);
        }
        func->insn[ref] =
            ir_mk(opcode, ir_ty(insn), ir_fl(insn), op_a, op_b, op_c);
    }
    if (opcode == IR_OP_CALL || opcode == IR_OP_CALL_INDIRECT) {
        resolve_packed(func, (pack_list){
                                 .base = (ir_ref)(ref + 1),
                                 .count = ir_a(insn),
                             });
    }
}

/**
 * ir_resolve_all() - Rewrite every operand past the forwards.
 * @func: the IR.
 *
 * Resolves the phi arguments and the value operands (call arguments
 * included) of every laid-out block, so no FWD slot is referenced anymore.
 */
void ir_resolve_all(ir_func *func)
{
    for (unsigned k = 0; k < func->nlayout; k++) {
        const ir_block *blk = &func->blocks[func->layout[k]];
        resolve_phis(func, blk);
        for (unsigned i = blk->first; i < blk->end;
             i += ir_insn_len(func->insn[i])) {
            resolve_operands(func, (ir_ref)i);
        }
    }
}

/**
 * shrink_slots() - Give back the unused end of the slot array.
 * @func: the IR, being finalized.
 *
 * Frees [slots.phi_top, slots.max): the phi region starts at an estimate
 * (measure.c), which the build may not use. After ir_finalize() the array
 * no longer grows, and the code generator allocates its arrays on top of
 * it, so this lowers the peak. The array is still the newest work block,
 * and may move. For less than SHRINK_MIN slots, or if the allocator does
 * not shrink it, it stays as it is.
 */
static void shrink_slots(ir_func *func)
{
    enum { SHRINK_MIN = 64 }; /* slots: 512 bytes */
    if ((unsigned)func->slots.max - func->slots.phi_top < SHRINK_MIN) {
        return;
    }
    ir_insn *insn = func->mem->work(
        func->mem->ctx, func->insn, (uint32_t)(func->slots.max * SLOT_SIZE),
        (uint32_t)(func->slots.phi_top * SLOT_SIZE));
    if (insn) {
        func->insn = insn;
        func->slots.max = func->slots.phi_top;
    }
}

/**
 * ir_finalize() - Finish building the IR.
 * @func: the IR.
 *
 * Closes the open block, checks that every laid-out block has a terminator
 * and that no branch goes to a block never begun, removes the trivial phis,
 * resolves the forwards, and gives back the unused end of the slot array
 * (shrink_slots(), which may move it: re-read func->insn). After this the
 * IR no longer grows and is ready for passes; scratch chunks come from
 * wasmc_allocator.work.
 *
 * Return: func->err: %WASMC_OK on success, %WASMC_ERR_IR_STATE if the CFG
 * check fails, or an earlier error.
 */
wasmc_err_t ir_finalize(ir_func *func)
{
    func->build.finalized = 1;
    if (func->err) {
        return (wasmc_err_t)func->err;
    }
    ir_block_end(func);

    for (unsigned k = 0; k < func->nlayout; k++) {
        if (func->blocks[func->layout[k]].term == IR_NIL) {
            /* block left without terminator */
            set_err(func, WASMC_ERR_IR_STATE);
        }
    }
    for (unsigned blk = 0; blk < func->nblocks; blk++) {
        if (func->blocks[blk].first == IR_NIL &&
            func->blocks[blk].npreds != 0) {
            /* branch to a block that was never emitted */
            set_err(func, WASMC_ERR_IR_STATE);
        }
    }
    if (func->err) {
        return (wasmc_err_t)func->err;
    }

    ir_phi_simplify(func);
    if (func->build.nfwd) {
        ir_resolve_all(func);
    }
    shrink_slots(func);
    return (wasmc_err_t)func->err;
}

/* ------------------------------------------------------------------------ */
/* Queries                                                                  */
/* ------------------------------------------------------------------------ */

/**
 * ir_insn_len() - Slots taken by an instruction.
 * @insn: its header.
 *
 * Walk a block body with:
 * for (i = first; i < end; i += ir_insn_len(func->insn[i])).
 *
 * Return: the slots of the header and its ext slots (>= 1).
 */
unsigned ir_insn_len(ir_insn insn)
{
    unsigned opcode = ir_op(insn);
    switch (opcode) {
    case IR_OP_NOP:
        return 1U + ir_a(insn);
    case IR_OP_CONST64:
        return 2U;
    case IR_OP_CALL:
    case IR_OP_CALL_INDIRECT:
        return 1U + pack_slots(ir_a(insn));
    case IR_OP_BR_TABLE:
        return 1U + pack_slots((unsigned)ir_c(insn) + 1U);
    default:
        if (is_mem_op(opcode) && (ir_fl(insn) & IR_FL_WIDE)) {
            return 2U;
        }
        return 1U;
    }
}

/**
 * ir_defines_value() - Whether an instruction defines an SSA value.
 * @insn: its header.
 *
 * Return: nonzero for a typed instruction other than NOP, FWD, a
 * terminator, a store or global.set; 0 otherwise.
 */
int ir_defines_value(ir_insn insn)
{
    unsigned opcode = ir_op(insn);
    if (opcode == IR_OP_NOP || opcode == IR_OP_FWD || ir_op_is_term(opcode)) {
        return 0;
    }
    if (opcode >= IR_OP_STORE && opcode <= IR_OP_STORE32) {
        return 0;
    }
    if (opcode == IR_OP_GLOBAL_SET) {
        return 0;
    }
    return ir_ty(insn) != IR_T_VOID;
}

/**
 * ir_kill() - Replace an instruction with a NOP.
 * @func: the IR.
 * @ref: the instruction.
 *
 * The NOP covers all the instruction's slots, so the body stays walkable.
 * Sets %WASMC_ERR_IR_STATE for a terminator, a phi, a FWD or a constant
 * (the emitters share an equal constant among its uses).
 */
void ir_kill(ir_func *func, ir_ref ref)
{
    ir_insn insn = func->insn[ref];
    if (ir_op_is_term(ir_op(insn)) || ir_op(insn) == IR_OP_PHI ||
        ir_op(insn) == IR_OP_FWD || ir_op(insn) == IR_OP_CONST32 ||
        ir_op(insn) == IR_OP_CONST64) {
        set_err(func, WASMC_ERR_IR_STATE);
        return;
    }
    func->insn[ref] =
        ir_mk(IR_OP_NOP, IR_T_VOID, 0, ir_insn_len(insn) - 1U, 0, 0);
}

/**
 * ir_mem_offset() - Static offset of a load or store.
 * @func: the IR.
 * @ref: the load or store.
 *
 * Return: the offset, from the ext slot if %IR_FL_WIDE, else operand c.
 */
uint32_t ir_mem_offset(const ir_func *func, ir_ref ref)
{
    ir_insn insn = func->insn[ref];
    if (ir_fl(insn) & IR_FL_WIDE) {
        return (uint32_t)func->insn[ref + 1];
    }
    return ir_c(insn);
}

/**
 * ir_call_arg() - An argument of a call.
 * @func: the IR.
 * @call: the CALL or CALL_INDIRECT.
 * @idx: the argument index.
 *
 * Return: the argument, or IR_NIL if @idx is out of range.
 */
ir_ref ir_call_arg(const ir_func *func, ir_ref call, unsigned idx)
{
    if (idx >= ir_a(func->insn[call])) {
        return IR_NIL;
    }
    return pack_get(&func->insn[call + 1], idx);
}

/**
 * ir_succ_count() - Number of successors of a block.
 * @func: the IR.
 * @blk: the block.
 *
 * Return: the successors named by its terminator (br_table targets counted
 * with repeats); 0 for return, unreachable or no terminator.
 */
unsigned ir_succ_count(const ir_func *func, ir_blk blk)
{
    ir_ref tmp = func->blocks[blk].term;
    if (tmp == IR_NIL) {
        return 0;
    }
    switch (ir_op(func->insn[tmp])) {
    case IR_OP_BR:
        return 1;
    case IR_OP_BR_IF:
        return 2;
    case IR_OP_BR_TABLE:
        return (unsigned)ir_c(func->insn[tmp]) + 1U;
    default:
        return 0;
    }
}

/**
 * ir_succ() - A successor of a block.
 * @func: the IR.
 * @blk: the block.
 * @idx: the successor index, in terminator order.
 *
 * Return: the successor, or IR_NIL if @idx is out of range.
 */
ir_blk ir_succ(const ir_func *func, ir_blk blk, unsigned idx)
{
    ir_ref tmp = func->blocks[blk].term;
    if (tmp == IR_NIL || idx >= ir_succ_count(func, blk)) {
        return IR_NIL;
    }
    ir_insn insn = func->insn[tmp];
    switch (ir_op(insn)) {
    case IR_OP_BR:
        return ir_b(insn);
    case IR_OP_BR_IF:
        return idx == 0 ? ir_b(insn) : ir_c(insn);
    default: /* BR_TABLE */
        return pack_get(&func->insn[tmp + 1], idx);
    }
}

/**
 * ir_pred() - A predecessor of a block.
 * @func: the IR.
 * @pos: the block and the predecessor index, in pred-chain (phi-argument)
 *     order.
 *
 * Walks the predecessor chain: O(@pos.idx).
 *
 * Return: the predecessor, or IR_NIL if the index is out of range.
 */
ir_blk ir_pred(const ir_func *func, ir_pred_pos pos)
{
    unsigned idx = pos.idx;
    uint16_t edge;
    IR_FOR_EACH_PRED(func, pos.blk, edge)
    {
        if (idx-- == 0) {
            return func->edges[edge].from;
        }
    }
    return IR_NIL;
}

/**
 * ir_first_pred() - The first predecessor of a block.
 * @func: the IR.
 * @blk: the block.
 *
 * Return: the predecessor, or IR_NIL if none.
 */
ir_blk ir_first_pred(const ir_func *func, ir_blk blk)
{
    return ir_pred(func, (ir_pred_pos){ .blk = blk, .idx = 0 });
}

/* ------------------------------------------------------------------------ */
/* Debug dump                                                               */
/* ------------------------------------------------------------------------ */
#ifdef IR_ENABLE_DUMP

#define IR_X_NAME(id, name, attr, mask) [IR_OP_##id] = (name),
static const char *const op_names[IR_OP__COUNT] = { IR_OPCODES(IR_X_NAME) };
#undef IR_X_NAME

static const char *const ty_names[] = { "void", "i32", "i64", "f32", "f64" };

/**
 * put_ref() - Print a value ref.
 * @out: the stream.
 * @ref: the ref: printed as "v<ref>", or "nil".
 */
static void put_ref(FILE *out, ir_ref ref)
{
    if (ref == IR_NIL) {
        fputs("nil", out);
    } else {
        fprintf(out, "v%u", ref);
    }
}

/**
 * dump_call() - Print the operands of a call or call_indirect.
 * @func: the IR.
 * @ref: the call.
 * @out: the stream.
 *
 * Prints the callee (function index, or type index and table index), then
 * the arguments.
 */
static void dump_call(const ir_func *func, ir_ref ref, FILE *out)
{
    ir_insn insn = func->insn[ref];
    if (ir_op(insn) == IR_OP_CALL) {
        fprintf(out, " f%u", ir_bc32(insn));
    } else {
        fprintf(out, " type%u [", ir_c(insn));
        put_ref(out, ir_b(insn));
        fputc(']', out);
    }
    for (unsigned k = 0; k < ir_a(insn); k++) {
        fputs(k ? ", " : " (", out);
        put_ref(out, ir_call_arg(func, ref, k));
    }
    fputs(ir_a(insn) ? ")" : " ()", out);
}

/**
 * dump_br_table() - Print the operands of a br_table.
 * @func: the IR.
 * @ref: the br_table.
 * @out: the stream.
 *
 * Prints the index, then the targets, the default last.
 */
static void dump_br_table(const ir_func *func, ir_ref ref, FILE *out)
{
    ir_insn insn = func->insn[ref];
    fputc(' ', out);
    put_ref(out, ir_a(insn));
    for (unsigned k = 0; k <= ir_c(insn); k++) {
        fprintf(out, "%sbb%u", k ? ", " : ", [",
                pack_get(&func->insn[ref + 1], k));
    }
    fputs("] (last = default)", out);
}

/**
 * dump_operands() - Print the value operands of an instruction.
 * @func: the IR.
 * @ref: the instruction.
 * @out: the stream.
 *
 * Prints the operands of the opcode's operand mask, and the offset of a
 * load or store.
 */
static void dump_operands(const ir_func *func, ir_ref ref, FILE *out)
{
    ir_insn insn = func->insn[ref];
    unsigned opcode = ir_op(insn);
    unsigned mask = ir_op_vmask(opcode);
    const char *sep = " ";
    if (mask & IR_M_A) {
        fputs(sep, out);
        sep = ", ";
        put_ref(out, ir_a(insn));
    }
    if (mask & IR_M_B) {
        fputs(sep, out);
        sep = ", ";
        put_ref(out, ir_b(insn));
    }
    if (mask & IR_M_C) {
        fputs(sep, out);
        put_ref(out, ir_c(insn));
    }
    if (opcode >= IR_OP_LOAD && opcode <= IR_OP_STORE32) {
        fprintf(out, " +%u", ir_mem_offset(func, ref));
    }
}

/**
 * dump_insn() - Print one instruction, on a line.
 * @func: the IR.
 * @ref: the instruction.
 * @out: the stream.
 */
static void dump_insn(const ir_func *func, ir_ref ref, FILE *out)
{
    ir_insn insn = func->insn[ref];
    unsigned opcode = ir_op(insn);
    fprintf(out, "  ");
    if (ir_defines_value(insn)) {
        fprintf(out, "v%u = ", ref);
    }
    fprintf(out, "%s", op_names[opcode]);
    if (ir_ty(insn) != IR_T_VOID && opcode != IR_OP_RETURN) {
        fprintf(out, ".%s", ty_names[ir_ty(insn)]);
    }
    switch (opcode) {
    case IR_OP_PARAM:
        fprintf(out, " #%u", ir_a(insn));
        break;
    case IR_OP_CONST32:
        fprintf(out, " 0x%x", ir_const32_bits(insn));
        break;
    case IR_OP_CONST64:
        fprintf(out, " 0x%llx", (unsigned long long)func->insn[ref + 1]);
        break;
    case IR_OP_GLOBAL_GET:
        fprintf(out, " g%u", ir_bc32(insn));
        break;
    case IR_OP_GLOBAL_SET:
        fprintf(out, " g%u, ", ir_bc32(insn));
        put_ref(out, ir_a(insn));
        break;
    case IR_OP_CALL:
    case IR_OP_CALL_INDIRECT:
        dump_call(func, ref, out);
        break;
    case IR_OP_BR:
        fprintf(out, " bb%u", ir_b(insn));
        break;
    case IR_OP_BR_IF:
        fputc(' ', out);
        put_ref(out, ir_a(insn));
        fprintf(out, ", bb%u, bb%u", ir_b(insn), ir_c(insn));
        break;
    case IR_OP_BR_TABLE:
        dump_br_table(func, ref, out);
        break;
    case IR_OP_RETURN:
        if (ir_a(insn) != IR_NIL) {
            fputc(' ', out);
            put_ref(out, ir_a(insn));
        }
        break;
    default:
        dump_operands(func, ref, out);
        break;
    }
    fputc('\n', out);
}

/**
 * ir_dump() - Print the IR, for debugging.
 * @func: the IR, possibly still being built.
 * @out: the stream.
 *
 * Prints a summary line, then each laid-out block with its predecessors,
 * phis (forwarded ones as fwd) and instructions, NOPs skipped. A block
 * still open is printed up to the last slot emitted.
 */
void ir_dump(const ir_func *func, FILE *out)
{
    fprintf(out,
            "; slots: %u low + %u phi of %u, blocks %u, edges %u, err %u\n",
            func->slots.ninsn,
            (unsigned)(func->slots.phi_top - func->slots.phi_base),
            func->slots.max, func->nblocks, func->nedges, func->err);
    for (unsigned k = 0; k < func->nlayout; k++) {
        ir_blk blk_id = func->layout[k];
        const ir_block *blk = &func->blocks[blk_id];
        uint16_t edge;
        fprintf(out, "bb%u:  ; preds:", blk_id);
        IR_FOR_EACH_PRED(func, blk_id, edge)
        fprintf(out, " bb%u", func->edges[edge].from);
        fputc('\n', out);
        for (ir_ref phi = blk->phi_head; phi != IR_NIL;
             phi = ir_a(func->insn[phi])) {
            ir_insn insn = func->insn[phi];
            if (ir_op(insn) == IR_OP_FWD) {
                fprintf(out, "  v%u = fwd v%u\n", phi, ir_b(insn));
                continue;
            }
            fprintf(out, "  v%u = phi.%s [", phi, ty_names[ir_ty(insn)]);
            for (unsigned i = 0; i < ir_c(insn); i++) {
                if (i) {
                    fputs(", ", out);
                }
                put_ref(out, ir_phi_arg(func, (ir_phi_slot){
                                                  .phi = phi,
                                                  .pred = i,
                                              }));
            }
            fputs("]\n", out);
        }
        unsigned end = blk->end == IR_NIL ? func->slots.ninsn :
                                            blk->end; /* block still open */
        for (unsigned i = blk->first; i < end;
             i += ir_insn_len(func->insn[i])) {
            if (ir_op(func->insn[i]) != IR_OP_NOP) {
                dump_insn(func, (ir_ref)i, out);
            }
        }
    }
}
#endif /* IR_ENABLE_DUMP */

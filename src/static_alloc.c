/*
 * wasmc - WebAssembly to 32-bit RISC-V on-device AOT compiler WAMR compatible
 * Copyright (C) 2025-2026  Luca Orlandello
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
/*
 * static_alloc.c - Output, aux and work blocks in one caller buffer.
 *
 * Implements wasmc_static_allocator() (see wasmc/static_alloc.h). The
 * buffer is laid out as:
 *
 *   base                                                   limit
 *   [ output block -> | aux blocks -> |   free   | <- work | state ]
 *          out_size        aux_size               top
 *
 * The allocator state (struct static_arena) lives in the last bytes of the
 * buffer, so callers need no storage of their own and never see it; @limit
 * is the address of the state itself.
 *
 * The output block never grows while an aux block is live, so the aux
 * stack sits directly on top of it and its newest block grows in place.
 *
 * No sanity checks are done: the library only ever resizes or frees the
 * newest block of each stack, and uses a single output block. The test
 * allocators verify that contract instead.
 */
#include "wasmc/static_alloc.h"
#include "wasmc/wasmc.h"

#include <stddef.h>
#include <stdint.h>
#include <string.h>

/* Alignment of every block, of both ends of the buffer and of the state. */
#define ARENA_ALIGN 8U

/**
 * struct static_arena - State of wasmc_static_allocator().
 * @base: start of the memory, ARENA_ALIGN aligned.
 * @top: lowest byte of the work blocks, which grow down from the state.
 * @out_size: bytes of the output block, which grows up from @base.
 * @aux_size: bytes of the aux blocks, which grow up from the end of the
 *     output block.
 *
 * Stored at the end of the caller's buffer; its own address is the limit
 * of the memory the blocks may use.
 */
struct static_arena {
    uint8_t *base;
    uint8_t *top;
    uint32_t out_size;
    uint32_t aux_size;
};

/**
 * block_size() - Round a block size up to ARENA_ALIGN.
 * @size: requested size in bytes.
 *
 * Return: @size rounded up to ARENA_ALIGN, or 0 on overflow.
 */
static uint32_t block_size(uint32_t size)
{
    const uint32_t bytes = (size + ARENA_ALIGN - 1U) & ~(ARENA_ALIGN - 1U);
    return bytes < size ? 0U : bytes;
}

/**
 * free_bytes() - Bytes left between the aux stack and the work stack.
 * @arena: the arena.
 *
 * Return: the size of the free gap in bytes.
 */
static uint32_t free_bytes(const struct static_arena *arena)
{
    return (uint32_t)(arena->top - arena->base) - arena->out_size -
           arena->aux_size;
}

/**
 * static_work() - Resize the newest block of the work stack.
 * @ctx: the &struct static_arena, or NULL if the buffer was too small.
 * @ptr: the newest work block, or NULL to allocate a new one.
 * @old_size: current size of @ptr in bytes.
 * @new_size: requested size in bytes, or 0 to free @ptr.
 *
 * The work stack grows down from the state and its newest block starts at
 * @top. Resizing moves the block with @top, keeping the first
 * min(@old_size, @new_size) bytes. Matches wasmc_resize_fn.
 *
 * Return: the new block address, or NULL when freeing or out of memory.
 */
/* NOLINTNEXTLINE(bugprone-easily-swappable-parameters) */
static void *static_work(void *ctx, void *ptr, uint32_t old_size,
                         uint32_t new_size)
{
    struct static_arena *arena = ctx;
    const uint32_t old_bytes = block_size(old_size);
    const uint32_t new_bytes = block_size(new_size);
    if (!arena) {
        return NULL;
    }
    if (!new_size) {
        arena->top += old_bytes;
        return NULL;
    }
    if (!new_bytes) {
        return NULL;
    }
    if (new_size < old_size) {
        /* Shrink: move the kept bytes up to the new top. */
        uint8_t *moved = arena->top + (old_bytes - new_bytes);
        memmove(moved, ptr, new_size);
        arena->top = moved;
        return moved;
    }
    if (new_bytes - old_bytes > free_bytes(arena)) {
        return NULL;
    }
    /* Allocate (@ptr is NULL) or grow: move the contents down. */
    arena->top -= new_bytes - old_bytes;
    if (ptr) {
        memmove(arena->top, ptr, old_size);
    }
    return arena->top;
}

/**
 * static_aux() - Resize the newest block of the aux stack.
 * @ctx: the &struct static_arena, or NULL if the buffer was too small.
 * @ptr: the newest aux block, or NULL to allocate a new one.
 * @old_size: current size of @ptr in bytes.
 * @new_size: requested size in bytes, or 0 to free @ptr.
 *
 * The aux stack grows up from the end of the output block. Its newest
 * block is the topmost one and only grows in place: a block never moves,
 * and shrinking is not supported. Matches wasmc_resize_fn.
 *
 * Return: the block address, or NULL when freeing, shrinking or out of
 * memory.
 */
/* NOLINTNEXTLINE(bugprone-easily-swappable-parameters) */
static void *static_aux(void *ctx, void *ptr, uint32_t old_size,
                        uint32_t new_size)
{
    struct static_arena *arena = ctx;
    const uint32_t old_bytes = block_size(old_size);
    const uint32_t new_bytes = block_size(new_size);
    if (!arena) {
        return NULL;
    }
    if (!new_size) {
        arena->aux_size -= old_bytes;
        return NULL;
    }
    if (!new_bytes || new_bytes < old_bytes ||
        new_bytes - old_bytes > free_bytes(arena)) {
        return NULL;
    }
    if (!ptr) {
        ptr = arena->base + arena->out_size + arena->aux_size;
    }
    arena->aux_size += new_bytes - old_bytes;
    return ptr;
}

/**
 * static_out() - Resize the output block.
 * @ctx: the &struct static_arena, or NULL if the buffer was too small.
 * @ptr: unused, the output block is always at @base.
 * @old_size: unused.
 * @new_size: requested size in bytes, or 0 to free the block.
 *
 * There is a single output block, at @base, which grows and shrinks in
 * place. It may not be resized while an aux block is live, since the aux
 * stack sits directly on top of it. Matches wasmc_resize_fn.
 *
 * Return: @base, or NULL when freeing, when an aux block is live or out of
 * memory.
 */
/* NOLINTNEXTLINE(bugprone-easily-swappable-parameters) */
static void *static_out(void *ctx, void *ptr, uint32_t old_size,
                        uint32_t new_size)
{
    struct static_arena *arena = ctx;
    (void)ptr;
    (void)old_size;
    const uint32_t bytes = block_size(new_size);
    if (!arena || arena->aux_size ||
        (new_size &&
         (!bytes || bytes > (uint32_t)(arena->top - arena->base)))) {
        return NULL;
    }
    arena->out_size = bytes;
    return new_size ? arena->base : NULL;
}

void wasmc_static_allocator(wasmc_allocator *mem, void *buf, uint32_t len)
{
    const uint32_t state = block_size((uint32_t)sizeof(struct static_arena));
    const uint32_t pad = (uint32_t)(-(uintptr_t)buf & (ARENA_ALIGN - 1U));
    const uint32_t size = len > pad ? (len - pad) & ~(ARENA_ALIGN - 1U) : 0U;

    mem->ctx = NULL;
    mem->work = static_work;
    mem->aux = static_aux;
    mem->out = static_out;
    mem->flags = WASMC_ALLOC_OUT_IN_PLACE;

    /* Too small for the aligned state: leave ctx NULL, so all fail. */
    if (!buf || size < state) {
        return;
    }

    /* Trim the buffer to aligned ends and carve the state off its top. */
    uint8_t *base = (uint8_t *)buf + pad;
    uint8_t *limit = base + (size - state);
    struct static_arena *arena = (void *)limit;

    *arena = (struct static_arena){ .base = base, .top = limit };
    mem->ctx = arena;
}

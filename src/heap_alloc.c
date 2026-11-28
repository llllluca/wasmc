/*
 * wasmc - WebAssembly to 32-bit RISC-V on-device AOT compiler WAMR compatible
 * Copyright (C) 2025-2026  Luca Orlandello
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
/*
 * heap_alloc.c - Output, aux and work blocks over the C heap.
 *
 * Implements wasmc_heap_allocator() (see wasmc/heap_alloc.h) on top of
 * malloc(), realloc() and free().
 *
 * This is the only library file that needs <stdlib.h>. Building with
 * -DWASMC_NO_HEAP_ALLOC compiles it empty, for toolchains without one.
 */
#include "wasmc/heap_alloc.h"
#include "wasmc/wasmc.h"

#ifndef WASMC_NO_HEAP_ALLOC

#include <stdint.h>
#include <stdlib.h>

/**
 * heap_resize() - Resize a work or output block.
 * @ctx: unused.
 * @ptr: the block, or NULL to allocate a new one.
 * @old_size: unused.
 * @new_size: requested size in bytes, or 0 to free @ptr.
 *
 * Wraps realloc(), which keeps the first min(old, new) bytes and may move
 * the block. Matches wasmc_resize_fn.
 *
 * Return: the new block address, or NULL when freeing or out of memory.
 */
/* NOLINTNEXTLINE(bugprone-easily-swappable-parameters) */
static void *heap_resize(void *ctx, void *ptr, uint32_t old_size,
                         uint32_t new_size)
{
    (void)ctx;
    (void)old_size;
    if (!new_size) {
        free(ptr);
        return NULL;
    }
    return realloc(ptr, new_size);
}

/**
 * heap_aux() - Allocate or free an aux block.
 * @ctx: unused.
 * @ptr: the block, or NULL to allocate a new one.
 * @old_size: unused.
 * @new_size: requested size in bytes, or 0 to free @ptr.
 *
 * An aux block must never move, and the heap cannot guarantee growing one
 * in place, so resizing a live block always fails. Matches wasmc_resize_fn.
 *
 * Return: the new block address, or NULL when freeing, resizing or out of
 * memory.
 */
/* NOLINTNEXTLINE(bugprone-easily-swappable-parameters) */
static void *heap_aux(void *ctx, void *ptr, uint32_t old_size,
                      uint32_t new_size)
{
    if (ptr && new_size) {
        return NULL;
    }
    return heap_resize(ctx, ptr, old_size, new_size);
}

void wasmc_heap_allocator(wasmc_allocator *mem)
{
    mem->ctx = NULL;
    mem->work = heap_resize;
    mem->aux = heap_aux;
    mem->out = heap_resize;
    mem->flags = 0;
}

#endif /* WASMC_NO_HEAP_ALLOC */

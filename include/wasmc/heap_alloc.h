/*
 * wasmc - WebAssembly to 32-bit RISC-V on-device AOT compiler WAMR compatible
 * Copyright (C) 2025-2026  Luca Orlandello
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
/*
 * wasmc/heap_alloc.h - An optional struct wasmc_allocator over malloc(),
 * realloc() and free().
 *
 * wasmc_compile() works with any struct wasmc_allocator (see wasmc.h); this
 * one is ready-made: include this header only if you use it.
 *
 *   wasmc_allocator mem;
 *   wasmc_result res;
 *   wasmc_heap_allocator(&mem);
 *   if (wasmc_compile(wasm, len, &mem, NULL, &res) == WASMC_OK) {
 *       use the AOT file [res.out, res.out + res.out_size), then
 *       mem.out(mem.ctx, res.out, res.out_cap, 0);    (or free(res.out))
 *   }
 *
 * A library built with -DWASMC_NO_HEAP_ALLOC leaves it out, for a toolchain
 * without <stdlib.h>; define it for the code that includes this header too.
 */
#ifndef WASMC_HEAP_ALLOC_H_INCLUDED
#define WASMC_HEAP_ALLOC_H_INCLUDED

#include "wasmc/wasmc.h"

#ifndef WASMC_NO_HEAP_ALLOC

/**
 * wasmc_heap_allocator() - An allocator over the C heap.
 * @mem: set to the allocator.
 *
 * Work and output blocks are malloc(), realloc() and free(). Aux blocks are
 * too, but are never grown: realloc() may move a block, and an aux block
 * must not move, so growing one returns NULL and the library chains a new
 * block instead. The flags are 0: the output block may move, so the library
 * grows it ahead of large functions (see %WASMC_ALLOC_OUT_IN_PLACE).
 *
 * malloc() aligns to 8 bytes at least on every target wasmc supports. The
 * AOT file is the caller's on success: free it with @mem->out() as shown
 * above, or with free(). The allocator keeps no state (@mem->ctx is NULL),
 * so one @mem may serve concurrent compilations.
 */
void wasmc_heap_allocator(wasmc_allocator *mem);

#endif /* WASMC_NO_HEAP_ALLOC */

#endif /* WASMC_HEAP_ALLOC_H_INCLUDED */

/*
 * wasmc - WebAssembly to 32-bit RISC-V on-device AOT compiler WAMR compatible
 * Copyright (C) 2025-2026  Luca Orlandello
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
/*
 * wasmc/static_alloc.h - An optional struct wasmc_allocator over one
 * caller buffer, for devices without a heap.
 *
 * wasmc_compile() works with any struct wasmc_allocator (see wasmc.h); this
 * one is ready-made: include this header only if you use it.
 *
 * On a device, one static buffer is enough:
 *
 *   static uint8_t ram[96 * 1024];
 *   wasmc_allocator mem;
 *   wasmc_result res;
 *   wasmc_static_allocator(&mem, ram, sizeof ram);
 *   if (wasmc_compile(wasm, len, &mem, NULL, &res) == WASMC_OK)
 *       the AOT file is [res.out, res.out + res.out_size), at the start of
 *       ram; res.work_peak + res.out_size is about the RAM it took.
 */
#ifndef WASMC_STATIC_ALLOC_H_INCLUDED
#define WASMC_STATIC_ALLOC_H_INCLUDED

#include "wasmc/wasmc.h"
#include <stdint.h>

/**
 * wasmc_static_allocator() - An allocator over one caller buffer.
 * @mem: set to the allocator.
 * @buf: the memory, any alignment; it must outlive the compilations that
 *     use @mem.
 * @len: its size in bytes.
 *
 * The output block grows up from the start of @buf, in place, and the work
 * blocks are a stack down from its end. The aux blocks are a stack up from
 * the end of the output block (the newest grows in place): the library
 * never grows the output while one is live. A compilation fails with
 * %WASMC_ERR_OUT_OF_MEMORY only if the two ends meet. Growing the newest work
 * block moves its contents down by the bytes added. The AOT file stays at the
 * start of @buf (8-byte aligned) until the next compilation that uses @mem;
 * freeing it is a no-op.
 *
 * The allocator keeps its state in the last bytes of @buf (at most 32), so
 * it needs no storage from the caller and keeps no global state. If @buf is
 * too small to hold that state, every allocation fails.
 *
 * It suits a device: no heap, no fragmentation, and the output block is
 * never copied. It allocates nothing itself. It sets
 * %WASMC_ALLOC_OUT_IN_PLACE in @mem->flags.
 */
void wasmc_static_allocator(wasmc_allocator *mem, void *buf, uint32_t len);

#endif /* WASMC_STATIC_ALLOC_H_INCLUDED */

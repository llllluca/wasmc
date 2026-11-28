/*
 * wasmc - WebAssembly to 32-bit RISC-V on-device AOT compiler WAMR compatible
 * Copyright (C) 2025-2026  Luca Orlandello
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
/*
 * rvc_stats.h - Why instructions are not compressed (--rvc-stats).
 *
 * A host debugging aid (-DIR_ENABLE_DUMP): the AOT writer passes every
 * instruction offered for compression (aotw_emit()) to rvc_stats_add(),
 * which sorts it by kind (mnemonic) and outcome:
 *
 *   compressed  rvc_compress() found a 16-bit form;
 *   regs        it would have one if its registers were in x8..x15: the
 *               registers are renamed to x8, x9, x10 (x0, ra and sp kept,
 *               equal registers kept equal) and rvc_compress() tried again;
 *   rd!=rs1     it would have one if also rd were rs1 (c.add, c.sub,
 *               c.andi, c.addi, shifts...: the two-address forms);
 *   imm/x0      none either way: the immediate or offset does not fit, an
 *               operand is x0 (neg = sub rd, x0, rs), or it is a HINT;
 *   no form     the C extension has no form for it at all (mul, sltu, lbu,
 *               the branches of the long form, auipc...).
 *
 * The instructions written with aotw_emit32() (jal, short branches, the
 * auipc + jalr pairs of the calls, jump tables) are only counted, as
 * "fixed": they must stay 32-bit.
 *
 * For the "regs" outcome it also counts, per register, the instructions in
 * which it is one of the registers outside x8..x15: the candidates to move.
 */
#ifndef RVC_STATS_H_INCLUDED
#define RVC_STATS_H_INCLUDED

#include <stdbool.h>
#include <stdint.h>

/* instruction kinds: the mnemonics with a compressed form, then the rest */
enum {
    RVC_K_LI,
    RVC_K_MV,
    RVC_K_ADDI,
    RVC_K_ANDI,
    RVC_K_SLLI,
    RVC_K_SRLI,
    RVC_K_SRAI,
    RVC_K_ADD,
    RVC_K_SUB,
    RVC_K_XOR,
    RVC_K_OR,
    RVC_K_AND,
    RVC_K_LUI,
    RVC_K_LW,
    RVC_K_SW,
    RVC_K_JALR,
    RVC_K_OTHER, /* no compressed form */
    RVC_K__COUNT
};

/* outcomes, see the file comment */
enum {
    RVC_O_COMPRESSED,
    RVC_O_REGS,
    RVC_O_TWO_ADDR,
    RVC_O_IMM,
    RVC_O_NO_FORM,
    RVC_O__COUNT
};

enum { RVC_STATS_NREGS = 32 };

/**
 * struct rvc_stats - The counters of one module.
 * @count: instructions offered for compression, by kind and outcome.
 * @blocker: per register, the "regs" instructions using it outside x8..x15.
 * @fixed: instructions written 32-bit on purpose (aotw_emit32()).
 */
typedef struct {
    uint32_t count[RVC_K__COUNT][RVC_O__COUNT];
    uint32_t blocker[RVC_STATS_NREGS];
    uint32_t fixed;
} rvc_stats;

#ifdef IR_ENABLE_DUMP

/**
 * rvc_stats_add() - Count one instruction offered for compression.
 * @stats: the counters.
 * @insn: the instruction, 32-bit encoding.
 */
void rvc_stats_add(rvc_stats *stats, uint32_t insn);

/**
 * rvc_stats_print() - Print the counters as a table on stdout.
 * @stats: the counters.
 */
void rvc_stats_print(const rvc_stats *stats);

#endif /* IR_ENABLE_DUMP */

#endif /* RVC_STATS_H_INCLUDED */

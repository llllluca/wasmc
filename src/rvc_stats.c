/*
 * wasmc - WebAssembly to 32-bit RISC-V on-device AOT compiler WAMR compatible
 * Copyright (C) 2025-2026  Luca Orlandello
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
/*
 * rvc_stats.c - Why instructions are not compressed: see rvc_stats.h.
 */
#include "rvc_stats.h"

#ifdef IR_ENABLE_DUMP

#include "rv32.h"
#include "rvc.h"
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

/* which fields of an instruction are registers */
typedef struct {
    bool dst, rs1, rs2;
} reg_fields;

static reg_fields fields_of(unsigned opcode)
{
    switch (opcode) {
    case RV_OP_REG:
        return (reg_fields){ true, true, true };
    case RV_OP_IMM:
    case RV_OP_LOAD:
    case RV_OP_JALR:
        return (reg_fields){ true, true, false };
    case RV_OP_STORE:
        return (reg_fields){ false, true, true };
    case RV_OP_LUI:
        return (reg_fields){ true, false, false };
    default:
        return (reg_fields){ false, false, false };
    }
}

static unsigned kind_op_imm(const rvc_fields *fld)
{
    switch (fld->funct3) {
    case RV_F3_ADD:
        if (fld->rs1 == RV_ZERO) {
            return RVC_K_LI;
        }
        return fld->imm_i == 0 ? RVC_K_MV : RVC_K_ADDI;
    case RV_F3_AND:
        return RVC_K_ANDI;
    case RV_F3_SLL:
        return RVC_K_SLLI;
    case RV_F3_SR:
        return (((unsigned)fld->imm_i >> RVC_SHIFT_F7_POS) == RV_F7_ALT) ?
                   RVC_K_SRAI :
                   RVC_K_SRLI;
    default:
        return RVC_K_OTHER; /* slti, sltiu, xori, ori */
    }
}

static unsigned kind_op(const rvc_fields *fld)
{
    if (fld->funct7 == RV_F7_ALT) {
        return fld->funct3 == RV_F3_ADD ? RVC_K_SUB : RVC_K_OTHER; /* sra */
    }
    if (fld->funct7 != RV_F7_BASE) {
        return RVC_K_OTHER; /* RV32M */
    }
    switch (fld->funct3) {
    case RV_F3_ADD:
        return RVC_K_ADD;
    case RV_F3_XOR:
        return RVC_K_XOR;
    case RV_F3_OR:
        return RVC_K_OR;
    case RV_F3_AND:
        return RVC_K_AND;
    default:
        return RVC_K_OTHER; /* sll, slt, sltu, srl */
    }
}

static unsigned kind_of(const rvc_fields *fld)
{
    switch (fld->opcode) {
    case RV_OP_IMM:
        return kind_op_imm(fld);
    case RV_OP_REG:
        return kind_op(fld);
    case RV_OP_LUI:
        return RVC_K_LUI;
    case RV_OP_LOAD:
        return fld->funct3 == RV_F3_WORD ? RVC_K_LW : RVC_K_OTHER;
    case RV_OP_STORE:
        return fld->funct3 == RV_F3_WORD ? RVC_K_SW : RVC_K_OTHER;
    case RV_OP_JALR:
        return RVC_K_JALR;
    default:
        return RVC_K_OTHER;
    }
}

/* x0, ra and sp have roles of their own in the compressed forms (c.li,
 * c.jalr, c.lwsp...): never renamed */
static bool keeps_name(unsigned reg)
{
    return reg == RV_ZERO || reg == RV_RA || reg == RV_SP;
}

static uint32_t set_reg(uint32_t insn, unsigned pos, unsigned reg)
{
    return (insn & ~((uint32_t)RV_REG_MASK << pos)) | ((uint32_t)reg << pos);
}

/* the renaming of the registers into x8, x9, x10, in order of first use */
typedef struct {
    uint8_t to[RVC_STATS_NREGS];
    unsigned next;
} renaming;

static unsigned rename_reg(renaming *ren, unsigned reg)
{
    if (keeps_name(reg)) {
        return reg;
    }
    if (!ren->to[reg]) {
        ren->to[reg] = (uint8_t)ren->next++;
    }
    return ren->to[reg];
}

/*
 * insn with its registers renamed into x8..x15, equal ones kept equal; with
 * `tie`, rd also becomes rs1 (for the two-address forms).
 */
static uint32_t remap(uint32_t insn, bool tie)
{
    const rvc_fields fld = rvc_split(insn);
    const reg_fields has = fields_of(fld.opcode);
    renaming ren = { .next = RVC_REG_P_FIRST };
    unsigned rs1 = 0;
    if (has.rs1) {
        rs1 = rename_reg(&ren, fld.rs1);
        insn = set_reg(insn, RV_POS_RS1, rs1);
    }
    if (has.rs2) {
        insn = set_reg(insn, RV_POS_RS2, rename_reg(&ren, fld.rs2));
    }
    if (has.dst) {
        const unsigned dst = (tie && has.rs1) ? rs1 : rename_reg(&ren, fld.dst);
        insn = set_reg(insn, RV_POS_RD, dst);
    }
    return insn;
}

/* counts, once each, the registers of insn outside x8..x15 */
static void count_blockers(rvc_stats *stats, uint32_t insn)
{
    const rvc_fields fld = rvc_split(insn);
    const reg_fields has = fields_of(fld.opcode);
    const unsigned regs[] = { has.dst ? fld.dst : RV_ZERO,
                              has.rs1 ? fld.rs1 : RV_ZERO,
                              has.rs2 ? fld.rs2 : RV_ZERO };
    const unsigned nregs = sizeof regs / sizeof regs[0];
    for (unsigned i = 0; i < nregs; i++) {
        bool seen = false;
        for (unsigned j = 0; j < i; j++) {
            seen = seen || regs[j] == regs[i];
        }
        if (!seen && !keeps_name(regs[i]) && !rvc_is_reg_p(regs[i])) {
            stats->blocker[regs[i]]++;
        }
    }
}

void rvc_stats_add(rvc_stats *stats, uint32_t insn)
{
    const rvc_fields fld = rvc_split(insn);
    const unsigned kind = kind_of(&fld);
    uint16_t half;
    unsigned outcome;
    if (rvc_compress(insn, &half)) {
        outcome = RVC_O_COMPRESSED;
    } else if (kind == RVC_K_OTHER) {
        outcome = RVC_O_NO_FORM;
    } else if (rvc_compress(remap(insn, false), &half)) {
        outcome = RVC_O_REGS;
        count_blockers(stats, insn);
    } else if (rvc_compress(remap(insn, true), &half)) {
        outcome = RVC_O_TWO_ADDR;
    } else {
        outcome = RVC_O_IMM;
    }
    stats->count[kind][outcome]++;
}

static const char *const kind_names[RVC_K__COUNT] = {
    "li",  "mv", "addi", "andi", "slli", "srli", "srai", "add",   "sub",
    "xor", "or", "and",  "lui",  "lw",   "sw",   "jalr", "other",
};

static const char *const reg_names[RVC_STATS_NREGS] = {
    "zero", "ra", "sp", "gp", "tp",  "t0",  "t1", "t2", "s0", "s1", "a0",
    "a1",   "a2", "a3", "a4", "a5",  "a6",  "a7", "s2", "s3", "s4", "s5",
    "s6",   "s7", "s8", "s9", "s10", "s11", "t3", "t4", "t5", "t6",
};

/* a count, "." for zero so that the others stand out */
static void print_count(uint32_t n, int width)
{
    if (n) {
        printf(" %*u", width, n);
    } else {
        printf(" %*s", width, ".");
    }
}

/* part as a percentage of whole, rounded */
static unsigned percent(uint32_t part, uint32_t whole)
{
    enum { PERCENT = 100 };
    return whole ? (unsigned)(((uint64_t)PERCENT * part + whole / 2U) / whole) :
                   0U;
}

/* widths of the columns of the table by instruction */
enum {
    RVC_W_COMPRESSED = 6,
    RVC_W_REASON = 8,
};

static void print_row(const char *name, const uint32_t *cnt)
{
    uint32_t total = 0;
    for (unsigned out = 0; out < RVC_O__COUNT; out++) {
        total += cnt[out];
    }
    printf("    %-7s %6u", name, total);
    print_count(cnt[RVC_O_COMPRESSED], RVC_W_COMPRESSED);
    printf(" %3u%%", percent(cnt[RVC_O_COMPRESSED], total));
    for (unsigned out = RVC_O_REGS; out < RVC_O__COUNT; out++) {
        print_count(cnt[out], RVC_W_REASON);
    }
    printf("\n");
}

/* the registers outside x8..x15 of the "regs" misses, most frequent
 * first, in rows of RVC_STATS_REG_COLS */
enum { RVC_STATS_REG_COLS = 4 };

static void print_blockers(const rvc_stats *stats, uint32_t nregs)
{
    printf("\n  registers outside x8..x15 in the %u \"regs\" misses\n", nregs);
    bool printed[RVC_STATS_NREGS] = { false };
    unsigned col = 0;
    for (;;) {
        unsigned best = RVC_STATS_NREGS;
        for (unsigned reg = 0; reg < RVC_STATS_NREGS; reg++) {
            if (!printed[reg] && stats->blocker[reg] &&
                (best == RVC_STATS_NREGS ||
                 stats->blocker[reg] > stats->blocker[best])) {
                best = reg;
            }
        }
        if (best == RVC_STATS_NREGS) {
            break;
        }
        printed[best] = true;
        char name[sizeof "zero (x31)"];
        snprintf(name, sizeof name, "%s (x%u)", reg_names[best], best);
        printf("    %-9s %4u", name, stats->blocker[best]);
        if (++col == RVC_STATS_REG_COLS) {
            printf("\n");
            col = 0;
        }
    }
    if (col) {
        printf("\n");
    }
}

/* one reason a candidate was not compressed: its tag (the column of the
 * table by instruction), what it means, how many, and the bytes a 16-bit
 * form would save */
static void print_reason(const char *tag, const char *what, uint32_t n,
                         bool gain)
{
    printf("    %-8s %-38s %6u", tag, what, n);
    if (gain && n) {
        printf(" %18u\n", 2U * n);
    } else {
        printf(" %18s\n", "-");
    }
}

/* --stats: a section title, "== Title =====...", 80 columns wide */
static void print_title(const char *title)
{
    static const char bar[] = "================================================"
                              "================================";
    const int pad = 80 - 4 - (int)strlen(title);
    printf("== %s %.*s\n\n", title, pad > 0 ? pad : 0, bar);
}

void rvc_stats_print(const rvc_stats *stats)
{
    uint32_t sum[RVC_O__COUNT] = { 0 };
    uint32_t total = 0;
    for (unsigned kind = 0; kind < RVC_K__COUNT; kind++) {
        for (unsigned out = 0; out < RVC_O__COUNT; out++) {
            sum[out] += stats->count[kind][out];
            total += stats->count[kind][out];
        }
    }
    const uint32_t comp = sum[RVC_O_COMPRESSED];
    printf("\n");
    print_title("RVC compression (16-bit instructions, C extension)");
    if (!total) {
        printf("  off (--no-rvc)\n");
        return;
    }
    printf("  %6u  candidates for a 16-bit form\n", total);
    printf("  %6u    compressed (%u%%), %u bytes saved\n", comp,
           percent(comp, total), 2U * comp);
    printf("  %6u    not compressed, see below\n", total - comp);
    printf("  %6u  always 32-bit: jal, branches, call pairs, jump tables\n",
           stats->fixed);

    printf("\n  %-49s %6s %18s\n", "why not compressed", "insns",
           "could save (bytes)");
    print_reason("regs", "uses a register outside x8..x15", sum[RVC_O_REGS],
                 true);
    print_reason("rd!=rs1", "16-bit form needs rd == rs1", sum[RVC_O_TWO_ADDR],
                 true);
    print_reason("imm/x0", "immediate too large, x0, or a HINT", sum[RVC_O_IMM],
                 false);
    print_reason("no form", "no 16-bit form (mul, sltu, lbu...)",
                 sum[RVC_O_NO_FORM], false);
    if (sum[RVC_O_REGS]) {
        print_blockers(stats, sum[RVC_O_REGS]);
    }

    printf("\n  by instruction\n");
    printf("    %-7s %6s %11s %8s %8s %8s %8s\n", "", "total", "compressed",
           "regs", "rd!=rs1", "imm/x0", "no form");
    for (unsigned kind = 0; kind < RVC_K__COUNT; kind++) {
        uint32_t any = 0;
        for (unsigned out = 0; out < RVC_O__COUNT; out++) {
            any |= stats->count[kind][out];
        }
        if (any) {
            print_row(kind_names[kind], stats->count[kind]);
        }
    }
    print_row("all", sum);
}

#endif /* IR_ENABLE_DUMP */

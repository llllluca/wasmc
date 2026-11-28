/*
 * wasmc - WebAssembly to 32-bit RISC-V on-device AOT compiler WAMR compatible
 * Copyright (C) 2025-2026  Luca Orlandello
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
/*
 * rvc.h - RV32C compressor: the 16-bit form of a 32-bit instruction.
 *
 * rvc_compress() takes an instruction encoded by rv32.h and returns its
 * compressed equivalent, if the C extension has one. It works on the
 * encoding alone, so the code generator does not change: aotw_emit()
 * compresses each instruction as it is written.
 *
 * Never compressed, because their size or encoding is relied on:
 *   - branches and jal: the fix-up chains (aotw.h) keep a link in their
 *     immediate and patch them in place, and their reach depends on the
 *     form (c.j, c.beqz and c.bnez would need branch relaxation);
 *   - auipc: it has no compressed form.
 * The caller writes the instructions that must keep 32 bits with
 * aotw_emit32() (e.g. the jalr of an auipc + jalr pair relocated by WAMR).
 *
 * Not produced either: the HINT encodings (rd = x0, c.addi with immediate
 * 0, shifts by 0), which are not the instruction they look like.
 *
 * The names and the encodings follow the RISC-V unprivileged ISA manual,
 * chapter "\"C\" Extension for Compressed Instructions" (RVC instruction
 * set listings).
 */
#ifndef RVC_H_INCLUDED
#define RVC_H_INCLUDED

#include "rv32.h"
#include <stdbool.h>
#include <stdint.h>

/* quadrants: bits 1:0 of a compressed instruction (11 = 32-bit) */
enum {
    RVC_Q0 = 0,
    RVC_Q1 = 1,
    RVC_Q2 = 2,
};

/* funct3, bits 15:13, within each quadrant */
enum {
    /* Q0 */
    RVC_F3_ADDI4SPN = 0,
    RVC_F3_LW = 2,
    RVC_F3_SW = 6,
    /* Q1 */
    RVC_F3_ADDI = 0,
    RVC_F3_LI = 2,
    RVC_F3_LUI = 3, /* also c.addi16sp, rd = sp */
    RVC_F3_MISC_ALU = 4,
    /* Q2 */
    RVC_F3_SLLI = 0,
    RVC_F3_LWSP = 2,
    RVC_F3_JR_MV_ADD = 4, /* c.jr/c.mv, bit 12 = 1: c.jalr/c.add */
    RVC_F3_SWSP = 6,
};

/* bits 11:10 of a Q1 MISC-ALU instruction */
enum {
    RVC_ALU_SRLI = 0,
    RVC_ALU_SRAI = 1,
    RVC_ALU_ANDI = 2,
    RVC_ALU_REG = 3, /* c.sub/xor/or/and, told apart by bits 6:5 */
};

/* bits 6:5 of a register-register MISC-ALU instruction */
enum {
    RVC_REG_SUB = 0,
    RVC_REG_XOR = 1,
    RVC_REG_OR = 2,
    RVC_REG_AND = 3,
};

/* bit positions of the fields */
enum {
    RVC_POS_FUNCT3 = 13,
    RVC_POS_BIT12 = 12,
    RVC_POS_RD = 7, /* full register field, bits 11:7 */
    RVC_POS_RS2 = 2, /* full register field, bits 6:2 */
    RVC_POS_RD_P = 7, /* rd'/rs1', bits 9:7 */
    RVC_POS_RS2_P = 2, /* rd'/rs2', bits 4:2 */
    RVC_POS_ALU = 10, /* bits 11:10 of MISC-ALU */
    RVC_POS_ALU_REG = 5, /* bits 6:5 of MISC-ALU register forms */
};

/* immediate ranges; the offsets are multiples of 4, addi16sp's of 16 */
enum {
    RVC_IMM6_MIN = -32,
    RVC_IMM6_MAX = 31,
    RVC_CL_MAX = 124, /* c.lw, c.sw */
    RVC_SP_MAX = 252, /* c.lwsp, c.swsp */
    RVC_ADDI4SPN_MAX = 1020, /* c.addi4spn */
    RVC_ADDI16SP_MIN = -512,
    RVC_ADDI16SP_MAX = 496,
    RVC_WORD_MASK = 3,
    RVC_ADDI16SP_MASK = 15,
};

/* fields of a 32-bit instruction not named in rv32.h */
enum {
    RVC_F3_FIELD_MASK = 7, /* funct3 */
    RVC_SHIFT_F7_POS = 5, /* funct7 of a shift, in its I-type immediate */
    RVC_F7_FIELD_MASK = 0x7F,
    RVC_U_IMM_BITS = 20,
};

/* c.nop (addi x0, x0, 0): also the code padding */
enum { RVC_NOP = 0x0001 };

/* the 3-bit registers rd', rs1', rs2' name x8..x15 */
enum {
    RVC_REG_P_FIRST = RV_S0,
    RVC_REG_P_LAST = RV_A5,
};

static inline bool rvc_is_reg_p(unsigned reg)
{
    return reg >= RVC_REG_P_FIRST && reg <= RVC_REG_P_LAST;
}

static inline uint32_t rvc_reg_p(unsigned reg)
{
    return reg - RVC_REG_P_FIRST;
}

static inline bool rvc_fits6(int32_t val)
{
    return val >= RVC_IMM6_MIN && val <= RVC_IMM6_MAX;
}

/*
 * The immediates are split over several fields, as in rv32.h; each table
 * lists the pieces (from bit, width, to bit) for rv_imm_scatter().
 */

/* CI: imm[4:0] -> 6:2, imm[5] -> 12 */
static inline rv_imm_layout rvc_ci_layout(void)
{
    static const rv_imm_piece pieces[] = { { 0, 5, 2 }, { 5, 1, 12 } };
    return (rv_imm_layout){ pieces, sizeof pieces / sizeof pieces[0] };
}
/* c.addi16sp: nzimm[5] -> 2, [8:7] -> 4:3, [6] -> 5, [4] -> 6, [9] -> 12 */
static inline rv_imm_layout rvc_addi16sp_layout(void)
{
    static const rv_imm_piece pieces[] = {
        { 5, 1, 2 }, { 7, 2, 3 }, { 6, 1, 5 }, { 4, 1, 6 }, { 9, 1, 12 }
    };
    return (rv_imm_layout){ pieces, sizeof pieces / sizeof pieces[0] };
}
/* c.addi4spn: nzuimm[3] -> 5, [2] -> 6, [9:6] -> 10:7, [5:4] -> 12:11 */
static inline rv_imm_layout rvc_addi4spn_layout(void)
{
    static const rv_imm_piece pieces[] = {
        { 3, 1, 5 }, { 2, 1, 6 }, { 6, 4, 7 }, { 4, 2, 11 }
    };
    return (rv_imm_layout){ pieces, sizeof pieces / sizeof pieces[0] };
}
/* c.lw, c.sw: uimm[6] -> 5, [2] -> 6, [5:3] -> 12:10 */
static inline rv_imm_layout rvc_cl_layout(void)
{
    static const rv_imm_piece pieces[] = { { 6, 1, 5 },
                                           { 2, 1, 6 },
                                           { 3, 3, 10 } };
    return (rv_imm_layout){ pieces, sizeof pieces / sizeof pieces[0] };
}
/* c.lwsp: uimm[7:6] -> 3:2, [4:2] -> 6:4, [5] -> 12 */
static inline rv_imm_layout rvc_lwsp_layout(void)
{
    static const rv_imm_piece pieces[] = { { 6, 2, 2 },
                                           { 2, 3, 4 },
                                           { 5, 1, 12 } };
    return (rv_imm_layout){ pieces, sizeof pieces / sizeof pieces[0] };
}
/* c.swsp: uimm[7:6] -> 8:7, [5:2] -> 12:9 */
static inline rv_imm_layout rvc_swsp_layout(void)
{
    static const rv_imm_piece pieces[] = { { 6, 2, 7 }, { 2, 4, 9 } };
    return (rv_imm_layout){ pieces, sizeof pieces / sizeof pieces[0] };
}

/* the fields of a 32-bit instruction */
typedef struct {
    unsigned opcode, dst, rs1, rs2, funct3, funct7;
    int32_t imm_i; /* I-type immediate */
    uint32_t insn; /* the instruction: the S and U immediates are decoded
                      only by the forms that need them (rvc_sw(), rvc_lui()):
                      this runs for every instruction emitted, twice */
} rvc_fields;

static inline rvc_fields rvc_split(uint32_t insn)
{
    rvc_fields fld;
    fld.opcode = insn & RV_OPCODE_MASK;
    fld.dst = (insn >> RV_POS_RD) & RV_REG_MASK;
    fld.rs1 = (insn >> RV_POS_RS1) & RV_REG_MASK;
    fld.rs2 = (insn >> RV_POS_RS2) & RV_REG_MASK;
    fld.funct3 = (insn >> RV_POS_FUNCT3) & RVC_F3_FIELD_MASK;
    fld.funct7 = insn >> RV_POS_FUNCT7;
    fld.imm_i = rv_sign_extend(insn >> RV_POS_IMM_I, RV_I_IMM_BITS);
    fld.insn = insn;
    return fld;
}

/* CI format: funct3 | imm[5] | rd | imm[4:0] | quadrant */
static inline uint16_t rvc_ci(unsigned funct3, unsigned quadrant, unsigned dst,
                              uint32_t imm6)
{
    return (uint16_t)((funct3 << RVC_POS_FUNCT3) | (dst << RVC_POS_RD) |
                      rv_imm_scatter(rvc_ci_layout(), imm6) | quadrant);
}

/* CR format: funct4 (funct3 + bit 12) | rd/rs1 | rs2 | quadrant 2 */
static inline uint16_t rvc_cr(unsigned bit12, unsigned dst, unsigned rs2)
{
    return (uint16_t)((RVC_F3_JR_MV_ADD << RVC_POS_FUNCT3) |
                      (bit12 << RVC_POS_BIT12) | (dst << RVC_POS_RD) |
                      (rs2 << RVC_POS_RS2) | RVC_Q2);
}

/* MISC-ALU with an immediate: c.srli, c.srai, c.andi on rd' */
static inline uint16_t rvc_alu_imm(unsigned kind, unsigned dst, uint32_t imm6)
{
    return (uint16_t)((RVC_F3_MISC_ALU << RVC_POS_FUNCT3) |
                      (kind << RVC_POS_ALU) | (rvc_reg_p(dst) << RVC_POS_RD_P) |
                      rv_imm_scatter(rvc_ci_layout(), imm6) | RVC_Q1);
}

/* MISC-ALU register-register (CA format): c.sub, c.xor, c.or, c.and */
static inline uint16_t rvc_alu_reg(unsigned kind, unsigned dst, unsigned rs2)
{
    return (uint16_t)((RVC_F3_MISC_ALU << RVC_POS_FUNCT3) |
                      (RVC_ALU_REG << RVC_POS_ALU) |
                      (rvc_reg_p(dst) << RVC_POS_RD_P) |
                      (kind << RVC_POS_ALU_REG) |
                      (rvc_reg_p(rs2) << RVC_POS_RS2_P) | RVC_Q1);
}

/* CL/CS format: c.lw / c.sw of `reg` at uimm(base) */
static inline uint16_t rvc_cl(unsigned funct3, unsigned reg, unsigned base,
                              uint32_t uimm)
{
    return (uint16_t)((funct3 << RVC_POS_FUNCT3) |
                      (rvc_reg_p(base) << RVC_POS_RD_P) |
                      (rvc_reg_p(reg) << RVC_POS_RS2_P) |
                      rv_imm_scatter(rvc_cl_layout(), uimm) | RVC_Q0);
}

/* a multiple of 4 in [min, max] */
static inline bool rvc_fits_word(int32_t off, int32_t min, int32_t max)
{
    return off >= min && off <= max && !(off & RVC_WORD_MASK);
}

static inline bool rvc_addi(const rvc_fields *fld, uint16_t *out)
{
    const unsigned dst = fld->dst;
    const unsigned rs1 = fld->rs1;
    const int32_t imm = fld->imm_i;
    const uint32_t uimm = (uint32_t)imm;
    if (dst == RV_ZERO) {
        if (rs1 == RV_ZERO && imm == 0) {
            *out = RVC_NOP;
            return true;
        }
        return false; /* HINTs */
    }
    if (imm == 0 && rs1 != RV_ZERO) { /* mv: c.mv rd, rs1 */
        *out = rvc_cr(0, dst, rs1);
        return true;
    }
    if (rs1 == RV_ZERO && rvc_fits6(imm)) { /* li: c.li */
        *out = rvc_ci(RVC_F3_LI, RVC_Q1, dst, uimm);
        return true;
    }
    if (dst == RV_SP && rs1 == RV_SP && imm != 0 &&
        !(imm & RVC_ADDI16SP_MASK) && imm >= RVC_ADDI16SP_MIN &&
        imm <= RVC_ADDI16SP_MAX) {
        *out =
            (uint16_t)((RVC_F3_LUI << RVC_POS_FUNCT3) | (RV_SP << RVC_POS_RD) |
                       rv_imm_scatter(rvc_addi16sp_layout(), uimm) | RVC_Q1);
        return true;
    }
    if (dst == rs1 && imm != 0 && rvc_fits6(imm)) { /* c.addi */
        *out = rvc_ci(RVC_F3_ADDI, RVC_Q1, dst, uimm);
        return true;
    }
    if (rs1 == RV_SP && rvc_is_reg_p(dst) && imm != 0 &&
        rvc_fits_word(imm, 0, RVC_ADDI4SPN_MAX)) {
        *out = (uint16_t)((RVC_F3_ADDI4SPN << RVC_POS_FUNCT3) |
                          rv_imm_scatter(rvc_addi4spn_layout(), uimm) |
                          (rvc_reg_p(dst) << RVC_POS_RS2_P) | RVC_Q0);
        return true;
    }
    return false;
}

static inline bool rvc_op_imm(const rvc_fields *fld, uint16_t *out)
{
    const unsigned dst = fld->dst;
    const unsigned shamt = (unsigned)fld->imm_i & RV_SHAMT_MASK;
    const unsigned shift_f7 = ((unsigned)fld->imm_i >> RVC_SHIFT_F7_POS) &
                              RVC_F7_FIELD_MASK;
    switch (fld->funct3) {
    case RV_F3_ADD:
        return rvc_addi(fld, out);
    case RV_F3_AND:
        if (dst == fld->rs1 && rvc_is_reg_p(dst) && rvc_fits6(fld->imm_i)) {
            *out = rvc_alu_imm(RVC_ALU_ANDI, dst, (uint32_t)fld->imm_i);
            return true;
        }
        return false;
    case RV_F3_SLL:
        if (dst == fld->rs1 && dst != RV_ZERO && shamt && !shift_f7) {
            *out = rvc_ci(RVC_F3_SLLI, RVC_Q2, dst, shamt);
            return true;
        }
        return false;
    case RV_F3_SR:
        if (dst == fld->rs1 && rvc_is_reg_p(dst) && shamt &&
            (shift_f7 == RV_F7_BASE || shift_f7 == RV_F7_ALT)) {
            const unsigned kind = shift_f7 ? RVC_ALU_SRAI : RVC_ALU_SRLI;
            *out = rvc_alu_imm(kind, dst, shamt);
            return true;
        }
        return false;
    default:
        return false;
    }
}

/* c.mv / c.add for add rd, rs1, rs2 */
static inline bool rvc_add(const rvc_fields *fld, uint16_t *out)
{
    const unsigned dst = fld->dst;
    const unsigned rs1 = fld->rs1;
    const unsigned rs2 = fld->rs2;
    if (dst == RV_ZERO) {
        return false;
    }
    if (rs1 == RV_ZERO || rs2 == RV_ZERO) { /* a move of the other one */
        const unsigned src = rs1 | rs2;
        if (src == RV_ZERO) {
            return false; /* rd = 0: rv32.h writes it as addi (c.li) */
        }
        *out = rvc_cr(0, dst, src);
        return true;
    }
    if (dst != rs1 && dst != rs2) {
        return false;
    }
    /* add is commutative: rd += the operand that is not rd */
    *out = rvc_cr(1, dst, dst == rs1 ? rs2 : rs1);
    return true;
}

static inline bool rvc_op(const rvc_fields *fld, uint16_t *out)
{
    const unsigned dst = fld->dst;
    const bool is_sub = fld->funct7 == RV_F7_ALT && fld->funct3 == RV_F3_ADD;
    if (fld->funct7 != RV_F7_BASE && !is_sub) {
        return false; /* RV32M, sra */
    }
    unsigned kind;
    switch (fld->funct3) {
    case RV_F3_ADD:
        if (!is_sub) {
            return rvc_add(fld, out);
        }
        kind = RVC_REG_SUB;
        break;
    case RV_F3_XOR:
        kind = RVC_REG_XOR;
        break;
    case RV_F3_OR:
        kind = RVC_REG_OR;
        break;
    case RV_F3_AND:
        kind = RVC_REG_AND;
        break;
    default:
        return false;
    }
    const bool commutative = !is_sub;
    unsigned other;
    if (dst == fld->rs1) {
        other = fld->rs2;
    } else if (commutative && dst == fld->rs2) {
        other = fld->rs1;
    } else {
        return false;
    }
    if (!rvc_is_reg_p(dst) || !rvc_is_reg_p(other)) {
        return false;
    }
    *out = rvc_alu_reg(kind, dst, other);
    return true;
}

static inline bool rvc_lui(const rvc_fields *fld, uint16_t *out)
{
    /* nzimm[17:12] sign-extended: imm20 in [1, 31] or [0xFFFE0, 0xFFFFF] */
    const int32_t imm6 =
        rv_sign_extend(fld->insn >> RV_POS_IMM_U, RVC_U_IMM_BITS);
    if (fld->dst == RV_ZERO || fld->dst == RV_SP || imm6 == 0 ||
        !rvc_fits6(imm6)) {
        return false;
    }
    *out = rvc_ci(RVC_F3_LUI, RVC_Q1, fld->dst, (uint32_t)imm6);
    return true;
}

static inline bool rvc_lw(const rvc_fields *fld, uint16_t *out)
{
    const int32_t off = fld->imm_i;
    const uint32_t uoff = (uint32_t)off;
    if (fld->funct3 != RV_F3_WORD || fld->dst == RV_ZERO) {
        return false;
    }
    if (fld->rs1 == RV_SP && rvc_fits_word(off, 0, RVC_SP_MAX)) {
        *out = (uint16_t)((RVC_F3_LWSP << RVC_POS_FUNCT3) |
                          (fld->dst << RVC_POS_RD) |
                          rv_imm_scatter(rvc_lwsp_layout(), uoff) | RVC_Q2);
        return true;
    }
    if (rvc_is_reg_p(fld->dst) && rvc_is_reg_p(fld->rs1) &&
        rvc_fits_word(off, 0, RVC_CL_MAX)) {
        *out = rvc_cl(RVC_F3_LW, fld->dst, fld->rs1, uoff);
        return true;
    }
    return false;
}

static inline bool rvc_sw(const rvc_fields *fld, uint16_t *out)
{
    const int32_t off =
        rv_sign_extend(rv_imm_gather(rv_s_layout(), fld->insn), RV_I_IMM_BITS);
    const uint32_t uoff = (uint32_t)off;
    if (fld->funct3 != RV_F3_WORD) {
        return false;
    }
    if (fld->rs1 == RV_SP && rvc_fits_word(off, 0, RVC_SP_MAX)) {
        *out = (uint16_t)((RVC_F3_SWSP << RVC_POS_FUNCT3) |
                          rv_imm_scatter(rvc_swsp_layout(), uoff) |
                          (fld->rs2 << RVC_POS_RS2) | RVC_Q2);
        return true;
    }
    if (rvc_is_reg_p(fld->rs2) && rvc_is_reg_p(fld->rs1) &&
        rvc_fits_word(off, 0, RVC_CL_MAX)) {
        *out = rvc_cl(RVC_F3_SW, fld->rs2, fld->rs1, uoff);
        return true;
    }
    return false;
}

static inline bool rvc_jalr(const rvc_fields *fld, uint16_t *out)
{
    if (fld->funct3 != 0 || fld->imm_i != 0 || fld->rs1 == RV_ZERO ||
        (fld->dst != RV_ZERO && fld->dst != RV_RA)) {
        return false;
    }
    /* c.jr rs1 (rd = x0), c.jalr rs1 (rd = ra) */
    *out = rvc_cr(fld->dst == RV_RA, fld->rs1, RV_ZERO);
    return true;
}

/**
 * rvc_compress() - The compressed form of an instruction.
 * @insn: a 32-bit instruction.
 * @out: set to its 16-bit equivalent, if any.
 *
 * Return: true if @insn has a compressed form (never for branches, jal and
 *   auipc).
 */
static inline bool rvc_compress(uint32_t insn, uint16_t *out)
{
    const rvc_fields fld = rvc_split(insn);
    switch (fld.opcode) {
    case RV_OP_IMM:
        return rvc_op_imm(&fld, out);
    case RV_OP_REG:
        return rvc_op(&fld, out);
    case RV_OP_LUI:
        return rvc_lui(&fld, out);
    case RV_OP_LOAD:
        return rvc_lw(&fld, out);
    case RV_OP_STORE:
        return rvc_sw(&fld, out);
    case RV_OP_JALR:
        return rvc_jalr(&fld, out);
    default:
        return false;
    }
}

/*
 * Compressed jumps and branches, written by aotw_jump_c() and
 * aotw_branch_c() only (never by rvc_compress(): their size and reach
 * matter to the fix-up chains, aotw.h).
 */

enum {
    RVC_F3_JAL = 1, /* Q1, RV32 only: jal ra */
    RVC_F3_J = 5, /* Q1 */
    RVC_F3_BEQZ = 6,
    RVC_F3_BNEZ = 7,
    RVC_CJ_BITS = 12, /* c.j / c.jal: offset in [-2048, 2046] */
    RVC_CB_BITS = 9, /* c.beqz / c.bnez: offset in [-256, 254] */
};

/* CJ: imm[5] -> 2, [3:1] -> 5:3, [7] -> 6, [6] -> 7, [10] -> 8, [9:8] -> 10:9,
 * [4] -> 11, [11] -> 12 */
static inline rv_imm_layout rvc_cj_layout(void)
{
    static const rv_imm_piece pieces[] = { { 5, 1, 2 },  { 1, 3, 3 },
                                           { 7, 1, 6 },  { 6, 1, 7 },
                                           { 10, 1, 8 }, { 8, 2, 9 },
                                           { 4, 1, 11 }, { 11, 1, 12 } };
    return (rv_imm_layout){ pieces, sizeof pieces / sizeof pieces[0] };
}
/* CB: imm[5] -> 2, [2:1] -> 4:3, [7:6] -> 6:5, [4:3] -> 11:10, [8] -> 12 */
static inline rv_imm_layout rvc_cb_layout(void)
{
    static const rv_imm_piece pieces[] = {
        { 5, 1, 2 }, { 1, 2, 3 }, { 6, 2, 5 }, { 3, 2, 10 }, { 8, 1, 12 }
    };
    return (rv_imm_layout){ pieces, sizeof pieces / sizeof pieces[0] };
}

static inline bool rvc_fits_cj(int64_t off)
{
    return off >= -(1 << (RVC_CJ_BITS - 1)) && off < (1 << (RVC_CJ_BITS - 1)) &&
           !(off & 1);
}
static inline bool rvc_fits_cb(int64_t off)
{
    return off >= -(1 << (RVC_CB_BITS - 1)) && off < (1 << (RVC_CB_BITS - 1)) &&
           !(off & 1);
}

/* c.j off (link = 0) or c.jal off (link = ra) */
static inline uint16_t rvc_j(bool link, int32_t off)
{
    return (uint16_t)(((link ? (uint32_t)RVC_F3_JAL : (uint32_t)RVC_F3_J)
                       << RVC_POS_FUNCT3) |
                      rv_imm_scatter(rvc_cj_layout(), (uint32_t)off) | RVC_Q1);
}

/* c.beqz rs1', off or c.bnez rs1', off */
static inline uint16_t rvc_bz(bool nez, unsigned rs1, int32_t off)
{
    return (uint16_t)(((nez ? (uint32_t)RVC_F3_BNEZ : (uint32_t)RVC_F3_BEQZ)
                       << RVC_POS_FUNCT3) |
                      (rvc_reg_p(rs1) << RVC_POS_RD_P) |
                      rv_imm_scatter(rvc_cb_layout(), (uint32_t)off) | RVC_Q1);
}

/* is `half` a compressed jump or branch of rvc_j() / rvc_bz()? */
static inline bool rvc_is_jump(uint16_t half)
{
    const unsigned funct3 = (unsigned)half >> RVC_POS_FUNCT3;
    return (half & 3U) == RVC_Q1 &&
           (funct3 == RVC_F3_J || funct3 == RVC_F3_JAL ||
            funct3 == RVC_F3_BEQZ || funct3 == RVC_F3_BNEZ);
}

static inline bool rvc_is_cb(uint16_t half)
{
    return ((unsigned)half >> RVC_POS_FUNCT3) >= RVC_F3_BEQZ;
}

/* the offset of a compressed jump or branch */
static inline int32_t rvc_jump_off(uint16_t half)
{
    return rvc_is_cb(half) ?
               rv_sign_extend(rv_imm_gather(rvc_cb_layout(), half),
                              RVC_CB_BITS) :
               rv_sign_extend(rv_imm_gather(rvc_cj_layout(), half),
                              RVC_CJ_BITS);
}

/* the same compressed jump or branch with offset `off` */
static inline uint16_t rvc_jump_set_off(uint16_t half, int32_t off)
{
    const rv_imm_layout layout = rvc_is_cb(half) ? rvc_cb_layout() :
                                                   rvc_cj_layout();
    const uint32_t fields = rv_imm_scatter(layout, ~0U);
    return (uint16_t)((half & ~fields) | rv_imm_scatter(layout, (uint32_t)off));
}

#endif /* RVC_H_INCLUDED */

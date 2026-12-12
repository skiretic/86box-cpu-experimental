/*
 * 86Box    A hypervisor and IBM PC system emulator that specializes in
 *          running old operating systems and software designed for IBM
 *          PC systems and compatibles from 1981 through fairly recent
 *          system designs based on the PCI bus.
 *
 *          This file is part of the 86Box distribution.
 *
 *          CPU test harness: the case generator. A seed draws an initial
 *          state and a body of 32-bit instructions from templates, by
 *          class. Memory operands are [ebx+disp8] into the data page,
 *          string operands are re-seated into it before every string
 *          instruction, and EBX, ESP, ESI and EDI are never written by
 *          anything else, so a case stays inside its pages. Faults are
 *          allowed (a DIV by zero, an unmasked x87 exception): the
 *          handler records them and both paths must agree. Only what the
 *          selected CPU and FPU have is drawn (harness_model).
 */
#include <inttypes.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "harness.h"

/* ---- PRNG ------------------------------------------------------------ */

static uint64_t rng;

static uint32_t
rnd(void)
{
    rng ^= rng << 13;
    rng ^= rng >> 7;
    rng ^= rng << 17;
    return (uint32_t) (rng >> 11);
}

static uint32_t
rnd_below(uint32_t n)
{
    return rnd() % n;
}

/* rnd_below(n), drawn again while it is one the CPU lacks (bit k of lacks
   set for k): with nothing lacking, the same draw as rnd_below(n). */
static uint32_t
rnd_below_but(uint32_t n, uint32_t lacks)
{
    uint32_t r;

    do {
        r = rnd_below(n);
    } while ((lacks >> r) & 1);
    return r;
}

static int
chance(int percent)
{
    return (int) rnd_below(100) < percent;
}

/* The second stream: every draw --shape makes. The stock templates that a
   shape's own templates call draw from it too, through streams_swap(). */
static uint64_t rng2;

static uint32_t
rnd2(void)
{
    rng2 ^= rng2 << 13;
    rng2 ^= rng2 >> 7;
    rng2 ^= rng2 << 17;
    return (uint32_t) (rng2 >> 11);
}

static uint32_t
rnd2_below(uint32_t n)
{
    return rnd2() % n;
}

static int
chance2(int percent)
{
    return (int) rnd2_below(100) < percent;
}

static void
streams_swap(void)
{
    uint64_t t = rng;

    rng  = rng2;
    rng2 = t;
}

/* ---- emit ------------------------------------------------------------ */

typedef struct emit_t {
    uint8_t *p;
    int      n;
    int      max;
    int      in_loop; /* ECX is the loop counter: not a destination */
} emit_t;

static void
e8(emit_t *e, uint8_t b)
{
    if (e->n < e->max)
        e->p[e->n] = b;
    e->n++;
}

static void
e16(emit_t *e, uint16_t v)
{
    e8(e, v & 0xff);
    e8(e, v >> 8);
}

static void
e32(emit_t *e, uint32_t v)
{
    e16(e, v & 0xffff);
    e16(e, v >> 16);
}

/* Registers never written by a generated instruction: EBX (memory base),
   ESP, ESI, EDI (string pointers). */
static int
dest_reg(const emit_t *e)
{
    static const int pool[4] = { 0, 1, 2, 5 }; /* EAX ECX EDX EBP */
    int r;

    do {
        r = pool[rnd_below(4)];
    } while (e->in_loop && r == 1);
    return r;
}

static int
src_reg(void)
{
    return (int) rnd_below(8);
}

/* An 8-bit destination: AL CL DL (AH CH DH BL BH read EBX's bytes, and
   BL/BH would write it). */
static int
dest_reg8(const emit_t *e)
{
    static const int pool[6] = { 0, 1, 2, 4, 5, 6 }; /* AL CL DL AH CH DH */
    int r;

    do {
        r = pool[rnd_below(6)];
    } while (e->in_loop && (r == 1 || r == 5));
    return r;
}

/* ModRM: register form, or [ebx+disp8] with the displacement bounded so
   an operand of up to 128 bytes stays in the data page. */
static void
modrm_reg(emit_t *e, int reg, int rm)
{
    e8(e, 0xc0 | (reg << 3) | rm);
}

static void
modrm_mem(emit_t *e, int reg)
{
    e8(e, 0x40 | (reg << 3) | 3);
    e8(e, (uint8_t) (int8_t) ((int) rnd_below(0xf8) - 0x80));
}

/* reg field + r/m: a register (dest) or memory. */
static void
modrm_rm(emit_t *e, int reg, int rm_is_mem, int rm_reg)
{
    if (rm_is_mem)
        modrm_mem(e, reg);
    else
        modrm_reg(e, reg, rm_reg);
}

/* The arguments of a call are evaluated in no fixed order (C11 6.5.2.2 p10)
   and several of them draw from the generator: drawn here left to right, so
   a seed gives the same case whatever compiler built the harness. */
#define modrm_rm(e, a, b, c)           \
    do {                               \
        int a_ = (a);                  \
        int b_ = (b);                  \
        int c_ = (c);                  \
        (modrm_rm)((e), a_, b_, c_);   \
    } while (0)

/* ---- shape state ------------------------------------------------------ */

uint32_t harness_gen_shapes;
uint32_t harness_gen_body_addr = HARNESS_CODE;

#define SEG_ES 0
#define SEG_FS 1
#define SEG_GS 2
#define SEG_SS 3

static const uint8_t seg_prefix[4] = { 0x26, 0x64, 0x65, 0x36 };

static harness_case_t *gcase;  /* the case being drawn */
static uint32_t        shapes; /* what it is drawn with */
static int             shape_depth; /* in a shape's own template: no insertions */
static int             walk_seg;    /* the segment of the limit walk, or -1 */

/* The base of segment s as the case loads it (0 without --shape seg). */
static uint32_t
seg_base(int s)
{
    return gcase->wide.seg[s].base;
}

/* A segment override for an instruction's memory operand, or -1: never the
   walk's segment, whose limit is set for the walk alone. */
static int
override_seg(void)
{
    int s = rnd2_below(4);

    return (s == walk_seg) ? -1 : s;
}

/* ---- templates ------------------------------------------------------- */

static void
gen_alu(emit_t *e)
{
    static const uint8_t ops[8] = { 0x00, 0x08, 0x10, 0x18, 0x20, 0x28, 0x30, 0x38 };
    int op   = ops[rnd_below(8)];
    int size = rnd_below(3); /* 0 byte, 1 word, 2 dword */
    int form = rnd_below(4);

    if (size == 1)
        e8(e, 0x66);
    switch (form) {
        case 0: /* op r/m, r */
            e8(e, op | (size ? 1 : 0));
            if (size)
                modrm_rm(e, src_reg(), chance(50), dest_reg(e));
            else
                modrm_rm(e, src_reg(), chance(50), dest_reg8(e));
            break;
        case 1: /* op r, r/m */
            e8(e, op | 2 | (size ? 1 : 0));
            if (size)
                modrm_rm(e, dest_reg(e), chance(50), src_reg());
            else
                modrm_rm(e, dest_reg8(e), chance(50), src_reg());
            break;
        case 2: /* op r/m, imm */
            if (!size) {
                e8(e, 0x80);
                modrm_rm(e, op >> 3, chance(50), dest_reg8(e));
                e8(e, rnd());
            } else if (chance(50)) {
                e8(e, 0x83);
                modrm_rm(e, op >> 3, chance(50), dest_reg(e));
                e8(e, rnd());
            } else {
                e8(e, 0x81);
                modrm_rm(e, op >> 3, chance(50), dest_reg(e));
                if (size == 1)
                    e16(e, rnd());
                else
                    e32(e, rnd());
            }
            break;
        default: /* TEST r/m, r or TEST r/m, imm */
            if (chance(50)) {
                e8(e, size ? 0x85 : 0x84);
                modrm_rm(e, src_reg(), chance(50), src_reg());
            } else {
                e8(e, size ? 0xf7 : 0xf6);
                modrm_rm(e, 0, chance(50), src_reg());
                if (size == 0)
                    e8(e, rnd());
                else if (size == 1)
                    e16(e, rnd());
                else
                    e32(e, rnd());
            }
            break;
    }
}

static void
gen_mov(emit_t *e)
{
    int size = rnd_below(3);

    switch (rnd_below(8)) {
        case 0: /* mov r/m, r */
            if (size == 1)
                e8(e, 0x66);
            e8(e, size ? 0x89 : 0x88);
            if (size)
                modrm_rm(e, src_reg(), chance(50), dest_reg(e));
            else
                modrm_rm(e, src_reg(), chance(50), dest_reg8(e));
            break;
        case 1: /* mov r, r/m */
            if (size == 1)
                e8(e, 0x66);
            e8(e, size ? 0x8b : 0x8a);
            if (size)
                modrm_rm(e, dest_reg(e), chance(50), src_reg());
            else
                modrm_rm(e, dest_reg8(e), chance(50), src_reg());
            break;
        case 2: /* mov r/m, imm */
            if (size == 1)
                e8(e, 0x66);
            e8(e, size ? 0xc7 : 0xc6);
            if (size)
                modrm_rm(e, 0, chance(50), dest_reg(e));
            else
                modrm_rm(e, 0, chance(50), dest_reg8(e));
            if (size == 0)
                e8(e, rnd());
            else if (size == 1)
                e16(e, rnd());
            else
                e32(e, rnd());
            break;
        case 3: /* mov r32, imm32 */
            e8(e, 0xb8 + dest_reg(e));
            e32(e, rnd());
            break;
        case 4: /* movzx / movsx r32, r/m8 or r/m16 */
            e8(e, 0x0f);
            {
                int op_ = chance(50) ? 0xb6 : 0xbe;

                e8(e, op_ | (chance(50) ? 1 : 0));
            }
            modrm_rm(e, dest_reg(e), chance(50), src_reg());
            break;
        case 5: /* xchg r, r/m */
            if (size == 1)
                e8(e, 0x66);
            e8(e, size ? 0x87 : 0x86);
            if (size)
                modrm_rm(e, dest_reg(e), chance(50), dest_reg(e));
            else
                modrm_rm(e, dest_reg8(e), chance(50), dest_reg8(e));
            break;
        case 6: /* lea r32, [ebx+disp8] */
            e8(e, 0x8d);
            modrm_mem(e, dest_reg(e));
            break;
        default: /* bswap, cdq, cwde */
            switch (rnd_below_but(3, harness_model.bswap ? 0 : 1)) {
                case 0:
                    e8(e, 0x0f);
                    e8(e, 0xc8 + dest_reg(e));
                    break;
                case 1:
                    if (e->in_loop)
                        e8(e, 0x98); /* cwde: EAX only */
                    else
                        e8(e, 0x99); /* cdq: EDX */
                    break;
                default:
                    e8(e, 0x98);
                    break;
            }
            break;
    }
}

static void
gen_shift(emit_t *e)
{
    int size = rnd_below(3);
    int sub  = rnd_below(8); /* ROL ROR RCL RCR SHL SHR SAL SAR */

    if (chance(25)) { /* shld / shrd */
        e8(e, 0x0f);
        if (chance(50)) {
            e8(e, chance(50) ? 0xa4 : 0xac);
            modrm_rm(e, src_reg(), chance(50), dest_reg(e));
            e8(e, rnd_below(40));
        } else {
            e8(e, chance(50) ? 0xa5 : 0xad);
            modrm_rm(e, src_reg(), chance(50), dest_reg(e));
        }
        return;
    }
    if (size == 1)
        e8(e, 0x66);
    switch (rnd_below(3)) {
        case 0: /* by imm8 */
            e8(e, size ? 0xc1 : 0xc0);
            if (size)
                modrm_rm(e, sub, chance(50), dest_reg(e));
            else
                modrm_rm(e, sub, chance(50), dest_reg8(e));
            e8(e, rnd_below(40));
            break;
        case 1: /* by 1 */
            e8(e, size ? 0xd1 : 0xd0);
            if (size)
                modrm_rm(e, sub, chance(50), dest_reg(e));
            else
                modrm_rm(e, sub, chance(50), dest_reg8(e));
            break;
        default: /* by CL */
            e8(e, size ? 0xd3 : 0xd2);
            if (size)
                modrm_rm(e, sub, chance(50), dest_reg(e));
            else
                modrm_rm(e, sub, chance(50), dest_reg8(e));
            break;
    }
}

static void
gen_mul(emit_t *e)
{
    int size = rnd_below(3);

    switch (rnd_below(4)) {
        case 0: /* mul / imul / div / idiv r/m (EAX, EDX) */
            if (size == 1)
                e8(e, 0x66);
            e8(e, size ? 0xf7 : 0xf6);
            {
                int sub = chance(90) ? (4 + (int) rnd_below(2)) : (6 + (int) rnd_below(2)); /* a divide now and then: #DE is a case too */
                modrm_rm(e, sub, chance(50), src_reg());
            }
            break;
        case 1: /* imul r, r/m */
            if (size == 1)
                e8(e, 0x66);
            e8(e, 0x0f);
            e8(e, 0xaf);
            modrm_rm(e, dest_reg(e), chance(50), src_reg());
            break;
        case 2: /* imul r, r/m, imm8 */
            if (size == 1)
                e8(e, 0x66);
            e8(e, 0x6b);
            modrm_rm(e, dest_reg(e), chance(50), src_reg());
            e8(e, rnd());
            break;
        default: /* imul r, r/m, imm32 */
            if (size == 1)
                e8(e, 0x66);
            e8(e, 0x69);
            modrm_rm(e, dest_reg(e), chance(50), src_reg());
            if (size == 1)
                e16(e, rnd());
            else
                e32(e, rnd());
            break;
    }
}

static void gen_one(emit_t *e, uint32_t classes);

static void
gen_flags(emit_t *e, uint32_t classes)
{
    int cc = rnd_below(16);

    switch (rnd_below_but(10, harness_model.cmov ? 0 : (1 << 1))) {
        case 0: /* setcc r/m8 */
            e8(e, 0x0f);
            e8(e, 0x90 + cc);
            modrm_rm(e, 0, chance(50), dest_reg8(e));
            break;
        case 1: /* cmovcc r32, r/m32 */
            e8(e, 0x0f);
            e8(e, 0x40 + cc);
            modrm_rm(e, dest_reg(e), chance(50), src_reg());
            break;
        case 2: { /* jcc short over the next instruction */
            emit_t sub = { e->p + e->n + 2, 0, e->max - e->n - 2, e->in_loop };
            if (sub.max < 16)
                break;
            gen_one(&sub, classes & ~GEN_FLAGS);
            if (sub.n > 127)
                break;
            e8(e, 0x70 + cc);
            e8(e, sub.n);
            e->n += sub.n;
            break;
        }
        case 3: /* inc / dec */
            if (chance(50))
                {
                    int op_ = chance(50) ? 0x40 : 0x48;

                    e8(e, op_ + dest_reg(e));
                }
            else {
                int size = rnd_below(3);
                if (size == 1)
                    e8(e, 0x66);
                e8(e, size ? 0xff : 0xfe);
                if (size)
                    modrm_rm(e, rnd_below(2), chance(50), dest_reg(e));
                else
                    modrm_rm(e, rnd_below(2), chance(50), dest_reg8(e));
            }
            break;
        case 4: /* neg / not */
            {
                int size = rnd_below(3);
                if (size == 1)
                    e8(e, 0x66);
                e8(e, size ? 0xf7 : 0xf6);
                if (size)
                    modrm_rm(e, 2 + rnd_below(2), chance(50), dest_reg(e));
                else
                    modrm_rm(e, 2 + rnd_below(2), chance(50), dest_reg8(e));
            }
            break;
        case 5: /* bt / bts / btr / btc */
            if (chance(50)) {
                static const uint8_t ops[4] = { 0xa3, 0xab, 0xb3, 0xbb };
                int op  = ops[rnd_below(4)];
                int reg = src_reg();
                int mem = chance(50);
                int rm  = dest_reg(e);

                if (mem) {
                    /* The register's bit offset moves the operand by
                       4 * (offset >> 5) or 2 * (offset >> 4) bytes, signed:
                       -0x400..0xbff keeps it in the data page for every
                       [ebx+disp8]. The word form ignores the upper half. */
                    int      w16 = chance(33);
                    uint32_t off = rnd_below(0x1000) - 0x400;

                    reg = dest_reg(e);
                    e8(e, 0xb8 + reg); /* mov reg, imm32 */
                    e32(e, w16 ? ((rnd() << 16) | (off & 0xffff)) : off);
                    if (w16)
                        e8(e, 0x66);
                }
                e8(e, 0x0f);
                e8(e, op);
                modrm_rm(e, reg, mem, rm);
            } else {
                e8(e, 0x0f);
                e8(e, 0xba);
                modrm_rm(e, 4 + rnd_below(4), chance(50), dest_reg(e));
                e8(e, rnd());
            }
            break;
        case 6: /* bsf / bsr */
            e8(e, 0x0f);
            e8(e, chance(50) ? 0xbc : 0xbd);
            modrm_rm(e, dest_reg(e), chance(50), src_reg());
            break;
        case 7: /* lahf / sahf / cmc / clc / stc / cld / std */
            {
                static const uint8_t ops[7] = { 0x9f, 0x9e, 0xf5, 0xf8, 0xf9, 0xfc, 0xfd };
                e8(e, ops[rnd_below(7)]);
            }
            break;
        case 8: /* adc / sbb chain on the carry from the last op */
            e8(e, chance(50) ? 0x11 : 0x19);
            modrm_rm(e, src_reg(), chance(50), dest_reg(e));
            break;
        default: /* cmp then setcc into memory */
            e8(e, 0x39);
            modrm_rm(e, src_reg(), chance(50), src_reg());
            e8(e, 0x0f);
            e8(e, 0x90 + cc);
            modrm_mem(e, 0);
            break;
    }
}

static int pushes;

static void
gen_stack(emit_t *e)
{
    switch (rnd_below(4)) {
        case 0: /* push r32 */
            if (pushes < 64) {
                e8(e, 0x50 + src_reg());
                pushes++;
            }
            break;
        case 1: /* pop r32 */
            e8(e, 0x58 + dest_reg(e));
            break;
        case 2: /* push imm */
            if (pushes < 64) {
                if (chance(50)) {
                    e8(e, 0x6a);
                    e8(e, rnd());
                } else {
                    e8(e, 0x68);
                    e32(e, rnd());
                }
                pushes++;
            }
            break;
        default: /* push r16 / pop r16 */
            e8(e, 0x66);
            if (chance(50) && pushes < 64) {
                e8(e, 0x50 + src_reg());
                pushes++;
            } else
                e8(e, 0x58 + dest_reg(e));
            break;
    }
}

static void
gen_str(emit_t *e)
{
    static const uint8_t ops[10] = { 0xa4, 0xa5, 0xaa, 0xab, 0xac, 0xad, 0xae, 0xaf, 0xa6, 0xa7 };
    int      op = ops[rnd_below(10)];
    int      src_seg = -1; /* --shape seg: an override on the DS:ESI operand */
    uint32_t src_base = 0;

    /* MOVS, LODS and CMPS read DS:ESI, which an override moves; STOS and
       SCAS have only ES:EDI. */
    if ((shapes & GEN_SHAPE_SEG) && !shape_depth && ((op & 0xfe) != 0xaa) && ((op & 0xfe) != 0xae) && chance2(40)) {
        src_seg = override_seg();
        if (src_seg >= 0)
            src_base = seg_base(src_seg);
    }

    /* Re-seat the pointers inside the data page and pick a small count. The
       values are offsets in their segments: the linear addresses are the
       same whatever bases --shape seg drew. */
    e8(e, 0xbe); /* mov esi, imm32 */
    e32(e, HARNESS_DATA + rnd_below(0x400) - src_base);
    e8(e, 0xbf); /* mov edi, imm32 */
    e32(e, HARNESS_DATA + 0x800 + rnd_below(0x400) - seg_base(SEG_ES));
    if (!e->in_loop) {
        e8(e, 0xb9); /* mov ecx, imm32 */
        e32(e, rnd_below(25));
    }
    if (chance(70))
        e8(e, chance(70) ? 0xf3 : 0xf2);
    if (chance(30))
        e8(e, 0x66);
    if (src_seg >= 0)
        e8(e, seg_prefix[src_seg]);
    e8(e, op);
}

static void
gen_x87(emit_t *e)
{
    int i = rnd_below(8);

    switch (rnd_below_but(24, harness_model.fcmov ? 0 : ((1 << 14) | (1 << 15)))) {
        case 0: /* fld m32 / m64 / m80 */
            switch (rnd_below(3)) {
                case 0: e8(e, 0xd9); modrm_mem(e, 0); break;
                case 1: e8(e, 0xdd); modrm_mem(e, 0); break;
                default: e8(e, 0xdb); modrm_mem(e, 5); break;
            }
            break;
        case 1: /* fild m16 / m32 / m64 */
            switch (rnd_below(3)) {
                case 0: e8(e, 0xdf); modrm_mem(e, 0); break;
                case 1: e8(e, 0xdb); modrm_mem(e, 0); break;
                default: e8(e, 0xdf); modrm_mem(e, 5); break;
            }
            break;
        case 2: /* fst / fstp m32 / m64, fstp m80 */
            switch (rnd_below(5)) {
                case 0: e8(e, 0xd9); modrm_mem(e, 2); break;
                case 1: e8(e, 0xd9); modrm_mem(e, 3); break;
                case 2: e8(e, 0xdd); modrm_mem(e, 2); break;
                case 3: e8(e, 0xdd); modrm_mem(e, 3); break;
                default: e8(e, 0xdb); modrm_mem(e, 7); break;
            }
            break;
        case 3: /* fist / fistp m16 / m32, fistp m64 */
            switch (rnd_below(5)) {
                case 0: e8(e, 0xdf); modrm_mem(e, 2); break;
                case 1: e8(e, 0xdf); modrm_mem(e, 3); break;
                case 2: e8(e, 0xdb); modrm_mem(e, 2); break;
                case 3: e8(e, 0xdb); modrm_mem(e, 3); break;
                default: e8(e, 0xdf); modrm_mem(e, 7); break;
            }
            break;
        case 4: /* arith m32 / m64: fadd fmul fcom fcomp fsub fsubr fdiv fdivr */
            e8(e, chance(50) ? 0xd8 : 0xdc);
            modrm_mem(e, rnd_below(8));
            break;
        case 5: /* integer arith m32 / m16 */
            e8(e, chance(50) ? 0xda : 0xde);
            modrm_mem(e, rnd_below(8));
            break;
        case 6: /* arith ST, ST(i) */
            e8(e, 0xd8);
            e8(e, 0xc0 + (rnd_below(8) << 3) + i);
            break;
        case 7: /* arith ST(i), ST: /2 and /3 are reserved in this form */
            {
                static const uint8_t subs[6] = { 0, 1, 4, 5, 6, 7 };
                e8(e, 0xdc);
                e8(e, 0xc0 + (subs[rnd_below(6)] << 3) + i);
            }
            break;
        case 8: /* arith and pop: the same six */
            {
                static const uint8_t subs[6] = { 0, 1, 4, 5, 6, 7 };
                e8(e, 0xde);
                e8(e, 0xc0 + (subs[rnd_below(6)] << 3) + i);
            }
            break;
        case 9: /* fxch, fld st(i), fst/fstp st(i), ffree */
            switch (rnd_below(5)) {
                case 0: e8(e, 0xd9); e8(e, 0xc8 + i); break;
                case 1: e8(e, 0xd9); e8(e, 0xc0 + i); break;
                case 2: e8(e, 0xdd); e8(e, 0xd0 + i); break;
                case 3: e8(e, 0xdd); e8(e, 0xd8 + i); break;
                default: e8(e, 0xdd); e8(e, 0xc0 + i); break;
            }
            break;
        case 10: /* constants */
            {
                static const uint8_t ops[7] = { 0xe8, 0xe9, 0xea, 0xeb, 0xec, 0xed, 0xee };
                e8(e, 0xd9);
                e8(e, ops[rnd_below(7)]);
            }
            break;
        case 11: /* fchs fabs ftst fxam */
            {
                static const uint8_t ops[4] = { 0xe0, 0xe1, 0xe4, 0xe5 };
                e8(e, 0xd9);
                e8(e, ops[rnd_below(4)]);
            }
            break;
        case 12: /* fsqrt frndint fscale fprem fprem1 fxtract f2xm1 fyl2x fptan fpatan fyl2xp1 fsincos fsin fcos */
            {
                static const uint8_t ops[14] = { 0xfa, 0xfc, 0xfd, 0xf8, 0xf5, 0xf4, 0xf0, 0xf1, 0xf2, 0xf3, 0xf9, 0xfb, 0xfe, 0xff };
                e8(e, 0xd9);
                e8(e, ops[rnd_below_but(14, harness_model.x87_387 ? 0 : ((1 << 4) | (1 << 11) | (1 << 12) | (1 << 13)))]); /* fprem1 fsincos fsin fcos */
            }
            break;
        case 13: /* fucom fucomp fucompp fcom fcomp fcompp */
            switch (rnd_below_but(6, harness_model.x87_387 ? 0 : 7)) {
                case 0: e8(e, 0xdd); e8(e, 0xe0 + i); break;
                case 1: e8(e, 0xdd); e8(e, 0xe8 + i); break;
                case 2: e8(e, 0xda); e8(e, 0xe9); break;
                case 3: e8(e, 0xd8); e8(e, 0xd0 + i); break;
                case 4: e8(e, 0xd8); e8(e, 0xd8 + i); break;
                default: e8(e, 0xde); e8(e, 0xd9); break;
            }
            break;
        case 14: /* fcomi fcomip fucomi fucomip (P6) */
            switch (rnd_below(4)) {
                case 0: e8(e, 0xdb); e8(e, 0xf0 + i); break;
                case 1: e8(e, 0xdf); e8(e, 0xf0 + i); break;
                case 2: e8(e, 0xdb); e8(e, 0xe8 + i); break;
                default: e8(e, 0xdf); e8(e, 0xe8 + i); break;
            }
            break;
        case 15: /* fcmovcc (P6) */
            e8(e, chance(50) ? 0xda : 0xdb);
            e8(e, 0xc0 + (rnd_below(4) << 3) + i);
            break;
        case 16: /* fnstsw ax, fnstsw m16, fnstcw m16 */
            switch (rnd_below(3)) {
                case 0: e8(e, 0xdf); e8(e, 0xe0); break;
                case 1: e8(e, 0xdd); modrm_mem(e, 7); break;
                default: e8(e, 0xd9); modrm_mem(e, 7); break;
            }
            break;
        case 17: /* fldcw from a word written just before, exceptions masked 7 times in 8 */
            {
                int8_t   d  = (int8_t) ((int) rnd_below(0xf8) - 0x80);
                uint16_t cw = chance(87) ? 0x3f : rnd_below(0x40);

                cw |= rnd_below(4) << 8;
                cw |= rnd_below(4) << 10;
                cw |= chance(50) ? 0x1000 : 0;
                e8(e, 0x66); e8(e, 0xc7); e8(e, 0x43); e8(e, d); e16(e, cw); /* mov word [ebx+d], cw */
                e8(e, 0xd9); e8(e, 0x6b); e8(e, d);                           /* fldcw [ebx+d] */
            }
            break;
        case 18: /* fninit fnclex fwait */
            switch (rnd_below(3)) {
                case 0: e8(e, 0xdb); e8(e, 0xe3); break;
                case 1: e8(e, 0xdb); e8(e, 0xe2); break;
                default: e8(e, 0x9b); break;
            }
            break;
        case 19: /* fincstp fdecstp fnop */
            switch (rnd_below(3)) {
                case 0: e8(e, 0xd9); e8(e, 0xf7); break;
                case 1: e8(e, 0xd9); e8(e, 0xf6); break;
                default: e8(e, 0xd9); e8(e, 0xd0); break;
            }
            break;
        case 20: /* fnstenv / fldenv, fnsave / frstor */
            switch (rnd_below(4)) {
                case 0: e8(e, 0xd9); modrm_mem(e, 6); break;
                case 1: e8(e, 0xd9); modrm_mem(e, 4); break;
                case 2: e8(e, 0xdd); modrm_mem(e, 6); break;
                default: e8(e, 0xdd); modrm_mem(e, 4); break;
            }
            break;
        case 21: /* fbld / fbstp */
            e8(e, 0xdf);
            modrm_mem(e, chance(50) ? 4 : 6);
            break;
        case 22: /* fild then fist round trip under the current RC */
            e8(e, 0xdb); modrm_mem(e, 0);
            e8(e, 0xdb); modrm_mem(e, 3);
            break;
        default: /* fld m64, fmul m64, fstp m64: the common game shape */
            e8(e, 0xdd); modrm_mem(e, 0);
            e8(e, 0xdc); modrm_mem(e, 1);
            e8(e, 0xdd); modrm_mem(e, 3);
            break;
    }
}

static void
gen_mmx(emit_t *e)
{
    int mm  = rnd_below(8);
    int mm2 = rnd_below(8);

    e8(e, 0x0f);
    switch (rnd_below(12)) {
        case 0: /* movq mm, m64 / mm */
            e8(e, 0x6f);
            modrm_rm(e, mm, chance(60), mm2);
            break;
        case 1: /* movq m64, mm */
            e8(e, 0x7f);
            modrm_mem(e, mm);
            break;
        case 2: /* movd mm, r/m32 */
            e8(e, 0x6e);
            modrm_rm(e, mm, chance(50), src_reg());
            break;
        case 3: /* movd r/m32, mm */
            e8(e, 0x7e);
            modrm_rm(e, mm, chance(50), dest_reg(e));
            break;
        case 4: /* padd / psub families */
            {
                static const uint8_t ops[16] = { 0xfc, 0xfd, 0xfe, 0xec, 0xed, 0xdc, 0xdd, 0xf8, 0xf9, 0xfa, 0xe8, 0xe9, 0xd8, 0xd9, 0xd5, 0xe5 };
                e8(e, ops[rnd_below(16)]);
                modrm_rm(e, mm, chance(50), mm2);
            }
            break;
        case 5: /* pmaddwd, pand, pandn, por, pxor */
            {
                static const uint8_t ops[5] = { 0xf5, 0xdb, 0xdf, 0xeb, 0xef };
                e8(e, ops[rnd_below(5)]);
                modrm_rm(e, mm, chance(50), mm2);
            }
            break;
        case 6: /* pcmpeq / pcmpgt */
            {
                static const uint8_t ops[6] = { 0x74, 0x75, 0x76, 0x64, 0x65, 0x66 };
                e8(e, ops[rnd_below(6)]);
                modrm_rm(e, mm, chance(50), mm2);
            }
            break;
        case 7: /* punpck */
            {
                static const uint8_t ops[6] = { 0x60, 0x61, 0x62, 0x68, 0x69, 0x6a };
                e8(e, ops[rnd_below(6)]);
                modrm_rm(e, mm, chance(50), mm2);
            }
            break;
        case 8: /* pack */
            {
                static const uint8_t ops[3] = { 0x63, 0x6b, 0x67 };
                e8(e, ops[rnd_below(3)]);
                modrm_rm(e, mm, chance(50), mm2);
            }
            break;
        case 9: /* shifts by mm / m64 */
            {
                static const uint8_t ops[8] = { 0xf1, 0xf2, 0xf3, 0xd1, 0xd2, 0xd3, 0xe1, 0xe2 };
                e8(e, ops[rnd_below(8)]);
                modrm_rm(e, mm, chance(50), mm2);
            }
            break;
        case 10: /* shifts by imm8 */
            {
                static const uint8_t ops[3] = { 0x71, 0x72, 0x73 };
                static const uint8_t subs[3] = { 2, 4, 6 }; /* psrl psra psll */
                int op  = rnd_below(3);
                int sub = (op == 2) ? (chance(50) ? 2 : 6) : subs[rnd_below(3)]; /* no psraq */
                e8(e, ops[op]);
                modrm_reg(e, sub, mm);
                e8(e, rnd_below(70));
            }
            break;
        default: /* emms */
            e8(e, 0x77);
            break;
    }
}

static void
gen_one_stock(emit_t *e, uint32_t classes)
{
    uint32_t pick[9];
    int      n = 0;

    if (classes & GEN_ALU)   pick[n++] = GEN_ALU;
    if (classes & GEN_MOV)   pick[n++] = GEN_MOV;
    if (classes & GEN_SHIFT) pick[n++] = GEN_SHIFT;
    if (classes & GEN_MUL)   pick[n++] = GEN_MUL;
    if (classes & GEN_FLAGS) pick[n++] = GEN_FLAGS;
    if (classes & GEN_STACK) pick[n++] = GEN_STACK;
    if (classes & GEN_STR)   pick[n++] = GEN_STR;
    if (classes & GEN_X87)   pick[n++] = GEN_X87;
    if (classes & GEN_MMX)   pick[n++] = GEN_MMX;
    if (!n)
        return;
    switch (pick[rnd_below(n)]) {
        case GEN_ALU:   gen_alu(e); break;
        case GEN_MOV:   gen_mov(e); break;
        case GEN_SHIFT: gen_shift(e); break;
        case GEN_MUL:   gen_mul(e); break;
        case GEN_FLAGS: gen_flags(e, classes); break;
        case GEN_STACK: gen_stack(e); break;
        case GEN_STR:   gen_str(e); break;
        case GEN_X87:   gen_x87(e); break;
        default:        gen_mmx(e); break;
    }
}

/* One instruction (or a template's few), and what --shape seg and brk put
   around it: a segment override in front, a JMP $+2 after, so a flags reader
   that follows sits in another block than its producer. An override on an
   instruction with no memory operand changes nothing; none goes on a Jcc. */
static void
gen_one(emit_t *e, uint32_t classes)
{
    int start = e->n;

    gen_one_stock(e, classes);
    if (!shapes || shape_depth || (e->n == start) || (e->n >= e->max))
        return;
    if ((shapes & GEN_SHAPE_SEG) && chance2(25) && ((e->p[start] & 0xf0) != 0x70)) {
        int s = override_seg();

        if (s >= 0) {
            memmove(e->p + start + 1, e->p + start, e->n - start);
            e->p[start] = seg_prefix[s];
            e->n++;
        }
    }
    if ((shapes & GEN_SHAPE_BRK) && chance2(35)) {
        e8(e, 0xeb); /* jmp $+2 */
        e8(e, 0x00);
    }
}

/* A counted loop of one to three instructions: what the unroller works on. */
static void
gen_loop(emit_t *e, uint32_t classes)
{
    emit_t body = { e->p + e->n + 5, 0, e->max - e->n - 5, 1 };
    int    count = 2 + rnd_below(11);
    int    n = 1 + rnd_below(3);

    if (body.max < 64)
        return;
    for (int i = 0; i < n; i++)
        gen_one(&body, classes & ~(GEN_STR | GEN_STACK));
    if (body.n > 120)
        return;
    e8(e, 0xb9); /* mov ecx, count */
    e32(e, count);
    e->n += body.n;
    if (chance(50)) {
        e8(e, 0x49);                     /* dec ecx */
        e8(e, 0x75);                     /* jnz back */
        e8(e, (uint8_t) -(body.n + 3));
    } else {
        e8(e, 0xe2);                     /* loop back */
        e8(e, (uint8_t) -(body.n + 2));
    }
}

/* ---- shapes ----------------------------------------------------------- */

/* A shape's template drawing stock instructions: from the second stream,
   with no insertions of their own. */
static void
gen_one_inner(emit_t *e, uint32_t classes)
{
    shape_depth++;
    streams_swap();
    gen_one(e, classes);
    streams_swap();
    shape_depth--;
}

/* The loop back to top (dec ecx / jnz, or loop): one more pass while ECX
   is not zero. */
static void
loop_back(emit_t *e, int top)
{
    if (chance2(50)) {
        e8(e, 0x49); /* dec ecx */
        e8(e, 0x75); /* jnz top */
        e8(e, (uint8_t) -(e->n + 1 - top));
    } else {
        e8(e, 0xe2); /* loop top */
        e8(e, (uint8_t) -(e->n + 1 - top));
    }
}

/* --shape seg, the limit walk: a counted loop that steps EDI through the
   walk's segment and crosses its limit on pass k >= 4, never on the pass
   that compiles the loop. Byte-granular limit, the access straddling it by
   0..size-1 bytes; a quarter of the walks end before the limit. */
static struct {
    int      on;
    uint32_t start; /* EDI, an offset in the segment */
    int      size;
    int      count;
} walk;

static uint32_t
walk_limit(void)
{
    int k = 4 + rnd2_below(walk.count - 3); /* the pass that faults */

    if (chance2(25))
        return walk.start + walk.count * walk.size + rnd2_below(64); /* no fault */
    return walk.start + (k - 1) * walk.size - 1 + rnd2_below(walk.size);
}

static void
gen_walk(emit_t *e, uint32_t classes)
{
    harness_gen_seg_t *s = &gcase->wide.seg[walk_seg];
    const uint32_t     lin = HARNESS_DATA + 0x400 + rnd2_below(0x700);
    const int          str = (walk_seg == SEG_ES) && chance2(50);
    const uint8_t      pfx = seg_prefix[walk_seg];
    int                top, form;

    walk.size  = 1 << rnd2_below(3);
    walk.count = 4 + rnd2_below(9);
    walk.start = lin - s->base;
    if (e->max - e->n < 160)
        return;
    if (str)
        e8(e, 0xfc); /* cld */
    e8(e, 0xbf); /* mov edi, start */
    e32(e, walk.start);
    e8(e, 0xb9); /* mov ecx, count */
    e32(e, walk.count);
    top = e->n;
    e->in_loop = 1;
    if ((classes & ~(GEN_STR | GEN_STACK)) && chance2(60))
        gen_one_inner(e, classes & ~(GEN_STR | GEN_STACK));
    e->in_loop = 0;
    if (e->n - top > 100) {
        e->n = top - 10 - str;
        return;
    }
    if (walk.size == 2)
        e8(e, 0x66);
    if (str)
        e8(e, (walk.size == 1) ? 0xaa : 0xab); /* stos */
    else {
        form = rnd2_below((walk.size == 4 && harness_model.x87) ? 5 : 4);
        e8(e, pfx); /* [edi] is DS's without it */
        switch (form) {
            case 0: /* mov [edi], r */
                e8(e, (walk.size == 1) ? 0x88 : 0x89);
                e8(e, (rnd2_below(8) << 3) | 7);
                break;
            case 1: /* mov r, [edi]: EAX EDX EBP, not the counter */
                {
                    static const int regs[3] = { 0, 2, 5 };
                    e8(e, (walk.size == 1) ? 0x8a : 0x8b);
                    e8(e, (regs[rnd2_below(3)] << 3) | 7);
                }
                break;
            case 2: /* add [edi], r */
                e8(e, (walk.size == 1) ? 0x00 : 0x01);
                e8(e, (rnd2_below(8) << 3) | 7);
                break;
            case 3: /* add [edi], imm8 */
                e8(e, (walk.size == 1) ? 0x80 : 0x83);
                e8(e, 0x07);
                e8(e, rnd2());
                break;
            default: /* fld / fst dword [edi] */
                e8(e, 0xd9);
                e8(e, chance2(50) ? 0x07 : 0x17);
                break;
        }
        e8(e, 0x83); /* add edi, size */
        e8(e, 0xc7);
        e8(e, walk.size);
    }
    loop_back(e, top);
    walk.on  = 1;
    s->gran  = 0;
    s->limit = walk_limit();
}

/* --shape smc: a counted loop whose body holds an instruction and a store
   into it, every pass or from the third, or a store into an instruction
   after the loop. A taken jump always lies between the store and the bytes
   it changed (the back edge; JMP $+2 before the one after the loop), and
   store and fetch use the same linear address: the form every book in the
   lane's refs gives for code that changes itself. The changed instruction
   keeps its length: MOV r32,imm32 gets a new immediate, an ALU op on EAX
   with imm32 a new opcode among the eight. */
static void
smc_store(emit_t *e, int opsite, int *disp_at)
{
    if (opsite) {
        static const uint8_t ops[8] = { 0x05, 0x0d, 0x15, 0x1d, 0x25, 0x2d, 0x35, 0x3d };
        uint8_t              op = ops[rnd2_below(8)];

        if (chance2(50)) {
            e8(e, 0xc6); e8(e, 0x05); *disp_at = e->n; e32(e, 0); e8(e, op);  /* mov byte [site], op */
        } else {
            e8(e, 0xc7); e8(e, 0x05); *disp_at = e->n; e32(e, 0);            /* mov dword [site], op | imm24 */
            e32(e, op | (rnd2() << 8));
        }
        return;
    }
    switch (rnd2_below(8)) {
        case 0: /* mov [site+1], r32 */
            e8(e, 0x89); e8(e, 0x05 | (rnd2_below(8) << 3)); *disp_at = e->n; e32(e, 1);
            break;
        case 1: /* mov [site+1 or +3], r16 */
            e8(e, 0x66); e8(e, 0x89); e8(e, 0x05 | (rnd2_below(8) << 3)); *disp_at = e->n; e32(e, 1 + 2 * rnd2_below(2));
            break;
        case 2: /* mov [site+1..4], r8 */
            e8(e, 0x88); e8(e, 0x05 | (rnd2_below(8) << 3)); *disp_at = e->n; e32(e, 1 + rnd2_below(4));
            break;
        case 3: /* inc dword [site+1] */
            e8(e, 0xff); e8(e, 0x05); *disp_at = e->n; e32(e, 1);
            break;
        case 4: /* add [site+1], r32 */
            e8(e, 0x01); e8(e, 0x05 | (rnd2_below(8) << 3)); *disp_at = e->n; e32(e, 1);
            break;
        case 5: /* xor byte [site+1..4], imm8 */
            e8(e, 0x80); e8(e, 0x35); *disp_at = e->n; e32(e, 1 + rnd2_below(4)); e8(e, rnd2());
            break;
        case 6: /* mov dword [site+1], imm32 */
            e8(e, 0xc7); e8(e, 0x05); *disp_at = e->n; e32(e, 1); e32(e, rnd2());
            break;
        default: /* mov edi, site+1; stosd (EDI is an offset in ES) */
            if (walk_seg == SEG_ES) {
                e8(e, 0xff); e8(e, 0x05); *disp_at = e->n; e32(e, 1);
                break;
            }
            e8(e, 0xbf); *disp_at = e->n; e32(e, 1 - seg_base(SEG_ES));
            e8(e, 0xab);
            break;
    }
}

static void
smc_site(emit_t *e, int opsite)
{
    if (opsite) {
        static const uint8_t ops[8] = { 0x05, 0x0d, 0x15, 0x1d, 0x25, 0x2d, 0x35, 0x3d };
        e8(e, ops[rnd2_below(8)]);
    } else {
        static const int regs[3] = { 0, 2, 5 }; /* not ECX, the counter */
        e8(e, 0xb8 + regs[rnd2_below(3)]);
    }
    e32(e, rnd2());
}

static void
gen_smc(emit_t *e, uint32_t classes)
{
    const int count  = 3 + rnd2_below(8);
    const int after  = chance2(30);
    const int from3  = chance2(50);
    const int opsite = chance2(40);
    int       top, site = -1, disp_at = -1, skip_at = -1, store_at;
    uint32_t  off;

    if (e->max - e->n < 160)
        return;
    e8(e, 0xb9); /* mov ecx, count */
    e32(e, count);
    top = e->n;
    if (!after) {
        site = e->n;
        smc_site(e, opsite);
    }
    e->in_loop = 1;
    if ((classes & ~(GEN_STR | GEN_STACK)) && chance2(60))
        gen_one_inner(e, classes & ~(GEN_STR | GEN_STACK));
    e->in_loop = 0;
    if (e->n - top > 90) {
        e->n = top - 5;
        return;
    }
    if (from3) {
        e8(e, 0x83); /* cmp ecx, count - 2 */
        e8(e, 0xf9);
        e8(e, count - 2);
        e8(e, 0x77); /* ja over the store: passes 1 and 2 */
        skip_at = e->n;
        e8(e, 0);
    }
    store_at = e->n;
    smc_store(e, opsite, &disp_at);
    if (skip_at >= 0)
        e->p[skip_at] = e->n - store_at;
    loop_back(e, top);
    if (after) {
        e8(e, 0xeb); /* jmp $+2 */
        e8(e, 0x00);
        site = e->n;
        smc_site(e, opsite);
    }
    if (e->n > e->max)
        return;
    /* The store's address: the site's, plus the offset smc_store() left in
       the displacement (EDI for STOSD, an offset in ES). */
    off = e->p[disp_at] | (e->p[disp_at + 1] << 8) | ((uint32_t) e->p[disp_at + 2] << 16) | ((uint32_t) e->p[disp_at + 3] << 24);
    off += harness_gen_body_addr + (uint32_t) (e->p + site - gcase->body);
    e->p[disp_at]     = off & 0xff;
    e->p[disp_at + 1] = (off >> 8) & 0xff;
    e->p[disp_at + 2] = (off >> 16) & 0xff;
    e->p[disp_at + 3] = off >> 24;
    gcase->wide.smc   = 1;
}

/* --shape pages: EBX moved to another page or back, as an offset in DS
   (flat). In [p+100h, p+e00h] of a page p every [ebx+disp8] form stays in
   p; the extra pages are one span, so EBX in [9100h, ae00h] keeps them in
   it, and near a000h an operand straddles the two. */
#define GEN_PAGE_X0 0x9000
#define GEN_PAGE_X1 0xa000

static void
gen_ebx(emit_t *e)
{
    uint32_t v;

    if (chance2(25))
        v = HARNESS_DATA + 0x100 + rnd2_below(0xd01);
    else if (chance2(40))
        v = GEN_PAGE_X1 - 0x80 + rnd2_below(0x100);
    else
        v = GEN_PAGE_X0 + 0x100 + rnd2_below(0x1d01);
    if (chance2(50))
        v &= ~7;
    e8(e, 0xbb); /* mov ebx, imm32 */
    e32(e, v);
}

/* Between two stock instructions at the top level: what the shapes add. */
static void
gen_shape_slot(emit_t *e, uint32_t classes)
{
    if ((walk_seg >= 0) && !walk.on && chance2(12))
        gen_walk(e, classes);
    if ((shapes & GEN_SHAPE_SMC) && harness_model.smc && !gcase->wide.smc && chance2(12))
        gen_smc(e, classes);
    if ((shapes & GEN_SHAPE_PAGES) && chance2(8))
        gen_ebx(e);
}

/* A base for ES, FS or GS: 0, a small one, or one a page or more away. With
   EBX in the window that keeps [ebx+disp8] in its page, an override through
   a base up to 1000h lands below the code page, and 3000h or 4000h on an
   extra page; the code page is out of reach of every one. */
static uint32_t
seg_base_draw(void)
{
    switch (rnd2_below(4)) {
        case 0:
            return 0;
        case 1:
            return (1 + rnd2_below(0x100)) << 4;
        case 2:
            return 1 + rnd2_below(0xfff);
        default:
            if (shapes & GEN_SHAPE_PAGES)
                return chance2(50) ? 0x3000 : 0x4000;
            return 0x1000;
    }
}

/* A limit that no access the generator makes passes: 4 GB, or byte-granular
   above every offset (c000h and up, past the extra pages). */
static void
seg_limit_big(harness_gen_seg_t *s)
{
    if (chance2(50)) {
        s->gran  = 1;
        s->limit = 0xfffff;
    } else {
        s->gran  = 0;
        s->limit = 0xc000 + rnd2_below(0xf4000);
    }
}

static void
gen_segs(harness_case_t *c, uint32_t classes)
{
    for (int i = SEG_ES; i <= SEG_GS; i++) {
        c->wide.seg[i].base = seg_base_draw();
        seg_limit_big(&c->wide.seg[i]);
    }
    c->wide.seg[SEG_SS].base = chance2(50) ? 0 : ((1 + rnd2_below(0x100)) << 4);
    seg_limit_big(&c->wide.seg[SEG_SS]);
    c->regs[4] -= c->wide.seg[SEG_SS].base; /* ESP */
    c->regs[7] -= c->wide.seg[SEG_ES].base; /* EDI */
    walk_seg = -1;
    if (harness_model.limit_walk && chance2(70))
        walk_seg = (classes & GEN_STR) ? (SEG_FS + rnd2_below(2)) : rnd2_below(3);
}

/* Two more data pages, as the case's extra pages: loaded, hashed into the
   state and put back like the code page, never part of the code. */
static void
gen_pages(harness_case_t *c)
{
    for (int p = 0; p < 2; p++) {
        c->pages[c->pages_nr].phys = p ? GEN_PAGE_X1 : GEN_PAGE_X0;
        for (int i = 0; i < HARNESS_PAGE; i++)
            c->pages[c->pages_nr].bytes[i] = rnd2();
        c->pages_nr++;
    }
}

/* --shape state: the second start state. The pointers (EBX ESP ESI EDI),
   the body, the segment bases and the extra pages stay; the rest is drawn
   again in part. A segment with base 0 may swap flat 4 GB for a 1 MB limit
   or back, which no offset here reaches; the walk's limit may move. */
static harness_case_t case_b;

static double
rnd2_double(void)
{
    switch (rnd2_below(8)) {
        case 0: return 0.0;
        case 1: return -0.0;
        case 2: return 1.0;
        case 3: return -1.0;
        case 4: return (double) (int32_t) rnd2();
        case 5: return INFINITY;
        case 6: return NAN;
        default: return 0.5 + rnd2_below(1000) / 7.0;
    }
}

static void
gen_state_b(const harness_case_t *c)
{
    static const int gprs[4] = { 0, 1, 2, 5 };

    memcpy(&case_b, c, sizeof(case_b));
    case_b.wide.b = NULL;
    for (int i = 0; i < 4; i++) {
        if (chance2(60))
            case_b.regs[gprs[i]] = rnd2();
    }
    case_b.eflags = (rnd2() & 0x0cd5) | 2;
    if (chance2(50)) {
        case_b.npxc = 0x003f | (rnd2_below(4) << 8);
        case_b.npxc |= rnd2_below(4) << 10;
    }
    case_b.top = rnd2_below(8);
    for (int i = 0; i < 8; i++) {
        if (chance2(30)) {
            case_b.tag[i] = 0;
            case_b.st[i]  = 0.0;
        } else if (chance2(50)) {
            case_b.tag[i] = 1;
            case_b.st[i]  = rnd2_double();
        }
        if (chance2(50)) {
            case_b.mm[i] = (uint64_t) rnd2() << 32;
            case_b.mm[i] |= rnd2();
        }
    }
    for (int i = 0; i < HARNESS_PAGE; i++) {
        if (chance2(25))
            case_b.data[i] = rnd2();
    }
    if (shapes & GEN_SHAPE_SEG) {
        for (int i = SEG_ES; i <= SEG_GS; i++) {
            harness_gen_seg_t *s = &case_b.wide.seg[i];

            if ((i == walk_seg) || s->base || !chance2(50))
                continue;
            s->gran  = !s->gran;
            s->limit = 0xfffff;
        }
        if (walk.on && chance2(50))
            case_b.wide.seg[walk_seg].limit = walk_limit();
    }
}

static const struct {
    const char *name;
    uint32_t    bit;
} shape_table[] = {
    { "seg", GEN_SHAPE_SEG }, { "smc", GEN_SHAPE_SMC }, { "pages", GEN_SHAPE_PAGES },
    { "state", GEN_SHAPE_STATE }, { "brk", GEN_SHAPE_BRK }, { "all", GEN_SHAPE_ALL },
};

const char *
harness_gen_shape_names(void)
{
    return "seg,smc,pages,state,brk,all";
}

int
harness_gen_shapes_parse(const char *spec, uint32_t *out)
{
    uint32_t v = 0;

    while (*spec) {
        const char *end = strchr(spec, ',');
        size_t      len = end ? (size_t) (end - spec) : strlen(spec);
        int         found = 0;

        for (size_t i = 0; i < sizeof(shape_table) / sizeof(shape_table[0]); i++) {
            if (strlen(shape_table[i].name) == len && !strncmp(spec, shape_table[i].name, len)) {
                v |= shape_table[i].bit;
                found = 1;
            }
        }
        if (!found)
            return 0;
        spec = end ? end + 1 : spec + len;
    }
    *out = v;
    return 1;
}

/* ---- initial state ---------------------------------------------------- */

static double
rnd_double(void)
{
    switch (rnd_below(16)) {
        case 0: return 0.0;
        case 1: return -0.0;
        case 2: return 1.0;
        case 3: return -1.0;
        case 4: return (double) (int32_t) rnd();
        case 5: return (double) (int16_t) rnd();
        case 6: return INFINITY;
        case 7: return -INFINITY;
        case 8: return NAN;
        case 9: return 4.9406564584124654e-324; /* denormal */
        case 10: return 0.5 + rnd_below(1000) / 7.0;
        case 11: {
            double m_ = (double) rnd();

            return ldexp(m_, (int) rnd_below(200) - 100);
        }
        case 12: return 3.14159265358979323846;
        case 13: return 1e300 * (chance(50) ? 1.0 : -1.0);
        default: {
            double n_ = (double) rnd();

            return n_ / (double) (rnd() | 1);
        }
    }
}

static const struct {
    const char *name;
    uint32_t    bit;
} class_table[] = {
    { "alu", GEN_ALU }, { "mov", GEN_MOV }, { "shift", GEN_SHIFT }, { "mul", GEN_MUL },
    { "flags", GEN_FLAGS }, { "stack", GEN_STACK }, { "str", GEN_STR }, { "x87", GEN_X87 },
    { "mmx", GEN_MMX }, { "all", GEN_ALL },
};

const char *
harness_gen_class_names(void)
{
    return "alu,mov,shift,mul,flags,stack,str,x87,mmx,all";
}

int
harness_gen_classes(const char *spec, uint32_t *classes)
{
    uint32_t out = 0;

    while (*spec) {
        const char *end = strchr(spec, ',');
        size_t      len = end ? (size_t) (end - spec) : strlen(spec);
        int         found = 0;

        for (size_t i = 0; i < sizeof(class_table) / sizeof(class_table[0]); i++) {
            if (strlen(class_table[i].name) == len && !strncmp(spec, class_table[i].name, len)) {
                out |= class_table[i].bit;
                found = 1;
            }
        }
        if (!found)
            return 0;
        spec = end ? end + 1 : spec + len;
    }
    *classes = out;
    return 1;
}

void
harness_gen_case(harness_case_t *c, uint64_t seed, uint32_t classes)
{
    emit_t e;
    int    n;
    char  *l;

    memset(c, 0, sizeof(*c));
    c->generated = 1;
    rng = seed * 0x9e3779b97f4a7c15ULL + 0x2545f4914f6cdd1dULL;
    for (int i = 0; i < 8; i++)
        rnd();
    gcase       = c;
    shapes      = harness_gen_shapes;
    shape_depth = 0;
    walk_seg    = -1;
    walk.on     = 0;
    rng2        = seed * 0xbf58476d1ce4e5b9ULL + 0x94d049bb133111ebULL;
    for (int i = 0; i < 8; i++)
        rnd2();

    for (int i = 0; i < 8; i++)
        c->regs[i] = rnd();
    c->regs[3] = HARNESS_DATA + 0x100 + (rnd_below(0xd00) & ~7); /* EBX */
    c->regs[4] = HARNESS_ESP0;
    c->regs[6] = HARNESS_DATA + rnd_below(0x400);
    c->regs[7] = HARNESS_DATA + 0x800 + rnd_below(0x400);
    c->eflags  = (rnd() & 0x0cd5) | 2;

    if (chance(60))
        c->npxc = 0x037f;
    else {
        c->npxc = 0x003f | (rnd_below(4) << 8);
        c->npxc |= rnd_below(4) << 10;
    }
    c->top  = rnd_below(8);
    for (int i = 0; i < 8; i++) {
        if (chance(30)) {
            c->tag[i] = 0; /* empty */
            c->st[i]  = 0.0;
        } else {
            c->tag[i] = 1; /* valid */
            c->st[i]  = rnd_double();
        }
        c->mm[i] = (uint64_t) rnd() << 32;
        c->mm[i] |= rnd();
    }
    for (int i = 0; i < HARNESS_PAGE; i++)
        c->data[i] = rnd();
    /* Some aligned doubles and words in the page that read as sane numbers */
    for (int i = 0; i < 64; i++) {
        double d = rnd_double();
        memcpy(c->data + 0x100 + i * 8, &d, 8);
        memcpy(c->data + 0x800 + i * 8, &d, 8);
    }
    c->wide.shapes = shapes;
    if (shapes & GEN_SHAPE_SEG)
        gen_segs(c, classes);
    if (shapes & GEN_SHAPE_PAGES)
        gen_pages(c);

    e.p      = c->body;
    e.n      = 0;
    e.max    = HARNESS_BODY_MAX - 16;
    e.in_loop = 0;
    pushes   = 0;
    n = 6 + rnd_below(43);
    for (int i = 0; i < n && e.n < e.max - 64; i++) {
        if (shapes)
            gen_shape_slot(&e, classes);
        if ((classes & (GEN_ALU | GEN_MOV | GEN_SHIFT | GEN_FLAGS | GEN_X87 | GEN_MMX)) && chance(8))
            gen_loop(&e, classes);
        else
            gen_one(&e, classes);
    }
    if (e.n > e.max)
        e.n = e.max;
    c->body_len = e.n;

    l = c->label;
    l += sprintf(l, "seed %" PRIu64 " [", seed);
    for (size_t i = 0; i + 1 < sizeof(class_table) / sizeof(class_table[0]); i++)
        if (classes & class_table[i].bit)
            l += sprintf(l, "%s%s", (l[-1] == '[') ? "" : ",", class_table[i].name);
    l += sprintf(l, "]");
    for (size_t i = 0; i + 1 < sizeof(shape_table) / sizeof(shape_table[0]); i++)
        if (shapes & shape_table[i].bit)
            l += sprintf(l, "%s%s", (l[-1] == ']') ? " +" : ",", shape_table[i].name);
    sprintf(l, " %d bytes", c->body_len);

    if (shapes) {
        char *r   = c->wide.replay;
        char *end = r + sizeof(c->wide.replay);

        r += snprintf(r, end - r, "--seed %" PRIu64 " --class ", seed);
        for (size_t i = 0; i + 1 < sizeof(class_table) / sizeof(class_table[0]) && r < end; i++)
            if (classes & class_table[i].bit)
                r += snprintf(r, end - r, "%s%s", (r[-1] == ' ') ? "" : ",", class_table[i].name);
        if (r < end)
            r += snprintf(r, end - r, " --shape ");
        for (size_t i = 0; i + 1 < sizeof(shape_table) / sizeof(shape_table[0]) && r < end; i++)
            if (shapes & shape_table[i].bit)
                r += snprintf(r, end - r, "%s%s", (r[-1] == ' ') ? "" : ",", shape_table[i].name);
    }

    if (shapes & GEN_SHAPE_STATE) {
        gen_state_b(c);
        c->wide.b = &case_b;
    }
}

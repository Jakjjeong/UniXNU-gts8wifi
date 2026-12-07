/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Four simulated amplifiers for the host tests: registers with the reset values of the Linux driver's table, write-one-to-clear fault
 * registers, a PLL that locks on the global enable. Every write is checked against what must never happen. */
#ifndef GTS8_FAKE_AMPS_H
#define GTS8_FAKE_AMPS_H
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned checks;
#define CHECK(x) do {if (!(x)) {fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); exit(1);} ++checks;} while (0)

enum {FakeRegs = 64};
typedef struct {uint32_t reg[FakeRegs], value[FakeRegs]; unsigned count;} FakeAmp;
static FakeAmp fake[4];
static unsigned fakeOps, fakeAudible;             /* operations; a bit per amplifier that was ever unmuted and on */
static int fakeFailAt = -1, fakeNoLock, fakeMany;           /* the operation that fails; a PLL that never locks; several amplifiers may be on */
static uint32_t fakeStuckReg = 0xffffffff, fakeStuckValue;

static uint32_t *fakeReg(unsigned amp, uint32_t reg)
{
    FakeAmp *a = &fake[amp];
    for (unsigned i = 0; i < a->count; ++i) if (a->reg[i] == reg) return &a->value[i];
    CHECK(a->count < FakeRegs);
    a->reg[a->count] = reg; a->value[a->count] = 0;
    return &a->value[a->count++];
}
static void fakeReset(void)
{
    static const uint32_t defaults[][2] = {{0x0, 0x35a460}, {0x2018, 0x3323}, {0x201c, 0x10}, {0x2c04, 0x510}, {0x2c0c, 3}, {0x4808, 0x18180200},
        {0x4820, 0x100}, {0x4840, 0x18}, {0x4c00, 8}, {0x6400, 0x00440017}, {0x7000, 0x00100000}, {0x7800, 0x2300}, {0xe01c, 3}, {0xe054, 0x10000}};
    memset(fake, 0, sizeof fake);
    for (unsigned a = 0; a < 4; ++a) for (unsigned i = 0; i < sizeof defaults / sizeof defaults[0]; ++i) *fakeReg(a, defaults[i][0]) = defaults[i][1];
}
static int fakeOn(unsigned a) {return (*fakeReg(a, 0x2014) & 1) && (*fakeReg(a, 0x2018) & 1) && !(*fakeReg(a, 0x7c04) & 1);}
/* What must hold after every write. */
static void fakeInvariants(void)
{
    unsigned on = 0, powered = 0;
    for (unsigned a = 0; a < 4; ++a) {
        if (*fakeReg(a, 0x2014) & 1) {
            ++powered;
            CHECK((*fakeReg(a, 0x2018) & 0x30) != 0x20);                    /* never powered with the boost on */
            CHECK(!(*fakeReg(a, 0x7800) & 0x300));                          /* 10 dBV */
            CHECK((*fakeReg(a, 0x7000) & 0x7ff) == 0x760);                  /* -20 dB */
        }
        if (fakeOn(a)) {++on; fakeAudible |= 1u << a; CHECK((*fakeReg(a, 0x4820) & 0x3f) == a && (*fakeReg(a, 0x4c00) & 0x7f) == 8);}
    }
    CHECK(fakeMany || (on <= 1 && powered <= 1));
}
static int fakeRead(void *c, uint8_t address, uint32_t reg, uint32_t *value)
{
    (void)c;
    CHECK(address >= 0x30 && address <= 0x33);
    if ((int)fakeOps++ == fakeFailAt) return -1;
    *value = reg == fakeStuckReg ? fakeStuckValue : *fakeReg(address - 0x30u, reg);
    return 0;
}
static int fakeWrite(void *c, uint8_t address, uint32_t reg, uint32_t value)
{
    (void)c;
    CHECK(address >= 0x30 && address <= 0x33);
    const unsigned a = address - 0x30u;
    if ((int)fakeOps++ == fakeFailAt) return -1;
    if (reg == 0xe010 || reg == 0xe018 || reg == 0xe01c || reg == 0xe054) {*fakeReg(a, reg) &= ~value; return 0;}
    if (reg == 0x2014 && (value & 1) && !(*fakeReg(a, reg) & 1) && !fakeNoLock) *fakeReg(a, 0xe018) |= 0x12;   /* unlock then lock */
    *fakeReg(a, reg) = value;
    fakeInvariants();
    return 0;
}
#endif

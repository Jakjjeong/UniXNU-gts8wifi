// SPDX-License-Identifier: BSD-2-Clause-Patent
// One SPMI arbiter transaction at a time (the mutex is in Gts8BacklightSysctl.c, which says why). Thread context only.
#pragma once
extern "C" void gts8_spmi_lock(void);
extern "C" void gts8_spmi_unlock(void);
struct Gts8SpmiGuard {
    Gts8SpmiGuard() {gts8_spmi_lock();}
    ~Gts8SpmiGuard() {gts8_spmi_unlock();}
    Gts8SpmiGuard(const Gts8SpmiGuard &) = delete;
    Gts8SpmiGuard &operator=(const Gts8SpmiGuard &) = delete;
};

/*
 * Guest-to-host calls for paravirtual services (the iphone4 machine's host
 * file access and GL forwarding). User-mode code executes
 *     mcr p15, 3, Rt, c15, c15, 0
 * an encoding no ARM core defines, with Rt pointing at a request block in
 * guest memory; the machine's handler (arm_hypercall_fn) serves it.
 * Without a handler the instruction stays undefined, as on hardware.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "cpu.h"
#include "exec/target_page.h"
#include "helper.h"
#include "internals.h"
#include "accel/tcg/cpu-ldst.h"
#include "accel/tcg/probe.h"
#include "exec/tlb-flags.h"

ArmHypercallFn *arm_hypercall_fn;
ArmHypercallFastFn *arm_hypercall_fast_fn;

/*
 * Copy between guest virtual memory (current address space, user access)
 * and a host buffer, a page at a time. A missing mapping raises the guest's
 * fault; the MCR then runs again once it has been handled, so handlers read
 * all their input before acting and fault in outputs before writing.
 */
static void arm_guest_copy(CPUARMState *env, uint32_t va, void *buf,
                           uint32_t len, bool write, uintptr_t ra)
{
    int mmu_idx = arm_cpu_mmu_index(env_cpu(env), false);
    uint8_t *p = buf;

    while (len) {
        uint32_t n = MIN(len, TARGET_PAGE_SIZE - (va & ~TARGET_PAGE_MASK));
        void *host;

        host = probe_access(env, va, n,
                                  write ? MMU_DATA_STORE : MMU_DATA_LOAD,
                                  mmu_idx, ra);
        uint32_t i;

        if (host) {
            if (write) {
                memcpy(host, p, n);
            } else {
                memcpy(p, host, n);
            }
        } else {                        /* not RAM: byte by byte */
            for (i = 0; i < n; i++) {
                if (write) {
                    cpu_stb_mmuidx_ra(env, va + i, p[i], mmu_idx, ra);
                } else {
                    p[i] = cpu_ldub_mmuidx_ra(env, va + i, mmu_idx, ra);
                }
            }
        }
        va += n;
        p += n;
        len -= n;
    }
}

void arm_guest_read(CPUARMState *env, uint32_t va, void *buf, uint32_t len,
                    uintptr_t ra)
{
    arm_guest_copy(env, va, buf, len, false, ra);
}

void arm_guest_write(CPUARMState *env, uint32_t va, const void *buf,
                     uint32_t len, uintptr_t ra)
{
    arm_guest_copy(env, va, (void *)buf, len, true, ra);
}

/*
 * Can the guest's [va, va + len) be written without a fault? If not, *fault
 * is set to the first address that would fault. Write faults are never
 * raised from a hypercall: XNU tells reads from writes by decoding the
 * faulting instruction, and an MCR looks like a read, so the kernel would
 * map the page read-only and the call would fault forever. Instead the
 * caller returns the address to the guest, which touches it with a real
 * store and retries (helpers/emu.h, helpers/emugl.c).
 */
bool arm_guest_writable(CPUARMState *env, uint32_t va, uint32_t len,
                        uintptr_t ra, uint32_t *fault)
{
    int mmu_idx = arm_cpu_mmu_index(env_cpu(env), false);

    while (len) {
        uint32_t n = MIN(len, TARGET_PAGE_SIZE - (va & ~TARGET_PAGE_MASK));
        void *host;

        if (probe_access_flags(env, va, n, MMU_DATA_STORE, mmu_idx, true,
                               &host, ra) & TLB_INVALID_MASK) {
            *fault = va;
            return false;
        }
        va += n;
        len -= n;
    }
    return true;
}

void HELPER(arm_hypercall)(CPUARMState *env, uint32_t arg)
{
    arm_hypercall_fn(env, arg, GETPC());
}

void HELPER(arm_hypercall_fast)(CPUARMState *env, uint32_t slot)
{
    arm_hypercall_fast_fn(env, slot, GETPC());
}

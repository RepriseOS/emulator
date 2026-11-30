/*
 * Timing model of the ARM926EJ-S caches for icount.
 *
 * The translator checks every load and store against the most recently used
 * line of its set (gen_cache_data in translate.c) and every 32-byte line of
 * code it fetches (gen_cache_insn); only a miss there comes here. A hit in an
 * older way moves the line to the front. A real miss costs the cycles in
 * arm_cache_model, charged to icount as instruction time at cpi256, so guest
 * time passes as it would while the core waits on memory. Loads allocate,
 * stores do not (the ARM926 has no write allocation): a store that misses,
 * or goes to a write-through or uncached buffered page, joins the write
 * buffer, which writes one store to SDRAM every write_drain cycles and only
 * holds the core up when it is full. A read from SDRAM waits until the
 * buffer is empty, and costs turnaround more when stores went out since the
 * last read. Taken branches and LDM/STM registers past the first cost extra
 * cycles too (gen_cache_cycles in translate.c). Write-back lines turn dirty and cost a
 * write-back when they leave. Whether an address is cached
 * comes from the page's C and B bits and SCTLR.C/I, what a miss costs from
 * the physical address: SDRAM, on-chip RAM or a device.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "cpu.h"
#include "exec/exec-all.h"
#include "exec/helper-proto.h"
#include "sysemu/cpu-timers.h"
#include "internals.h"

ARMCacheModel arm_cache_model;

#ifdef CONFIG_USER_ONLY

void HELPER(cache_data)(CPUARMState *env, uint32_t addr, uint32_t info)
{
}

void HELPER(cache_insn)(CPUARMState *env, uint32_t pc, uint32_t mmu_idx)
{
}

void arm_cache_model_maint(CPUARMState *env, int crm, int opc2, uint32_t value)
{
}

#else

enum cache_kind { KIND_NONE, KIND_DEVICE, KIND_FAST, KIND_SDRAM };

static void charge(CPUARMState *env, uint32_t cycles)
{
    uint32_t acc = env->cachesim.frac + cycles * 256;

    env->cachesim.frac = acc % arm_cache_model.cpi256;
    if (acc >= arm_cache_model.cpi256) {
        icount_charge(env_cpu(env), acc / arm_cache_model.cpi256);
    }
}

/*
 * One store into the write buffer. Its timeline is icount x256; the core waits
 * for whatever the buffer cannot hold.
 */
static void buffer_store(CPUARMState *env)
{
    ARMCacheModel *m = &arm_cache_model;
    ARMCacheSim *c = &env->cachesim;
    int64_t now = icount_now(env_cpu(env)) * 256;
    int64_t drain = (int64_t)m->write_drain * 256 * 256 / m->cpi256;
    int64_t wait;

    c->wb_free = MAX(c->wb_free, now) + drain;
    c->wb_used = true;
    wait = c->wb_free - now - drain * m->write_depth;
    if (wait > 0) {
        icount_charge(env_cpu(env), (wait + 255) / 256);
    }
}

/* Wait for the write buffer to empty. */
static void buffer_wait(CPUARMState *env)
{
    ARMCacheSim *c = &env->cachesim;
    int64_t wait = c->wb_free - icount_now(env_cpu(env)) * 256;

    if (wait > 0) {
        icount_charge(env_cpu(env), (wait + 255) / 256);
    }
    c->wb_free = 0;
}

/* A read from SDRAM: the write buffer empties first, then the bus turns. */
static void buffer_drain(CPUARMState *env)
{
    ARMCacheSim *c = &env->cachesim;

    buffer_wait(env);
    if (c->wb_used) {
        c->wb_used = false;
        charge(env, arm_cache_model.turnaround);
    }
}

/* Where addr goes, and whether its page is cacheable (write-back in *wb). */
static enum cache_kind classify(CPUARMState *env, uint32_t addr,
                                MMUAccessType type, int mmu_idx,
                                bool *cacheable, bool *wb)
{
    ARMCacheModel *m = &arm_cache_model;
    uint64_t sctlr = arm_sctlr(env, arm_current_el(env));
    CPUTLBEntryFull *full;
    void *host;
    uint64_t pa;
    uint8_t attrs;
    int flags;

    flags = probe_access_full(env, addr, 0, type, mmu_idx, true, &host,
                              &full, 0);
    if (flags & TLB_INVALID_MASK) {
        return KIND_NONE;
    }
    /*
     * A device access in the middle of a TB is run again on its own
     * (cpu_io_recompile); it is charged then.
     */
    if ((flags & TLB_MMIO) && !env_cpu(env)->neg.can_do_io) {
        return KIND_NONE;
    }
    pa = full->phys_addr;
    attrs = full->extra.arm.pte_attrs;
    if (!(sctlr & SCTLR_M)) {
        /* Without the MMU the D-cache is off and the I-cache caches all. */
        *cacheable = type == MMU_INST_FETCH && (sctlr & SCTLR_I);
        *wb = false;
    } else {
        bool on = type == MMU_INST_FETCH ? (sctlr & SCTLR_I) : (sctlr & SCTLR_C);
        *cacheable = on && (attrs == 0xff || attrs == 0xaa);
        *wb = attrs == 0xff;
    }
    if (pa - m->fast_base < m->fast_size) {
        return KIND_FAST;
    }
    if (pa - m->sdram_base[0] < m->sdram_size ||
        pa - m->sdram_base[1] < m->sdram_size) {
        return KIND_SDRAM;
    }
    return KIND_DEVICE;
}

/* Move way i of a set to the front; returns its tag. */
static uint32_t *promote(uint32_t *ways, int i)
{
    uint32_t tag = ways[i];

    memmove(&ways[1], &ways[0], i * sizeof(uint32_t));
    ways[0] = tag;
    return &ways[0];
}

/* Put a new line at the front, dropping the least recently used one. */
static void allocate(CPUARMState *env, uint32_t *ways, uint32_t tag)
{
    uint32_t old = ways[ARM_CACHE_WAYS - 1];

    if ((old & (ARM_CACHE_VALID | ARM_CACHE_DIRTY)) ==
        (ARM_CACHE_VALID | ARM_CACHE_DIRTY)) {
        charge(env, arm_cache_model.writeback);
    }
    memmove(&ways[1], &ways[0], (ARM_CACHE_WAYS - 1) * sizeof(uint32_t));
    ways[0] = tag;
}

/* info: the MMU index, with bit 8 set for a store. */
void HELPER(cache_data)(CPUARMState *env, uint32_t addr, uint32_t info)
{
    ARMCacheModel *m = &arm_cache_model;
    bool store = info & 0x100;
    uint32_t line = addr & ~(ARM_CACHE_LINE - 1);
    uint32_t *ways = env->cachesim.dtag[(addr / ARM_CACHE_LINE) %
                                        ARM_CACHE_SETS];
    bool cacheable, wb;

    for (int i = 0; i < ARM_CACHE_WAYS; i++) {
        if ((ways[i] & ARM_CACHE_VALID) &&
            (ways[i] & ~(ARM_CACHE_LINE - 1)) == line) {
            uint32_t *tag = promote(ways, i);
            if (store) {
                if (*tag & ARM_CACHE_WB) {
                    *tag |= ARM_CACHE_DIRTY;
                } else {
                    buffer_store(env);            /* write-through */
                }
            }
            return;
        }
    }
    switch (classify(env, addr, store ? MMU_DATA_STORE : MMU_DATA_LOAD,
                     info & 0xff, &cacheable, &wb)) {
    case KIND_NONE:
        return;     /* the access itself faults */
    case KIND_DEVICE:
        charge(env, m->device);
        return;
    case KIND_FAST:
        charge(env, m->fast);
        return;
    case KIND_SDRAM:
        if (store) {
            buffer_store(env);
        } else if (cacheable) {
            buffer_drain(env);
            allocate(env, ways, line | ARM_CACHE_VALID | (wb ? ARM_CACHE_WB : 0));
            charge(env, m->read_miss);
        } else {
            buffer_drain(env);
            charge(env, m->uncached_read);
        }
        return;
    }
}

void HELPER(cache_insn)(CPUARMState *env, uint32_t pc, uint32_t mmu_idx)
{
    ARMCacheModel *m = &arm_cache_model;
    uint32_t line = pc & ~(ARM_CACHE_LINE - 1);
    uint32_t *ways = env->cachesim.itag[(pc / ARM_CACHE_LINE) % ARM_CACHE_SETS];
    bool cacheable, wb;

    for (int i = 1; i < ARM_CACHE_WAYS; i++) {
        if ((ways[i] & ARM_CACHE_VALID) &&
            (ways[i] & ~(ARM_CACHE_LINE - 1)) == line) {
            promote(ways, i);
            return;
        }
    }
    switch (classify(env, pc, MMU_INST_FETCH, mmu_idx, &cacheable, &wb)) {
    case KIND_SDRAM:
        buffer_drain(env);
        if (cacheable) {
            allocate(env, ways, line | ARM_CACHE_VALID);
            charge(env, m->read_miss);
        } else {
            /* Every instruction of the line is a separate read. */
            charge(env, m->uncached_read * (ARM_CACHE_LINE / 4));
        }
        return;
    default:
        return;     /* on-chip RAM keeps pace with the core */
    }
}

static void maint_line(CPUARMState *env, uint32_t *tag, bool clean,
                       bool invalidate)
{
    if (clean && (*tag & (ARM_CACHE_VALID | ARM_CACHE_DIRTY)) ==
        (ARM_CACHE_VALID | ARM_CACHE_DIRTY)) {
        charge(env, arm_cache_model.writeback);
        *tag &= ~ARM_CACHE_DIRTY;
    }
    if (invalidate) {
        *tag = 0;
    }
}

/*
 * ARM926EJ-S CP15 c7, from its Technical Reference Manual (ARM DDI 0198):
 * CRm 5 is the I-cache, 6 the D-cache, 7 both, 10 cleans the D-cache, 14
 * cleans and invalidates it; opc2 0 is the whole cache, 1 a line by address,
 * 2 a line by set (bits 11:5) and way (bits 31:30); CRm 10 opc2 4 drains the
 * write buffer. Invalidating drops lines, cleaning costs a write-back for
 * each dirty one.
 */
void arm_cache_model_maint(CPUARMState *env, int crm, int opc2, uint32_t value)
{
    ARMCacheSim *c = &env->cachesim;
    bool icache = crm == 5 || crm == 7;
    bool dcache = crm == 6 || crm == 7 || crm == 10 || crm == 14;
    bool clean = crm == 10 || crm == 14;
    bool invalidate = crm != 10;
    unsigned set = (value / ARM_CACHE_LINE) % ARM_CACHE_SETS;

    if (!arm_cache_model.enabled) {
        return;
    }
    if (crm == 10 && opc2 == 4) {
        buffer_wait(env);
        return;
    }
    if (opc2 > 2) {
        return;
    }
    for (int w = 0; w < ARM_CACHE_WAYS; w++) {
        if (opc2 == 0) {
            for (int s = 0; s < ARM_CACHE_SETS; s++) {
                if (icache) {
                    c->itag[s][w] = 0;
                }
                if (dcache) {
                    maint_line(env, &c->dtag[s][w], clean, invalidate);
                }
            }
            continue;
        }
        /* The model keeps its ways in use order, not by way number. */
        if (opc2 == 2 && w != 0) {
            break;
        }
        for (int v = 0; v < ARM_CACHE_WAYS; v++) {
            uint32_t want = value & ~(ARM_CACHE_LINE - 1);
            if (icache && (opc2 == 2 ? (unsigned)v == value >> 30
                           : (c->itag[set][v] & ~(ARM_CACHE_LINE - 1)) == want)) {
                c->itag[set][v] = 0;
            }
            if (dcache && (opc2 == 2 ? (unsigned)v == value >> 30
                           : (c->dtag[set][v] & ~(ARM_CACHE_LINE - 1)) == want)) {
                maint_line(env, &c->dtag[set][v], clean, invalidate);
            }
        }
        break;
    }
}

#endif /* !CONFIG_USER_ONLY */

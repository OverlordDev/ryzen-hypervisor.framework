/*
 * Asid.hpp - Per-physical-CPU AMD SVM ASID allocator and selective TLB flush manager.
 *
 * Clean-room implementation following AMD64 Architecture Programmer's Manual Vol. 2
 * (Chapters 15.16 "TLB Control" and 15.17 "ASID").
 *
 * Pure C++ (stdint only + VMCB.hpp), tested on the host by tests/asid_test.cpp.
 *
 * Invariants:
 *   - ASID 0 is reserved for the host; guest ASIDs are allocated in [1, maxAsid - 1].
 *   - Each physical CPU maintains its own independent generation counter and nextAsid
 *     cursor. Callers invoke prepare() / rollbackInvalid() with interrupts disabled on
 *     that physical CPU, so per-CPU state requires no lock and causes zero cache-line
 *     contention across cores (each CpuState is 64-byte aligned).
 *   - Steady-state VM exits on the same pCPU with an unchanged address-space TLB
 *     generation use TLB_DO_NOTHING (0), preserving guest TLB and NPT walk caches.
 *   - NPT changes (map/unmap/protect), space switches, and explicit hv_vcpu_invalidate_tlb
 *     use TLB_FLUSH_ASID (3) when FlushByAsid is supported, or allocate a fresh ASID
 *     otherwise. TLB_FLUSH_ALL (1) is emitted only on first use of a CPU, ASID
 *     generation wraparound, host sleep/wake epoch bumps, or EFER/HSAVE heal events.
 */
#ifndef RYZENHV_ASID_HPP
#define RYZENHV_ASID_HPP

#include <stdint.h>

#include "VMCB.hpp"

namespace rhv {
namespace asid {

struct VcpuState {
    int      lastCpu;      /* last physical CPU this vCPU ran on (-1 = never) */
    uint64_t asidGen;      /* pCPU ASID generation when `asid` was assigned */
    uint32_t asid;         /* currently assigned ASID (0 = unassigned) */
    uint64_t lastTlbGen;   /* shared address-space TLB generation last observed */
    bool     needFlush;    /* explicit flush requested (invalidateTlb, space switch, EXIT_INVALID) */

    void reset()
    {
        lastCpu    = -1;
        asidGen    = 0;
        asid       = 0;
        lastTlbGen = 0;
        needFlush  = true;
    }
};

struct PrepareResult {
    uint32_t asid;         /* guest ASID to load into VMCB.control.asid (>= 1) */
    uint8_t  tlbCtl;       /* TLB_DO_NOTHING, TLB_FLUSH_ASID, or TLB_FLUSH_ALL */
    bool     migrated;     /* vCPU moved to a different pCPU -> caller must mark VMCB all-dirty */
    bool     asidChanged;  /* ASID was newly allocated -> caller must clear CLEAN_ASID */
};

template <unsigned MaxCpus>
class Pool {
public:
    struct alignas(64) CpuState {
        uint64_t generation;
        uint64_t epoch;
        uint32_t nextAsid;
        bool     needFlushAll;
    };

    void reset()
    {
        for (unsigned i = 0; i < MaxCpus; i++) {
            fCpu[i].generation   = 1;
            fCpu[i].epoch        = 0;
            fCpu[i].nextAsid     = 1;
            fCpu[i].needFlushAll = true;
        }
    }

    /*
     * Selects guest ASID and TLB control for VMRUN on physical CPU `cpu`.
     * Must be called with interrupts disabled on `cpu`.
     */
    PrepareResult prepare(int cpu, uint32_t maxAsid, bool flushByAsid, uint64_t epoch,
                          uint64_t sharedTlbGen, bool forceFlushAll, VcpuState *vs)
    {
        PrepareResult res = { 1, rhv::vmcb::TLB_FLUSH_ALL, true, true };
        if (cpu < 0 || (unsigned)cpu >= MaxCpus || maxAsid < 2 || !vs)
            return res;

        CpuState &cs = fCpu[cpu];
        if (cs.generation == 0) {
            /* Safe lazy init when Pool lives in zeroed BSS. */
            cs.generation   = 1;
            cs.epoch        = epoch;
            cs.nextAsid     = 1;
            cs.needFlushAll = true;
        }

        if (cs.epoch != epoch || forceFlushAll) {
            cs.epoch        = epoch;
            cs.generation++;
            cs.nextAsid     = 1;
            cs.needFlushAll = true;
        }

        const bool migrated = (vs->lastCpu != cpu);
        if (migrated) {
            vs->lastCpu = cpu;
            vs->asidGen = 0;
        }

        const bool needNewAsid =
            (vs->asidGen != cs.generation) || (vs->asid == 0) || (vs->asid >= maxAsid);
        const bool tlbStale = vs->needFlush || (vs->lastTlbGen != sharedTlbGen);

        if (needNewAsid || (tlbStale && !flushByAsid)) {
            if (cs.nextAsid >= maxAsid) {
                cs.generation++;
                cs.nextAsid     = 1;
                cs.needFlushAll = true;
            }
            vs->asid       = cs.nextAsid++;
            vs->asidGen    = cs.generation;
            vs->lastTlbGen = sharedTlbGen;
            vs->needFlush  = false;

            res.asid        = vs->asid;
            res.migrated    = migrated;
            res.asidChanged = true;
            if (cs.needFlushAll) {
                res.tlbCtl      = rhv::vmcb::TLB_FLUSH_ALL;
                cs.needFlushAll = false;
            } else {
                res.tlbCtl = rhv::vmcb::TLB_DO_NOTHING;
            }
            return res;
        }

        res.asid        = vs->asid;
        res.migrated    = false;
        res.asidChanged = false;
        if (tlbStale) {
            vs->lastTlbGen = sharedTlbGen;
            vs->needFlush  = false;
            res.tlbCtl     = rhv::vmcb::TLB_FLUSH_ASID;
        } else {
            res.tlbCtl     = rhv::vmcb::TLB_DO_NOTHING;
        }
        return res;
    }

    /*
     * Restores pending TLB flush state when VMRUN fails with VMEXIT_INVALID
     * (hardware does not execute tlbCtl on an invalid VMCB). Must be called
     * with interrupts disabled on `cpu`.
     */
    void rollbackInvalid(int cpu, const PrepareResult &res, VcpuState *vs)
    {
        if (vs)
            vs->needFlush = true;
        if (res.tlbCtl == rhv::vmcb::TLB_FLUSH_ALL && cpu >= 0 && (unsigned)cpu < MaxCpus)
            fCpu[cpu].needFlushAll = true;
    }

private:
    CpuState fCpu[MaxCpus];
};

} // namespace asid
} // namespace rhv

#endif /* RYZENHV_ASID_HPP */

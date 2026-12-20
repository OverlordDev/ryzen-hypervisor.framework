/*
 * asid_test.cpp - Host unit tests for per-pCPU AMD SVM ASID allocation and selective TLB flushing.
 */
#include <stdio.h>

#include "../kext/Source/Asid.hpp"

using namespace rhv::asid;
using namespace rhv::vmcb;

namespace {

int fails = 0;

#define CHECK(cond)                                                                      \
    do {                                                                                 \
        if (!(cond)) {                                                                   \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                      \
            fails++;                                                                     \
        }                                                                                \
    } while (0)

void testSteadyStateAndFlushByAsid()
{
    Pool<8> pool{};  /* zero-initialized BSS simulation */
    VcpuState v0;
    v0.reset();

    /* First run on CPU 0: allocates ASID 1 and flushes all once. */
    PrepareResult r = pool.prepare(0, 32768, true, 1, 1, false, &v0);
    CHECK(r.asid == 1 && r.tlbCtl == TLB_FLUSH_ALL && r.migrated && r.asidChanged);

    /* Steady state on CPU 0 with unchanged tlbGen: zero TLB flushes! */
    r = pool.prepare(0, 32768, true, 1, 1, false, &v0);
    CHECK(r.asid == 1 && r.tlbCtl == TLB_DO_NOTHING && !r.migrated && !r.asidChanged);

    /* Second vCPU on same pCPU gets ASID 2 with TLB_DO_NOTHING (fresh ASID in same gen). */
    VcpuState v1;
    v1.reset();
    r = pool.prepare(0, 32768, true, 1, 1, false, &v1);
    CHECK(r.asid == 2 && r.tlbCtl == TLB_DO_NOTHING && r.migrated && r.asidChanged);

    /* NPT map/unmap/protect bumps sharedTlbGen -> TLB_FLUSH_ASID, keeps ASID 1. */
    r = pool.prepare(0, 32768, true, 1, 2, false, &v0);
    CHECK(r.asid == 1 && r.tlbCtl == TLB_FLUSH_ASID && !r.migrated && !r.asidChanged);
    /* Next run is clean again. */
    r = pool.prepare(0, 32768, true, 1, 2, false, &v0);
    CHECK(r.asid == 1 && r.tlbCtl == TLB_DO_NOTHING && !r.migrated && !r.asidChanged);

    /* Explicit invalidateTlb() -> one TLB_FLUSH_ASID. */
    v0.needFlush = true;
    r = pool.prepare(0, 32768, true, 1, 2, false, &v0);
    CHECK(r.asid == 1 && r.tlbCtl == TLB_FLUSH_ASID && !r.migrated && !r.asidChanged);
    r = pool.prepare(0, 32768, true, 1, 2, false, &v0);
    CHECK(r.asid == 1 && r.tlbCtl == TLB_DO_NOTHING);
}

void testNoFlushByAsidAndWraparound()
{
    Pool<4> pool;
    pool.reset();
    VcpuState v0;
    v0.reset();

    /* maxAsid = 4 -> valid guest ASIDs are 1, 2, 3. */
    PrepareResult r = pool.prepare(0, 4, false, 0, 1, false, &v0);
    CHECK(r.asid == 1 && r.tlbCtl == TLB_FLUSH_ALL && r.asidChanged);

    /* Without FlushByAsid, a tlbGen bump allocates a fresh ASID (2) with TLB_DO_NOTHING. */
    r = pool.prepare(0, 4, false, 0, 2, false, &v0);
    CHECK(r.asid == 2 && r.tlbCtl == TLB_DO_NOTHING && !r.migrated && r.asidChanged);

    r = pool.prepare(0, 4, false, 0, 3, false, &v0);
    CHECK(r.asid == 3 && r.tlbCtl == TLB_DO_NOTHING && !r.migrated && r.asidChanged);

    /* Next allocation wraps generation: back to ASID 1 with TLB_FLUSH_ALL! */
    r = pool.prepare(0, 4, false, 0, 4, false, &v0);
    CHECK(r.asid == 1 && r.tlbCtl == TLB_FLUSH_ALL && !r.migrated && r.asidChanged);

    /* Subsequent run is steady-state TLB_DO_NOTHING. */
    r = pool.prepare(0, 4, false, 0, 4, false, &v0);
    CHECK(r.asid == 1 && r.tlbCtl == TLB_DO_NOTHING && !r.migrated && !r.asidChanged);
}

void testMigrationAndEpochAndMinAsid()
{
    Pool<4> pool;
    pool.reset();
    VcpuState v0;
    v0.reset();

    /* Run on CPU 0 -> ASID 1 (TLB_FLUSH_ALL). */
    PrepareResult r = pool.prepare(0, 16, true, 1, 1, false, &v0);
    CHECK(r.asid == 1 && r.tlbCtl == TLB_FLUSH_ALL && r.migrated);

    /* Migrate to CPU 1 -> migrated=true, ASID 1 on CPU 1 (first use -> TLB_FLUSH_ALL). */
    r = pool.prepare(1, 16, true, 1, 1, false, &v0);
    CHECK(r.asid == 1 && r.tlbCtl == TLB_FLUSH_ALL && r.migrated && r.asidChanged);

    /* Migrate back to CPU 0 -> must NOT reuse ASID 1; allocates ASID 2 with TLB_DO_NOTHING. */
    r = pool.prepare(0, 16, true, 1, 1, false, &v0);
    CHECK(r.asid == 2 && r.tlbCtl == TLB_DO_NOTHING && r.migrated && r.asidChanged);

    /* Sleep/wake epoch bump (1 -> 2) forces fresh generation + TLB_FLUSH_ALL once on CPU 0. */
    r = pool.prepare(0, 16, true, 2, 1, false, &v0);
    CHECK(r.asid == 1 && r.tlbCtl == TLB_FLUSH_ALL && !r.migrated && r.asidChanged);
    r = pool.prepare(0, 16, true, 2, 1, false, &v0);
    CHECK(r.asid == 1 && r.tlbCtl == TLB_DO_NOTHING);

    /* ensureThisCpu heal (forceFlushAll=true) forces TLB_FLUSH_ALL once. */
    r = pool.prepare(0, 16, true, 2, 1, true, &v0);
    CHECK(r.asid == 1 && r.tlbCtl == TLB_FLUSH_ALL && r.asidChanged);
    r = pool.prepare(0, 16, true, 2, 1, false, &v0);
    CHECK(r.asid == 1 && r.tlbCtl == TLB_DO_NOTHING);

    /* Minimum hardware maxAsid = 2 (only ASID 1 exists). */
    Pool<2> minPool;
    minPool.reset();
    VcpuState a, b;
    a.reset();
    b.reset();
    r = minPool.prepare(0, 2, true, 1, 1, false, &a);
    CHECK(r.asid == 1 && r.tlbCtl == TLB_FLUSH_ALL);
    r = minPool.prepare(0, 2, true, 1, 1, false, &a);
    CHECK(r.asid == 1 && r.tlbCtl == TLB_DO_NOTHING);
    r = minPool.prepare(0, 2, true, 1, 2, false, &a);
    CHECK(r.asid == 1 && r.tlbCtl == TLB_FLUSH_ASID);
    /* Second vCPU on same pCPU wraps and flushes all. */
    r = minPool.prepare(0, 2, true, 1, 1, false, &b);
    CHECK(r.asid == 1 && r.tlbCtl == TLB_FLUSH_ALL);
}

void testRollbackInvalidAndBounds()
{
    Pool<4> pool;
    pool.reset();
    VcpuState v0;
    v0.reset();

    /* First VMRUN requests TLB_FLUSH_ALL, then fails with VMEXIT_INVALID. */
    PrepareResult r = pool.prepare(0, 16, true, 1, 1, false, &v0);
    CHECK(r.asid == 1 && r.tlbCtl == TLB_FLUSH_ALL);
    pool.rollbackInvalid(0, r, &v0);

    /* Next valid VMRUN must NOT lose the pending flush (and a new vCPU must still see needFlushAll). */
    VcpuState v1;
    v1.reset();
    PrepareResult r1 = pool.prepare(0, 16, true, 1, 1, false, &v1);
    CHECK(r1.asid == 2 && r1.tlbCtl == TLB_FLUSH_ALL);

    /* v0 itself also retained needFlush. */
    PrepareResult r0 = pool.prepare(0, 16, true, 1, 1, false, &v0);
    CHECK(r0.asid == 1 && r0.tlbCtl == TLB_FLUSH_ASID);

    /* Out-of-range CPU / invalid maxAsid fall back safely. */
    r = pool.prepare(-1, 16, true, 1, 1, false, &v0);
    CHECK(r.asid == 1 && r.tlbCtl == TLB_FLUSH_ALL && r.migrated);
    r = pool.prepare(99, 16, true, 1, 1, false, &v0);
    CHECK(r.asid == 1 && r.tlbCtl == TLB_FLUSH_ALL && r.migrated);
    r = pool.prepare(0, 1, true, 1, 1, false, &v0);
    CHECK(r.asid == 1 && r.tlbCtl == TLB_FLUSH_ALL && r.migrated);
}

} // namespace

int main()
{
    testSteadyStateAndFlushByAsid();
    testNoFlushByAsidAndWraparound();
    testMigrationAndEpochAndMinAsid();
    testRollbackInvalidAndBounds();
    if (fails) {
        printf("asid_test: %d FAILED\n", fails);
        return 1;
    }
    printf("asid_test: OK\n");
    return 0;
}

/*
 * KernelDecls.hpp - kernel symbols that are exported but not in the public
 * headers. All of them resolve through com.apple.kpi.unsupported / .mach.
 * If the link step reports one of these as undefined, tell me which.
 */
#ifndef RYZENHV_KERNELDECLS_HPP
#define RYZENHV_KERNELDECLS_HPP

#include <stddef.h>
#include <stdint.h>

extern "C" {
void         mp_rendezvous_no_intrs(void (*action)(void *), void *arg);
/* Runs `action` on the CPUs in the mask (bit n = CPU n) from an IPI. mode: 0 SYNC, 1 ASYNC, 2 NOSYNC. Returns the CPUs reached. */
uint64_t     mp_cpus_call(uint64_t cpus, int mode, void (*action)(void *), void *arg);
int          cpu_number(void);
uint64_t     mach_absolute_time(void);
void         nanoseconds_to_absolutetime(uint64_t nanoseconds, uint64_t *result);
struct task *current_task(void);
int          ml_set_interrupts_enabled(int enable);   /* returns the previous state */
void         rhv_svm_vmrun(void *guestGprs, uint64_t guestVmcbPa, uint64_t hostVmcbPa);  /* SvmRun.S */

/* XNU hypervisor KPIs exported via com.apple.kpi.private. */
int          hv_ast_pending(void);
int          hv_get_volatile_state(int state);        /* 0 = HV_DEBUG_STATE */

struct hv_ion_grp;
typedef struct hv_ion_grp hv_ion_grp_t;

typedef struct {
    uint64_t addr;
    uint64_t size;
    uint64_t value;
    uint32_t port_name;
    uint32_t flags;
} hv_ion_t;

int          hv_io_notifier_grp_alloc(hv_ion_grp_t **grp_p);
void         hv_io_notifier_grp_free(hv_ion_grp_t **grp_p);
int          hv_io_notifier_grp_add(hv_ion_grp_t *grp, const hv_ion_t *ion);
int          hv_io_notifier_grp_remove(hv_ion_grp_t *grp, const hv_ion_t *ion);
int          hv_io_notifier_grp_fire(hv_ion_grp_t *grp, uint64_t addr, size_t size, uint64_t value);
}

#endif /* RYZENHV_KERNELDECLS_HPP */

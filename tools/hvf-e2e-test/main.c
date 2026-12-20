/*
 * hvf-e2e-test - hardware E2E verification of clean-room Hypervisor.framework features on AMD Ryzen:
 *   stage 1: multi-space isolation (hv_vm_space_create / hv_vm_map_space / hv_vcpu_set_space / hv_vm_space_destroy)
 *   stage 2: hv_vcpu_run_until finite deadline (VMX_REASON_VMX_TIMER_EXPIRED = 52)
 *   stage 3: hv_vcpu_set_tsc_relative (guest RDTSC observes applied relative offset)
 *   stage 4: hv_vm_add_pio_notifier / hv_vm_remove_pio_notifier (in-kernel Mach message without VM exit on OUT)
 *   stage 5: Intel VMCALL (0F 01 C1) translated from #UD to VMX_REASON_VMCALL (18, instr_len = 3)
 *   stage 6: split read/write MSR passthrough (hv_vcpu_set_msr_access)
 */
#include <Hypervisor/hv.h>
#include <Hypervisor/hv_vmx.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <mach/mach_vm.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <sys/mman.h>

#define PAGE 4096u
#define EXPECT(cond, fmt, ...) do {                                             \
    if (!(cond)) {                                                              \
        printf("  FAIL: " fmt "\n", ##__VA_ARGS__);                             \
        failures++;                                                             \
    } else {                                                                    \
        printf("  ok: " fmt "\n", ##__VA_ARGS__);                               \
    }                                                                           \
} while (0)

static int failures;

typedef struct {
    unsigned idx;
    uint64_t codeOff;
    pthread_mutex_t *mu;
    pthread_cond_t *cv;
    int *ready;
    int *go;
    int total;
    int ok;
    hv_return_t err;
    uint32_t vcpuId;
} smp_arg_t;

static void *smp_worker(void *p)
{
    smp_arg_t *a = (smp_arg_t *)p;
    hv_vcpuid_t vid = 0;
    a->err = hv_vcpu_create(&vid, HV_VCPU_DEFAULT);
    a->vcpuId = vid;
    pthread_mutex_lock(a->mu);
    (*a->ready)++;
    pthread_cond_broadcast(a->cv);
    while (!*a->go)
        pthread_cond_wait(a->cv, a->mu);
    pthread_mutex_unlock(a->mu);
    if (a->err != HV_SUCCESS)
        return NULL;

    uint64_t pinCap = 0, procCap = 0, entryCap = 0, exitCap = 0;
    hv_vmx_read_capability(HV_VMX_CAP_PINBASED, &pinCap);
    hv_vmx_read_capability(HV_VMX_CAP_PROCBASED, &procCap);
    hv_vmx_read_capability(HV_VMX_CAP_ENTRY, &entryCap);
    hv_vmx_read_capability(HV_VMX_CAP_EXIT, &exitCap);

    hv_vmx_vcpu_write_vmcs(vid, VMCS_CTRL_PIN_BASED, (0 | (pinCap & 0xFFFFFFFFull)) & (pinCap >> 32));
    hv_vmx_vcpu_write_vmcs(vid, VMCS_CTRL_CPU_BASED, (CPU_BASED_HLT | (procCap & 0xFFFFFFFFull)) & (procCap >> 32));
    hv_vmx_vcpu_write_vmcs(vid, VMCS_CTRL_VMENTRY_CONTROLS, (0 | (entryCap & 0xFFFFFFFFull)) & (entryCap >> 32));
    hv_vmx_vcpu_write_vmcs(vid, VMCS_CTRL_VMEXIT_CONTROLS, (0 | (exitCap & 0xFFFFFFFFull)) & (exitCap >> 32));
    hv_vmx_vcpu_write_vmcs(vid, VMCS_GUEST_CS, 0);
    hv_vmx_vcpu_write_vmcs(vid, VMCS_GUEST_CS_LIMIT, 0xFFFF);
    hv_vmx_vcpu_write_vmcs(vid, VMCS_GUEST_CS_AR, 0x9B);
    hv_vmx_vcpu_write_vmcs(vid, VMCS_GUEST_CS_BASE, 0);
    const uint32_t dsegs[] = { VMCS_GUEST_DS, VMCS_GUEST_ES, VMCS_GUEST_FS, VMCS_GUEST_GS, VMCS_GUEST_SS };
    const uint32_t dlims[] = { VMCS_GUEST_DS_LIMIT, VMCS_GUEST_ES_LIMIT, VMCS_GUEST_FS_LIMIT, VMCS_GUEST_GS_LIMIT, VMCS_GUEST_SS_LIMIT };
    const uint32_t dars[]  = { VMCS_GUEST_DS_AR, VMCS_GUEST_ES_AR, VMCS_GUEST_FS_AR, VMCS_GUEST_GS_AR, VMCS_GUEST_SS_AR };
    const uint32_t dbas[]  = { VMCS_GUEST_DS_BASE, VMCS_GUEST_ES_BASE, VMCS_GUEST_FS_BASE, VMCS_GUEST_GS_BASE, VMCS_GUEST_SS_BASE };
    for (int i = 0; i < 5; i++) {
        hv_vmx_vcpu_write_vmcs(vid, dsegs[i], 0);
        hv_vmx_vcpu_write_vmcs(vid, dlims[i], 0xFFFF);
        hv_vmx_vcpu_write_vmcs(vid, dars[i], 0x93);
        hv_vmx_vcpu_write_vmcs(vid, dbas[i], 0);
    }
    hv_vmx_vcpu_write_vmcs(vid, VMCS_GUEST_TR, 0);
    hv_vmx_vcpu_write_vmcs(vid, VMCS_GUEST_TR_LIMIT, 0xFFFF);
    hv_vmx_vcpu_write_vmcs(vid, VMCS_GUEST_TR_AR, 0x8B);
    hv_vmx_vcpu_write_vmcs(vid, VMCS_GUEST_TR_BASE, 0);
    hv_vmx_vcpu_write_vmcs(vid, VMCS_GUEST_LDTR, 0);
    hv_vmx_vcpu_write_vmcs(vid, VMCS_GUEST_LDTR_LIMIT, 0);
    hv_vmx_vcpu_write_vmcs(vid, VMCS_GUEST_LDTR_AR, 0x10000);
    hv_vmx_vcpu_write_vmcs(vid, VMCS_GUEST_LDTR_BASE, 0);
    hv_vmx_vcpu_write_vmcs(vid, VMCS_GUEST_CR0, 0x10);
    hv_vmx_vcpu_write_vmcs(vid, VMCS_GUEST_CR3, 0);
    hv_vmx_vcpu_write_vmcs(vid, VMCS_GUEST_CR4, 0);
    hv_vcpu_write_register(vid, HV_X86_RIP, a->codeOff);
    hv_vcpu_write_register(vid, HV_X86_RSP, 0x4000);
    hv_vcpu_write_register(vid, HV_X86_RFLAGS, 0x2);

    for (int i = 0; i < 64; i++) {
        if (hv_vcpu_run(vid) != HV_SUCCESS)
            break;
        uint64_t r = 0;
        hv_vmx_vcpu_read_vmcs(vid, VMCS_RO_EXIT_REASON, &r);
        if ((r & 0xFFFF) == VMX_REASON_HLT) {
            a->ok = 1;
            break;
        }
        if ((r & 0xFFFF) != VMX_REASON_IRQ)
            break;
    }
    hv_vcpu_destroy(vid);
    return NULL;
}

static uint64_t cap2ctrl(uint64_t cap, uint64_t ctrl)
{
    return (ctrl | (cap & 0xFFFFFFFFull)) & (cap >> 32);
}

static uint64_t rvmcs(hv_vcpuid_t v, uint32_t field)
{
    uint64_t val = 0;
    hv_vmx_vcpu_read_vmcs(v, field, &val);
    return val;
}

static void wvmcs(hv_vcpuid_t v, uint32_t field, uint64_t val)
{
    hv_vmx_vcpu_write_vmcs(v, field, val);
}

static uint64_t rreg(hv_vcpuid_t v, hv_x86_reg_t reg)
{
    uint64_t val = 0;
    hv_vcpu_read_register(v, reg, &val);
    return val;
}

static void wreg(hv_vcpuid_t v, hv_x86_reg_t reg, uint64_t val)
{
    hv_vcpu_write_register(v, reg, val);
}

static void setup_real_mode(hv_vcpuid_t v, uint64_t rip)
{
    uint64_t pin = 0, proc = 0, proc2 = 0, entry = 0;
    hv_vmx_read_capability(HV_VMX_CAP_PINBASED, &pin);
    hv_vmx_read_capability(HV_VMX_CAP_PROCBASED, &proc);
    hv_vmx_read_capability(HV_VMX_CAP_PROCBASED2, &proc2);
    hv_vmx_read_capability(HV_VMX_CAP_ENTRY, &entry);

    wvmcs(v, VMCS_CTRL_PIN_BASED, cap2ctrl(pin, 0));
    wvmcs(v, VMCS_CTRL_CPU_BASED, cap2ctrl(proc, CPU_BASED_HLT | CPU_BASED_SECONDARY_CTLS));
    wvmcs(v, VMCS_CTRL_CPU_BASED2, cap2ctrl(proc2, CPU_BASED2_EPT | CPU_BASED2_UNRESTRICTED));
    wvmcs(v, VMCS_CTRL_VMENTRY_CONTROLS, cap2ctrl(entry, 0));
    wvmcs(v, VMCS_CTRL_EXC_BITMAP, 0);

    wvmcs(v, VMCS_GUEST_CS, 0);    wvmcs(v, VMCS_GUEST_CS_BASE, 0); wvmcs(v, VMCS_GUEST_CS_LIMIT, 0xFFFF); wvmcs(v, VMCS_GUEST_CS_AR, 0x9B);
    wvmcs(v, VMCS_GUEST_DS, 0);    wvmcs(v, VMCS_GUEST_DS_BASE, 0); wvmcs(v, VMCS_GUEST_DS_LIMIT, 0xFFFF); wvmcs(v, VMCS_GUEST_DS_AR, 0x93);
    wvmcs(v, VMCS_GUEST_ES, 0);    wvmcs(v, VMCS_GUEST_ES_BASE, 0); wvmcs(v, VMCS_GUEST_ES_LIMIT, 0xFFFF); wvmcs(v, VMCS_GUEST_ES_AR, 0x93);
    wvmcs(v, VMCS_GUEST_FS, 0);    wvmcs(v, VMCS_GUEST_FS_BASE, 0); wvmcs(v, VMCS_GUEST_FS_LIMIT, 0xFFFF); wvmcs(v, VMCS_GUEST_FS_AR, 0x93);
    wvmcs(v, VMCS_GUEST_GS, 0);    wvmcs(v, VMCS_GUEST_GS_BASE, 0); wvmcs(v, VMCS_GUEST_GS_LIMIT, 0xFFFF); wvmcs(v, VMCS_GUEST_GS_AR, 0x93);
    wvmcs(v, VMCS_GUEST_SS, 0);    wvmcs(v, VMCS_GUEST_SS_BASE, 0); wvmcs(v, VMCS_GUEST_SS_LIMIT, 0xFFFF); wvmcs(v, VMCS_GUEST_SS_AR, 0x93);
    wvmcs(v, VMCS_GUEST_TR, 0);    wvmcs(v, VMCS_GUEST_TR_BASE, 0); wvmcs(v, VMCS_GUEST_TR_LIMIT, 0xFFFF); wvmcs(v, VMCS_GUEST_TR_AR, 0x8B);
    wvmcs(v, VMCS_GUEST_LDTR, 0);  wvmcs(v, VMCS_GUEST_LDTR_BASE, 0); wvmcs(v, VMCS_GUEST_LDTR_LIMIT, 0); wvmcs(v, VMCS_GUEST_LDTR_AR, 0x10000);
    wvmcs(v, VMCS_GUEST_GDTR_BASE, 0); wvmcs(v, VMCS_GUEST_GDTR_LIMIT, 0xFFFF);
    wvmcs(v, VMCS_GUEST_IDTR_BASE, 0); wvmcs(v, VMCS_GUEST_IDTR_LIMIT, 0xFFFF);

    wvmcs(v, VMCS_GUEST_CR0, 0x30);
    wvmcs(v, VMCS_GUEST_CR3, 0);
    wvmcs(v, VMCS_GUEST_CR4, 0x2000);
    wvmcs(v, VMCS_GUEST_IA32_EFER, 0);

    wreg(v, HV_X86_RIP, rip);
    wreg(v, HV_X86_RSP, 0x7000);
    wreg(v, HV_X86_RFLAGS, 0x2);
    wreg(v, HV_X86_RAX, 0);
    wreg(v, HV_X86_RBX, 0);
    wreg(v, HV_X86_RCX, 0);
    wreg(v, HV_X86_RDX, 0);
}

static hv_return_t run_skip_irq(hv_vcpuid_t v)
{
    for (int i = 0; i < 64; i++) {
        hv_return_t r = hv_vcpu_run(v);
        if (r != HV_SUCCESS)
            return r;
        if ((rvmcs(v, VMCS_RO_EXIT_REASON) & 0xFFFF) != VMX_REASON_IRQ)
            return HV_SUCCESS;
    }
    return HV_BUSY;
}

typedef struct {
    mach_msg_header_t hdr;
    uint64_t addr;
    uint64_t size;
    uint64_t value;
    mach_msg_trailer_t trailer;
} pio_msg_t;

int main(void)
{
    if (hv_vm_create(HV_VM_DEFAULT) != HV_SUCCESS) {
        printf("FAIL: hv_vm_create failed\n");
        return 1;
    }

    uint8_t *ram0 = mmap(NULL, 64 * 1024, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
    uint8_t *ram1 = mmap(NULL, 64 * 1024, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
    memset(ram0, 0x90, 64 * 1024);
    memset(ram1, 0x90, 64 * 1024);
    EXPECT(hv_vm_map(ram0, 0, 64 * 1024, HV_MEMORY_READ | HV_MEMORY_WRITE | HV_MEMORY_EXEC) == HV_SUCCESS, "map default space 0");

    hv_vcpuid_t v = 0;
    EXPECT(hv_vcpu_create(&v, HV_VCPU_TSC_RELATIVE) == HV_SUCCESS, "hv_vcpu_create(HV_VCPU_TSC_RELATIVE)");

    /* Stage 1: Multi-space isolation */
    printf("stage 1: hv_vm_space_* (multi-space NPT isolation)\n");
    hv_vm_space_t sp1 = 0;
    EXPECT(hv_vm_space_create(&sp1) == HV_SUCCESS && sp1 > 0, "hv_vm_space_create -> space %u", sp1);
    EXPECT(hv_vm_map_space(sp1, ram1, 0, 64 * 1024, HV_MEMORY_READ | HV_MEMORY_WRITE | HV_MEMORY_EXEC) == HV_SUCCESS, "hv_vm_map_space(space %u)", sp1);

    /* Space 0 code at 0x1000: mov ax, 0x1111; hlt */
    const uint8_t code_sp0[] = { 0xB8, 0x11, 0x11, 0xF4 };
    /* Space 1 code at 0x1000: mov ax, 0x2222; hlt */
    const uint8_t code_sp1[] = { 0xB8, 0x22, 0x22, 0xF4 };
    memcpy(ram0 + 0x1000, code_sp0, sizeof(code_sp0));
    memcpy(ram1 + 0x1000, code_sp1, sizeof(code_sp1));

    setup_real_mode(v, 0x1000);
    EXPECT(run_skip_irq(v) == HV_SUCCESS && (rvmcs(v, VMCS_RO_EXIT_REASON) & 0xFFFF) == VMX_REASON_HLT && (rreg(v, HV_X86_RAX) & 0xFFFF) == 0x1111,
           "space 0 executed ax=0x%04" PRIx64, rreg(v, HV_X86_RAX) & 0xFFFF);

    EXPECT(hv_vcpu_set_space(v, sp1) == HV_SUCCESS, "hv_vcpu_set_space(%u)", sp1);
    EXPECT(hv_vm_space_destroy(sp1) == HV_BUSY, "hv_vm_space_destroy refuses in-use space");
    setup_real_mode(v, 0x1000);
    EXPECT(run_skip_irq(v) == HV_SUCCESS && (rvmcs(v, VMCS_RO_EXIT_REASON) & 0xFFFF) == VMX_REASON_HLT && (rreg(v, HV_X86_RAX) & 0xFFFF) == 0x2222,
           "space %u executed ax=0x%04" PRIx64, sp1, rreg(v, HV_X86_RAX) & 0xFFFF);

    EXPECT(hv_vcpu_set_space(v, HV_VM_SPACE_DEFAULT) == HV_SUCCESS, "switch back to default space 0");
    EXPECT(hv_vm_space_destroy(sp1) == HV_SUCCESS, "hv_vm_space_destroy(%u) after detach", sp1);

    /* Stage 2: hv_vcpu_run_until finite deadline -> VMX_REASON_VMX_TIMER_EXPIRED (52) */
    printf("stage 2: hv_vcpu_run_until deadline\n");
    const uint8_t code_spin[] = { 0xEB, 0xFE };  /* jmp $ */
    memcpy(ram0 + 0x1100, code_spin, sizeof(code_spin));
    setup_real_mode(v, 0x1100);
    mach_timebase_info_data_t tb = { 1, 1 };
    mach_timebase_info(&tb);
    uint64_t delta_ticks = (2000000ull * tb.denom) / tb.numer; /* 2 ms */
    uint64_t dl = mach_absolute_time() + delta_ticks;
    uint64_t reason = 0;
    for (int i = 0; i < 64; i++) {
        hv_return_t rr = hv_vcpu_run_until(v, dl);
        if (rr != HV_SUCCESS) break;
        reason = rvmcs(v, VMCS_RO_EXIT_REASON) & 0xFFFF;
        if (reason == VMX_REASON_VMX_TIMER_EXPIRED)
            break;
    }
    EXPECT(reason == VMX_REASON_VMX_TIMER_EXPIRED, "hv_vcpu_run_until expired with reason %" PRIu64 " (expect 52)", reason);

    /* Stage 3: hv_vcpu_set_tsc_relative */
    printf("stage 3: hv_vcpu_set_tsc_relative\n");
    /* rdtsc; hlt */
    const uint8_t code_rdtsc[] = { 0x0F, 0x31, 0xF4 };
    memcpy(ram0 + 0x1200, code_rdtsc, sizeof(code_rdtsc));
    setup_real_mode(v, 0x1200);
    const int64_t bigOff = 0x0000100000000000LL;
    EXPECT(hv_vcpu_set_tsc_relative(v, bigOff) == HV_SUCCESS, "hv_vcpu_set_tsc_relative(+0x100000000000)");
    uint32_t lo0 = 0, hi0 = 0;
    __asm__ volatile("rdtsc" : "=a"(lo0), "=d"(hi0));
    uint64_t host0 = ((uint64_t)hi0 << 32) | lo0;
    EXPECT(run_skip_irq(v) == HV_SUCCESS && (rvmcs(v, VMCS_RO_EXIT_REASON) & 0xFFFF) == VMX_REASON_HLT, "rdtsc guest reached HLT");
    uint64_t guestTsc = (rreg(v, HV_X86_RDX) << 32) | (rreg(v, HV_X86_RAX) & 0xFFFFFFFFull);
    int64_t diff = (int64_t)(guestTsc - host0);
    EXPECT(diff >= bigOff - 0x10000000LL && diff <= bigOff + 0x100000000LL,
           "guest RDTSC offset observed: diff=0x%" PRIx64 " (expected ~0x%" PRIx64 ")", (uint64_t)diff, (uint64_t)bigOff);
    hv_vcpu_set_tsc_relative(v, 0);

    /* Stage 4: Kernel PIO notifier (hv_vm_add_pio_notifier / hv_vm_remove_pio_notifier) */
    printf("stage 4: hv_vm_add_pio_notifier (in-kernel Mach message)\n");
    mach_port_t port = MACH_PORT_NULL;
    kern_return_t kr = mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &port);
    if (kr == KERN_SUCCESS)
        kr = mach_port_insert_right(mach_task_self(), port, port, MACH_MSG_TYPE_MAKE_SEND);
    EXPECT(kr == KERN_SUCCESS, "allocated Mach port for PIO notifier");

    EXPECT(hv_vm_add_pio_notifier(0x03F8, 1, 0x5A, port, 0) == HV_SUCCESS, "hv_vm_add_pio_notifier(port=0x3F8, sz=1, val=0x5A)");
    /* mov dx, 0x3F8; mov al, 0x5A; out dx, al; hlt */
    const uint8_t code_pio[] = { 0xBA, 0xF8, 0x03, 0xB0, 0x5A, 0xEE, 0xF4 };
    memcpy(ram0 + 0x1300, code_pio, sizeof(code_pio));
    setup_real_mode(v, 0x1300);
    EXPECT(run_skip_irq(v) == HV_SUCCESS && (rvmcs(v, VMCS_RO_EXIT_REASON) & 0xFFFF) == VMX_REASON_HLT,
           "guest stepped past OUT straight to HLT without userland IO exit");

    pio_msg_t msg;
    memset(&msg, 0, sizeof(msg));
    kr = mach_msg(&msg.hdr, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof(msg), port, 50, MACH_PORT_NULL);
    EXPECT(kr == KERN_SUCCESS && msg.addr == 0x3F8 && msg.size == 1 && msg.value == 0x5A,
           "received Mach PIO notification: addr=0x%" PRIx64 " size=%" PRIu64 " value=0x%" PRIx64,
           msg.addr, msg.size, msg.value);
    EXPECT(hv_vm_remove_pio_notifier(0x03F8, 1, 0x5A, port, 0) == HV_SUCCESS, "hv_vm_remove_pio_notifier");
    mach_port_deallocate(mach_task_self(), port);

    /* Stage 5: Intel VMCALL (0F 01 C1) on AMD Ryzen */
    printf("stage 5: Intel VMCALL (0F 01 C1) -> VMX_REASON_VMCALL (18)\n");
    const uint8_t code_vmcall[] = { 0x0F, 0x01, 0xC1, 0xF4 };
    memcpy(ram0 + 0x1400, code_vmcall, sizeof(code_vmcall));
    setup_real_mode(v, 0x1400);
    wreg(v, HV_X86_RAX, 0x41000004);
    EXPECT(run_skip_irq(v) == HV_SUCCESS && (rvmcs(v, VMCS_RO_EXIT_REASON) & 0xFFFF) == VMX_REASON_VMCALL &&
           rvmcs(v, VMCS_RO_VMEXIT_INSTR_LEN) == 3,
           "Intel VMCALL reported reason %" PRIu64 " ilen %" PRIu64,
           rvmcs(v, VMCS_RO_EXIT_REASON) & 0xFFFF, rvmcs(v, VMCS_RO_VMEXIT_INSTR_LEN));

    /* Stage 6: Split read/write MSR access */
    printf("stage 6: hv_vcpu_set_msr_access (read-only vs write-trapped)\n");
    EXPECT(hv_vcpu_set_msr_access(v, 0x10 /* IA32_TSC */, 1 /* READ only */) == HV_SUCCESS, "IA32_TSC read-only passthrough allowed");
    EXPECT(hv_vcpu_set_msr_access(v, 0x10 /* IA32_TSC */, 2 /* WRITE */) != HV_SUCCESS, "IA32_TSC write passthrough refused");
    EXPECT(hv_vcpu_set_msr_access(v, 0xC0000082 /* LSTAR */, 1 /* READ only */) == HV_SUCCESS, "LSTAR read-only passthrough allowed");
    EXPECT(hv_vcpu_set_msr_access(v, 0xC0000082 /* LSTAR */, 3 /* R+W */) == HV_SUCCESS, "LSTAR R+W passthrough allowed");
    EXPECT(hv_vcpu_set_msr_access(v, 0xC0000082 /* LSTAR */, 0 /* none */) == HV_SUCCESS, "LSTAR passthrough disabled");

    /* Stage 7: Selective ASID TLB invalidation (hv_vm_protect + hv_vcpu_invalidate_tlb) */
    printf("stage 7: selective ASID + hv_vm_protect + hv_vcpu_invalidate_tlb\n");
    /* mov word ptr [0x3000], 0x1234; hlt */
    const uint8_t code_store[] = { 0xC7, 0x06, 0x00, 0x30, 0x34, 0x12, 0xF4 };
    memcpy(ram0 + 0x1500, code_store, sizeof(code_store));
    memset(ram0 + 0x3000, 0, 16);
    setup_real_mode(v, 0x1500);
    EXPECT(run_skip_irq(v) == HV_SUCCESS && (rvmcs(v, VMCS_RO_EXIT_REASON) & 0xFFFF) == VMX_REASON_HLT &&
           *(uint16_t *)(ram0 + 0x3000) == 0x1234,
           "initial RW store succeeded");
    /* Drop write permission on page 0x3000 -> must trigger EPT violation even with ASID retained! */
    EXPECT(hv_vm_protect(0x3000, 4096, HV_MEMORY_READ | HV_MEMORY_EXEC) == HV_SUCCESS, "hv_vm_protect(RO)");
    EXPECT(hv_vcpu_invalidate_tlb(v) == HV_SUCCESS, "hv_vcpu_invalidate_tlb");
    *(uint16_t *)(ram0 + 0x3000) = 0;
    setup_real_mode(v, 0x1500);
    EXPECT(run_skip_irq(v) == HV_SUCCESS && (rvmcs(v, VMCS_RO_EXIT_REASON) & 0xFFFF) == VMX_REASON_EPT_VIOLATION,
           "write to RO page trapped with EPT_VIOLATION (reason %" PRIu64 ")",
           rvmcs(v, VMCS_RO_EXIT_REASON) & 0xFFFF);
    /* Restore RW permission -> write succeeds again */
    EXPECT(hv_vm_protect(0x3000, 4096, HV_MEMORY_READ | HV_MEMORY_WRITE | HV_MEMORY_EXEC) == HV_SUCCESS, "hv_vm_protect(RW)");
    EXPECT(hv_vcpu_invalidate_tlb(v) == HV_SUCCESS, "hv_vcpu_invalidate_tlb after RW");
    EXPECT(run_skip_irq(v) == HV_SUCCESS && (rvmcs(v, VMCS_RO_EXIT_REASON) & 0xFFFF) == VMX_REASON_HLT &&
           *(uint16_t *)(ram0 + 0x3000) == 0x1234,
           "post-RW store succeeded");

    /* Stage 8: hv_vcpu_get_exec_time + hv_vcpu_read_msr(IA32_TSC) */
    printf("stage 8: hv_vcpu_get_exec_time & hv_vcpu_read_msr(IA32_TSC)\n");
    uint64_t exec0 = 0, exec1 = 0;
    EXPECT(hv_vcpu_get_exec_time(v, &exec0) == HV_SUCCESS && exec0 > 0,
           "hv_vcpu_get_exec_time reported %" PRIu64 " ticks (> 0)", exec0);
    /* Short busy loop (mov cx, 4000; 1: loop 1b; hlt) so exec_time strictly increases. */
    const uint8_t code_loop[] = { 0xB9, 0xA0, 0x0F, 0xE2, 0xFE, 0xF4 };
    memcpy(ram0 + 0x1600, code_loop, sizeof(code_loop));
    setup_real_mode(v, 0x1600);
    EXPECT(run_skip_irq(v) == HV_SUCCESS && (rvmcs(v, VMCS_RO_EXIT_REASON) & 0xFFFF) == VMX_REASON_HLT,
           "busy-loop guest reached HLT");
    EXPECT(hv_vcpu_get_exec_time(v, &exec1) == HV_SUCCESS && exec1 > exec0,
           "hv_vcpu_get_exec_time increased: %" PRIu64 " -> %" PRIu64, exec0, exec1);

    uint64_t tscA = 0, tscB = 0;
    EXPECT(hv_vcpu_read_msr(v, 0x10 /* IA32_TSC */, &tscA) == HV_SUCCESS && tscA > 0,
           "hv_vcpu_read_msr(IA32_TSC) returned non-zero 0x%" PRIx64, tscA);
    const int64_t deltaOff = 0x0000010000000000LL;
    EXPECT(hv_vcpu_set_tsc_relative(v, deltaOff) == HV_SUCCESS, "hv_vcpu_set_tsc_relative(+0x10000000000)");
    setup_real_mode(v, 0x1600);
    EXPECT(run_skip_irq(v) == HV_SUCCESS, "guest ran with relative TSC offset");
    EXPECT(hv_vcpu_read_msr(v, 0x10 /* IA32_TSC */, &tscB) == HV_SUCCESS &&
           (int64_t)(tscB - tscA) >= deltaOff - 0x10000000LL,
           "hv_vcpu_read_msr(IA32_TSC) reflects offset: delta=0x%" PRIx64, (uint64_t)(tscB - tscA));
    hv_vcpu_set_tsc_relative(v, 0);

    /* Stage 9: 2 MiB superpage NPT mapping + sub-page protect split + unmap */
    printf("stage 9: 2 MiB large-page NPT + sub-page split\n");
    const size_t k2M = 2u * 1024u * 1024u;
    const uint64_t kLargeGpa = 0x00200000ull; /* 2 MiB aligned GPA */
    mach_vm_address_t spAddr = 0;
    int usedSuperpage = 1;
    kr = mach_vm_allocate(mach_task_self(), &spAddr, k2M, VM_FLAGS_ANYWHERE | VM_FLAGS_SUPERPAGE_SIZE_2MB);
    if (kr != KERN_SUCCESS) {
        usedSuperpage = 0;
        kr = mach_vm_allocate(mach_task_self(), &spAddr, k2M, VM_FLAGS_ANYWHERE);
    }
    EXPECT(kr == KERN_SUCCESS, "allocated 2 MiB buffer (superpage=%d)", usedSuperpage);
    uint8_t *spBuf = (uint8_t *)(uintptr_t)spAddr;
    memset(spBuf, 0, k2M);
    EXPECT(hv_vm_map(spBuf, kLargeGpa, k2M, HV_MEMORY_READ | HV_MEMORY_WRITE | HV_MEMORY_EXEC) == HV_SUCCESS,
           "hv_vm_map 2 MiB aligned at GPA 0x200000");
    /* Put a tiny guest in low RAM (CS:0) using unreal/32-bit? Even simpler: map spBuf also testable via DS base=0x200000! */
    /* mov word ptr [0x1000], 0xBEEF; hlt  (with DS.base = 0x200000 -> GPA 0x201000!) */
    const uint8_t code_2m[] = { 0xC7, 0x06, 0x00, 0x10, 0xEF, 0xBE, 0xF4 };
    memcpy(ram0 + 0x1700, code_2m, sizeof(code_2m));
    setup_real_mode(v, 0x1700);
    wvmcs(v, VMCS_GUEST_DS_BASE, kLargeGpa);
    EXPECT(run_skip_irq(v) == HV_SUCCESS && (rvmcs(v, VMCS_RO_EXIT_REASON) & 0xFFFF) == VMX_REASON_HLT &&
           *(uint16_t *)(spBuf + 0x1000) == 0xBEEF,
           "store through 2 MiB NPT page landed (0x%04x)", *(uint16_t *)(spBuf + 0x1000));
    /* Protect a single 4 KiB page inside the 2 MiB range RO -> exercises 2 MiB -> 4 KiB split! */
    EXPECT(hv_vm_protect(kLargeGpa + 0x1000, PAGE, HV_MEMORY_READ | HV_MEMORY_EXEC) == HV_SUCCESS,
           "hv_vm_protect single 4 KiB page inside 2 MiB range (split)");
    *(uint16_t *)(spBuf + 0x1000) = 0;
    setup_real_mode(v, 0x1700);
    wvmcs(v, VMCS_GUEST_DS_BASE, kLargeGpa);
    EXPECT(run_skip_irq(v) == HV_SUCCESS && (rvmcs(v, VMCS_RO_EXIT_REASON) & 0xFFFF) == VMX_REASON_EPT_VIOLATION,
           "write to split 4 KiB RO page trapped with EPT_VIOLATION (reason %" PRIu64 ")",
           rvmcs(v, VMCS_RO_EXIT_REASON) & 0xFFFF);
    /* Adjacent 4 KiB page inside the same 2 MiB range (0x202000) must still be writable! */
    const uint8_t code_2m_adj[] = { 0xC7, 0x06, 0x00, 0x20, 0xFE, 0xCA, 0xF4 };
    memcpy(ram0 + 0x1740, code_2m_adj, sizeof(code_2m_adj));
    setup_real_mode(v, 0x1740);
    wvmcs(v, VMCS_GUEST_DS_BASE, kLargeGpa);
    EXPECT(run_skip_irq(v) == HV_SUCCESS && (rvmcs(v, VMCS_RO_EXIT_REASON) & 0xFFFF) == VMX_REASON_HLT &&
           *(uint16_t *)(spBuf + 0x2000) == 0xCAFE,
           "sibling page inside split 2 MiB range still writable (0x%04x)", *(uint16_t *)(spBuf + 0x2000));
    EXPECT(hv_vm_unmap(kLargeGpa, k2M) == HV_SUCCESS, "hv_vm_unmap 2 MiB range");
    mach_vm_deallocate(mach_task_self(), spAddr, k2M);

    /* Stage 10: 32 concurrent vCPUs in one VM (unblocks 16C/32T hosts > 16 vCPUs) */
    printf("stage 10: 32 concurrent vCPUs in one VM\n");
    ram0[0x1800] = 0xF4; /* hlt */
    enum { kExtraVcpus = 31 }; /* + main thread's vCPU 0 = 32 concurrent vCPUs */
    pthread_t th[kExtraVcpus];
    smp_arg_t args[kExtraVcpus];
    pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
    pthread_cond_t  cv = PTHREAD_COND_INITIALIZER;
    int ready = 0, go = 0;
    for (int i = 0; i < kExtraVcpus; i++) {
        memset(&args[i], 0, sizeof(args[i]));
        args[i].idx     = (unsigned)(i + 1);
        args[i].codeOff = 0x1800;
        args[i].mu      = &mu;
        args[i].cv      = &cv;
        args[i].ready   = &ready;
        args[i].go      = &go;
        args[i].total   = kExtraVcpus;
        pthread_create(&th[i], NULL, smp_worker, &args[i]);
    }
    pthread_mutex_lock(&mu);
    while (ready < kExtraVcpus)
        pthread_cond_wait(&cv, &mu);
    go = 1;
    pthread_cond_broadcast(&cv);
    pthread_mutex_unlock(&mu);
    int createdOk = 0, ranOk = 0;
    for (int i = 0; i < kExtraVcpus; i++) {
        pthread_join(th[i], NULL);
        if (args[i].err == HV_SUCCESS)
            createdOk++;
        if (args[i].ok)
            ranOk++;
    }
    EXPECT(createdOk == kExtraVcpus && ranOk == kExtraVcpus,
           "32 concurrent vCPUs created and halted (%d/%d extra created, %d/%d halted)",
           createdOk, kExtraVcpus, ranOk, kExtraVcpus);

    hv_vcpu_destroy(v);
    hv_vm_destroy();
    munmap(ram0, 64 * 1024);
    munmap(ram1, 64 * 1024);

    if (failures) {
        printf("FAIL: %d check(s) failed\n", failures);
        return 1;
    }
    printf("PASS: all 10 clean-room E2E hardware checks passed\n");
    return 0;
}

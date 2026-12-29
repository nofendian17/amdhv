/*
 * HvVmObjects.hpp - the front end's VM/vCPU objects.
 *
 * HvVm/HvVcpu mirror the framework's per-task model: shared pages, capability
 * words, APIC models and the SVM core objects behind them. Data only — behavior
 * (trap handlers, sync, lifecycle) lives in Frontend.cpp.
 */
#ifndef AMDHV_HV_VM_OBJECTS_HPP
#define AMDHV_HV_VM_OBJECTS_HPP

#include <stdint.h>

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>

#include "ApicState.hpp"
#include "AMDHV.hpp"
#include "SharedPageLayout.hpp"
#include "Vm.hpp"
#include "VmcsCaps.hpp"

namespace amdhv {
namespace hv {
namespace detail {

/* ---- VM / vCPU objects (mirror the framework's shared-page model) ---- */
struct HvVm;

struct HvVcpu {
    HvVm *vm;
    uint32_t id;
    volatile SInt32 refs;   /* pins held by thread traps / teardown (vcpuPin in Frontend.cpp) */
    bool     dying;         /* destroy or task teardown claimed it: no new pins, freed at refs == 0 */
    uint8_t *rw;       /* kernel address of this vCPU's rw slice */
    uint8_t *ro;
    com_amdhv_AMDHVVm *cpu;   /* the vCPU object of the SVM core, joined to vm->shared */
    AMDHVRunIn  in;      /* run-call buffers live here, not on the kernel stack */
    AMDHVRunOut out;
    AMDHVFpuState fpu;
    uint8_t *msrPage;          /* this vCPU's 4 KiB page in the ro area: managed MSR list, 16-byte entries {msr, value} */
    uint32_t nManaged;
    bool     cpuidPending;     /* last exit was CPUID: filter the guest's answer before re-entry */
    uint32_t cpuidLeaf;
    uint32_t cpuidSub;
    uint64_t idleNs;           /* cumulative HLT idle time, published at ro+8 for hv_vcpu_get_idle_time */
    uint64_t haltSince;        /* mach_absolute_time of the last HLT exit; 0 while the vCPU is not halted */
    uint64_t cr2Page;          /* CR2 word as this driver last left it; different value means client write (injected #PF) */
    uint64_t tprPage;          /* TPR word as this driver last left it; client's write is applied when it differs */
    bool     tprLogged;        /* log the client's first TPR-shadow use once */
    uint8_t  managedIdx[256];  /* position in list -> MSR cache index, 0 = hole */
    amdhv::apic::LapicState lapic;  /* in-kernel APIC state of this vCPU */
    uint64_t applied[144];          /* last value handed to the core for each MSR cache index */
    uint8_t  appliedKnown[144];
    uint64_t procCtls;              /* cached VMCS processor-based controls (0x4002) for NMI-window check */
};

struct HvVm {
    HvVm   *clockNext;                /* next live VM for the wake-time clock repair (gTargetLock) */
    IOLock *lock;
    volatile int inFlight;             /* traps currently holding this VM (guarded by gTargetLock) */
    bool     dying;                    /* teardown has claimed it; new traps must fail (guarded by gTargetLock) */
    IOBufferMemoryDescriptor *md[3];   /* rw, ro, commpage */
    IOMemoryMap *map[3];
    uint8_t *kva[3];
    com_amdhv_AMDHVVmShared *shared;   /* nested page tables and guest memory pinned from the client */
    uint32_t fpStride;                 /* bytes per vCPU in the two FP-state arrays */
    uint32_t roArrOff;                 /* offset of per-vCPU 4 KiB pages (managed MSR lists) in the ro area */
    IOLock  *tscLock;                  /* serialises vm_sync_tsc with a run's TSC decision */
    uint64_t clockHostTscLoss;
    bool     apicAccel;                /* created with HV_VM_ACCEL_APIC (opt-in, see gApicAccel) */
    uint64_t caps[amdhv::vmx::CAP_COUNT];  /* VMX capability words this VM's client was shown (HV_VMX_CAP_*) */
    amdhv::apic::IoApicState ioapic;        /* in-kernel APIC state (opt-in VMs) */
    uint64_t        apicBusFreq;            /* last hv_vm_set_apic_bus_freq value (Hz), 0 = never set */
    amdhv::apic::AtpicState atpic[2];       /* primary and secondary 8259A */
    HvVcpu *vcpu[kMaxVcpus];
    uint32_t nVcpus;
};

} // namespace detail
} // namespace hv
} // namespace amdhv

#endif /* AMDHV_HV_VM_OBJECTS_HPP */

/*
 * FrontendInternal.hpp - internal data model for the Hypervisor.framework front end.
 *
 * Separation of concerns:
 *   - This header owns the shared-page layout constants and the VM/vCPU data structures
 *     (the "shape" the framework expects).
 *   - Frontend.cpp owns behavior: trap handlers, state sync, registration, and lifecycle.
 *
 * Keeping layout/types here makes the trap logic easier to read without scrolling past
 * offset tables and struct definitions.
 */
#ifndef AMDHV_FRONTEND_INTERNAL_HPP
#define AMDHV_FRONTEND_INTERNAL_HPP

#include <mach/kern_return.h>
#include <stdint.h>

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>

#include "ApicState.hpp"
#include "AMDHV.hpp"
#include "Vm.hpp"
#include "VmcsCaps.hpp"

namespace amdhv {
namespace hv {
namespace detail {

/* ---- Framework return codes (hv_return_t values expected by Hypervisor.framework) ---- */
constexpr kern_return_t kHvOk          = 0;
constexpr kern_return_t kHvError       = (kern_return_t)0xfae94001;
constexpr kern_return_t kHvBusy        = (kern_return_t)0xfae94002;
constexpr kern_return_t kHvBadArg      = (kern_return_t)0xfae94003;
constexpr kern_return_t kHvNoRes       = (kern_return_t)0xfae94005;
constexpr kern_return_t kHvNoDev       = (kern_return_t)0xfae94006;
constexpr kern_return_t kHvDenied      = (kern_return_t)0xfae94007;
constexpr kern_return_t kHvFault       = (kern_return_t)0xfae94008;
constexpr kern_return_t kHvUnsupported = (kern_return_t)0xfae9400f;

/* Entitlement AppleHV requires before hv_vm_create(); the legacy name is accepted too. */
constexpr const char *kHypervisorEntitlement       = "com.apple.security.hypervisor";
constexpr const char *kLegacyHypervisorEntitlement = "com.apple.vm.hypervisor";

/* ---- Shared-page layout (fixed by the framework ABI) ---- */
constexpr unsigned kMaxVcpus   = 64;
constexpr uint32_t kRwSlice    = 0xe18;                 /* per-vCPU rw slice size */
constexpr uint32_t kRoSlice    = 0x6d8;                 /* per-vCPU ro slice size */
constexpr uint32_t kRwFpOff    = kMaxVcpus * kRwSlice;   /* 0x38600 */
constexpr uint32_t kRoFpOff    = kMaxVcpus * kRoSlice;   /* 0x1b600 */
constexpr uint32_t kCacheSlots = 93;                     /* slots 0..92 live in the rw slice; rest is kernel-owned */

/* rw slice offsets */
constexpr uint32_t kRwMsrVal      = 0x7d0;
constexpr uint32_t kRwMsrValid    = 0xc50;               /* 3 words */
constexpr uint32_t kRwValid       = 0x2f0;
constexpr uint32_t kRwDirty       = 0x300;               /* 2 words each */
constexpr uint32_t kRwRegs        = 0xc80;               /* register array */
constexpr uint32_t kRwTscRelative = 0xc78;               /* hv_vcpu_set_tsc_relative value, applied when flag 0x100 is set */

/* ro slice offsets (arrays are unaligned) */
constexpr uint32_t kRoMsrPos   = 0x58;                  /* one byte per MSR index, 0xff = not managed */
constexpr uint32_t kRoSynced   = 0xe8;
constexpr uint32_t kRoCapMin   = 0xf1;
constexpr uint32_t kRoCapMax   = 0x3d9;
constexpr uint32_t kRoCapValid = 0x6c1;

constexpr uint32_t kInfoBytes = 0x118;

/* ---- VM / vCPU objects (mirror the framework's shared-page model) ---- */
struct HvVm;

struct HvVcpu {
    HvVm *vm;
    uint32_t id;
    uint8_t *rw;       /* kernel address of this vCPU's rw slice */
    uint8_t *ro;
    com_amdhv_AMDHVVm *cpu;   /* the vCPU object of the SVM core, joined to vm->shared */
    AMDHVRunIn  in;      /* run-call buffers live here, not on the kernel stack */
    AMDHVRunOut out;
    AMDHVFpuState fpu;
    uint8_t *msrPage;          /* this vCPU's 4 KiB page in the ro area: managed MSR list, 16-byte entries {msr, value} */
    uint32_t nManaged;
    bool     cpuidPending;     /* last exit was CPUID leaf 7 subleaf 0: answer loses PKU/OSPKE on the way back in */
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
};

struct HvVm {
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

#endif /* AMDHV_FRONTEND_INTERNAL_HPP */

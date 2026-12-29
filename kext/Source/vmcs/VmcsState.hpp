/*
 * VmcsState.hpp - the "VMCS" a Hypervisor.framework client sees, implemented on top of a VMCB.
 *
 * A client calls hv_vmx_vcpu_write_vmcs(field, value) and hv_vmx_vcpu_read_vmcs(field, &value) and
 * sets execution controls (CPU_BASED, PIN_BASED, exception bitmap, ...). On AMD there is no VMCS: the guest
 * state lives in the VMCB and "controls" are intercept bits. This class keeps a shadow value for every field,
 * forwards state fields to/from the VMCB, and turns the control fields into intercepts right before VMRUN.
 *
 * Pure C++ over a caller-owned Vmcb buffer, tested on the host (tests/vmcs_state_test.cpp).
 *
 * Known gaps (documented in docs/CAPABILITIES.md): CR0/CR4 read shadows, MSR/IO bitmaps given by the
 * guest (we intercept all MSRs and, when I/O exiting is on, all ports), VPID, posted interrupts.
 * NMI-window exiting is answered by the front end, which reports the window as open at once.
 */
#ifndef AMDHV_VMCSSTATE_HPP
#define AMDHV_VMCSSTATE_HPP

#include <string.h>

#include "../../../include/AMDHVShared.h"
#include "CleanBits.hpp"
#include "RipAdvance.hpp"
#include "MsrMap.hpp"
#include "VmxMap.hpp"
#include "VmcsCaps.hpp"

namespace amdhv {
namespace vmx {

/* The VMCS fields this class treats specially. */
enum : uint32_t {
    F_PIN_BASED          = 0x4000,
    F_CPU_BASED          = 0x4002,
    F_EXC_BITMAP         = 0x4004,
    F_VMEXIT_CONTROLS    = 0x400c,
    F_VMENTRY_CONTROLS   = 0x4012,
    F_VMENTRY_IRQ_INFO   = 0x4016,
    F_VMENTRY_EXC_ERROR  = 0x4018,
    F_VMENTRY_INSTR_LEN  = 0x401a,
    F_TPR_THRESHOLD      = 0x401c,
    F_CPU_BASED2         = 0x401e,
    F_CR0_MASK           = 0x6000,
    F_CR4_MASK           = 0x6002,
    F_GUEST_CR0          = 0x6800,
    F_GUEST_CR3          = 0x6802,
    F_GUEST_CR4          = 0x6804,
    F_RO_INSTR_ERROR     = 0x4400,
    F_RO_EXIT_REASON     = 0x4402,
    F_RO_IRQ_INFO        = 0x4404,
    F_RO_IRQ_ERROR       = 0x4406,
    F_RO_IDT_INFO        = 0x4408,
    F_RO_IDT_ERROR       = 0x440a,
    F_RO_INSTR_LEN       = 0x440c,
    F_RO_QUALIFICATION   = 0x6400,
    F_RO_GUEST_LIN_ADDR  = 0x640a,
    F_RO_GUEST_PHYS      = 0x2400,
    F_GUEST_INTERRUPTIBILITY = 0x4824,
    F_GUEST_ACTIVITY     = 0x4826,
    F_GUEST_EFER         = 0x2806,
    F_GUEST_SS_AR        = 0x4818,
    F_GUEST_DR7          = 0x681a,
    F_GUEST_RIP          = 0x681e,
    F_GUEST_RFLAGS       = 0x6820
};

/* CPU_BASED (primary processor-based) execution controls, Intel SDM Vol. 3, table 24-6. */
enum : uint32_t {
    CPU_INTR_WINDOW   = 1u << 2,
    CPU_TSC_OFFSETING = 1u << 3,
    CPU_HLT_EXIT      = 1u << 7,
    CPU_INVLPG_EXIT   = 1u << 9,
    CPU_MWAIT_EXIT    = 1u << 10,
    CPU_RDPMC_EXIT    = 1u << 11,
    CPU_RDTSC_EXIT    = 1u << 12,
    CPU_CR3_LOAD_EXIT = 1u << 15,
    CPU_CR3_STORE_EXIT = 1u << 16,
    CPU_CR8_LOAD_EXIT = 1u << 19,
    CPU_CR8_STORE_EXIT = 1u << 20,
    CPU_TPR_SHADOW    = 1u << 21,
    CPU_MOV_DR_EXIT   = 1u << 23,
    CPU_IO_EXIT       = 1u << 24,
    CPU_IO_BITMAPS    = 1u << 25,
    CPU_MONITOR_EXIT  = 1u << 29,
    CPU_PAUSE_EXIT    = 1u << 30
};
/* CPU_BASED2 */
enum : uint32_t { CPU2_WBINVD_EXIT = 1u << 6 };
/* VM-entry controls */
enum : uint32_t { ENTRY_IA32E_GUEST = 1u << 9 };

/* VMCB intercept bits that are not named in VMCB.hpp. Vector 3 = VMCB 0x00C, vector 4 = 0x010. */
enum : uint32_t {
    V3_VINTR   = 1u << 4,
    V3_RDTSC   = 1u << 14,
    V3_RDPMC   = 1u << 15,
    V3_PAUSE   = 1u << 23,
    V3_INVLPG  = 1u << 25
};
enum : uint32_t { V4_RDTSCP_BIT = 1u << 7, V4_XSETBV_BIT = 1u << 13 };

/* CR4.VMXE: Intel clients (QEMU's HVF backend) always set it in the guest CR4 and hide it with the CR4 mask/shadow. It
 * is reserved on AMD and makes VMRUN fail with VMEXIT_INVALID, so it never reaches the VMCB; the field remembers it. */
constexpr uint64_t CR4_VMXE = 1ull << 13;
/* CR0.NW without CD is illegal guest state on AMD (VMRUN fails with VMEXIT_INVALID); Intel accepts it in a VMCS, and
 * the Android emulator (QEMU's HVF backend) writes exactly that on reset. NW is kept in the field and dropped from the VMCB. */
constexpr uint64_t CR0_NW = 1ull << 29;
constexpr uint64_t CR0_CD = 1ull << 30;
constexpr uint64_t EFER_LME = 1ull << 8;
constexpr uint64_t EFER_LMA = 1ull << 10;
constexpr uint32_t INT_CTL_V_IRQ = 1u << 8;
constexpr uint32_t INT_CTL_V_IGN_TPR = 1u << 20;
constexpr uint64_t CR0_PE = 1ull << 0;
constexpr uint64_t CR0_MP = 1ull << 1;
constexpr uint64_t CR0_TS = 1ull << 3;
constexpr uint64_t RFLAGS_VM = 1ull << 17;
constexpr uint64_t DR7_GD = 1ull << 13;
constexpr uint32_t SEG_DPL_MASK = 3u << 5;

enum : unsigned { EXC_DB = 1, EXC_AC = 17, EXC_MC = 18 };
constexpr uint32_t kHostInterceptedExceptions = (1u << EXC_DB) | (1u << EXC_AC) | (1u << EXC_MC);

enum Result { R_OK = 0, R_INVALID_FIELD, R_READ_ONLY };

static inline uint8_t intelCpl(uint64_t cr0, uint64_t rflags, unsigned ssDpl)
{
    if (!(cr0 & CR0_PE))
        return 0;
    if (rflags & RFLAGS_VM)
        return 3;
    return (uint8_t)(ssDpl & 3);
}

/**
 * @brief Translate a VMX event-injection word into the VMCB format.
 *
 * @param info Info word describing the exit.
 * @param isSoftware Whether the exception is software-generated.
 *
 * @return The uint32_t result.
 */
static inline uint32_t eventInjFromVmx(uint32_t info, bool *isSoftware)
{
    *isSoftware = false;
    if (!(info & (1u << 31)))
        return 0;
    uint32_t vector = info & 0xFF;
    uint32_t type   = (info >> 8) & 7;
    uint32_t svm;
    /* AMD APM 15.20 Table 15-11 allows only SVM types 0/2/3/4. Intel VMX type 6 is a software
     * exception (#BP/#OF): SVM type 3 delivers it as an exception (INT3/INTO trap) with no DPL check,
     * matching the fact that #BP/#OF succeed at any CPL. Type 5 (ICEBP/INT1) has no SVM equivalent;
     * SVM type 4 (software interrupt) is used so the privileged-software-exception DPL check applies,
     * and the INTn skip keeps the instruction from being re-executed. */
    switch (type) {
    case 0: svm = 0; break;
    case 2: svm = 2; break;
    case 3: svm = 3; break;
    case 4: svm = 4; *isSoftware = true; break;
    case 5: svm = 4; *isSoftware = true; break;
    case 6: svm = 3; *isSoftware = true; break;
    default: return 0;
    }
    return (1u << 31) | ((info & (1u << 11)) ? (1u << 11) : 0) | (svm << 8) | vector;
}

class VmcsState {
public:
    VmcsState() : fVmcb(nullptr), fTprShadow(true) { init(); }
    explicit VmcsState(amdhv::vmcb::Vmcb *vmcb) : fVmcb(vmcb), fTprShadow(true) { init(); }

    void attach(amdhv::vmcb::Vmcb *vmcb) { fVmcb = vmcb; }
    void reset()
    {
        memset(fShadow, 0, sizeof(fShadow));
        memset(fDr, 0, sizeof(fDr));
        fTscAux = 0;
        fCpuBased = fCpuBased2 = fExcBitmap = fTprThreshold = 0;
        fCr0Mask = fCr4Mask = 0;
        fVmEntryControls = fVmEntryIrqInfo = fVmEntryExcError = fVmEntryInstrLen = 0;
    }

    /*
     * VMCB clean bits. The caller marks all groups clean after a successful VMRUN, and markAllDirty()
     * when the vCPU moves to another CPU. Every write through this class clears the group it touches;
     * applyControls() does the same for the fields it writes directly. Only call markAllClean() when
     * the CPU reports VMCB_CLEAN, otherwise the field must stay 0.
     */
    void markDirty(unsigned bit)
    {
        if (bit < 32)
            fVmcb->control.clean &= ~(1u << bit);
    }
    void markAllDirty() { fVmcb->control.clean = 0; }
    void markAllClean() { fVmcb->control.clean = amdhv::vmcb::kCleanableMask; }

    /* Whether the TPR shadow is offered to clients of this VM (Frontend.cpp's gTprShadow). It only affects which
     * control bits are accepted: the shadow itself keeps working if a client sets it while the switch is off. */
    void setTprShadow(bool on) { fTprShadow = on; }

    /* IA32_TSC_AUX of the guest (RDTSCP): the kext puts it in the real MSR while the guest runs. 32 bits. */
    uint64_t tscAux() const { return fTscAux; }
    void     setTscAux(uint64_t v) { fTscAux = v & 0xFFFFFFFFull; }

    /* Pause intercept filtering (AMD APM Vol. 2, 15.14.4). Only the fields the CPU reports are used. */
    void setPauseFilter(bool count, bool thresh) { fPauseFilter = count; fPauseThresh = thresh; }

    /* DR0-DR3 of the guest. The kext loads them into the CPU around VMRUN, VMRUN itself does not. */
    uint64_t dr(unsigned i) const { return fDr[i & 3]; }
    void     setDr(unsigned i, uint64_t v) { fDr[i & 3] = v; }

    Result read(uint32_t enc, uint64_t *out) const
    {
        int idx = fieldIndex(enc);
        if (idx < 0 && !isExtField(enc))
            return R_INVALID_FIELD;
        switch (enc) {
        case F_CPU_BASED:       *out = fCpuBased;       return R_OK;
        case F_CPU_BASED2:      *out = fCpuBased2;      return R_OK;
        case F_EXC_BITMAP:      *out = fExcBitmap;      return R_OK;
        case F_TPR_THRESHOLD:   *out = fTprThreshold;   return R_OK;
        case F_CR0_MASK:        *out = fCr0Mask;        return R_OK;
        case F_CR4_MASK:        *out = fCr4Mask;        return R_OK;
        case F_VMENTRY_CONTROLS: *out = fVmEntryControls; return R_OK;
        case F_VMENTRY_IRQ_INFO: *out = fVmEntryIrqInfo;  return R_OK;
        case F_VMENTRY_EXC_ERROR: *out = fVmEntryExcError; return R_OK;
        case F_VMENTRY_INSTR_LEN: *out = fVmEntryInstrLen; return R_OK;
        default: break;
        }
        StateMap m = mapField(enc);
        switch (m.kind) {
        case KIND_EXT_DR:
            *out = fDr[m.vmcbOff];
            return R_OK;
        case KIND_VMCB: {
            uint64_t v = loadBytes(m.vmcbOff, m.vmcbSize);
            if (enc == F_GUEST_CR4)
                v |= fShadow[idx] & CR4_VMXE;
            else if (enc == F_GUEST_CR0)
                v |= fShadow[idx] & CR0_NW;
            *out = v & mask(fieldBytes(enc));
            return R_OK;
        }
        case KIND_SEG_AR: {
            uint32_t ar = arFromAttrib((uint16_t)loadBytes(m.vmcbOff, 2));
            if (enc == F_GUEST_SS_AR)
                ar = (ar & ~SEG_DPL_MASK) | ((uint32_t)fVmcb->save.cpl << 5);
            *out = ar;
            return R_OK;
        }
        case KIND_EFER:
            *out = loadBytes(m.vmcbOff, 8) & ~amdhv::vmcb::EFER_SVME;     /* SVME is ours, the guest never sees it */
            return R_OK;
        case KIND_READONLY:
        case KIND_SHADOW:
        default:
            if (enc == F_GUEST_INTERRUPTIBILITY) {
                /*
                 * Hide STI/MOV-SS shadow from the client. AMD SVM can latch VMCB interrupt shadow
                 * (bit 0) across an intercepted HLT (instruction not retired), and VZ will not inject
                 * while it sees the shadow, creating a permanent post-S3 HLT storm. NMI blocking
                 * (VMX bit 3) remains visible.
                 */
                *out = fShadow[idx] & ~3ull;
                return R_OK;
            }
            *out = fShadow[idx];
            return R_OK;
        }
    }

    Result write(uint32_t enc, uint64_t value)
    {
        if (enc != F_GUEST_SS_AR && enc != F_GUEST_CR0 && enc != F_GUEST_RFLAGS)
            return store(enc, value);
        const uint64_t cplModeBefore = cplModeBits();
        const Result r = store(enc, value);
        if (r != R_OK)
            return r;
        if (enc == F_GUEST_SS_AR)
            setCpl(intelCpl(fVmcb->save.cr0, fVmcb->save.rflags, ((uint32_t)value & SEG_DPL_MASK) >> 5));
        else if (cplModeBits() != cplModeBefore)
            setCpl(intelCpl(fVmcb->save.cr0, fVmcb->save.rflags, (fVmcb->save.ss.attrib & SEG_DPL_MASK) >> 5));
        return r;
    }

    bool clientInterceptsException(unsigned vector) const { return vector < 32 && ((fExcBitmap >> vector) & 1); }

    /* An intercepted instruction that the VMM will complete/skip (HLT, MWAIT, ...) consumes the
     * one-instruction interrupt shadow, but SVM may leave VMCB interrupt shadow latched across the
     * intercept. Clear STI/MOV-SS shadow bits (VMX 0-1 / SVM bit 0) and keep NMI blocking (VMX bit 3). */
    void clearInterruptShadow()
    {
        fVmcb->control.intState &= ~1u;     /* SVM VMCB interrupt shadow (bit 0) */
        const int idx = fSlot[S_INT];
        if (idx >= 0)
            fShadow[idx] &= ~3ull;          /* VMX interruptibility: STI/MOV-SS only */
    }

    void compensateHostTscLoss(uint64_t hostTscLoss)
    {
        if (hostTscLoss == fHostTscLoss)
            return;
        fVmcb->control.tscOffset += hostTscLoss - fHostTscLoss;
        fHostTscLoss = hostTscLoss;
        markDirty(amdhv::vmcb::CLEAN_INTERCEPTS);
    }
    void adoptHostTscLoss(uint64_t hostTscLoss) { fHostTscLoss = hostTscLoss; }
    void loadTscOffset(uint64_t offset, uint64_t hostTscLoss)
    {
        fVmcb->control.tscOffset = offset;
        fHostTscLoss = hostTscLoss;
        markDirty(amdhv::vmcb::CLEAN_INTERCEPTS);
    }

private:
    enum ShadowSlot : unsigned {
        S_INT = 0,
        S_ACTIVITY,
        S_CR0,
        S_CR4,
        S_VMENTRY_IRQ_INFO,
        S_RO_EXIT_REASON,
        S_RO_QUALIFICATION,
        S_RO_INSTR_LEN,
        S_RO_IRQ_INFO,
        S_RO_IRQ_ERROR,
        S_RO_GUEST_PHYS,
        S_RO_GUEST_LIN_ADDR,
        S_RO_IDT_INFO,
        S_RO_IDT_ERROR,
        S_COUNT
    };

    void init()
    {
        memset(fShadow, 0, sizeof(fShadow));
        memset(fDr, 0, sizeof(fDr));
        fTscAux = 0;
        fCpuBased = fCpuBased2 = fExcBitmap = fTprThreshold = 0;
        fCr0Mask = fCr4Mask = 0;
        fVmEntryControls = fVmEntryIrqInfo = fVmEntryExcError = fVmEntryInstrLen = 0;
        fSlot[S_INT]              = fieldIndex(F_GUEST_INTERRUPTIBILITY);
        fSlot[S_ACTIVITY]         = fieldIndex(F_GUEST_ACTIVITY);
        fSlot[S_CR0]              = fieldIndex(F_GUEST_CR0);
        fSlot[S_CR4]              = fieldIndex(F_GUEST_CR4);
        fSlot[S_VMENTRY_IRQ_INFO] = fieldIndex(F_VMENTRY_IRQ_INFO);
        fSlot[S_RO_EXIT_REASON]   = fieldIndex(F_RO_EXIT_REASON);
        fSlot[S_RO_QUALIFICATION] = fieldIndex(F_RO_QUALIFICATION);
        fSlot[S_RO_INSTR_LEN]     = fieldIndex(F_RO_INSTR_LEN);
        fSlot[S_RO_IRQ_INFO]      = fieldIndex(F_RO_IRQ_INFO);
        fSlot[S_RO_IRQ_ERROR]     = fieldIndex(F_RO_IRQ_ERROR);
        fSlot[S_RO_GUEST_PHYS]    = fieldIndex(F_RO_GUEST_PHYS);
        fSlot[S_RO_GUEST_LIN_ADDR] = fieldIndex(F_RO_GUEST_LIN_ADDR);
        fSlot[S_RO_IDT_INFO]      = fieldIndex(F_RO_IDT_INFO);
        fSlot[S_RO_IDT_ERROR]     = fieldIndex(F_RO_IDT_ERROR);
    }

    void cacheValue(uint32_t enc, uint64_t value)
    {
        switch (enc) {
        case F_CPU_BASED:         fCpuBased = (uint32_t)value;        break;
        case F_CPU_BASED2:        fCpuBased2 = (uint32_t)value;       break;
        case F_EXC_BITMAP:        fExcBitmap = (uint32_t)value;       break;
        case F_TPR_THRESHOLD:     fTprThreshold = (uint32_t)value;    break;
        case F_CR0_MASK:          fCr0Mask = value;                   break;
        case F_CR4_MASK:          fCr4Mask = value;                   break;
        case F_VMENTRY_CONTROLS:  fVmEntryControls = (uint32_t)value; break;
        case F_VMENTRY_IRQ_INFO:  fVmEntryIrqInfo = (uint32_t)value;  break;
        case F_VMENTRY_EXC_ERROR: fVmEntryExcError = (uint32_t)value; break;
        case F_VMENTRY_INSTR_LEN: fVmEntryInstrLen = (uint32_t)value; break;
        default: break;
        }
    }

    Result store(uint32_t enc, uint64_t value)
    {
        int idx = fieldIndex(enc);
        if (idx < 0 && !isExtField(enc))
            return R_INVALID_FIELD;
        StateMap m = mapField(enc);
        value &= mask(fieldBytes(enc));
        const uint64_t stored = value;
        /* A control field only accepts the bits AMDHV advertises (or the compatibility no-ops). Refusing the write is
         * better than shadowing a feature the kext cannot honour: the front end logs it, and a client that read the
         * capability word never sets those bits in the first place. */
        if (isControlField(enc) && !controlAllowed(enc, value, fTprShadow))
            return R_INVALID_FIELD;
        switch (m.kind) {
        case KIND_EXT_DR:
            fDr[m.vmcbOff] = value;
            return R_OK;
        case KIND_VMCB:
            if (enc == F_GUEST_CR4) {
                fShadow[idx] = value & CR4_VMXE;
                value &= ~CR4_VMXE;
            } else if (enc == F_GUEST_CR0) {
                fShadow[idx] = value & CR0_NW;
                if (!(value & CR0_CD))
                    value &= ~CR0_NW;
            } else if (enc == F_EXC_BITMAP) {
                fShadow[idx] = value;
                value |= kHostInterceptedExceptions;
            }
            storeBytes(m.vmcbOff, m.vmcbSize, value);
            cacheValue(enc, stored);
            return R_OK;
        case KIND_SEG_AR:
            storeBytes(m.vmcbOff, 2, attribFromAr((uint32_t)value));
            return R_OK;
        case KIND_EFER:
            storeBytes(m.vmcbOff, 8, value | amdhv::vmcb::EFER_SVME);
            return R_OK;
        case KIND_READONLY:
            return R_READ_ONLY;
        case KIND_SHADOW:
        default:
            if (enc == F_GUEST_INTERRUPTIBILITY) {
                /*
                 * Drop STI/MOV-SS shadow (VMX bits 0-1). SVM HLT intercepts do not retire the
                 * instruction, so the VMCB shadow (bit 0) can remain latched; VZ restores 0x4824
                 * on every run, which deadlocks post-S3 (HLT storm, interrupt injection blocked).
                 * NMI blocking (VMX bit 3) is preserved.
                 */
                value &= ~3ull;
                fVmcb->control.intState &= ~1u;
            }
            fShadow[idx] = value;
            cacheValue(enc, stored);
            return R_OK;
        }
    }

    uint64_t cplModeBits() const { return (fVmcb->save.cr0 & CR0_PE) | (fVmcb->save.rflags & RFLAGS_VM); }

    void setCpl(uint8_t cpl)
    {
        if (fVmcb->save.cpl == cpl)
            return;
        fVmcb->save.cpl = cpl;
        markDirty(amdhv::vmcb::CLEAN_SEG);
    }

public:
    /* The client uses the TPR shadow and has left CR8 accesses to the hardware (CR8-load exiting off). */
    bool tprShadowActive() const
    {
        return (fCpuBased & CPU_TPR_SHADOW) && !(fCpuBased & CPU_CR8_LOAD_EXIT);
    }
    /* TPR threshold, bits 3:0 (the class of the interrupt that waits for a lower TPR); 0 means "never exit". */
    uint32_t tprThreshold() const { return fTprThreshold & 0xF; }

    /* Convenience for the kext's own use. */
    uint64_t get(uint32_t enc) const { uint64_t v = 0; read(enc, &v); return v; }

    /*
     * Turns the control fields into VMCB intercepts and event injection. Call right before every VMRUN.
     * Intercepts the host needs to stay in control are always on, whatever the client asked for.
     */
    void applyControls()
    {
        using namespace amdhv::vmcb;
        Control &c = fVmcb->control;
        const uint32_t cpu  = fCpuBased;
        const uint32_t cpu2 = fCpuBased2;

        /* Always: host interrupts, NMI/SMI/INIT, triple fault, CPUID and INVD (VMX always exits on both). */
        uint32_t v3 = V3_INTR | V3_NMI | V3_SMI | V3_INIT | V3_CPUID | V3_INVD | V3_SHUTDOWN;
        uint32_t v4 = V4_VMRUN | V4_VMMCALL | V4_VMLOAD | V4_VMSAVE | V4_STGI | V4_CLGI | V4_SKINIT | V4_XSETBV_BIT;

        if (cpu & CPU_HLT_EXIT)     v3 |= V3_HLT;
        if (cpu & CPU_INVLPG_EXIT)  v3 |= V3_INVLPG;
        if (cpu & CPU_RDPMC_EXIT)   v3 |= V3_RDPMC;
        if (cpu & CPU_RDTSC_EXIT) {
            /* Intel: with RDTSC exiting, RDTSCP exits too. Leaving it out lets RDTSCP read the raw host TSC while the
             * client hands out its own virtual TSC for RDTSC: two clocks hours apart, and Windows' QPC goes negative. */
            v3 |= V3_RDTSC;
            v4 |= V4_RDTSCP_BIT;
        }
        if (cpu & CPU_PAUSE_EXIT)   v3 |= V3_PAUSE;
        v3 |= V3_IOIO;      /* Hypervisor.framework always hands port I/O to the client, whatever CPU_BASED says */
        v3 |= V3_MSR;                                              /* all MSRs exit; see Vm::fMsrpm for native ones */
        if (cpu & CPU_MWAIT_EXIT)   v4 |= V4_MWAIT;
        if (cpu & CPU_MONITOR_EXIT) v4 |= V4_MONITOR;
        if (cpu2 & CPU2_WBINVD_EXIT) v4 |= V4_WBINVD;

        /* Control registers: CR3/CR8 per control, CR0/CR4 writes when the client masks any bit of them. */
        uint32_t cr = 0;
        if (cpu & CPU_CR3_STORE_EXIT) cr |= 1u << 3;
        if (cpu & CPU_CR3_LOAD_EXIT)  cr |= 1u << (16 + 3);
        if (cpu & CPU_CR8_STORE_EXIT) cr |= 1u << 8;
        if (cpu & CPU_CR8_LOAD_EXIT)  cr |= 1u << (16 + 8);
        /*
         * TPR shadow: the guest's CR8 is V_TPR (VMRUN virtualizes it when V_INTR_MASKING is on) and a MOV to CR8 does not
         * exit, except while the client has a TPR threshold set: then the write is intercepted so Vm::run can compare
         * the new TPR with the threshold (Intel exits with "TPR below threshold" at that point).
         */
        if (tprShadowActive() && (fTprThreshold & 0xF))
            cr |= 1u << (16 + 8);
        const uint64_t cr0Mask = fCr0Mask;
        if (cr0Mask & (CR0_TS | CR0_MP)) cr |= 1u << (16 + 0);
        else if (cr0Mask)                v3 |= V3_CR0_SEL_WRITE;
        if (fCr4Mask) cr |= 1u << (16 + 4);

        /* Interrupt window: ask the CPU for a virtual interrupt and exit when the guest can take it. */
        if (cpu & CPU_INTR_WINDOW) {
            v3 |= V3_VINTR;
            c.intCtl |= INT_CTL_V_IRQ | INT_CTL_V_IGN_TPR;
        } else {
            c.intCtl &= ~(INT_CTL_V_IRQ | INT_CTL_V_IGN_TPR);
        }
        c.intCtl |= INT_CTL_V_INTR_MASKING;

        const uint32_t oldV3 = c.interceptVec3, oldV4 = c.interceptVec4;
        const uint32_t oldCr = c.interceptCr, oldDr = c.interceptDr, oldExc = c.interceptExc;
        /*
         * Pause filtering: a guest that spins on PAUSE should not exit on every iteration. The count is
         * loaded into an internal counter on VMRUN and decremented per PAUSE; the threshold (when the CPU
         * has it) resets the counter when the PAUSEs are far apart. Both fields are reserved when the CPU
         * does not report the feature, so they stay zero then.
         */
        const uint16_t oldPfc = c.pauseFilterCount, oldPft = c.pauseFilterThresh;
        c.pauseFilterCount  = ((cpu & CPU_PAUSE_EXIT) && fPauseFilter) ? 3000 : 0;
        c.pauseFilterThresh = ((cpu & CPU_PAUSE_EXIT) && fPauseThresh) ? 128 : 0;
        c.interceptVec3 = v3;
        c.interceptVec4 = v4;
        c.interceptCr   = cr;
        c.interceptDr   = (cpu & CPU_MOV_DR_EXIT) ? 0xFFFFFFFFu : 0;
        /* interceptExc is the client's exception bitmap (F_EXC_BITMAP maps onto it) plus the host's own vectors. */
        c.interceptExc = fExcBitmap | kHostInterceptedExceptions;
        if (oldV3 != c.interceptVec3 || oldV4 != c.interceptVec4 ||
            oldCr != c.interceptCr || oldDr != c.interceptDr || oldExc != c.interceptExc ||
            oldPfc != c.pauseFilterCount || oldPft != c.pauseFilterThresh)
            markDirty(CLEAN_INTERCEPTS);

        /* The EFER.LMA bit follows the "IA-32e mode guest" entry control, like VM entry does. */
        const uint64_t oldEfer = fVmcb->save.efer;
        uint64_t efer = oldEfer | EFER_SVME;
        if (fVmEntryControls & ENTRY_IA32E_GUEST) efer |= EFER_LMA; else efer &= ~EFER_LMA;
        if (efer != oldEfer) {
            fVmcb->save.efer = efer;
            markDirty(CLEAN_CR);
        }

        fVmcb->save.rflags |= 2;                        /* bit 1 is always set */

        /* Event injection. */
        bool soft = false;
        uint32_t ev = eventInjFromVmx(fVmEntryIrqInfo, &soft);
        c.eventInj    = ev;
        c.eventInjErr = fVmEntryExcError;
        if (ev && soft)
            c.nextRip = amdhv::rip::advanceRip(fVmcb->save.rip, fVmEntryInstrLen);
        /* Like VM entry: the valid bit is consumed, the event is injected once. */
        const uint32_t irqInfo = fVmEntryIrqInfo & ~(1u << 31);
        fVmEntryIrqInfo = irqInfo;
        const int irqIdx = fSlot[S_VMENTRY_IRQ_INFO];
        if (irqIdx >= 0)
            fShadow[irqIdx] = irqInfo;
    }

    /*
     * Fills the read-only exit fields after a #VMEXIT. `perm` is the NPT rights of the faulting page for NPF.
     * Returns false when the exit has no VMX equivalent (the caller injects #UD for SVM instructions).
     */
    bool recordExit(uint32_t nptPerm)
    {
        SvmExit in;
        in.code = fVmcb->control.exitCode;
        in.info1 = fVmcb->control.exitInfo1;
        in.info2 = fVmcb->control.exitInfo2;
        in.rip = fVmcb->save.rip;
        in.nextRip = fVmcb->control.nextRip;
        in.insnLen = fVmcb->control.insnLen;
        in.nptPerm = nptPerm;

        VmxExit out;
        bool ok = translateExit(in, &out);
        if (!ok)
            return false;

        setSlot(S_RO_EXIT_REASON, F_RO_EXIT_REASON, out.reason);
        setSlot(S_RO_QUALIFICATION, F_RO_QUALIFICATION, out.qual);
        setSlot(S_RO_INSTR_LEN, F_RO_INSTR_LEN, out.instrLen);
        setSlot(S_RO_IRQ_INFO, F_RO_IRQ_INFO, out.intrInfo);
        setSlot(S_RO_IRQ_ERROR, F_RO_IRQ_ERROR, out.intrError);
        setSlot(S_RO_GUEST_PHYS, F_RO_GUEST_PHYS, out.gpa);
        setSlot(S_RO_GUEST_LIN_ADDR, F_RO_GUEST_LIN_ADDR, out.guestLinear);
        /* Interrupted event delivery: SVM's EXITINTINFO has the same layout as VMX's IDT-vectoring information. */
        setSlot(S_RO_IDT_INFO, F_RO_IDT_INFO, fVmcb->control.exitIntInfo);
        setSlot(S_RO_IDT_ERROR, F_RO_IDT_ERROR, fVmcb->control.exitIntInfoErr);
        return true;
    }

    /* Fill the 55 VMCS fields returned by every run (AMDHV_RUN_FIELDS_LIST order) straight from
     * the VMCB and shadow, avoiding a fieldIndex+mapField lookup per field. */
    void readRunFields(uint64_t *out) const
    {
        using namespace amdhv::vmcb;
        static_assert(AMDHV_RUN_NFIELDS == 55, "readRunFields covers the run field list");
        out[0]  = shadowSlot(S_RO_EXIT_REASON);
        out[1]  = shadowSlot(S_RO_QUALIFICATION);
        out[2]  = shadowSlot(S_RO_INSTR_LEN);
        out[3]  = shadowSlot(S_RO_IRQ_INFO);
        out[4]  = shadowSlot(S_RO_IRQ_ERROR);
        out[5]  = shadowSlot(S_RO_IDT_INFO);
        out[6]  = shadowSlot(S_RO_IDT_ERROR);
        out[7]  = shadowSlot(S_RO_GUEST_PHYS);
        out[8]  = shadowSlot(S_RO_GUEST_LIN_ADDR);
        out[9]  = shadowSlot(S_INT) & ~3ull;
        out[10] = shadowSlot(S_ACTIVITY);
        out[11] = loadBytes(AMDHV_CTL_OFF(intCtl), 1);
        out[12] = loadBytes(AMDHV_SAVE_OFF(cr0), 8) | (shadowSlot(S_CR0) & CR0_NW);
        out[13] = loadBytes(AMDHV_SAVE_OFF(cr3), 8);
        out[14] = loadBytes(AMDHV_SAVE_OFF(cr4), 8) | (shadowSlot(S_CR4) & CR4_VMXE);
        out[15] = loadBytes(AMDHV_SAVE_OFF(efer), 8) & ~EFER_SVME;
        out[16] = loadBytes(AMDHV_SAVE_OFF(dr7), 8);
        out[17] = loadBytes(AMDHV_SAVE_OFF(cr2), 8);
        out[18] = fCpuBased;

        /* Segment selectors. */
        out[19] = loadBytes(AMDHV_SAVE_OFF(es) + offsetof(Seg, selector), 2);
        out[20] = loadBytes(AMDHV_SAVE_OFF(cs) + offsetof(Seg, selector), 2);
        out[21] = loadBytes(AMDHV_SAVE_OFF(ss) + offsetof(Seg, selector), 2);
        out[22] = loadBytes(AMDHV_SAVE_OFF(ds) + offsetof(Seg, selector), 2);
        out[23] = loadBytes(AMDHV_SAVE_OFF(fs) + offsetof(Seg, selector), 2);
        out[24] = loadBytes(AMDHV_SAVE_OFF(gs) + offsetof(Seg, selector), 2);
        out[25] = loadBytes(AMDHV_SAVE_OFF(ldtr) + offsetof(Seg, selector), 2);
        out[26] = loadBytes(AMDHV_SAVE_OFF(tr) + offsetof(Seg, selector), 2);

        /* Segment limits, GDTR/IDTR limits. */
        out[27] = loadBytes(AMDHV_SAVE_OFF(es) + offsetof(Seg, limit), 4);
        out[28] = loadBytes(AMDHV_SAVE_OFF(cs) + offsetof(Seg, limit), 4);
        out[29] = loadBytes(AMDHV_SAVE_OFF(ss) + offsetof(Seg, limit), 4);
        out[30] = loadBytes(AMDHV_SAVE_OFF(ds) + offsetof(Seg, limit), 4);
        out[31] = loadBytes(AMDHV_SAVE_OFF(fs) + offsetof(Seg, limit), 4);
        out[32] = loadBytes(AMDHV_SAVE_OFF(gs) + offsetof(Seg, limit), 4);
        out[33] = loadBytes(AMDHV_SAVE_OFF(ldtr) + offsetof(Seg, limit), 4);
        out[34] = loadBytes(AMDHV_SAVE_OFF(tr) + offsetof(Seg, limit), 4);
        out[35] = loadBytes(AMDHV_SAVE_OFF(gdtr) + offsetof(Seg, limit), 4);
        out[36] = loadBytes(AMDHV_SAVE_OFF(idtr) + offsetof(Seg, limit), 4);

        /* Segment access rights (SS gets its DPL from the VMCB CPL, like read()). */
        out[37] = arFromAttrib((uint16_t)loadBytes(AMDHV_SAVE_OFF(es) + offsetof(Seg, attrib), 2));
        out[38] = arFromAttrib((uint16_t)loadBytes(AMDHV_SAVE_OFF(cs) + offsetof(Seg, attrib), 2));
        {
            uint32_t ar = arFromAttrib((uint16_t)loadBytes(AMDHV_SAVE_OFF(ss) + offsetof(Seg, attrib), 2));
            out[39] = (ar & ~SEG_DPL_MASK) | ((uint32_t)fVmcb->save.cpl << 5);
        }
        out[40] = arFromAttrib((uint16_t)loadBytes(AMDHV_SAVE_OFF(ds) + offsetof(Seg, attrib), 2));
        out[41] = arFromAttrib((uint16_t)loadBytes(AMDHV_SAVE_OFF(fs) + offsetof(Seg, attrib), 2));
        out[42] = arFromAttrib((uint16_t)loadBytes(AMDHV_SAVE_OFF(gs) + offsetof(Seg, attrib), 2));
        out[43] = arFromAttrib((uint16_t)loadBytes(AMDHV_SAVE_OFF(ldtr) + offsetof(Seg, attrib), 2));
        out[44] = arFromAttrib((uint16_t)loadBytes(AMDHV_SAVE_OFF(tr) + offsetof(Seg, attrib), 2));

        /* Segment and descriptor-table bases. */
        out[45] = loadBytes(AMDHV_SAVE_OFF(es) + offsetof(Seg, base), 8);
        out[46] = loadBytes(AMDHV_SAVE_OFF(cs) + offsetof(Seg, base), 8);
        out[47] = loadBytes(AMDHV_SAVE_OFF(ss) + offsetof(Seg, base), 8);
        out[48] = loadBytes(AMDHV_SAVE_OFF(ds) + offsetof(Seg, base), 8);
        out[49] = loadBytes(AMDHV_SAVE_OFF(fs) + offsetof(Seg, base), 8);
        out[50] = loadBytes(AMDHV_SAVE_OFF(gs) + offsetof(Seg, base), 8);
        out[51] = loadBytes(AMDHV_SAVE_OFF(ldtr) + offsetof(Seg, base), 8);
        out[52] = loadBytes(AMDHV_SAVE_OFF(tr) + offsetof(Seg, base), 8);
        out[53] = loadBytes(AMDHV_SAVE_OFF(gdtr) + offsetof(Seg, base), 8);
        out[54] = loadBytes(AMDHV_SAVE_OFF(idtr) + offsetof(Seg, base), 8);
    }

    /*
     * Guest MSR access for hv_vcpu_read_msr / hv_vcpu_write_msr: only MSRs the VMCB holds (MsrMap.hpp). `hostTsc` is
     * the host's current TSC, needed for the TSC MSR. R_INVALID_FIELD for MSRs we do not keep.
     */
    Result readMsr(uint32_t msr, uint64_t hostTsc, uint64_t *out) const
    {
        msr::Info mi = msr::info(msr);
        switch (mi.kind) {
        case msr::K_VMCB:
            *out = loadBytes(mi.vmcbOff, 8) & (mi.valueBits >= 64 ? ~0ull : ((1ull << mi.valueBits) - 1));
            return R_OK;
        case msr::K_EFER:
            return read(F_GUEST_EFER, out);
        case msr::K_TSC:
            *out = hostTsc + fVmcb->control.tscOffset;
            return R_OK;
        case msr::K_TSC_AUX:
            *out = fTscAux;
            return R_OK;
        default:
            return R_INVALID_FIELD;
        }
    }

    Result writeMsr(uint32_t msr, uint64_t hostTsc, uint64_t value)
    {
        msr::Info mi = msr::info(msr);
        switch (mi.kind) {
        case msr::K_VMCB:
            storeBytes(mi.vmcbOff, 8, value & (mi.valueBits >= 64 ? ~0ull : ((1ull << mi.valueBits) - 1)));
            return R_OK;
        case msr::K_EFER:
            return write(F_GUEST_EFER, value);
        case msr::K_TSC:
            fVmcb->control.tscOffset = value - hostTsc;
            markDirty(amdhv::vmcb::CLEAN_INTERCEPTS);   /* TSC offset is in the intercepts group */
            return R_OK;
        case msr::K_TSC_AUX:
            setTscAux(value);
            return R_OK;
        default:
            return R_INVALID_FIELD;
        }
    }

    /*
     * VmRun returned without a guest-caused exit (time slice over, or hv_vcpu_interrupt): to a Hypervisor.framework
     * client that looks like an external-interrupt exit, which is what the real framework reports.
     */
    /*
     * `idtInfo`/`idtError`: an event the client asked to inject (or one whose delivery was interrupted) that was not
     * delivered before this exit. It is handed back in the IDT-vectoring information so the client injects it again;
     * without it the interrupt is lost (QEMU's APIC then keeps it "in service" and blocks every lower vector). 0 when
     * there is none: the field must not keep the previous exit's value either.
     */
    void recordSynthetic(uint32_t reason, uint32_t idtInfo = 0, uint32_t idtError = 0)
    {
        setSlot(S_RO_EXIT_REASON, F_RO_EXIT_REASON, reason);
        setSlot(S_RO_QUALIFICATION, F_RO_QUALIFICATION, 0);
        setSlot(S_RO_INSTR_LEN, F_RO_INSTR_LEN, 0);
        setSlot(S_RO_IRQ_INFO, F_RO_IRQ_INFO, 0);
        setSlot(S_RO_IRQ_ERROR, F_RO_IRQ_ERROR, 0);
        setSlot(S_RO_IDT_INFO, F_RO_IDT_INFO, idtInfo);
        setSlot(S_RO_IDT_ERROR, F_RO_IDT_ERROR, idtError);
    }

private:
    static uint64_t mask(unsigned bytes) { return bytes >= 8 ? ~0ull : ((1ull << (bytes * 8)) - 1); }

    uint64_t loadBytes(unsigned off, unsigned size) const
    {
        uint64_t v = 0;
        memcpy(&v, reinterpret_cast<const uint8_t *>(fVmcb) + off, size);
        return v;
    }

    void storeBytes(unsigned off, unsigned size, uint64_t v)
    {
        /* A 32-bit VMCS field into a 64-bit VMCB slot (SYSENTER_CS) is stored zero-extended. */
        memcpy(reinterpret_cast<uint8_t *>(fVmcb) + off, &v, size);
        /* The processor may reuse its cached copy of a clean group: every write must dirty it. */
        const amdhv::vmcb::CleanBit bit = amdhv::vmcb::cleanBitForOffset(off);
        if (bit < 32)
            fVmcb->control.clean &= ~(1u << bit);
    }

    uint64_t shadowSlot(ShadowSlot slot) const
    {
        const int idx = fSlot[slot];
        return idx >= 0 ? fShadow[idx] : 0;
    }

    void setSlot(ShadowSlot slot, uint32_t enc, uint64_t v)
    {
        const int idx = fSlot[slot];
        if (idx >= 0)
            fShadow[idx] = v & mask(fieldBytes(enc));
    }

    void set(uint32_t enc, uint64_t v)
    {
        int idx = fieldIndex(enc);
        if (idx >= 0) {
            const uint64_t masked = v & mask(fieldBytes(enc));
            fShadow[idx] = masked;
            cacheValue(enc, masked);
        }
    }

    amdhv::vmcb::Vmcb *fVmcb;
    uint64_t         fShadow[kNumFields];
    uint64_t         fDr[4];
    int              fSlot[S_COUNT];
    uint64_t         fTscAux = 0;
    uint64_t         fHostTscLoss = 0;
    bool             fTprShadow;
    bool             fPauseFilter = false;
    bool             fPauseThresh = false;
    uint32_t         fCpuBased = 0;
    uint32_t         fCpuBased2 = 0;
    uint32_t         fExcBitmap = 0;
    uint32_t         fTprThreshold = 0;
    uint64_t         fCr0Mask = 0;
    uint64_t         fCr4Mask = 0;
    uint32_t         fVmEntryControls = 0;
    uint32_t         fVmEntryIrqInfo = 0;
    uint32_t         fVmEntryExcError = 0;
    uint32_t         fVmEntryInstrLen = 0;
};

} // namespace vmx
} // namespace amdhv

#endif /* AMDHV_VMCSSTATE_HPP */

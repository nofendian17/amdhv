/*
 * vmcs_state_test.cpp - host-side tests for kext/Source/vmcs/VmcsState.hpp: VMCS reads and writes landing in the
 * VMCB, execution controls becoming intercepts, event injection, exit recording.
 */
#include <stdio.h>
#include <string.h>

#include "../kext/Source/vmcs/VmcsState.hpp"
#include "../include/AMDHVFields.h"

using namespace amdhv::vmx;
using namespace amdhv::vmcb;
namespace msr = amdhv::msr;

namespace {

int fails = 0;
#define CHECK(c)                                                          \
    do {                                                                  \
        if (!(c)) {                                                       \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);           \
            fails++;                                                      \
        }                                                                 \
    } while (0)

struct Fixture {
    Vmcb      vmcb;
    VmcsState st;
    Fixture() : vmcb(), st(&vmcb) { memset(&vmcb, 0, sizeof(vmcb)); }
};

uint64_t rd(Fixture &f, uint32_t enc)
{
    uint64_t v = ~0ull;
    CHECK(f.st.read(enc, &v) == R_OK);
    return v;
}

void testStateFields()
{
    Fixture f;

    CHECK(f.st.write(0x681e, 0x1000) == R_OK);                       /* RIP */
    CHECK(f.vmcb.save.rip == 0x1000 && rd(f, 0x681e) == 0x1000);
    CHECK(f.st.write(0x681c, 0xfff0) == R_OK && f.vmcb.save.rsp == 0xfff0);
    CHECK(f.st.write(0x6800, 0x80050033) == R_OK && f.vmcb.save.cr0 == 0x80050033);
    CHECK(f.st.write(0x6800, 0x20000030) == R_OK && f.vmcb.save.cr0 == 0x30);     /* NW without CD is invalid on AMD ... */
    { uint64_t c0 = 0; CHECK(f.st.read(0x6800, &c0) == R_OK && c0 == 0x20000030); }   /* ... but reads back */
    CHECK(f.st.write(0x6800, 0x60000010) == R_OK && f.vmcb.save.cr0 == 0x60000010);   /* CD+NW is fine */
    CHECK(f.st.write(0x6800, 0x80050033) == R_OK && f.vmcb.save.cr0 == 0x80050033);
    CHECK(f.st.write(0x6802, 0x1234000) == R_OK && f.vmcb.save.cr3 == 0x1234000);
    CHECK(f.st.write(0x6804, 0x2620) == R_OK && f.vmcb.save.cr4 == 0x620);   /* VMXE (bit 13) never reaches the VMCB ... */
    { uint64_t c4 = 0; CHECK(f.st.read(0x6804, &c4) == R_OK && c4 == 0x2620); }   /* ... but reads back */
    CHECK(f.st.write(0x6804, 0x620) == R_OK && f.vmcb.save.cr4 == 0x620);
    { uint64_t c4 = 0; CHECK(f.st.read(0x6804, &c4) == R_OK && c4 == 0x620); }
    CHECK(f.st.write(0x6820, 0x2) == R_OK && f.vmcb.save.rflags == 0x2);
    CHECK(f.st.write(0x2804, 0x0007040600070406ull) == R_OK && f.vmcb.save.gPat == 0x0007040600070406ull);

    /* Segments: selector, limit, base, access rights. A flat 64-bit code segment. */
    CHECK(f.st.write(0x0802, 0x08) == R_OK && f.vmcb.save.cs.selector == 0x08);
    CHECK(f.st.write(0x4802, 0xFFFFFFFF) == R_OK && f.vmcb.save.cs.limit == 0xFFFFFFFF);
    CHECK(f.st.write(0x6808, 0) == R_OK && f.vmcb.save.cs.base == 0);
    CHECK(f.st.write(0x4816, 0xA09B) == R_OK && f.vmcb.save.cs.attrib == 0xA9B);
    CHECK(rd(f, 0x4816) == 0xA09B);
    /* ...and an unusable one, as 64-bit mode leaves DS/ES. */
    CHECK(f.st.write(0x481a, 0x10000) == R_OK && f.vmcb.save.ds.attrib == 0);
    CHECK((rd(f, 0x481a) & AR_UNUSABLE) != 0);
    /* TR and the descriptor tables. */
    CHECK(f.st.write(0x6814, 0xFFFFFF8000123000ull) == R_OK && f.vmcb.save.tr.base == 0xFFFFFF8000123000ull);
    CHECK(f.st.write(0x6816, 0x1000) == R_OK && f.vmcb.save.gdtr.base == 0x1000);
    CHECK(f.st.write(0x4810, 0x7F) == R_OK && f.vmcb.save.gdtr.limit == 0x7F);
    CHECK(f.st.write(0x6818, 0x2000) == R_OK && f.vmcb.save.idtr.base == 0x2000);
    CHECK(f.st.write(0x4812, 0xFFF) == R_OK && f.vmcb.save.idtr.limit == 0xFFF);

    /* Width masking: a 16-bit selector and a 32-bit limit drop the high bits. */
    CHECK(f.st.write(0x0804, 0xFFFF0010) == R_OK && f.vmcb.save.ss.selector == 0x10);
    CHECK(f.st.write(0x4804, 0x1FFFFFFFFull) == R_OK && f.vmcb.save.ss.limit == 0xFFFFFFFF);
    /* SYSENTER_CS is 32 bits in the VMCS but a 64-bit slot in the VMCB. */
    CHECK(f.st.write(0x482a, 0xFFFFFFFF08ull) == R_OK && f.vmcb.save.sysenterCs == 0xFFFFFF08 && rd(f, 0x482a) == 0xFFFFFF08);
    CHECK(f.st.write(0x6824, 0xffffff8000001000ull) == R_OK && f.vmcb.save.sysenterEsp == 0xffffff8000001000ull);

    /* EFER: SVME stays set on the AMD side and is invisible to the guest. */
    CHECK(f.st.write(0x2806, 0xD01) == R_OK);                         /* SCE | LME | LMA | NXE */
    CHECK((f.vmcb.save.efer & EFER_SVME) && (f.vmcb.save.efer & 0xD01) == 0xD01);
    CHECK(rd(f, 0x2806) == 0xD01);
    CHECK(f.st.write(0x2806, 0) == R_OK && (f.vmcb.save.efer & EFER_SVME) && rd(f, 0x2806) == 0);

    /* Direct controls. */
    CHECK(f.st.write(0x2010, 0xdeadbeef00ull) == R_OK && f.vmcb.control.tscOffset == 0xdeadbeef00ull);
    CHECK(f.st.write(0x4004, 1u << 6) == R_OK && f.vmcb.control.interceptExc == ((1u << 6) | kHostInterceptedExceptions));
    CHECK(rd(f, 0x4004) == (1u << 6) && !f.st.clientInterceptsException(EXC_AC));
}

void testHostExceptionsAndCpl()
{
    Fixture f;
    f.st.applyControls();
    f.vmcb.control.clean = kCleanableMask;
    f.vmcb.control.interceptExc = 0;
    f.st.applyControls();
    CHECK(f.vmcb.control.interceptExc == kHostInterceptedExceptions && rd(f, 0x4004) == 0);
    CHECK((f.vmcb.control.clean & (1u << CLEAN_INTERCEPTS)) == 0);

    CHECK(intelCpl(0x10, 0x2, 3) == 0);
    CHECK(intelCpl(0x11, 0x2 | RFLAGS_VM, 0) == 3);
    CHECK(intelCpl(0x11, 0x2, 3) == 3 && intelCpl(0x11, 0x2, 0) == 0);

    f.st.write(0x6800, 0x11);
    f.st.write(0x4818, 0xF3);
    CHECK(f.vmcb.save.cpl == 3 && (rd(f, 0x4818) & 0x60) == 0x60);
    f.vmcb.save.cpl = 0;
    f.st.write(0x6820, 0x202);
    CHECK(f.vmcb.save.cpl == 0 && (rd(f, 0x4818) & 0x60) == 0);
    f.st.write(0x6820, 0x20202);
    CHECK(f.vmcb.save.cpl == 3);
    f.st.write(0x6800, 0x10);
    CHECK(f.vmcb.save.cpl == 0);

    f.vmcb.control.tscOffset = 100;
    f.st.adoptHostTscLoss(5);
    f.st.compensateHostTscLoss(5);
    CHECK(f.vmcb.control.tscOffset == 100);
    f.st.compensateHostTscLoss(25);
    CHECK(f.vmcb.control.tscOffset == 120);

    f.vmcb.control.clean = kCleanableMask;
    f.st.loadTscOffset(1000, 40);
    CHECK(f.vmcb.control.tscOffset == 1000 && (f.vmcb.control.clean & (1u << CLEAN_INTERCEPTS)) == 0);
    f.st.compensateHostTscLoss(40);
    CHECK(f.vmcb.control.tscOffset == 1000);
    f.st.compensateHostTscLoss(50);
    CHECK(f.vmcb.control.tscOffset == 1010);
}

void testShadowAndErrors()
{
    Fixture f;
    uint64_t v;

    /* Plain control fields are stored and read back, nothing else changes. */
    CHECK(f.st.write(0x4002, 0x8401E172) == R_OK && rd(f, 0x4002) == 0x8401E172);
    CHECK(f.st.write(0x401e, 0x82) == R_OK && rd(f, 0x401e) == 0x82);
    CHECK(f.st.write(0x6004, 0x80050033) == R_OK && rd(f, 0x6004) == 0x80050033);           /* CR0 shadow */
    CHECK(f.st.write(0x2000, 0xAAAA0000ull) == R_OK && rd(f, 0x2000) == 0xAAAA0000ull);   /* IO bitmap A */
    CHECK(f.st.write(0x4000, 0x100000016ull) == R_OK && rd(f, 0x4000) == 0x16);     /* 32-bit control is masked */

    /* Unknown encodings. */
    CHECK(f.st.read(0x1, &v) == R_INVALID_FIELD && f.st.write(0x7000, 1) == R_INVALID_FIELD);
    CHECK(f.st.read(0xFFFFFFFF, &v) == R_INVALID_FIELD);

    /* Exit information is read-only for the client. */
    CHECK(f.st.write(0x4402, 1) == R_READ_ONLY && f.st.write(0x6400, 1) == R_READ_ONLY);
    CHECK(f.st.read(0x4402, &v) == R_OK && v == 0);
}

void testInterruptibility()
{
    Fixture f;
    /* STI/MOV-SS shadow is intentionally dropped: SVM HLT intercept + VZ restore deadlocks. */
    CHECK(f.st.write(0x4824, 1) == R_OK);                      /* blocking by STI -> dropped */
    CHECK(!(f.vmcb.control.intState & 1) && rd(f, 0x4824) == 0);
    CHECK(f.st.write(0x4824, 2) == R_OK);                      /* blocking by MOV-SS -> dropped */
    CHECK(!(f.vmcb.control.intState & 1) && rd(f, 0x4824) == 0);
    CHECK(f.st.write(0x4824, 3) == R_OK);                      /* STI+MOVSS -> dropped */
    CHECK(!(f.vmcb.control.intState & 1) && rd(f, 0x4824) == 0);
    CHECK(f.st.write(0x4824, 8) == R_OK);                      /* NMI blocking is kept in the shadow */
    CHECK(rd(f, 0x4824) == 8);
    /* Hardware-set shadow is hidden from the client, but clearInterruptShadow() still clears VMCB. */
    f.vmcb.control.intState = 1;
    CHECK(rd(f, 0x4824) == 8);                                 /* shadow hidden from VMX view */
    f.st.clearInterruptShadow();
    CHECK(!(f.vmcb.control.intState & 1));
    CHECK(rd(f, 0x4824) == 8);                                 /* NMI blocking preserved */
}

void testControls()
{
    Fixture f;

    /* Nothing asked: only what the host needs. */
    f.st.applyControls();
    const Control &c = f.vmcb.control;
    uint32_t base3 = V3_INTR | V3_NMI | V3_SMI | V3_INIT | V3_CPUID | V3_INVD | V3_SHUTDOWN | V3_MSR | V3_IOIO;
    CHECK((c.interceptVec3 & base3) == base3);                  /* port I/O always goes to the client */
    CHECK(!(c.interceptVec3 & (V3_HLT | V3_RDTSC | V3_PAUSE | V3_INVLPG | V3_VINTR)));
    CHECK((c.interceptVec4 & (V4_VMRUN | V4_VMMCALL | V4_VMLOAD | V4_VMSAVE | V4_STGI | V4_CLGI | V4_SKINIT)) ==
          (V4_VMRUN | V4_VMMCALL | V4_VMLOAD | V4_VMSAVE | V4_STGI | V4_CLGI | V4_SKINIT));
    CHECK(c.interceptVec4 & V4_XSETBV_BIT);
    CHECK(!(c.interceptVec4 & (V4_MWAIT | V4_MONITOR | V4_WBINVD)));
    CHECK(c.interceptCr == 0 && c.interceptDr == 0);
    CHECK(c.intCtl & INT_CTL_V_INTR_MASKING);
    CHECK((f.vmcb.save.rflags & 2) != 0);

    /* The typical QEMU/HVF set: HLT exit, unconditional I/O exit, MOV DR exit, PAUSE, MWAIT, MONITOR, secondary on. */
    f.st.write(0x4002, CPU_HLT_EXIT | CPU_IO_EXIT | CPU_MOV_DR_EXIT | CPU_PAUSE_EXIT | CPU_MWAIT_EXIT | CPU_MONITOR_EXIT | CPU_INVLPG_EXIT | (1u << 31));
    f.st.write(0x401e, CPU2_WBINVD_EXIT);
    f.st.applyControls();
    CHECK((c.interceptVec3 & (V3_HLT | V3_IOIO | V3_PAUSE | V3_INVLPG)) == (V3_HLT | V3_IOIO | V3_PAUSE | V3_INVLPG));
    CHECK((c.interceptVec4 & (V4_MWAIT | V4_MONITOR | V4_WBINVD)) == (V4_MWAIT | V4_MONITOR | V4_WBINVD));
    CHECK(c.interceptDr == 0xFFFFFFFFu);
    CHECK((c.interceptVec3 & base3) == base3);                 /* host intercepts survive */

    /* Turning controls back off removes the intercepts. */
    f.st.write(0x4002, 0);
    f.st.write(0x401e, 0);
    f.st.applyControls();
    CHECK(!(c.interceptVec3 & (V3_HLT | V3_PAUSE)) && (c.interceptVec3 & V3_IOIO) && !(c.interceptVec4 & (V4_MWAIT | V4_WBINVD | V4_RDTSCP_BIT)) && c.interceptDr == 0);

    /* The client can never switch the host's own intercepts off. */
    f.st.write(0x4000, 0);                                      /* "no external-interrupt exiting" */
    f.st.applyControls();
    CHECK((c.interceptVec3 & (V3_INTR | V3_NMI | V3_SHUTDOWN)) == (V3_INTR | V3_NMI | V3_SHUTDOWN));

    /* RDTSC / RDPMC / CR3 / CR8 / CR0 and CR4 masks. */
    f.st.write(0x4002, CPU_RDTSC_EXIT | CPU_RDPMC_EXIT | CPU_CR3_LOAD_EXIT | CPU_CR3_STORE_EXIT | CPU_CR8_LOAD_EXIT);
    f.st.write(0x6000, 0x60000000);                             /* CR0 mask: CD, NW */
    f.st.write(0x6002, 0);
    f.st.applyControls();
    CHECK((c.interceptVec3 & (V3_RDTSC | V3_RDPMC)) == (V3_RDTSC | V3_RDPMC));
    CHECK(c.interceptVec4 & V4_RDTSCP_BIT);                     /* RDTSC exiting takes RDTSCP along */
    CHECK(c.interceptCr == ((1u << 3) | (1u << 19) | (1u << 24)));   /* CR3 store, CR3 load, CR8 load */
    CHECK(c.interceptVec3 & V3_CR0_SEL_WRITE);                  /* CLTS must not exit while TS is the guest's */
    f.st.write(0x6000, 0x60000008);                             /* CR0 mask: CD, NW, TS */
    f.st.applyControls();
    CHECK((c.interceptCr & (1u << 16)) && !(c.interceptVec3 & V3_CR0_SEL_WRITE));
    f.st.write(0x6000, 0);
    f.st.write(0x6002, 0x20);                                   /* CR4 mask: PAE */
    f.st.applyControls();
    CHECK((c.interceptCr & (1u << 20)) && !(c.interceptCr & (1u << 16)));

    /* TPR shadow: CR8 is virtualized (V_TPR), a write exits only while a TPR threshold is set. */
    f.st.write(0x6000, 0);
    f.st.write(0x6002, 0);
    f.st.write(0x4002, CPU_TPR_SHADOW);
    f.st.write(0x401c, 0);
    f.st.applyControls();
    CHECK(c.interceptCr == 0 && f.st.tprShadowActive() && f.st.tprThreshold() == 0);
    f.st.write(0x401c, 0xd);
    f.st.applyControls();
    CHECK(c.interceptCr == (1u << (16 + 8)) && f.st.tprThreshold() == 0xd);          /* only the CR8 write, not the read */
    f.st.write(0x401c, 0x1000d);                                                      /* bits above 3:0 are ignored */
    CHECK(f.st.tprThreshold() == 0xd);
    f.st.write(0x4002, CPU_TPR_SHADOW | CPU_CR8_LOAD_EXIT);                           /* CR8-load exiting wins: no shadow */
    f.st.applyControls();
    CHECK(!f.st.tprShadowActive() && (c.interceptCr & (1u << (16 + 8))));
    f.st.write(0x4002, CPU_CR8_LOAD_EXIT | CPU_CR8_STORE_EXIT);                       /* no shadow: exits as the client asked */
    f.st.write(0x401c, 0);
    f.st.applyControls();
    CHECK(c.interceptCr == ((1u << 8) | (1u << (16 + 8))));

    /* Interrupt window exiting asks for a virtual interrupt and the VINTR exit. */
    f.st.write(0x4002, CPU_INTR_WINDOW);
    f.st.applyControls();
    CHECK((c.interceptVec3 & V3_VINTR) && (c.intCtl & INT_CTL_V_IRQ) && (c.intCtl & INT_CTL_V_INTR_MASKING));
    f.st.write(0x4002, 0);
    f.st.applyControls();
    CHECK(!(c.interceptVec3 & V3_VINTR) && !(c.intCtl & INT_CTL_V_IRQ) && (c.intCtl & INT_CTL_V_INTR_MASKING));

    /* IA-32e mode guest entry control drives EFER.LMA, SVME stays on. */
    f.st.write(0x2806, EFER_LME | 1);
    f.st.write(0x4012, ENTRY_IA32E_GUEST);
    f.st.applyControls();
    CHECK((f.vmcb.save.efer & EFER_LMA) && (f.vmcb.save.efer & EFER_LME) && (f.vmcb.save.efer & EFER_SVME));
    f.st.write(0x4012, 0);
    f.st.applyControls();
    CHECK(!(f.vmcb.save.efer & EFER_LMA) && (f.vmcb.save.efer & EFER_SVME));
}

void testEventInjection()
{
    bool soft;
    CHECK(eventInjFromVmx(0, &soft) == 0 && !soft);                                       /* nothing valid */
    CHECK(eventInjFromVmx((1u << 31) | 0x20, &soft) == ((1u << 31) | 0x20) && !soft);      /* external interrupt, vector 0x20 */
    CHECK(eventInjFromVmx((1u << 31) | (2u << 8) | 2, &soft) == ((1u << 31) | (2u << 8) | 2));   /* NMI */
    uint32_t gp = (1u << 31) | (1u << 11) | (3u << 8) | 13;                                /* #GP with error code */
    CHECK(eventInjFromVmx(gp, &soft) == gp && !soft);
    CHECK(eventInjFromVmx((1u << 31) | (4u << 8) | 0x80, &soft) == ((1u << 31) | (4u << 8) | 0x80) && soft);   /* INT 0x80 */
    CHECK(eventInjFromVmx((1u << 31) | (5u << 8) | 1, &soft) == ((1u << 31) | (4u << 8) | 1) && soft);         /* ICEBP: no SVM type, INTn skip */
    CHECK(eventInjFromVmx((1u << 31) | (6u << 8) | 3, &soft) == ((1u << 31) | (3u << 8) | 3) && soft);         /* #BP: INT3 trap, SVM type 3 */
    CHECK(eventInjFromVmx((1u << 31) | (7u << 8) | 1, &soft) == 0);                        /* "other" type: not injectable */

    Fixture f;
    f.vmcb.save.rip = 0x1000;
    f.st.write(0x4016, (1u << 31) | (1u << 11) | (3u << 8) | 14);                          /* #PF */
    f.st.write(0x4018, 0x6);
    f.st.applyControls();
    CHECK(f.vmcb.control.eventInj == ((1u << 31) | (1u << 11) | (3u << 8) | 14) && f.vmcb.control.eventInjErr == 6);
    CHECK((rd(f, 0x4016) & (1u << 31)) == 0);                  /* consumed: the second run injects nothing */
    f.st.applyControls();
    CHECK(f.vmcb.control.eventInj == 0);
    /* Software interrupts need NRIPS: next_rip = rip + instruction length. */
    f.st.write(0x4016, (1u << 31) | (4u << 8) | 0x21);
    f.st.write(0x401a, 2);
    f.st.applyControls();
    CHECK(f.vmcb.control.nextRip == 0x1002);
    /* Clearing the valid bit stops injecting. */
    f.st.write(0x4016, 0);
    f.st.applyControls();
    CHECK(f.vmcb.control.eventInj == 0);
}

void testRecordExit()
{
    Fixture f;
    f.vmcb.save.rip = 0x1014;
    f.vmcb.control.nextRip = 0x1016;
    f.vmcb.control.exitCode = EXIT_CPUID;
    CHECK(f.st.recordExit(0));
    CHECK(rd(f, 0x4402) == VMX_CPUID && rd(f, 0x440c) == 2);

    /* I/O out to 0x3F8. */
    f.vmcb.control.exitCode = EXIT_IOIO;
    f.vmcb.control.exitInfo1 = ((uint64_t)0x3F8 << 16) | (1u << 4);
    f.vmcb.save.rip = 0x100b; f.vmcb.control.nextRip = 0x100c;
    CHECK(f.st.recordExit(0) && rd(f, 0x4402) == VMX_IO && (rd(f, 0x6400) >> 16) == 0x3F8 && rd(f, 0x440c) == 1);

    /* EPT violation: write to a page that is read/execute only. */
    f.vmcb.control.exitCode = EXIT_NPF;
    f.vmcb.control.exitInfo1 = (1ull << 32) | 0x7;      /* bit 32: EXITINFO2 is a GPA (DecodeAssists) */
    f.vmcb.control.exitInfo2 = 0x101010;
    f.vmcb.control.nextRip = 0;
    CHECK(f.st.recordExit(1 | 4) && rd(f, 0x4402) == VMX_EPT_VIOLATION && rd(f, 0x2400) == 0x101010);
    CHECK((rd(f, 0x6400) & 7) == 2 && (rd(f, 0x6400) & (1 << 3)) && !(rd(f, 0x6400) & (1 << 4)));
    /* NPF: nRIP is zero on AMD, so the length comes from VMCB 0xD0 (APM 15.8.4). */
    f.vmcb.control.insnLen = 7;
    CHECK(f.st.recordExit(1 | 4) && rd(f, 0x440c) == 7);

    /* Intercepted #PF also fills VMCS_RO_GUEST_LIN_ADDR. */
    f.vmcb.control.exitCode = 0x40 + 14;
    f.vmcb.control.exitInfo1 = 2;
    f.vmcb.control.exitInfo2 = 0xdead000;
    f.vmcb.control.insnLen = 0;
    CHECK(f.st.recordExit(0) && rd(f, 0x640a) == 0xdead000);

    /* An interrupted event delivery is reported as IDT-vectoring information. */
    f.vmcb.control.exitCode = EXIT_HLT;
    f.vmcb.control.exitIntInfo = (1u << 31) | (3u << 8) | 14;
    f.vmcb.control.exitIntInfoErr = 4;
    CHECK(f.st.recordExit(0) && rd(f, 0x4408) == ((1u << 31) | (3u << 8) | 14) && rd(f, 0x440a) == 4);

    /* Exits with no VMX meaning leave the fields alone and say so. */
    f.vmcb.control.exitCode = 0x80;                             /* VMRUN executed by the guest */
    CHECK(!f.st.recordExit(0));
    CHECK(rd(f, 0x4402) == VMX_HLT);
}

void testExtensionsAndMsrs()
{
    Fixture f;
    uint64_t v;

    /* CR2, DR6, TPR live in the VMCB; DR0-DR3 are the kext's. */
    CHECK(f.st.write(X_CR2, 0xdeadbeef000ull) == R_OK && f.vmcb.save.cr2 == 0xdeadbeef000ull && rd(f, X_CR2) == 0xdeadbeef000ull);
    CHECK(f.st.write(X_DR6, 0xFFFF0FF1ull) == R_OK && f.vmcb.save.dr6 == 0xFFFF0FF1ull);
    f.vmcb.control.intCtl = INT_CTL_V_INTR_MASKING | 0x77;
    CHECK(f.st.write(X_TPR, 0xB) == R_OK && (f.vmcb.control.intCtl & 0xFF) == 0xB && (f.vmcb.control.intCtl & INT_CTL_V_INTR_MASKING));
    CHECK(rd(f, X_TPR) == 0xB);
    for (unsigned i = 0; i < 4; i++) {
        CHECK(f.st.write(X_DR0 + 2 * i, 0x1000 * (i + 1)) == R_OK);
        CHECK(f.st.dr(i) == 0x1000 * (i + 1) && rd(f, X_DR0 + 2 * i) == 0x1000 * (i + 1));
    }
    CHECK(f.st.read(0xF006, &v) == R_INVALID_FIELD && f.st.read(0xF011, &v) == R_INVALID_FIELD && f.st.read(0xF018, &v) == R_INVALID_FIELD);

    /* MSRs: native ones are VMCB slots. */
    CHECK(f.st.writeMsr(msr::MSR_LSTAR, 0, 0xffffff8000001234ull) == R_OK && f.vmcb.save.lstar == 0xffffff8000001234ull);
    uint64_t out = 0;
    CHECK(f.st.readMsr(msr::MSR_LSTAR, 0, &out) == R_OK && out == 0xffffff8000001234ull);
    CHECK(f.st.writeMsr(msr::MSR_KERNEL_GS_BASE, 0, 0x55) == R_OK && f.vmcb.save.kernelGsBase == 0x55);
    CHECK(f.st.writeMsr(msr::MSR_FS_BASE, 0, 0x7000) == R_OK && f.vmcb.save.fs.base == 0x7000);
    CHECK(f.st.writeMsr(msr::MSR_SYSENTER_CS, 0, 0x1FFFFFF08ull) == R_OK && f.vmcb.save.sysenterCs == 0xFFFFFF08);   /* 32-bit MSR */
    CHECK(f.st.writeMsr(msr::MSR_EFER, 0, 0xD01) == R_OK && (f.vmcb.save.efer & EFER_SVME));
    CHECK(f.st.readMsr(msr::MSR_EFER, 0, &out) == R_OK && out == 0xD01);
    CHECK(f.st.writeMsr(0x1B, 0, 1) == R_INVALID_FIELD && f.st.readMsr(0xC0000104, 0, &out) == R_INVALID_FIELD);
    /* TSC_AUX is not in the VMCB; the state keeps it (32 bits) for the kext to load around VMRUN. */
    CHECK(f.st.writeMsr(msr::MSR_TSC_AUX, 0, 0x1234ABCDull) == R_OK && f.st.tscAux() == 0x1234ABCDull);
    CHECK(f.st.readMsr(msr::MSR_TSC_AUX, 0, &out) == R_OK && out == 0x1234ABCDull);
    CHECK(f.st.writeMsr(msr::MSR_TSC_AUX, 0, 0xFFFFFFFF00000007ull) == R_OK && f.st.tscAux() == 7);   /* high half is reserved */
    f.st.reset();
    CHECK(f.st.tscAux() == 0);
    /* The guest TSC is the host TSC plus the offset; writing it sets the offset. */
    CHECK(f.st.writeMsr(msr::MSR_TSC, 1000, 5000) == R_OK && f.vmcb.control.tscOffset == 4000);
    CHECK(f.st.readMsr(msr::MSR_TSC, 1500, &out) == R_OK && out == 5500);
    CHECK(f.st.writeMsr(msr::MSR_TSC, 9000, 100) == R_OK && f.vmcb.control.tscOffset == (uint64_t)(100 - 9000));   /* wraps like hardware */

    /* A synthetic exit looks like an external interrupt and clears the rest. */
    f.vmcb.control.exitCode = EXIT_IOIO;
    f.vmcb.control.exitInfo1 = ((uint64_t)0x3F8 << 16) | (1u << 4);
    CHECK(f.st.recordExit(0) && rd(f, 0x4402) == VMX_IO);
    f.st.recordSynthetic(VMX_EXT_INTR);
    CHECK(rd(f, 0x4402) == VMX_EXT_INTR && rd(f, 0x6400) == 0 && rd(f, 0x440c) == 0 && rd(f, 0x4404) == 0);

    /* An exit with an interrupted delivery, then a synthetic one: the old vectoring info must not survive. */
    f.vmcb.control.exitCode = EXIT_NPF;
    f.vmcb.control.exitIntInfo = 0x80000030;
    CHECK(f.st.recordExit(0) && rd(f, 0x4408) == 0x80000030);
    f.st.recordSynthetic(VMX_EXT_INTR);
    CHECK(rd(f, 0x4408) == 0 && rd(f, 0x440a) == 0);
    /* An injection that never got in is handed back for the client to repeat. */
    f.st.recordSynthetic(VMX_EXT_INTR, 0x800000ec, 0);
    CHECK(rd(f, 0x4408) == 0x800000ec && rd(f, 0x4402) == VMX_EXT_INTR);
    f.st.recordSynthetic(VMX_EXT_INTR, 0x80000b0e, 0x14);                 /* exception with an error code */
    CHECK(rd(f, 0x4408) == 0x80000b0e && rd(f, 0x440a) == 0x14);
}

/* The shim decides up front which VMCS writes the kernel will refuse (it buffers them); it must agree with VmcsState
 * on every possible encoding. */
void testShimFieldTable()
{
    Fixture f;
    for (uint32_t enc = 0; enc < 0x10000; enc++) {
        uint64_t v = 0;
        Result rr = f.st.read(enc, &v);
        Result wr = f.st.write(enc, 0);
        int shimRead  = amdhv_vmcs_read_status(enc);
        int shimWrite = amdhv_vmcs_write_status(enc, 0);
        CHECK((rr == R_OK) == (shimRead == AMDHV_FIELD_OK));
        int want = wr == R_OK ? AMDHV_FIELD_OK : wr == R_READ_ONLY ? AMDHV_FIELD_READ_ONLY : AMDHV_FIELD_INVALID;
        if (want != shimWrite) {
            printf("field %#x: kernel %d, shim %d\n", enc, want, shimWrite);
            fails++;
        }
    }
    CHECK(amdhv_vmcs_write_status(0xF010, 0x0000800000000000ull) == AMDHV_FIELD_BAD_VALUE);     /* non-canonical DR0 */
    CHECK(amdhv_vmcs_write_status(0xF010, 0xFFFF800000000000ull) == AMDHV_FIELD_OK);
    CHECK(amdhv_vmcs_write_status(0xF002, 0x0000800000000000ull) == AMDHV_FIELD_OK);            /* DR6 is not loaded */
}

void testCapabilities()
{
    /* Pin-based: allowed-0 0x16, allowed-1 0x1f. External interrupts and NMIs are offered; virtual NMIs are not. */
    CHECK(capability(CAP_PINBASED, true) == 0x0000001f00000016ull);
    CHECK(capability(CAP_TRUE_PINBASED, true) == capability(CAP_PINBASED, true));

    /* Primary: I/O and MSR bitmaps are no longer advertised; the TPR shadow follows the switch. */
    CHECK(capability(CAP_PROCBASED, false) == 0xe5d9fffe04006172ull);
    CHECK(capability(CAP_PROCBASED, true) == 0xe5f9fffe04006172ull);
    CHECK((capability(CAP_PROCBASED, true) & (1ull << (32 + 21))) != 0);
    CHECK((capability(CAP_PROCBASED, false) & (1ull << (32 + 21))) == 0);

    /* Secondary: VPID is gone; EPT/NPT, RDTSCP, WBINVD, unrestricted guest and INVPCID remain. */
    CHECK(capability(CAP_PROCBASED2, true) == 0x000010ca00000000ull);

    /* NPT is a 4-level walk with WB memory: no 2 MiB/1 GiB leaves, INVEPT, execute-only or A/D bits. */
    CHECK(capability(CAP_EPT_VPID_CAP, true) == 0x4040);

    /* SDK index 32 exists (HV_VMX_CAP_PREEMPTION_TIMER) but there is no guest-programmable
     * preemption timer: the run deadline is enforced host-side, so the frequency reads 0. */
    CHECK(CAP_PREEMPTION_TIMER == 32);
    CHECK(capability(CAP_PREEMPTION_TIMER, true) == 0);
    CHECK(capability(CAP_PREEMPTION_TIMER, false) == 0);

    /* Compatibility bits are accepted but not advertised. */
    CHECK(controlAllowed(C_PIN_BASED, bit(5), true));               /* virtual NMIs */
    CHECK((capability(CAP_PINBASED, true) >> 32 & bit(5)) == 0);
    CHECK(controlAllowed(C_CPU_BASED, bit(22), true));              /* NMI-window exiting is offered */
    CHECK(controlAllowed(C_CPU_BASED, bit(25), true));              /* I/O bitmaps */
    CHECK(controlAllowed(C_CPU_BASED, bit(28), true));              /* MSR bitmaps */
    CHECK(controlAllowed(C_CPU_BASED2, bit(5), true));              /* old VPID bit */
    CHECK(controlAllowed(C_CPU_BASED, bit(21), false));             /* TPR shadow with the switch off */

    /* Genuinely unimplemented controls are refused instead of being shadowed. */
    CHECK(!controlAllowed(C_CPU_BASED, bit(17), true));             /* tertiary controls */
    CHECK(!controlAllowed(C_CPU_BASED2, bit(0), true));             /* virtualize APIC accesses */
    CHECK(!controlAllowed(C_CPU_BASED2, bit(9), true));             /* virtual-interrupt delivery */
    CHECK(!controlAllowed(C_CPU_BASED, bit(17) | bit(21), true));

    /* An unknown field has no capabilities; a non-control field imposes no restriction at all.
     * Volatile inputs keep these constexpr helpers in the runtime trace instead of folding them away. */
    volatile uint32_t unknownField = 0x4008;
    volatile bool shadow = true;
    const ControlCaps none = controlCaps(unknownField, shadow);
    CHECK(none.mustOne == 0 && none.mayOne == 0 && none.ignored == 0);
    CHECK(controlAllowed(unknownField, ~0ull, shadow));

    /* VmcsState::write() applies the same rule. */
    Fixture f;
    CHECK(f.st.write(0x4000, bit(5)) == R_OK);
    CHECK(f.st.write(0x4002, bit(25)) == R_OK);
    CHECK(f.st.write(0x401e, bit(5)) == R_OK);
    CHECK(f.st.write(0x4002, bit(17)) == R_INVALID_FIELD);
    CHECK(f.st.write(0x401e, bit(0)) == R_INVALID_FIELD);
    f.st.setTprShadow(false);
    CHECK(f.st.write(0x4002, bit(21)) == R_OK);
    CHECK(f.st.write(0x4002, bit(21) | bit(17)) == R_INVALID_FIELD);
}


void testReadRunFields()
{
    Fixture f;
    static const uint32_t kRunFields[AMDHV_RUN_NFIELDS] = {
#define AMDHV_X(enc) enc,
        AMDHV_RUN_FIELDS_LIST(AMDHV_X)
#undef AMDHV_X
    };

    /* Give every run field a distinct, non-trivial value (including the shadows and
     * conversions that readRunFields() must replicate without going through read()). */
    CHECK(f.st.write(0x4002, CPU_HLT_EXIT | CPU_TPR_SHADOW | CPU_MWAIT_EXIT | CPU_INTR_WINDOW) == R_OK);
    CHECK(f.st.write(0x6800, 0x20000031) == R_OK);                 /* NW kept in shadow */
    CHECK(f.st.write(0x6802, 0x0000000123400000ull) == R_OK);
    CHECK(f.st.write(0x6804, 0x2620) == R_OK);                     /* VMXE kept in shadow */
    CHECK(f.st.write(0x2806, 0xD01) == R_OK);
    CHECK(f.st.write(0x681a, 0x400) == R_OK);
    CHECK(f.st.write(X_CR2, 0xdeadbeef000ull) == R_OK);
    CHECK(f.st.write(0x4824, 8) == R_OK);                          /* NMI blocking only */
    CHECK(f.st.write(0x4826, 3) == R_OK);                          /* activity state */
    f.vmcb.control.intCtl = INT_CTL_V_INTR_MASKING | 0xB;
    f.vmcb.save.cpl = 3;

    struct SegInit { uint32_t sel, lim, ar, base; };
    const SegInit segs[8] = {
        { 0x10, 0xFFFF, 0x0A09B, 0x1000 }, { 0x08, 0xFFFFF, 0x0A09B, 0x2000 },
        { 0x1B, 0xFFFF, 0x0F093, 0x3000 }, { 0x23, 0xFFFF, 0x0C093, 0x4000 },
        { 0x2B, 0xFFFF, 0x0C093, 0x5000 }, { 0x33, 0xFFFF, 0x0C093, 0x6000 },
        { 0x3B, 0xFFFF, 0x0082B, 0x7000 }, { 0x43, 0xFFFF, 0x0088B, 0x8000 },
    };
    const uint32_t selEnc[8] = { 0x0800, 0x0802, 0x0804, 0x0806, 0x0808, 0x080a, 0x080c, 0x080e };
    const uint32_t limEnc[8] = { 0x4800, 0x4802, 0x4804, 0x4806, 0x4808, 0x480a, 0x480c, 0x480e };
    const uint32_t arEnc[8]  = { 0x4814, 0x4816, 0x4818, 0x481a, 0x481c, 0x481e, 0x4820, 0x4822 };
    const uint32_t baseEnc[8] = { 0x6806, 0x6808, 0x680a, 0x680c, 0x680e, 0x6810, 0x6812, 0x6814 };
    for (unsigned i = 0; i < 8; i++) {
        CHECK(f.st.write(selEnc[i], segs[i].sel) == R_OK);
        CHECK(f.st.write(limEnc[i], segs[i].lim) == R_OK);
        CHECK(f.st.write(arEnc[i], segs[i].ar) == R_OK);
        CHECK(f.st.write(baseEnc[i], segs[i].base) == R_OK);
    }
    CHECK(f.st.write(0x4810, 0x7F) == R_OK && f.st.write(0x4812, 0xFFF) == R_OK);
    CHECK(f.st.write(0x6816, 0x9000) == R_OK && f.st.write(0x6818, 0xA000) == R_OK);
    CHECK(f.st.write(0x4012, ENTRY_IA32E_GUEST) == R_OK);

    auto compare = [&]() {
        uint64_t fast[AMDHV_RUN_NFIELDS];
        f.st.readRunFields(fast);
        for (unsigned i = 0; i < AMDHV_RUN_NFIELDS; i++) {
            uint64_t slow = 0;
            CHECK(f.st.read(kRunFields[i], &slow) == R_OK);
            if (fast[i] != slow) {
                printf("run field %u (%#x): fast %#llx slow %#llx\n", i, kRunFields[i],
                       (unsigned long long)fast[i], (unsigned long long)slow);
                fails++;
            }
        }
    };

    compare();
    f.st.applyControls();                                          /* EFER.LMA, RFLAGS bit 1, intCtl */
    compare();
    f.vmcb.control.exitCode = EXIT_HLT;
    f.vmcb.control.exitIntInfo = (1u << 31) | (3u << 8) | 14;
    f.vmcb.control.exitIntInfoErr = 6;
    CHECK(f.st.recordExit(0));
    compare();
    f.st.recordSynthetic(VMX_EXT_INTR, 0x800000ec, 0);
    compare();
    CHECK(f.st.write(0x4016, (1u << 31) | (4u << 8) | 0x21) == R_OK);
    f.st.applyControls();
    compare();

    /* reset() must clear the cached control shadows just like the shadow array. */
    f.st.reset();
    uint64_t v = ~0ull;
    CHECK(f.st.read(0x4002, &v) == R_OK && v == 0);
    CHECK(!f.st.tprShadowActive() && f.st.tprThreshold() == 0);
    CHECK(f.st.read(0x4004, &v) == R_OK && v == 0);
    f.st.applyControls();
    CHECK(!(f.vmcb.control.interceptVec3 & V3_HLT) && (f.vmcb.control.interceptExc & kHostInterceptedExceptions));
}
} // namespace

int main()
{
    testShimFieldTable();
    testCapabilities();
    testStateFields();
    testHostExceptionsAndCpl();
    testShadowAndErrors();
    testInterruptibility();
    testControls();
    testEventInjection();
    testRecordExit();
    testExtensionsAndMsrs();
    testReadRunFields();
    if (fails) {
        printf("vmcs_state_test: %d FAILED\n", fails);
        return 1;
    }
    printf("vmcs_state_test: OK\n");
    return 0;
}

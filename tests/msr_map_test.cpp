/* msr_map_test.cpp - host tests for kext/Source/svm/MsrMap.hpp. */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "../kext/Source/svm/HvMsrs.hpp"
#include "../kext/Source/svm/MsrMap.hpp"

using namespace amdhv::msr;

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); fails++; } } while (0)

int main()
{
    /* Where the MSRs live in the VMCB (offsets from the AMD manual: save area starts at 0x400). */
    Info i = info(MSR_LSTAR);            CHECK(i.kind == K_VMCB && i.vmcbOff == 0x400 + 0x208 && i.vmcbSize == 8);
    i = info(MSR_STAR);                  CHECK(i.kind == K_VMCB && i.vmcbOff == 0x400 + 0x200);
    i = info(MSR_CSTAR);                 CHECK(i.kind == K_VMCB && i.vmcbOff == 0x400 + 0x210);
    i = info(MSR_SFMASK);                CHECK(i.kind == K_VMCB && i.vmcbOff == 0x400 + 0x218);
    i = info(MSR_KERNEL_GS_BASE);        CHECK(i.kind == K_VMCB && i.vmcbOff == 0x400 + 0x220);
    i = info(MSR_TSC_AUX);               CHECK(i.kind == K_TSC_AUX && i.valueBits == 32);
    i = info(MSR_SYSENTER_CS);           CHECK(i.kind == K_VMCB && i.vmcbOff == 0x400 + 0x228 && i.valueBits == 32);
    i = info(MSR_SYSENTER_ESP);          CHECK(i.kind == K_VMCB && i.vmcbOff == 0x400 + 0x230);
    i = info(MSR_SYSENTER_EIP);          CHECK(i.kind == K_VMCB && i.vmcbOff == 0x400 + 0x238);
    i = info(MSR_PAT);                   CHECK(i.kind == K_VMCB && i.vmcbOff == 0x400 + 0x268);
    i = info(MSR_FS_BASE);               CHECK(i.kind == K_VMCB && i.vmcbOff == 0x400 + 0x040 + 8);
    i = info(MSR_GS_BASE);               CHECK(i.kind == K_VMCB && i.vmcbOff == 0x400 + 0x050 + 8);
    i = info(MSR_EFER);                  CHECK(i.kind == K_EFER && i.vmcbOff == 0x400 + 0x0D0);
    i = info(MSR_TSC);                   CHECK(i.kind == K_TSC);
    CHECK(info(0x1B).kind == K_UNKNOWN); /* APIC base: the client emulates it */
    CHECK(info(0xC0000103).kind == K_TSC_AUX); /* TSC_AUX: kept by the kext, swapped around VMRUN */
    CHECK(info(0x80).kind == K_UNKNOWN);

    i = info(MSR_SPEC_CTRL);             CHECK(i.kind == K_SPEC_CTRL && i.vmcbOff == 0x400 + 0x2E0);
    CHECK(info(MSR_PRED_CMD).kind == K_PRED_CMD);

    const uint32_t zen3Ebx = (1u << 12) | (1u << 14) | (1u << 15) | (1u << 17) | (1u << 24);
    const SpecCtrlCaps zen3 = specCtrlCaps(zen3Ebx, 1u << 20);
    const SpecCtrlCaps noVirt = specCtrlCaps(zen3Ebx, 0);
    const SpecCtrlCaps none = specCtrlCaps(0, 1u << 20);
    CHECK(zen3.specCtrl && zen3.predCmd && zen3.hostSwapsSpecCtrl);
    CHECK(noVirt.specCtrl && !noVirt.hostSwapsSpecCtrl);
    CHECK(!none.specCtrl && !none.predCmd && !none.hostSwapsSpecCtrl);
    CHECK(specCtrlValueValid(SPEC_CTRL_IBRS | SPEC_CTRL_STIBP | SPEC_CTRL_SSBD, zen3) && specCtrlValueValid(0, zen3));
    CHECK(!specCtrlValueValid(SPEC_CTRL_PSFD, zen3) && !specCtrlValueValid(1ull << 32, zen3) &&
          !specCtrlValueValid(0, none));
    CHECK(specCtrlValueValid(SPEC_CTRL_PSFD, specCtrlCaps(zen3Ebx | (1u << 28), 0)));
    CHECK(predCmdValueValid(PRED_CMD_IBPB, zen3) && predCmdValueValid(0, zen3) && !predCmdValueValid(2, zen3) &&
          !predCmdValueValid(PRED_CMD_IBPB, none));
    CHECK(!mustIntercept(MSR_SPEC_CTRL, zen3) && mustIntercept(MSR_SPEC_CTRL, noVirt) &&
          mustIntercept(MSR_SPEC_CTRL, none) && mustIntercept(MSR_PRED_CMD, zen3));

    /*
     * MSRs that must stay intercepted even when the client asks for native access. TSC is the one with a
     * host-safety consequence: SVM applies TSC_OFFSET to reads only, so a native WRMSR 10h would write the
     * physical TSC. TSC_AUX is deliberately not here: the kext swaps it around VMRUN, so a native write is
     * captured after the exit.
     */
    CHECK(mustIntercept(MSR_TSC, zen3));
    CHECK(mustIntercept(MSR_EFER, zen3));
    CHECK(!mustIntercept(MSR_LSTAR, zen3) && !mustIntercept(MSR_FS_BASE, zen3) && !mustIntercept(MSR_TSC_AUX, zen3));
    /* Every MSR the AMD core does not model stays intercepted, even when the framework's Intel-
     * shaped cache offers it (0xDA0 = IA32_XSS, 0xDC0.. = Intel PT, 0x6xx = Intel LBR). */
    CHECK(mustIntercept(0xDA0, zen3) && mustIntercept(0xDC0, zen3) && mustIntercept(0x680, zen3) &&
          mustIntercept(0x1B, zen3) && mustIntercept(0x80, zen3));
    /* The guard is load-bearing: setNative() alone would clear the TSC intercept. */
    {
        uint8_t tscMap[kMsrpmSize];
        memset(tscMap, 0xFF, sizeof(tscMap));
        CHECK(setNative(tscMap, MSR_TSC, true) && isNative(tscMap, MSR_TSC));
    }

    /* MSRPM layout, checked against the manual's examples. */
    uint32_t off; unsigned bit;
    CHECK(msrpmBit(0x00000000, &off, &bit) && off == 0x0000 && bit == 0);
    CHECK(msrpmBit(0x00000001, &off, &bit) && off == 0x0000 && bit == 2);
    CHECK(msrpmBit(0x00000004, &off, &bit) && off == 0x0001 && bit == 0);
    CHECK(msrpmBit(0x00001FFF, &off, &bit) && off == 0x07FF && bit == 6);
    CHECK(msrpmBit(0xC0000000, &off, &bit) && off == 0x0800 && bit == 0);
    CHECK(msrpmBit(0xC0000080, &off, &bit) && off == 0x0800 + 0x20 && bit == 0);    /* EFER */
    CHECK(msrpmBit(0xC0000081, &off, &bit) && off == 0x0800 + 0x20 && bit == 2);    /* STAR */
    CHECK(msrpmBit(0xC0000082, &off, &bit) && off == 0x0800 + 0x20 && bit == 4);    /* LSTAR */
    CHECK(msrpmBit(0xC0000102, &off, &bit) && off == 0x0800 + 0x40 + 0 && bit == 4);  /* KERNEL_GS_BASE: (0x102*2)=0x204 -> byte 0x40, bit 4 */
    CHECK(msrpmBit(0xC0000103, &off, &bit) && off == 0x0800 + 0x40 && bit == 6);    /* TSC_AUX */
    CHECK(msrpmBit(0xC0010000, &off, &bit) && off == 0x1000 && bit == 0);
    CHECK(msrpmBit(0xC0011FFF, &off, &bit) && off == 0x17FF && bit == 6);
    CHECK(!msrpmBit(0x2000, &off, &bit) && !msrpmBit(0xBFFFFFFF, &off, &bit) && !msrpmBit(0xC0002000, &off, &bit) &&
          !msrpmBit(0xC0012000, &off, &bit) && !msrpmBit(0xFFFFFFFF, &off, &bit));

    /* Making an MSR native clears exactly its two bits. */
    uint8_t map[kMsrpmSize];
    memset(map, 0xFF, sizeof(map));
    CHECK(!isNative(map, MSR_LSTAR));
    CHECK(setNative(map, MSR_LSTAR, true));
    CHECK(isNative(map, MSR_LSTAR));
    CHECK(!isNative(map, MSR_STAR) && !isNative(map, MSR_CSTAR) && !isNative(map, MSR_EFER));   /* neighbours untouched */
    size_t cleared = 0;
    for (size_t b = 0; b < sizeof(map); b++)
        for (int k = 0; k < 8; k++)
            if (!((map[b] >> k) & 1))
                cleared++;
    CHECK(cleared == 2);
    CHECK(setNative(map, MSR_LSTAR, false));
    CHECK(!isNative(map, MSR_LSTAR));
    for (size_t b = 0; b < sizeof(map); b++)
        CHECK(map[b] == 0xFF);
    CHECK(!setNative(map, 0x2000, true) && !setNative(map, 0x40000000, true));

    /* The whole supported set at once. */
    static const uint32_t all[] = { MSR_SYSENTER_CS, MSR_SYSENTER_ESP, MSR_SYSENTER_EIP, MSR_PAT, MSR_STAR, MSR_LSTAR,
                                    MSR_CSTAR, MSR_SFMASK, MSR_FS_BASE, MSR_GS_BASE, MSR_KERNEL_GS_BASE };
    for (uint32_t m : all)
        CHECK(setNative(map, m, true) && isNative(map, m));
    cleared = 0;
    for (size_t b = 0; b < sizeof(map); b++)
        for (int k = 0; k < 8; k++)
            if (!((map[b] >> k) & 1))
                cleared++;
    CHECK(cleared == 2 * (sizeof(all) / sizeof(all[0])));

    /* Width check for the 64-bit managed-MSR trap argument (HvMsrs.hpp). managedOn() rejects
     * out-of-range indices afterwards; this only stops a wide argument from being truncated
     * onto a valid one (0x100000001 -> index 1). */
    unsigned idx = 999;
    CHECK(amdhv::hv::managedMsrIndex(0, &idx) && idx == 0);
    CHECK(amdhv::hv::managedMsrIndex(1, &idx) && idx == 1);
    CHECK(amdhv::hv::managedMsrIndex(143, &idx) && idx == 143);
    CHECK(amdhv::hv::managedMsrIndex(150, &idx) && idx == 150);
    CHECK(amdhv::hv::managedMsrIndex(0xFFFFFFFFull, &idx) && idx == 0xFFFFFFFFu);
    idx = 77;
    CHECK(!amdhv::hv::managedMsrIndex(0x100000000ull, &idx) && idx == 77);
    CHECK(!amdhv::hv::managedMsrIndex(0x100000001ull, &idx) && idx == 77);
    CHECK(!amdhv::hv::managedMsrIndex(~0ull, &idx) && idx == 77);
    CHECK(!amdhv::hv::managedMsrIndex(1, nullptr));

    if (fails) { printf("msr_map_test: %d FAILED\n", fails); return 1; }
    printf("msr_map_test: OK\n");
    return 0;
}

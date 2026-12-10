/*
 * apic_test.cpp - host-side tests for kext/Source/arch/ApicState.hpp.
 *
 * The guest-facing wiring needs a kext, but the register rules do not.
 */
#include <stdio.h>
#include <stdint.h>
#include <string.h>

#include "../kext/Source/arch/ApicState.hpp"

namespace {

int fails;
#define CHECK(c)                                                          \
    do {                                                                  \
        if (!(c)) {                                                       \
            printf("FAIL line %d: %s\n", __LINE__, #c);                   \
            fails++;                                                      \
        }                                                                 \
    } while (0)

void testLapicPriority()
{
    amdhv::apic::LapicState s;
    amdhv::apic::reset(s);
    CHECK(amdhv::apic::tprClass(s) == 0);
    CHECK(amdhv::apic::pprClass(s) == 0);
    s.tpr = 0x50;
    CHECK(amdhv::apic::tprClass(s) == 5);
    CHECK(amdhv::apic::pprClass(s) == 5);
    amdhv::apic::setIrr(s, 0x61);
    CHECK(amdhv::apic::takeInterrupt(s) == 0x61);   /* class 6 beats TPR class 5 */
    CHECK(amdhv::apic::highestIsrVector(s) == 0x61);
    CHECK(amdhv::apic::pprClass(s) == 6);
    CHECK(amdhv::apic::takeInterrupt(s) == 0);
    amdhv::apic::setIrr(s, 0x55);                   /* same class as TPR: blocked */
    CHECK(amdhv::apic::takeInterrupt(s) == 0);
    amdhv::apic::setEoi(s, 0x61);
    CHECK(amdhv::apic::highestIsrVector(s) == 0);
    s.tpr = 0x40;                               /* class 4 now lets the vector 0x55 through */
    CHECK(amdhv::apic::takeInterrupt(s) == 0x55);
}

void testLapicBounds()
{
    amdhv::apic::LapicState s;
    amdhv::apic::reset(s);
    amdhv::apic::setIrr(s, 0);
    amdhv::apic::setIrr(s, 15);
    amdhv::apic::setIrr(s, 256);
    for (unsigned i = 0; i < 8; i++)
        CHECK(s.irr[i] == 0);
    amdhv::apic::setIrr(s, 255);
    CHECK(s.irr[7] == (1u << 31));
    CHECK(amdhv::apic::takeInterrupt(s) == 255);
    amdhv::apic::setEoi(s, 255);
    CHECK(s.isr[7] == 0);
}

void testIoApic()
{
    amdhv::apic::IoApicState s;
    amdhv::apic::reset(s);
    CHECK(amdhv::apic::ioRead(s, 0x01) == 0x00170011u);   /* 24 redirection entries */
    CHECK((amdhv::apic::ioRead(s, 0x10) & 0x10000u) != 0); /* masked by default */
    amdhv::apic::ioWrite(s, 0x10, 0x21);                  /* vector 0x21, unmasked */
    CHECK(amdhv::apic::ioRead(s, 0x10) == 0x21);
    amdhv::apic::assertIrq(s, 0);
    CHECK(amdhv::apic::pendingVector(s) == 0x21);
    amdhv::apic::deassertIrq(s, 0);
    CHECK(amdhv::apic::pendingVector(s) == 0);
    /* A high half write keeps the low half, so masking one entry does not disturb its vector. */
    amdhv::apic::ioWrite(s, 0x11, 1);
    CHECK(amdhv::apic::ioRead(s, 0x10) == 0x21);
    CHECK((amdhv::apic::ioRead(s, 0x11) & 1) == 1);
    amdhv::apic::ioWrite(s, 0x10, 0x10021);              /* mask it again */
    amdhv::apic::assertIrq(s, 0);
    CHECK(amdhv::apic::pendingVector(s) == 0);

    /* ID register, reserved/version registers and unknown selectors. */
    amdhv::apic::ioWrite(s, 0x00, 0x05000000u);
    CHECK(amdhv::apic::ioRead(s, 0x00) == 0x05000000u);
    CHECK(amdhv::apic::ioRead(s, 0x02) == 0);
    CHECK(amdhv::apic::ioRead(s, 0x60) == 0);
    amdhv::apic::ioWrite(s, 0x60, 0);                     /* unknown selector: no-op */
    CHECK(amdhv::apic::ioRead(s, 0x60) == 0);

    /* Out-of-range vectors and empty state must not corrupt the register model. */
    amdhv::apic::LapicState q;
    amdhv::apic::reset(q);
    CHECK(amdhv::apic::highestIsrVector(q) == 0);
    CHECK(amdhv::apic::highestBit32(0) == 0);   /* no bit set: the scan falls through */
    amdhv::apic::setEoi(q, 15);
    amdhv::apic::setEoi(q, 256);
    CHECK(amdhv::apic::highestIsrVector(q) == 0);
}

void testAtpic()
{
    amdhv::apic::AtpicState s;
    amdhv::apic::reset(s);
    CHECK(s.mask == 0xFF);
    s.mask &= ~(1u << 4);
    s.request = 1u << 4;
    CHECK((s.request & ~s.mask) != 0);                    /* IRQ4 can be serviced */
    CHECK(amdhv::apic::atpicPending(s) == 0x34);          /* default ICW2 base 0x30 + IRQ4 */
    s.mask |= 1u << 4;
    CHECK(amdhv::apic::atpicPending(s) == 0);
    s.mask &= ~(1u << 4);
    s.service = 1u << 4;
    s.request = 0;
    CHECK(s.service == (1u << 4));
}

void testAtpicPriorityAndMaskLatch()
{
    /* Fixed priority: IRQ0 is highest, IRQ7 lowest (not the highest bit number). */
    amdhv::apic::AtpicState s;
    amdhv::apic::reset(s);
    s.mask = 0;
    s.irq_base = 0x20;
    s.request = (1u << 0) | (1u << 7);
    CHECK(amdhv::apic::atpicPending(s) == 0x20);          /* IRQ0 wins over IRQ7 */

    s.request = (1u << 3) | (1u << 5);
    CHECK(amdhv::apic::atpicPending(s) == 0x23);          /* IRQ3 wins over IRQ5 */

    /* Consuming a delivered request (inject_extint) clears only that line. */
    amdhv::apic::atpicClearRequest(s, 3);
    CHECK(amdhv::apic::atpicPending(s) == 0x25);
    amdhv::apic::atpicClearRequest(s, 99);                /* out of range: ignored */
    CHECK(amdhv::apic::atpicPending(s) == 0x25);

    /* Mask blocks delivery but does not erase a latched request. */
    s = {};
    amdhv::apic::reset(s);
    s.irq_base = 0x20;
    s.mask = 0xFF;                                        /* all masked */
    s.request |= (1u << 4);                               /* IRR latch stays set */
    CHECK(s.request == (1u << 4));
    CHECK(amdhv::apic::atpicPending(s) == 0);             /* masked -> not delivered */
    s.mask &= ~(1u << 4);                                 /* unmask */
    CHECK(amdhv::apic::atpicPending(s) == 0x24);          /* latched request now delivered */

    /* A request already in service is not reported as pending again. */
    s.request = (1u << 4);
    s.service = (1u << 4);
    CHECK(amdhv::apic::atpicPending(s) == 0);

    /* Higher-priority IRQ can preempt; lower-priority cannot. */
    s = {};
    amdhv::apic::reset(s);
    s.mask = 0;
    s.irq_base = 0x20;
    s.service = (1u << 5);
    s.request = (1u << 2) | (1u << 5);
    CHECK(amdhv::apic::atpicPending(s) == 0x22);          /* IRQ2 preempts IRQ5 */

    s.request = (1u << 7) | (1u << 5);
    CHECK(amdhv::apic::atpicPending(s) == 0);             /* IRQ7 blocked by IRQ5 */
}

void testIcrDeliveryDecode()
{
    /* INIT (DM=5) to physical destination APIC ID 1. */
    amdhv::apic::IcrDelivery d = amdhv::apic::decodeIcrDelivery((5u << 8), (1u << 24), 0);
    CHECK(d.isInitSipi && d.valid && !d.isSipi);
    CHECK(d.bitmap == (1ull << 1));

    /* SIPI (DM=6) uses vector as startup RIP, not as bitmap. */
    d = amdhv::apic::decodeIcrDelivery((6u << 8) | 0x08u, (2u << 24), 0);
    CHECK(d.isInitSipi && d.valid && d.isSipi);
    CHECK(d.bitmap == (1ull << 2));
    CHECK(d.rip == (0x08ull << 12));

    /* Reserved DM=3 must not be treated as INIT. */
    d = amdhv::apic::decodeIcrDelivery((3u << 8), (1u << 24), 0);
    CHECK(!d.isInitSipi && !d.valid);

    /* Physical broadcast destination 0xFF. */
    d = amdhv::apic::decodeIcrDelivery((5u << 8), (0xFFu << 24), 0);
    CHECK(d.valid && d.bitmap == ~0ull);

    /* Shorthand: self / all / all-excluding-self (destination field ignored). */
    d = amdhv::apic::decodeIcrDelivery((5u << 8) | (1u << 18), (9u << 24), 3);
    CHECK(d.valid && d.bitmap == (1ull << 3));
    d = amdhv::apic::decodeIcrDelivery((5u << 8) | (2u << 18), (9u << 24), 3);
    CHECK(d.valid && d.bitmap == ~0ull);
    d = amdhv::apic::decodeIcrDelivery((5u << 8) | (3u << 18), (9u << 24), 3);
    CHECK(d.valid && d.bitmap == (~0ull ^ (1ull << 3)));

    /* Logical destination mode (shorthand 0, bit 11 set): unresolved INIT/SIPI, no wrong target.
     * Caller must not silently deliver it; VmRun leaves the MMIO unserved so it surfaces as an
     * NPF/MMIO exit (there is no APIC_ACCESS_WRITE ABI code). */
    d = amdhv::apic::decodeIcrDelivery((5u << 8) | (1u << 11), (1u << 24), 0);
    CHECK(d.isInitSipi && !d.valid);

    /* Out-of-range APIC ID is safely ignored (no UB/shift). */
    d = amdhv::apic::decodeIcrDelivery((5u << 8), (80u << 24), 0);
    CHECK(d.valid && d.bitmap == 0);
}

void testLapicRegisters()
{
    amdhv::apic::LapicState s;
    amdhv::apic::reset(s);
    amdhv::apic::writeReg(s, 0x080, 0x50);
    CHECK(amdhv::apic::readReg(s, 0x080) == 0x50);
    CHECK(amdhv::apic::readReg(s, 0x0A0) == 0x50);
    amdhv::apic::writeReg(s, 0x300, 0x21);
    CHECK(amdhv::apic::readReg(s, 0x300) == 0x21);
    /* EOI clears the highest in-service vector, not the ESR register. */
    amdhv::apic::setIrr(s, 0x61);
    CHECK(amdhv::apic::takeInterrupt(s) == 0x61);
    CHECK(amdhv::apic::highestIsrVector(s) == 0x61);
    amdhv::apic::writeReg(s, 0x0B0, 0);
    CHECK(amdhv::apic::highestIsrVector(s) == 0);
    amdhv::apic::writeReg(s, 0x350, 0xE0);
    CHECK(amdhv::apic::readReg(s, 0x350) == 0xE0);
    CHECK(amdhv::apic::readReg(s, 0x777) == 0);

    /* ID/LDR/DFR/timer registers and writeReg's applied report (hv_vcpu_apic_write's
     * no_side_effect output): xAPIC ID writes take bits 31:24 only while SVR bit 8 is clear.
     * Timer offsets per SDM: 0x380 initial count, 0x390 current (read-only), 0x3E0 divide. */
    CHECK(amdhv::apic::readReg(s, 0x030) == 0x50014u);   /* version 0x14, max LVT entry 5 */
    s.apic_id = 3;
    CHECK(amdhv::apic::readReg(s, 0x020) == (3u << 24));
    CHECK(amdhv::apic::writeReg(s, 0x020, 0x07000000u));
    CHECK(s.apic_id == 7);
    CHECK(amdhv::apic::writeReg(s, 0x0D0, 0x12345678u));
    CHECK(amdhv::apic::readReg(s, 0x0D0) == 0x12345678u);
    CHECK(amdhv::apic::writeReg(s, 0x0E0, 0x80000000u));
    CHECK(amdhv::apic::readReg(s, 0x0E0) == 0x80000000u);
    CHECK(amdhv::apic::writeReg(s, 0x380, 0x1000u));    /* timer initial count */
    CHECK(amdhv::apic::readReg(s, 0x380) == 0x1000u);
    CHECK(amdhv::apic::writeReg(s, 0x3E0, 0xB));        /* divide configuration */
    CHECK(amdhv::apic::readReg(s, 0x3E0) == 0xB);
    CHECK(!amdhv::apic::writeReg(s, 0x390, 1));         /* timer current count is read-only */
    CHECK(!amdhv::apic::writeReg(s, 0x090, 1));      /* APR read-only */
    CHECK(!amdhv::apic::writeReg(s, 0x210, 1));      /* IRR read-only */
    CHECK(!amdhv::apic::writeReg(s, 0x777, 1));      /* unknown offset */
    CHECK(amdhv::apic::writeReg(s, 0x0B0, 0));       /* EOI has its side effect */
    uint8_t ext[8 + sizeof(amdhv::apic::LapicState)] = {0};
    amdhv::apic::encodeState(s, ext);
    uint32_t ver = 0;
    memcpy(&ver, ext, 4);
    CHECK(ver == 100);
    amdhv::apic::LapicState copy;
    amdhv::apic::reset(copy);
    CHECK(amdhv::apic::decodeState(copy, ext, sizeof(ext)));
    CHECK(amdhv::apic::readReg(copy, 0x080) == 0x50);
    /* Truncated blobs are refused without reading past the buffer (ASan watches ext). */
    CHECK(!amdhv::apic::decodeState(copy, ext, 4));
    CHECK(!amdhv::apic::decodeState(copy, ext, sizeof(ext) - 1));
    CHECK(!amdhv::apic::decodeState(copy, ext, 0));
    ext[0] = 0;                                   /* wrong version must be refused */
    CHECK(!amdhv::apic::decodeState(copy, ext, sizeof(ext)));
}

void testLapicReadOnlyRegs()
{
    amdhv::apic::LapicState s;
    amdhv::apic::reset(s);

    /* ESR lives at 0x280. EOI is write-only at 0x0B0 (a read must not alias ESR). */
    s.esr = 0x1234;
    CHECK(amdhv::apic::readReg(s, 0x280) == 0x1234);
    CHECK(amdhv::apic::readReg(s, 0x0B0) == 0);

    /* EOI write still clears the highest in-service vector. */
    amdhv::apic::setIrr(s, 0x61);
    CHECK(amdhv::apic::takeInterrupt(s) == 0x61);
    amdhv::apic::writeReg(s, 0x0B0, 0);
    CHECK(amdhv::apic::highestIsrVector(s) == 0);
    CHECK(amdhv::apic::readReg(s, 0x280) == 0x1234);     /* EOI did not clobber ESR */

    /* APR/ISR/TMR/IRR are read-only. */
    s.apr = 0x11;
    s.isr[1] = 0x22;
    s.tmr[2] = 0x33;
    s.irr[3] = 0x44;
    amdhv::apic::writeReg(s, 0x090, 0xdeadbeefu);
    amdhv::apic::writeReg(s, 0x110, 0xdeadbeefu);
    amdhv::apic::writeReg(s, 0x180 + 0x20, 0xdeadbeefu);
    amdhv::apic::writeReg(s, 0x200 + 0x30, 0xdeadbeefu);
    CHECK(s.apr == 0x11);
    CHECK(s.isr[1] == 0x22);
    CHECK(s.tmr[2] == 0x33);
    CHECK(s.irr[3] == 0x44);

    /* ESR write: value is ignored; ESR is updated from esr_pending and pending is cleared. */
    s.esr = 0x5;
    s.esr_pending = 0x2;
    amdhv::apic::writeReg(s, 0x280, 0xdeadbeefu);        /* written value must not become ESR */
    CHECK(amdhv::apic::readReg(s, 0x280) == 0x2);
    CHECK(s.esr_pending == 0);
    /* A second write with no new pending errors clears ESR. */
    amdhv::apic::writeReg(s, 0x280, 0xffffffffu);
    CHECK(amdhv::apic::readReg(s, 0x280) == 0);
}

void testLayouts()
{
    CHECK(sizeof(amdhv::apic::LapicState) == 240);
    CHECK(sizeof(amdhv::apic::IoApicState) == 272);
    CHECK(sizeof(amdhv::apic::AtpicState) == 16);
}

/* Wire formats captured from Apple's framework trap log (task trap 10).
 * hv_vm_lapic_set_intr(0, 0x41, edge)    -> a=0x7f4100000000, b low byte 0
 * hv_vm_lapic_set_intr(1, 0x44, level)   -> a=0x7f4400000001, b low byte 2
 * hv_vm_send_ioapic_intr(0x30)           -> a=0x30, b is an opaque cookie
 * IOAPIC redirection entry: vector 7:0, mask bit 16, destination 63:56. */
void testApicWireDecode()
{
    amdhv::apic::LapicIntrWire lapic = amdhv::apic::decodeLapicIntr(0x7f4100000000ull, 0x91f483e00000002ull);
    CHECK(lapic.vcpu == 0);
    CHECK(lapic.vector == 0x41);
    CHECK(lapic.trigger == 2);

    lapic = amdhv::apic::decodeLapicIntr(0x7f4400000001ull, 0x3f6a511900000000ull);
    CHECK(lapic.vcpu == 1);
    CHECK(lapic.vector == 0x44);
    CHECK(lapic.trigger == 0);

    amdhv::apic::IoapicIntrWire io = amdhv::apic::decodeIoapicIntr(0x30ull);
    CHECK(io.vector == 0x30);
    CHECK(io.destination == 0);
    CHECK(!io.masked);
    CHECK(io.valid);

    io = amdhv::apic::decodeIoapicIntr(0x02000000000000f0ull);  /* dest 2, vector 0xf0 */
    CHECK(io.vector == 0xf0);
    CHECK(io.destination == 2);
    CHECK(!io.masked);

    io = amdhv::apic::decodeIoapicIntr(0x0000000000010021ull);  /* masked redirection entry */
    CHECK(io.vector == 0x21);
    CHECK(io.masked);
    CHECK(!io.valid);

    io = amdhv::apic::decodeIoapicIntr(0xff00000000000060ull);  /* broadcast destination */
    CHECK(io.destination == 0xff);
    CHECK(io.valid);

    io = amdhv::apic::decodeIoapicIntr(0x0full);                 /* vector below the APIC's valid range */
    CHECK(io.vector == 0x0f);
    CHECK(!io.valid);
    CHECK(!io.logical);

    io = amdhv::apic::decodeIoapicIntr(0x2100000000000840ull);  /* logical mode (RTE bit 11), dest 0x21, vector 0x40 */
    CHECK(io.logical);
    CHECK(io.destination == 0x21);
    CHECK(io.valid);
}

/* xAPIC logical destination matching: flat mode (DFR bit 31 clear) matches any
 * shared bit between LDR's low byte and the destination; cluster mode (bit 31
 * set) needs the cluster nibble (dest 7:4 vs LDR 31:28) and a shared logical
 * bit (dest 3:0 vs LDR 27:24). */
void testLogicalDestMatches()
{
    const uint32_t flatDfr = 0;
    CHECK(amdhv::apic::logicalDestMatches(0x01u, flatDfr, 0x01));
    CHECK(amdhv::apic::logicalDestMatches(0x81u, flatDfr, 0x01));
    CHECK(amdhv::apic::logicalDestMatches(0xFFu, flatDfr, 0x40));
    CHECK(!amdhv::apic::logicalDestMatches(0x02u, flatDfr, 0x01));
    CHECK(!amdhv::apic::logicalDestMatches(0x00u, flatDfr, 0xFF));

    const uint32_t clusterDfr = 0x80000000u;
    const uint32_t ldrCluster2Bit1 = (2u << 28) | (1u << 24);
    CHECK(amdhv::apic::logicalDestMatches(ldrCluster2Bit1, clusterDfr, 0x21));   /* cluster 2, logical bit 0 */
    CHECK(!amdhv::apic::logicalDestMatches(ldrCluster2Bit1, clusterDfr, 0x22));  /* wrong logical bit */
    CHECK(!amdhv::apic::logicalDestMatches(ldrCluster2Bit1, clusterDfr, 0x31));  /* wrong cluster */
    CHECK(!amdhv::apic::logicalDestMatches(ldrCluster2Bit1, clusterDfr, 0x01));  /* cluster 0 */
    const uint32_t ldrClusterFMulti = (0xFu << 28) | 0x0Fu << 24;
    CHECK(amdhv::apic::logicalDestMatches(ldrClusterFMulti, clusterDfr, 0xF8));
    /* The same LDR/destination pair must not match across modes by accident:
     * flat reads only the low byte, cluster reads only the top nibble. */
    CHECK(!amdhv::apic::logicalDestMatches(ldrCluster2Bit1, flatDfr, 0x21));
    CHECK(!amdhv::apic::logicalDestMatches(0x21u, clusterDfr, 0x21));

    /* Bitmap form over a VM's LAPICs: index i is vCPU i's LDR/DFR pair, bit position is its APIC ID. */
    const uint32_t ldrs[4] = { 0x80u, (2u << 28) | (1u << 24), (2u << 28) | (2u << 24), 0x00u };
    const uint32_t dfrs[4] = { 0u, clusterDfr, clusterDfr, 0u };
    const uint32_t ids[4]  = { 0u, 1u, 2u, 3u };
    CHECK(amdhv::apic::logicalDestBitmap(ldrs, dfrs, ids, 4, 0x80) == 0x1ull);   /* flat: only vCPU0's LDR bit 7 */
    CHECK(amdhv::apic::logicalDestBitmap(ldrs, dfrs, ids, 4, 0x21) == 0x2ull);   /* cluster 2, logical bit 0: only vCPU1 */
    CHECK(amdhv::apic::logicalDestBitmap(ldrs, dfrs, ids, 4, 0x22) == 0x4ull);   /* cluster 2, logical bit 1: only vCPU2 */
    CHECK(amdhv::apic::logicalDestBitmap(ldrs, dfrs, ids, 4, 0x23) == 0x6ull);   /* cluster 2, logical bits 0+1: vCPU1+vCPU2 */
    CHECK(amdhv::apic::logicalDestBitmap(ldrs, dfrs, ids, 4, 0xFF) == 0x1ull);  /* flat vCPU0 matches; cluster nibble F matches nobody */
    CHECK(amdhv::apic::logicalDestBitmap(ldrs, dfrs, ids, 0, 0xFF) == 0ull);

    /* Bit position follows APIC ID, not the array index (the two come from independent slot
     * allocations). Index 3 carries a client-written ID of 99 and must never set a bit. */
    const uint32_t remappedIds[4] = { 7u, 5u, 9u, 99u };
    const uint32_t ldrsAll[4]     = { 0x80u, (2u << 28) | (1u << 24), (2u << 28) | (2u << 24), 0xFFu };
    CHECK(amdhv::apic::logicalDestBitmap(ldrsAll, dfrs, remappedIds, 4, 0x80) == (1ull << 7));
    CHECK(amdhv::apic::logicalDestBitmap(ldrsAll, dfrs, remappedIds, 4, 0x21) == (1ull << 5));
    CHECK(amdhv::apic::logicalDestBitmap(ldrsAll, dfrs, remappedIds, 4, 0x23) == ((1ull << 5) | (1ull << 9)));
    CHECK(amdhv::apic::logicalDestBitmap(ldrsAll, dfrs, remappedIds, 4, 0xFF) == (1ull << 7));
}

/* hv_vm_lapic_msi hands the trap (data << 32) | addr. Captured wire values:
 * addr 0xfee00000, data 0x41 -> arg 0x41fee00000 (physical destination 0)
 * addr 0xfee01000, data 0x50 -> arg 0x50fee01000 (physical destination 1)
 * MSI address: 31:20 0xfee, 19:12 destination, bit 3 redirection hint, bit 2 logical mode.
 * MSI data: 7:0 vector. */
void testApicMsiDecode()
{
    amdhv::apic::LapicMsiWire m = amdhv::apic::decodeLapicMsi(0xFEE00000ull, 0x41ull);
    CHECK(m.valid);
    CHECK(m.vector == 0x41);
    CHECK(m.destination == 0);
    CHECK(!m.logical);
    CHECK(!m.redirect);

    m = amdhv::apic::decodeLapicMsi(0xFEE01000ull, 0x50ull);
    CHECK(m.valid);
    CHECK(m.vector == 0x50);
    CHECK(m.destination == 1);

    m = amdhv::apic::decodeLapicMsi(0xFEE00008ull, 0x60ull);     /* redirection hint (bit 3) */
    CHECK(m.valid);
    CHECK(m.redirect);
    CHECK(!m.logical);

    m = amdhv::apic::decodeLapicMsi(0xFEE00004ull, 0x61ull);     /* logical destination mode (bit 2) */
    CHECK(m.valid);
    CHECK(m.logical);

    m = amdhv::apic::decodeLapicMsi(0xFEC00000ull, 0x62ull);     /* IOAPIC address, not an MSI */
    CHECK(!m.valid);

    m = amdhv::apic::decodeLapicMsi(0xFEE00000ull, 0x0full);     /* vector below the APIC's valid range */
    CHECK(!m.valid);
}

} // namespace

int main()
{
    testLapicPriority();
    testLapicBounds();
    testIoApic();
    testAtpic();
    testAtpicPriorityAndMaskLatch();
    testLapicRegisters();
    testLapicReadOnlyRegs();
    testLayouts();
    testApicWireDecode();
    testApicMsiDecode();
    testLogicalDestMatches();
    testIcrDeliveryDecode();
    if (fails) {
        printf("apic_test: %d failure(s)\n", fails);
        return 1;
    }
    printf("apic_test: OK\n");
    return 0;
}

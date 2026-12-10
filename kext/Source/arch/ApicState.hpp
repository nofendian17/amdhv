/*
 * ApicState.hpp - the software APIC registers an in-kernel provider has to keep.
 *
 * The layouts mirror Hypervisor.framework's hv_apic_state / hv_atpic_state / hv_ioapic_state so a
 * get/put trap can copy them verbatim. The register rules are host-testable here
 * (tests/apic_test.cpp); the VMCB/NPT side that makes guest accesses reach them lives in the kext.
 */
#ifndef AMDHV_APIC_STATE_HPP
#define AMDHV_APIC_STATE_HPP

#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace amdhv {
namespace apic {

struct LapicState {
    uint64_t apic_gpa;
    uint64_t apic_controls;
    uint64_t tsc_deadline;
    uint32_t apic_id;
    uint32_t ver;
    uint32_t tpr;
    uint32_t apr;
    uint32_t ldr;
    uint32_t dfr;
    uint32_t svr;
    uint32_t isr[8];
    uint32_t tmr[8];
    uint32_t irr[8];
    uint32_t esr;
    uint32_t lvt[7];
    uint32_t icr[2];
    uint32_t icr_timer;
    uint32_t dcr_timer;
    uint32_t ccr_timer;
    uint32_t esr_pending;
    uint32_t boot_state;
    uint32_t aeoi[8];
};

struct AtpicState {
    uint8_t ready, icw_num, rd_cmd_reg;
    uint8_t aeoi, poll, rotate, sfn;
    uint8_t irq_base, request, service, mask, smm, last_request, lowprio, intr_raised, elc;
};

struct IoApicState {
    uint64_t rtbl[32];
    uint32_t irr;
    uint32_t ioa_id;
    uint32_t ioregsel;
};

/* xAPIC logical destination matching (Intel SDM, logical destination mode):
 * DFR bit 31 clear is flat mode, where the low byte of LDR is the bitmap of
 * APIC IDs this LAPIC accepts and any shared bit with the destination matches.
 * DFR bit 31 set is cluster mode: destination bits 7:4 are the cluster ID and
 * must equal LDR bits 31:28, and any shared bit between destination bits 3:0
 * and LDR bits 27:24 matches. `dest` is the 8-bit destination field (MSI
 * address bits 19:12, or the ICR destination byte). */
inline bool logicalDestMatches(uint32_t ldr, uint32_t dfr, unsigned dest)
{
    dest &= 0xFFu;
    if ((dfr & 0x80000000u) == 0)
        return (ldr & dest) != 0;
    const unsigned cluster = (dest >> 4) & 0xFu;
    return ((ldr >> 28) & 0xFu) == cluster && (((ldr >> 24) & 0xFu) & (dest & 0xFu)) != 0;
}

/** Bitmap of the LAPICs whose LDR/DFR match a logical destination byte, bit `apicIds[i]` per LAPIC.
 * The bit position is the LAPIC's own APIC ID (the vCPU id the client sees), not the array index:
 * the two come from independent first-free allocations and can diverge under concurrent vCPU
 * creation. IDs >= 64 (a client-written state can carry any value) never set a bit. */
inline uint64_t logicalDestBitmap(const uint32_t *ldrs, const uint32_t *dfrs, const uint32_t *apicIds,
                                  unsigned count, unsigned dest)
{
    uint64_t bitmap = 0;
    for (unsigned i = 0; i < count && i < 64; i++)
        if (apicIds[i] < 64 && logicalDestMatches(ldrs[i], dfrs[i], dest))
            bitmap |= 1ull << apicIds[i];
    return bitmap;
}

/**
 * @brief Reset the object to a clean state.
 *
 * @param s State object to operate on.
 */
inline void reset(LapicState &s)
{
    for (unsigned i = 0; i < 8; i++)
        s.isr[i] = s.tmr[i] = s.irr[i] = s.aeoi[i] = 0;
    for (unsigned i = 0; i < 7; i++)
        s.lvt[i] = 0;
    s.icr[0] = s.icr[1] = 0;
    s.apic_gpa = s.apic_controls = s.tsc_deadline = 0;
    s.apic_id = s.tpr = s.apr = s.ldr = s.dfr = s.svr = 0;
    s.ver     = 0x50014;   /* xAPIC version 0x14 (low byte), max LVT entry 5 (bits 23:16) */
    s.esr = s.icr_timer = s.dcr_timer = s.ccr_timer = s.esr_pending = 0;
    s.boot_state = 0;
}

/**
 * @brief Reset the object to a clean state.
 *
 * @param s State object to operate on.
 */
inline void reset(AtpicState &s)
{
    s.ready = s.icw_num = s.rd_cmd_reg = 0;
    s.aeoi = s.poll = s.rotate = s.sfn = 0;
    s.irq_base = 0x30;
    s.request = s.service = s.smm = s.last_request = s.lowprio = 0;
    s.mask = 0xFF;                       /* every IRQ masked until the guestInitialises it */
    s.intr_raised = s.elc = 0;
}

/**
 * @brief Reset the object to a clean state.
 *
 * @param s State object to operate on.
 */
inline void reset(IoApicState &s)
{
    for (unsigned i = 0; i < 32; i++)
        s.rtbl[i] = 0x00010000ull;       /* masked, vector 0 */
    s.irr = s.ioa_id = s.ioregsel = 0;
}

/**
 * @brief Return the task-priority class of the current TPR.
 *
 * @param s State object to operate on.
 *
 * @return The unsigned result.
 */
inline unsigned tprClass(const LapicState &s) { return (s.tpr >> 4) & 0xF; }

/** Highest ISR class currently in service; the PPR is the larger of it and the TPR class. */
inline unsigned highestBit32(uint32_t v)
{
    for (int bit = 31; bit >= 0; bit--)
        if (v & (1u << bit))
            return (unsigned)bit;
    return 0;
}

/**
 * @brief Return the highest-priority vector currently in service.
 *
 * @param s State object to operate on.
 *
 * @return The unsigned result.
 */
inline unsigned highestIsrVector(const LapicState &s)
{
    for (int i = 7; i >= 0; i--)
        if (s.isr[i])
            return (unsigned)i * 32 + highestBit32(s.isr[i]);
    return 0;                            /* no vector in service */
}

/**
 * @brief Return the processor-priority class of the LAPIC.
 *
 * @param s State object to operate on.
 *
 * @return The unsigned result.
 */
inline unsigned pprClass(const LapicState &s)
{
    const unsigned inService = highestIsrVector(s) / 16;
    return tprClass(s) > inService ? tprClass(s) : inService;
}

/**
 * @brief Mark an interrupt request pending in the IRR.
 *
 * @param s State object to operate on.
 * @param vector Interrupt vector.
 */
inline void setIrr(LapicState &s, unsigned vector)
{
    if (vector < 16 || vector > 255)
        return;
    s.irr[vector / 32] |= 1u << (vector & 31);
}

/**
 * @brief Clear an interrupt from the ISR after an EOI.
 *
 * @param s State object to operate on.
 * @param vector Interrupt vector.
 */
inline void setEoi(LapicState &s, unsigned vector)
{
    if (vector < 16 || vector > 255)
        return;
    s.isr[vector / 32] &= ~(1u << (vector & 31));
}

/** Moves the highest-priority IRR entry above the PPR into ISR: the interrupt the core may inject. */
inline unsigned takeInterrupt(LapicState &s)
{
    for (int i = 7; i >= 0; i--) {
        uint32_t v = s.irr[i];
        while (v) {
            const unsigned bit = highestBit32(v);
            const unsigned vector = (unsigned)i * 32 + bit;
            v &= ~(1u << bit);
            if (vector >= 16 && vector / 16 > pprClass(s)) {
                s.irr[i] &= ~(1u << bit);
                s.isr[i] |= 1u << bit;
                return vector;
            }
        }
    }
    return 0;
}

/** MMIO view of the LAPIC register file used by hv_vcpu_apic_read/write. Offsets the state struct
 * does not model are accepted but read as zero; the fields a guest actually uses are mapped. */
inline uint32_t readReg(const LapicState &s, uint32_t off)
{
    if (off == 0x020) return s.apic_id << 24;             /* ID (xAPIC: bits 31:24) */
    if (off == 0x030) return s.ver;                       /* version */
    if (off == 0x080) return s.tpr;
    if (off == 0x090) return s.apr;
    if (off == 0x0A0) return pprClass(s) << 4;
    if (off == 0x0B0) return 0;                          /* EOI is write-only */
    if (off == 0x0D0) return s.ldr;
    if (off == 0x0E0) return s.dfr;
    if (off == 0x0F0) return s.svr;
    if (off >= 0x100 && off < 0x180) return s.isr[(off - 0x100) >> 4];
    if (off >= 0x180 && off < 0x200) return s.tmr[(off - 0x180) >> 4];
    if (off >= 0x200 && off < 0x280) return s.irr[(off - 0x200) >> 4];
    if (off == 0x280) return s.esr;
    if (off == 0x300) return s.icr[0];
    if (off == 0x310) return s.icr[1];
    if (off >= 0x320 && off <= 0x370 && ((off - 0x320) & 0xF) == 0) return s.lvt[(off - 0x320) >> 4];
    if (off == 0x380) return s.icr_timer;                /* timer initial count */
    if (off == 0x390) return s.ccr_timer;                /* timer current count (stored; no timer runs) */
    if (off == 0x3E0) return s.dcr_timer;                /* divide configuration */
    return 0;
}

/**
 * @brief Write Reg. Returns true when a writable register took the value (or the write had its
 * side effect, EOI/ESR), false for read-only/unknown offsets — the front end reports that as
 * hv_vcpu_apic_write's no_side_effect output.
 *
 * @param s State object to operate on.
 * @param off Byte offset.
 * @param value Value to apply.
 */
inline bool writeReg(LapicState &s, uint32_t off, uint32_t value)
{
    if (off == 0x020) {   /* ID: xAPIC mode takes bits 31:24, x2APIC (SVR bit 8) the full value */
        s.apic_id = (s.svr & 0x100) ? value : ((value >> 24) & 0xFF);
        return true;
    }
    if (off == 0x080) { s.tpr = value; return true; }
    if (off == 0x090) return false;                      /* APR is read-only */
    if (off == 0x0A0) return false;                      /* PPR is read-only */
    if (off == 0x0B0) { setEoi(s, highestIsrVector(s)); return true; }   /* EOI */
    if (off == 0x0D0) { s.ldr = value; return true; }
    if (off == 0x0E0) { s.dfr = value; return true; }
    if (off == 0x0F0) { s.svr = value; return true; }
    if (off >= 0x100 && off < 0x280) return false;       /* ISR/TMR/IRR are read-only */
    if (off == 0x280) {
        /* xAPIC ESR write: value is ignored; update ESR with errors recorded since the previous
         * write and clear the pending error set. (No error sources are modeled yet, so this clears
         * a stale ESR when no pending errors exist.) */
        s.esr = s.esr_pending;
        s.esr_pending = 0;
        return true;
    }
    if (off == 0x300) { s.icr[0] = value; return true; }
    if (off == 0x310) { s.icr[1] = value; return true; }
    if (off >= 0x320 && off <= 0x370 && ((off - 0x320) & 0xF) == 0) {
        s.lvt[(off - 0x320) >> 4] = value;
        return true;
    }
    if (off == 0x380) { s.icr_timer = value; return true; }
    if (off == 0x390) return false;                      /* current count is read-only */
    if (off == 0x3E0) { s.dcr_timer = value; return true; }
    return false;
}

/** Encode/decode into a KERNEL buffer. The caller then uses copyout/copyin for the user pointer:
 * memcpy straight to userspace faults under SMAP. */
inline void encodeState(const LapicState &s, void *kernelExt)
{
    const uint32_t ver = 100;                 /* HV_APIC_STATE_EXT_VER */
    memcpy(kernelExt, &ver, 4);               /* +4 is padding in the SDK struct */
    memcpy((uint8_t *)kernelExt + 8, &s, sizeof(s));
}

/**
 * @brief Decode the kernel-provided APIC state blob.
 *
 * @param s State object to operate on.
 * @param kernelExt Kernel-provided extended state blob.
 *
 * @return The bool result.
 */
inline bool decodeState(LapicState &s, const void *kernelExt, size_t len)
{
    /* The blob comes from the client through the framework: refuse a short one
     * instead of copying struct-sized bytes out of whatever follows it. */
    if (!kernelExt || len < 8 + sizeof(LapicState))
        return false;
    uint32_t ver = 0;
    memcpy(&ver, kernelExt, 4);
    if (ver != 100)                           /* HV_APIC_STATE_EXT_VER */
        return false;
    memcpy(&s, (const uint8_t *)kernelExt + 8, sizeof(s));
    return true;
}

struct IcrDelivery {
    bool     isInitSipi; /* DM is INIT(5) or SIPI(6) */
    bool     valid;      /* target resolved; safe to publish */
    bool     isSipi;
    uint64_t bitmap;     /* target vCPU bitmap */
    uint64_t rip;        /* SIPI startup RIP (vector << 12) */
};

/* Decode INIT/SIPI delivery from xAPIC ICR write. Physical destination mode is resolved here;
 * logical destination mode (shorthand==0) is reported unresolved (valid=false, isInitSipi=true)
 * because resolving it needs every LAPIC's LDR/DFR: the caller resolves it with
 * logicalDestBitmap() over the VM's LAPIC states. */
static inline IcrDelivery decodeIcrDelivery(uint32_t icrLow, uint32_t icrHigh, uint8_t selfApicId)
{
    IcrDelivery d = { false, false, false, 0, 0 };
    const unsigned dm = (icrLow >> 8) & 7u;         /* 101b=INIT, 110b=SIPI */
    if (dm != 5 && dm != 6)
        return d;
    d.isInitSipi = true;
    d.isSipi = (dm == 6);
    const unsigned shorthand = (icrLow >> 18) & 3u; /* 0=none 1=self 2=all 3=all-excl-self */
    const bool logical = (icrLow & (1u << 11)) != 0;
    if (shorthand == 0 && logical)
        return d; /* logical destination not resolved */
    const unsigned dest = (unsigned)((icrHigh >> 24) & 0xFFu);
    const unsigned self = (unsigned)(selfApicId & 0x3Fu);
    uint64_t bitmap = 0;
    switch (shorthand) {
    case 0: bitmap = (dest == 0xFFu) ? ~0ull : ((dest < 64) ? (1ull << dest) : 0); break;
    case 1: bitmap = (self < 64) ? (1ull << self) : 0; break;
    case 2: bitmap = ~0ull; break;
    case 3: bitmap = ~(1ull << self); break;
    }
    d.valid = true;
    d.bitmap = bitmap;
    if (d.isSipi)
        d.rip = (uint64_t)(icrLow & 0xFFu) << 12;
    return d;
}

inline unsigned lowestBit8(uint8_t v)
{
    for (unsigned i = 0; i < 8; i++)
        if (v & (1u << i))
            return i;
    return 0;
}

/** Highest-priority (lowest-numbered) unmasked 8259A request, translated to an interrupt vector
 * via ICW2's base. IRR bits stay latched in s.request even while masked; IMR only gates delivery.
 * Fixed priority: an in-service IRQ blocks lower/equal-priority requests but allows higher-priority
 * (lower-numbered) preemption.
 * Limitation: fixed-priority mode only. rotate/lowprio/smm/sfn (priority rotation, special mask,
 * special fully-nested) are not modeled; callers relying on them need explicit support. */
inline unsigned atpicPending(const AtpicState &s)
{
    const uint8_t pending = s.request & ~s.mask;
    if (!pending)
        return 0;
    uint8_t allowed = pending;
    if (s.service) {
        const unsigned inService = lowestBit8(s.service); /* highest-priority in-service IRQ */
        allowed = (uint8_t)(pending & ((1u << inService) - 1u));
    }
    if (!allowed)
        return 0;
    return (unsigned)s.irq_base + lowestBit8(allowed);
}

/** Consume a latched 8259A request (the line was acknowledged by delivering its vector). */
inline void atpicClearRequest(AtpicState &s, unsigned irq)
{
    if (irq < 8)
        s.request &= ~(1u << irq);
}

/** I/O APIC redirect-table access through the IOREGSEL/IOWIN pair. */
inline uint32_t ioRead(const IoApicState &s, uint32_t sel)
{
    if (sel == 0x00)
        return s.ioa_id << 24;
    if (sel == 0x01)
        return 0x00170011u;              /* 24 entries, APIC version 0x17 */
    if (sel == 0x02)
        return 0;
    if (sel >= 0x10 && sel < 0x50) {
        const uint64_t e = s.rtbl[(sel - 0x10) / 2];
        return (sel & 1) ? (uint32_t)(e >> 32) : (uint32_t)e;
    }
    return 0;
}

/**
 * @brief Write a register of the I/O APIC redirect table.
 *
 * @param s State object to operate on.
 * @param sel I/O APIC register selector.
 * @param value Value to apply.
 */
inline void ioWrite(IoApicState &s, uint32_t sel, uint32_t value)
{
    if (sel == 0x00)
        s.ioa_id = value >> 24;
    else if (sel >= 0x10 && sel < 0x50) {
        const unsigned i = (sel - 0x10) / 2;
        if (sel & 1)
            s.rtbl[i] = (s.rtbl[i] & 0xffffffffull) | ((uint64_t)value << 32);
        else
            s.rtbl[i] = (s.rtbl[i] & ~0xffffffffull) | value;
    }
}

/**
 * @brief Assert an I/O APIC input line.
 *
 * @param s State object to operate on.
 * @param intin I/O APIC input line.
 */
inline void assertIrq(IoApicState &s, unsigned intin)
{
    if (intin < 32)
        s.irr |= 1u << intin;
}

/**
 * @brief Deassert an I/O APIC input line.
 *
 * @param s State object to operate on.
 * @param intin I/O APIC input line.
 */
inline void deassertIrq(IoApicState &s, unsigned intin)
{
    if (intin < 32)
        s.irr &= ~(1u << intin);
}

/** Highest unmasked redirected interrupt, or 0. Bit 16 of a low entry is the mask bit. */
inline unsigned pendingVector(const IoApicState &s)
{
    unsigned best = 0;
    for (unsigned i = 0; i < 32; i++) {
        if (!(s.irr & (1u << i)) || (s.rtbl[i] & 0x10000u))
            continue;
        const unsigned vector = (unsigned)(s.rtbl[i] & 0xFF);
        if (vector > best)
            best = vector;
    }
    return best;
}

/* Wire formats of the two task-trap-10 calls that inject interrupts. Decoded from the framework's
 * own argument blocks (see docs/COMPATIBILITY_CHECKLIST.md); the IOAPIC entry layout is the one
 * Apple documents for hv_vm_send_ioapic_intr and AMD APM Vol.2 uses for the I/O APIC RTE.
 * Source: https://developer.apple.com/documentation/hypervisor/hv_vm_send_ioapic_intr
 *         https://developer.apple.com/documentation/hypervisor/hv_vm_lapic_set_intr */
struct LapicIntrWire {
    unsigned vcpu;
    unsigned vector;
    unsigned trigger;
};

inline LapicIntrWire decodeLapicIntr(uint64_t a, uint64_t b)
{
    return { (unsigned)(a & 0xFFFFFFFFull), (unsigned)((a >> 32) & 0xFFull), (unsigned)(b & 0xFFull) };
}

struct IoapicIntrWire {
    unsigned vector;
    unsigned destination;
    bool     masked;
    bool     logical;  /* RTE destination-mode bit 11: 0 = physical, 1 = logical (LDR/DFR) */
    bool     valid;
};

inline IoapicIntrWire decodeIoapicIntr(uint64_t data)
{
    const unsigned vector = (unsigned)(data & 0xFFull);
    const bool     masked = (data & 0x10000ull) != 0;
    const bool     logical = (data & 0x800ull) != 0;
    return { vector, (unsigned)((data >> 56) & 0xFFull), masked, logical,
             vector >= 16 && vector <= 255 && !masked };
}

/* hv_vm_lapic_msi receives an MSI message: address 31:20 = 0xfee, 19:12 = destination, bit 3 =
 * redirection hint, bit 2 = destination mode; data 7:0 = vector (AMD APM Vol.2, LAPIC MSI). */
struct LapicMsiWire {
    unsigned vector;
    unsigned destination;
    bool     logical;
    bool     redirect;
    bool     valid;
};

inline LapicMsiWire decodeLapicMsi(uint64_t addr, uint64_t data)
{
    const unsigned vector = (unsigned)(data & 0xFFull);
    return { vector, (unsigned)((addr >> 12) & 0xFFull), ((addr >> 2) & 1ull) != 0,
             ((addr >> 3) & 1ull) != 0,
             (addr & 0xFFF00000ull) == 0xFEE00000ull && vector >= 16 && vector <= 255 };
}

} // namespace apic
} // namespace amdhv

#endif

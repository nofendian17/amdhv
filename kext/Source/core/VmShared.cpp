/*
 * VmShared.cpp - the part of a VM all its vCPUs share: the nested page tables,
 * the per-VM address spaces and the per-task VM registry.
 */
#include <IOKit/IOLib.h>

#include "KernelDecls.hpp"
#include "Frontend.hpp"
#include "Asid.hpp"
#include "MsrMap.hpp"
#include "RunDeadline.hpp"
#include "SleepPolicy.hpp"
#include "TlbPolicy.hpp"
#include "LazyLookup.hpp"
#include "X86.hpp"
#include "Log.hpp"
#include "SVM.hpp"
#include "Vm.hpp"
#include "ApicMmio.hpp"

#define super OSObject

OSDefineMetaClassAndStructors(com_amdhv_AMDHVVmShared, OSObject)

using namespace amdhv;
using namespace amdhv::vmcb;

/* ---- the part of a VM all its vCPUs share ---- */

static_assert((int)AMDHV_MEM_READ == (int)amdhv::npt::PERM_R && (int)AMDHV_MEM_WRITE == (int)amdhv::npt::PERM_W &&
                  (int)AMDHV_MEM_EXEC == (int)amdhv::npt::PERM_X,
              "AMDHV_MEM_* must match the NPT permission bits");

namespace {

/** Table pages are wired physically contiguous kernel pages. Node bookkeeping is plain kernel heap. */
bool nptAllocPage(void *, amdhv::npt::Page *out)
{
    amdhv::PhysMem *m = (amdhv::PhysMem *)IOMalloc(sizeof(amdhv::PhysMem));
    if (!m)
        return false;
    if (!amdhv::physAlloc(m, 4096)) {
        IOFree(m, sizeof(amdhv::PhysMem));
        return false;
    }
    out->va     = m->va;
    out->pa     = m->pa;
    out->handle = m;
    return true;
}

/**
 * @brief Release an NPT page through the allocator.
 *
 * @param p Page or pointer.
 */
void nptFreePage(void *, const amdhv::npt::Page *p)
{
    amdhv::PhysMem *m = (amdhv::PhysMem *)p->handle;
    amdhv::physFree(m);
    IOFree(m, sizeof(amdhv::PhysMem));
}

/**
 * @brief Allocate zeroed kernel heap memory for the NPT.
 *
 * @param n Number of bytes.
 */
void *nptAllocMem(void *, size_t n)
{
    void *p = IOMalloc(n);
    if (p)
        bzero(p, n);
    return p;
}

/**
 * @brief Release NPT heap memory through the allocator.
 *
 * @param p Page or pointer.
 * @param n Number of bytes.
 */
void nptFreeMem(void *, void *p, size_t n)
{
    IOFree(p, n);
}

const amdhv::npt::Allocator kNptAllocator = { nullptr, nptAllocPage, nptFreePage, nptAllocMem,
                                            nptFreeMem };

/*
 * Registration is capped per VM at kMaxLazyChunks chunks (32768, i.e.
 * 64 GiB of guest RAM). AppleHV has no such
 * cap, but there every registration is also a kernel descriptor object retained
 * for the VM's lifetime: unbounded registration is unbounded kernel heap for
 * one entitled process. Past the cap, map fails with kIOReturnNoResources.
 * Within the cap, a map that cannot be wired still fails naturally in
 * prepare(), in the descriptor/backing allocation, or in Table::mapRange()
 * (kIOReturnNoMemory), which the front end surfaces as HV_NO_RESOURCES.
 *
 * Like AppleHV, registration is lazy: hv_vm_map only records the range (as
 * 2 MiB chunks), and a chunk is wired (prepare) and installed into the NPT on
 * the first guest fault inside it (faultInLazyGpa). Untouched guest RAM costs
 * the host nothing, which is what lets a VM larger than free RAM still boot.
 */
const uint64_t kLazyChunkSize = 2ull << 20;
const uint32_t kMaxLazyChunks = 32768;   /* per-VM registration quota: 64 GiB of guest RAM */

} // namespace

namespace {
IOLock *gSharedLock;                       /* guards the registry below */
com_amdhv_AMDHVVmShared *gShared[16];
uint64_t gNextId = 1;

/**
 * @brief Return the lazily created VM registry lock.
 */
IOLock *sharedLock()
{
    if (!gSharedLock) {
        IOLock *l = IOLockAlloc();
        if (l && !OSCompareAndSwapPtr(nullptr, l, &gSharedLock))
            IOLockFree(l);
    }
    return gSharedLock;
}

} // namespace

com_amdhv_AMDHVVmShared *com_amdhv_AMDHVVmShared::create(task_t owner, IOReturn *err)
{
    IOLock *reg = sharedLock();
    if (!reg) {
        *err = kIOReturnNoMemory;
        return nullptr;
    }
    com_amdhv_AMDHVVmShared *sh = OSTypeAlloc(com_amdhv_AMDHVVmShared);
    if (!sh) {
        *err = kIOReturnNoMemory;
        return nullptr;
    }
    if (!sh->init()) {
        sh->release();
        *err = kIOReturnNoMemory;
        return nullptr;
    }
    if (!sh->setup(owner)) {
        sh->release();
        *err = kIOReturnNoMemory;
        return nullptr;
    }
    IOLockLock(reg);
    int slot = -1;
    for (unsigned i = 0; i < sizeof(gShared) / sizeof(gShared[0]); i++) {
        if (!gShared[i]) {
            slot = (int)i;
            break;
        }
    }
    if (slot >= 0) {
        sh->fId = gNextId++;
        gShared[slot] = sh;            /* not retained: free() takes it out again */
    }
    IOLockUnlock(reg);
    if (slot < 0) {
        AMDHV_WARN("VmCreate: too many VMs");
        sh->release();
        *err = kIOReturnNoResources;
        return nullptr;
    }
    *err = kIOReturnSuccess;
    return sh;
}

bool com_amdhv_AMDHVVmShared::init()
{
    if (!OSObject::init())
        return false;
    fId = 0;
    fOwner = nullptr;
    fRw = nullptr;
    fRegLock = nullptr;
    bzero(fVcpus, sizeof(fVcpus));
    bzero(fLazy, sizeof(fLazy));
    fPagesMapped = 0;
    fLazyChunks    = 0;
    fMaxLazyChunks = kMaxLazyChunks;
    fTlbGen = 1;                  /* 1, not 0: every vCPU's first run flushes the TLB */
    fIon = nullptr;
    fSpaceIds.reset();            /* space 0 (fNpt) is the default; the rest start free */
    fRw = IORWLockAlloc();
    fRegLock = IOLockAlloc();
    return fRw && fRegLock;
}

void com_amdhv_AMDHVVmShared::free()
{
    IOLock *reg = gSharedLock;
    if (reg) {
        IOLockLock(reg);
        for (unsigned i = 0; i < sizeof(gShared) / sizeof(gShared[0]); i++)
            if (gShared[i] == this)
                gShared[i] = nullptr;
        IOLockUnlock(reg);
    }
    /* Unpins every buffer that is still mapped, then returns the tables. */
    fNpt.shutdown(&releaseOwner, this);
    for (unsigned i = 0; i < amdhv::space::kMax; i++)
        fSpaces[i].shutdown(&releaseOwner, this);
    /* Installed pages are gone; drop the registrations (and their chunk references) now. */
    for (unsigned i = 0; i < sizeof(fLazy) / sizeof(fLazy[0]); i++)
        freeLazySlot((int)i);
    if (fRw) {
        IORWLockFree(fRw);
        fRw = nullptr;
    }
    if (fRegLock) {
        IOLockFree(fRegLock);
        fRegLock = nullptr;
    }
    if (fIon) {
        hv_io_notifier_grp_free(&fIon);      /* releases every entry's send right */
        fIon = nullptr;
    }
    OSObject::free();
}

static inline unsigned hostNptLevels()
{
    uint64_t cr4 = 0;
    __asm__ volatile("mov %%cr4, %0" : "=r"(cr4));
    return (cr4 & (1ull << 12)) ? 5u : 4u; /* CR4.LA57 */
}

bool com_amdhv_AMDHVVmShared::setup(task_t owner)
{
    fOwner = owner;
    const unsigned levels = hostNptLevels();
    const unsigned guestPhysBits = amdhv::svm::guestPhysAddrBits();
    if (guestPhysBits < 12 || guestPhysBits >= 64) {
        AMDHV_ERR("VM setup: no valid common NPT guest-physical address width across usable CPUs");
        return false;
    }
    if (!fNpt.init(kNptAllocator, levels, guestPhysBits))
        return false;
    /* xnu owns the notifier entries and the send rights; the VM only owns the group. */
    return hv_io_notifier_grp_alloc(&fIon) == KERN_SUCCESS;
}

IOReturn com_amdhv_AMDHVVmShared::attach(com_amdhv_AMDHVVm *vcpu, uint32_t *index)
{
    IOReturn rc = kIOReturnNoResources;
    IOLockLock(fRegLock);
    for (uint32_t i = 0; i < AMDHV_MAX_VCPUS_PER_VM; i++) {
        if (!fVcpus[i]) {
            fVcpus[i] = vcpu;
            *index = i;
            rc = kIOReturnSuccess;
            break;
        }
    }
    IOLockUnlock(fRegLock);
    return rc;
}

void com_amdhv_AMDHVVmShared::detach(com_amdhv_AMDHVVm *vcpu)
{
    IOLockLock(fRegLock);
    for (uint32_t i = 0; i < AMDHV_MAX_VCPUS_PER_VM; i++)
        if (fVcpus[i] == vcpu)
            fVcpus[i] = nullptr;
    IOLockUnlock(fRegLock);
}

/* Sends every vCPU that is inside the guest back to userland now, so a writer of the page tables need not wait a slice. */
void com_amdhv_AMDHVVmShared::kickAll()
{
    IOLockLock(fRegLock);
    for (uint32_t i = 0; i < AMDHV_MAX_VCPUS_PER_VM; i++)
        if (fVcpus[i])
            fVcpus[i]->kick();
    IOLockUnlock(fRegLock);
}

/* Same, except the faulting vCPU itself: it is already out of the guest handling its own fault. */
void com_amdhv_AMDHVVmShared::kickAllExcept(com_amdhv_AMDHVVm *skip)
{
    IOLockLock(fRegLock);
    for (uint32_t i = 0; i < AMDHV_MAX_VCPUS_PER_VM; i++)
        if (fVcpus[i] && fVcpus[i] != skip)
            fVcpus[i]->kick();
    IOLockUnlock(fRegLock);
}

void com_amdhv_AMDHVVmShared::syncTsc(uint64_t offset, uint64_t hostTscLoss)
{
    IOLockLock(fRegLock);
    fTscSync.publishSerialised(offset, hostTscLoss);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    for (uint32_t i = 0; i < AMDHV_MAX_VCPUS_PER_VM; i++)
        if (fVcpus[i])
            fVcpus[i]->exitGuestMode();
    IOLockUnlock(fRegLock);
}

/* Called for every page that stops pointing into `b`, and once per LazyReg naming it. The last
 * reference unpins (complete, only when prepared) and frees it. */
void com_amdhv_AMDHVVmShared::dropPage(Backing *b)
{
    if (--b->live != 0)
        return;
    if (b->prepared)
        b->md->complete(b->dir);
    b->md->release();
    if (fLazyChunks)
        fLazyChunks--;
    IOFree(b, sizeof(*b));
}

/* Table::clear/shutdown callback: one call per page that is still mapped. */
void com_amdhv_AMDHVVmShared::releaseOwner(void *ctx, void *owner)
{
    com_amdhv_AMDHVVmShared *vm = static_cast<com_amdhv_AMDHVVmShared *>(ctx);
    vm->fPagesMapped--;
    AMDHV_STAT_ADD(vmPagesMapped, -1);
    vm->dropPage(static_cast<Backing *>(owner));
}

/** Where byte `offset` of `ctx` (an IOMemoryDescriptor) lives in physical memory, see amdhv::npt::SegmentFn. */
static bool mdSegment(void *ctx, uint64_t offset, uint64_t *pa, uint64_t *len)
{
    IOMemoryDescriptor *md = static_cast<IOMemoryDescriptor *>(ctx);
    IOByteCount seg = 0;
    addr64_t addr = md->getPhysicalSegment(offset, &seg, kIOMemoryMapperNone);
    if (!addr || !seg) {
        AMDHV_ERR("VM map: no physical segment at offset 0x%llx", (unsigned long long)offset);
        return false;
    }
    *pa  = addr;
    *len = seg;
    return true;
}

/* SegmentFn over one chunk descriptor when installing a subrange of it (descriptor offset base). */
struct ChunkSegCtx {
    IOMemoryDescriptor *md;
    uint64_t            base;
};

static bool chunkSegment(void *ctx, uint64_t offset, uint64_t *pa, uint64_t *len)
{
    ChunkSegCtx *c = static_cast<ChunkSegCtx *>(ctx);
    return mdSegment(c->md, c->base + offset, pa, len);
}

int com_amdhv_AMDHVVmShared::lazySlot(const amdhv::npt::Table *table) const
{
    if (table == &fNpt)
        return 0;
    for (unsigned i = 0; i < amdhv::space::kMax; i++)
        if (table == &fSpaces[i])
            return (int)i + 1;
    return -1;
}

/* The registration covering `gpa`, or nullptr. Registrations are kept sorted by gpa. */
com_amdhv_AMDHVVmShared::LazyReg *com_amdhv_AMDHVVmShared::findLazyReg(int slot, uint64_t gpa) const
{
    return const_cast<LazyReg *>(amdhv::lazy::find(fLazy[slot], gpa));
}

/* Caller holds fRw for reading. No locks taken here, and no vCPU is kicked. */
bool com_amdhv_AMDHVVmShared::lazyCoversLocked(uint32_t space, uint64_t gpa)
{
    amdhv::npt::Table *table = tableFor(space);
    const int slot           = table ? lazySlot(table) : -1;
    return slot >= 0 && amdhv::lazy::covers(fLazy[slot], gpa);
}

/* Ensure no registration crosses `boundary` (split it, sharing its chunk). False only on OOM. */
bool com_amdhv_AMDHVVmShared::splitLazyAt(int slot, uint64_t boundary)
{
    for (LazyReg *r = fLazy[slot]; r; r = r->next) {
        if (r->gpa < boundary && boundary < r->gpa + r->size) {
            LazyReg *n = (LazyReg *)IOMalloc(sizeof(LazyReg));
            if (!n)
                return false;
            *n              = { boundary, r->gpa + r->size - boundary, r->perm, r->chunk, r->next };
            r->size         = boundary - r->gpa;
            r->chunk->live += 1;    /* the new registration's own reference */
            r->next         = n;
            return true;
        }
        if (r->gpa >= boundary)
            break;
    }
    return true;
}

void com_amdhv_AMDHVVmShared::freeLazySlot(int slot)
{
    while (fLazy[slot]) {
        LazyReg *r = fLazy[slot];
        fLazy[slot] = r->next;
        dropPage(r->chunk);
        IOFree(r, sizeof(LazyReg));
    }
}

/* Drop every registration inside [first, last). Caller has split at both boundaries and already
 * unmapped the installed pages, so chunk references drop to their registration counts. */
void com_amdhv_AMDHVVmShared::dropLazyRange(int slot, uint64_t first, uint64_t last)
{
    LazyReg **link = &fLazy[slot];
    while (*link) {
        LazyReg *r = *link;
        if (r->gpa >= first && r->gpa + r->size <= last) {
            *link = r->next;
            dropPage(r->chunk);
            IOFree(r, sizeof(LazyReg));
        } else {
            link = &r->next;
        }
    }
}

/*
 * Registers [gpa, gpa+size) of `task` for lazy fault-in, one LazyReg per 2 MiB chunk: chunk
 * descriptors are created now (cheap, unwired) and each is prepare()d and installed on the first
 * guest fault inside it. Nothing is wired or installed here, matching AppleHV where hv_vm_map
 * is a registration, not a pin of the whole range. Caller holds fRw for writing.
 */
IOReturn com_amdhv_AMDHVVmShared::registerLazyLocked(int slot, amdhv::npt::Table &table, task_t task,
                                                     uint64_t uva, uint64_t gpa, uint64_t size, uint32_t perm)
{
    if (table.nextMapped(gpa, gpa + size) != gpa + size) {
        AMDHV_DBG("VM map: guest page 0x%llx is already mapped", (unsigned long long)table.nextMapped(gpa, gpa + size));
        return kIOReturnBusy;
    }
    for (LazyReg *r = fLazy[slot]; r && r->gpa < gpa + size; r = r->next) {
        if (gpa < r->gpa + r->size) {
            AMDHV_DBG("VM map: guest page 0x%llx is already mapped (lazy range)", (unsigned long long)gpa);
            return kIOReturnBusy;
        }
    }

    /* Quota: one Backing (+ descriptor) per chunk is retained for the VM's
     * lifetime, so bound the total before allocating any of them. */
    const uint64_t needed = (size + kLazyChunkSize - 1) / kLazyChunkSize;
    if (needed > fMaxLazyChunks - fLazyChunks) {
        AMDHV_WARN("VM map: lazy chunk quota exceeded (%u of %u chunks in use, %llu needed)", fLazyChunks,
                   fMaxLazyChunks, (unsigned long long)needed);
        return kIOReturnNoResources;
    }

    /* Build this range's registrations as one ascending run, then splice it into the sorted list. */
    LazyReg *runFirst = nullptr, **runTail = &runFirst;
    IOReturn rc       = kIOReturnSuccess;
    for (uint64_t off = 0; off < size && rc == kIOReturnSuccess;) {
        const uint64_t len = size - off < kLazyChunkSize ? size - off : kLazyChunkSize;
        IOMemoryDescriptor *md = IOMemoryDescriptor::withAddressRange(uva + off, len, kIODirectionInOut, task);
        Backing *b             = md ? (Backing *)IOMalloc(sizeof(Backing)) : nullptr;
        LazyReg *rec           = b ? (LazyReg *)IOMalloc(sizeof(LazyReg)) : nullptr;
        if (!md || !b || !rec) {
            rc = !md ? kIOReturnVMError : kIOReturnNoMemory;   /* unmapped/non-writable host range, or OOM */
            if (b) {
                /* dropPage releases md (still unprepared, so no complete) and frees the backing. */
                *b = { md, 1, kIODirectionInOut, false, gpa + off, len };
                fLazyChunks++;   /* dropPage decrements it again below */
                dropPage(b);
            } else if (md) {
                md->release();
            }
            break;
        }
        *b            = { md, 1, kIODirectionInOut, false, gpa + off, len };
        fLazyChunks++;
        *rec          = { gpa + off, len, perm, b, nullptr };
        *runTail      = rec;
        runTail       = &rec->next;
        off += len;
    }
    if (rc != kIOReturnSuccess) {
        while (runFirst) {
            LazyReg *r = runFirst;
            runFirst   = r->next;
            dropPage(r->chunk);
            IOFree(r, sizeof(LazyReg));
        }
        return rc;
    }
    /* Splice the run where its gpa belongs (registrations are sorted and non-overlapping). */
    LazyReg **link = &fLazy[slot];
    while (*link && (*link)->gpa < gpa)
        link = &(*link)->next;
    *runTail = *link;
    *link    = runFirst;
    return kIOReturnSuccess;
}

/*
 * VmRun NPF path: wire and install the registered chunk covering `gpa` (or just the faulted page
 * when the rest of its interval was installed earlier), so the guest access can proceed. Returns
 * kIOReturnSuccess only when the access should be retried; every other outcome (no registration,
 * access outside the registered rights, already installed with insufficient rights, pending
 * failure) leaves the exit for the client to handle, exactly as a permission NPF does on AppleHV.
 */
IOReturn com_amdhv_AMDHVVmShared::faultInLazyGpa(com_amdhv_AMDHVVm *skip, uint32_t space, uint64_t gpa,
                                                  uint32_t needPerm)
{
    kickAllExcept(skip);              /* other vCPUs leave the guest before the tables change */
    IORWLockWrite(fRw);
    amdhv::npt::Table *table = tableFor(space);
    IOReturn rc              = kIOReturnNotFound;
    if (table) {
        const int slot     = lazySlot(table);
        LazyReg *reg       = slot >= 0 ? findLazyReg(slot, gpa) : nullptr;
        Backing *chunk     = reg ? reg->chunk : nullptr;
        if (reg && table->lookup(gpa, nullptr, nullptr)) {
            rc = kIOReturnSuccess;    /* installed meanwhile: retry reaches it (rights already checked by HW) */
        } else if (reg && (reg->perm & needPerm) == needPerm) {
            if (!chunk->prepared) {
                /* Same read-only fallback as eager wiring had: a range the client itself can only
                 * read is wired for reading and the guest loses W, which it could not have used. */
                IODirection dir = kIODirectionInOut;
                rc              = chunk->md->prepare(dir);
                if (rc != kIOReturnSuccess) {
                    const IOReturn first = rc;
                    dir                  = kIODirectionOut;
                    rc                   = chunk->md->prepare(dir);
                    if (rc == kIOReturnSuccess)
                        AMDHV_WARN("VM fault-in: gpa 0x%llx cannot be pinned for writing (0x%x), mapped read-only",
                                   (unsigned long long)gpa, first);
                }
                if (rc == kIOReturnSuccess) {
                    chunk->dir      = dir;
                    chunk->prepared = true;
                }
            }
            if (chunk->prepared) {
                uint32_t installPerm = reg->perm;
                if (!chunk->wiredForWriting())
                    installPerm &= ~(uint32_t)amdhv::npt::PERM_W;
                uint64_t           done        = 0;
                uint64_t           installedAt = reg->gpa;
                ChunkSegCtx        ctx         = { chunk->md, reg->gpa - chunk->gpa };
                amdhv::npt::Status st          = table->mapRange(reg->gpa, reg->size, installPerm, chunk,
                                                                &chunkSegment, &ctx, &done);
                if (st == amdhv::npt::BUSY) {
                    /* Part of the interval was installed earlier (e.g. a protect split it): install
                     * just the faulted page, which the lookup above proved is not present yet. */
                    ChunkSegCtx pageCtx = { chunk->md, gpa - chunk->gpa };
                    done                = 0;
                    installedAt         = gpa;
                    st                  = table->mapRange(gpa, 4096, installPerm, chunk, &chunkSegment, &pageCtx,
                                                          &done);
                }
                fPagesMapped += done / 4096;
                AMDHV_STAT_ADD(vmPagesMapped, done / 4096);
                chunk->live += done / 4096;
                if (st != amdhv::npt::OK) {
                    switch (st) {
                    case amdhv::npt::NO_MEMORY:   rc = kIOReturnNoMemory; break;
                    case amdhv::npt::BUSY:        rc = kIOReturnBusy; break;
                    case amdhv::npt::BAD_SEGMENT: rc = kIOReturnVMError; break;
                    default:                      rc = kIOReturnBadArgument; break;
                    }
                    for (uint64_t q = 0; q < done; q += 4096) {
                        if (table->unmap(installedAt + q)) {
                            fPagesMapped--;
                            AMDHV_STAT_ADD(vmPagesMapped, -1);
                            chunk->live--;
                        }
                    }
                } else {
                    rc = kIOReturnSuccess;
                    if (done)
                        fTlbGen++;    /* new translations: no vCPU may keep a stale not-present result */
                }
            }
        }
    }
    IORWLockUnlock(fRw);
    return rc;
}

/* The table of `space`, or nullptr when the space does not exist. Caller holds fRw. */
amdhv::npt::Table *com_amdhv_AMDHVVmShared::tableFor(uint32_t space)
{
    if (!space)
        return &fNpt;
    const int slot = fSpaceIds.index(space);
    return slot < 0 ? nullptr : &fSpaces[slot];
}

IOReturn com_amdhv_AMDHVVmShared::spaceCreate(uint32_t *id)
{
    if (!id)
        return kIOReturnBadArgument;

    IORWLockWrite(fRw);
    uint32_t sid = 0;
    unsigned slot = 0;
    IOReturn rc = kIOReturnSuccess;
    if (!fSpaceIds.create(&sid, &slot)) {
        rc = kIOReturnNoResources;      /* 64 spaces are already alive */
    } else if (!fSpaces[slot].init(kNptAllocator, fNpt.levels(), fNpt.gpaBits())) {
        fSpaceIds.release(sid);
        rc = kIOReturnNoMemory;
    } else {
        fTlbGen++;
    }
    IORWLockUnlock(fRw);

    if (rc == kIOReturnSuccess)
        *id = sid;
    return rc;
}

IOReturn com_amdhv_AMDHVVmShared::spaceDestroy(uint32_t id)
{
    if (!id)
        return kIOReturnBadArgument;    /* the default space always exists */

    kickAll();
    IORWLockWrite(fRw);                 /* no map/unmap/protect or set_space may be in flight */
    const int slot = fSpaceIds.index(id);
    IOReturn rc;
    if (slot < 0) {
        rc = kIOReturnBadArgument;
    } else if (spaceInUse(id)) {
        rc = kIOReturnBusy;             /* a vCPU still runs in it: the client must rebind it first */
    } else {
        fSpaces[slot].shutdown(&releaseOwner, this);
        freeLazySlot(slot + 1);     /* registrations (and unprepared chunks) die with the space */
        fSpaceIds.release(id);
        fTlbGen++;
        rc = kIOReturnSuccess;
    }
    IORWLockUnlock(fRw);
    return rc;
}

bool com_amdhv_AMDHVVmShared::spaceRootLocked(uint32_t space, uint64_t *pa)
{
    amdhv::npt::Table *table = tableFor(space);
    if (table && pa)
        *pa = table->rootPa();
    return table != nullptr;
}

bool com_amdhv_AMDHVVmShared::spaceRoot(uint32_t space, uint64_t *pa)
{
    IORWLockRead(fRw);
    const bool found = spaceRootLocked(space, pa);
    IORWLockUnlock(fRw);
    return found;
}

uint32_t com_amdhv_AMDHVVmShared::spacePerm(uint32_t space, uint64_t gpa)
{
    uint32_t perm = 0;
    IORWLockRead(fRw);
    amdhv::npt::Table *table = tableFor(space);
    if (table)
        table->lookup(gpa, nullptr, &perm);
    IORWLockUnlock(fRw);
    return perm;
}

/* Copy `n` bytes at guest physical `gpa` in `space` into `dst`, for callers already holding
 * rw() for reading (the VMRUN loop's NptReadGuard).
 * The copy is bounded by the chunk the GPA belongs to: `n` bytes starting at `gpa` must lie
 * inside [chunk.gpa, chunk.gpa + chunk.size), never read past its end into the descriptor's
 * following pages (which belong to a different guest range, or to none). */
bool com_amdhv_AMDHVVmShared::guestBytesLocked(uint32_t space, uint64_t gpa, void *dst, size_t n)
{
    amdhv::npt::Table *table = tableFor(space);
    if (!table || (n && !dst))
        return false;
    if (n == 0)
        return true;
    uint64_t hpa = 0;
    Backing *b = static_cast<Backing *>(table->lookup(gpa, &hpa, nullptr));
    hpa |= (gpa & 0xFFFull);          /* lookup() returns the 4 KiB leaf base, not the byte address */
    if (!b || !b->md || gpa < b->gpa || n > b->size - (gpa - b->gpa))
        return false;
    const IOByteCount total = b->md->getLength();
    for (IOByteCount cursor = 0; cursor < total;) {
        IOByteCount seg = 0;
        addr64_t pa = b->md->getPhysicalSegment(cursor, &seg, kIOMemoryMapperNone);
        if (!pa || !seg)
            break;
        if (hpa >= pa && hpa < pa + seg)
            return b->md->readBytes(cursor + (hpa - pa), dst, n) == n;
        cursor += seg;
    }
    return false;
}

/* Bitmap of attached vCPUs whose LAPIC LDR/DFR match a logical destination byte. */
uint64_t com_amdhv_AMDHVVmShared::logicalDestBitmap(unsigned dest) const
{
    uint32_t ldrs[AMDHV_MAX_VCPUS_PER_VM]   = {};
    uint32_t dfrs[AMDHV_MAX_VCPUS_PER_VM]   = {};
    uint32_t apicIds[AMDHV_MAX_VCPUS_PER_VM];
    for (unsigned i = 0; i < AMDHV_MAX_VCPUS_PER_VM; i++)
        apicIds[i] = AMDHV_MAX_VCPUS_PER_VM;    /* no LAPIC: never a valid bit position */
    IOLockLock(fRegLock);
    for (unsigned i = 0; i < AMDHV_MAX_VCPUS_PER_VM; i++) {
        const amdhv::apic::LapicState *lapic = fVcpus[i] ? fVcpus[i]->lapicState() : nullptr;
        if (lapic) {
            ldrs[i]    = lapic->ldr;
            dfrs[i]    = lapic->dfr;
            apicIds[i] = lapic->apic_id;
        }
    }
    IOLockUnlock(fRegLock);
    return amdhv::apic::logicalDestBitmap(ldrs, dfrs, apicIds, AMDHV_MAX_VCPUS_PER_VM, dest);
}

bool com_amdhv_AMDHVVmShared::spaceInUse(uint32_t space)
{
    bool used = false;
    IOLockLock(fRegLock);
    for (unsigned i = 0; i < AMDHV_MAX_VCPUS_PER_VM; i++) {
        if (fVcpus[i] && fVcpus[i]->spaceId() == space) {
            used = true;
            break;
        }
    }
    IOLockUnlock(fRegLock);
    return used;
}

IOReturn com_amdhv_AMDHVVmShared::map(task_t task, uint32_t space, uint64_t uva, uint64_t gpa,
                                      uint64_t size, uint32_t flags)
{
    /* Only the task that owns this VM may register memory into it (the fOwner
     * invariant Vm.hpp documents; map() is one of the two places it is enforced). */
    if (task != fOwner)
        return kIOReturnNotPermitted;
    uint32_t perm = flags;
    const uint64_t limit = fNpt.gpaLimit();
    if (!amdhv::npt::normalizePerm(&perm) || size == 0 ||
        ((uva | gpa | size) & 0xFFF) || gpa >= limit ||
        size > limit - gpa || uva + size < uva)
        return kIOReturnBadArgument;

    /* Lazy registration only: no descriptor is prepared and no NPT entry is installed here;
     * chunks are wired on first guest fault (faultInLazyGpa), as on AppleHV. */
    kickAll();
    IORWLockWrite(fRw);            /* no vCPU is inside the guest while the tables change */
    amdhv::npt::Table *table = tableFor(space);
    const int slot           = table ? lazySlot(table) : -1;
    IOReturn rc              = (table && slot >= 0) ? registerLazyLocked(slot, *table, task, uva, gpa, size, perm)
                                                    : kIOReturnBadArgument;
    fTlbGen++;                     /* every vCPU flushes on its next entry: no translation may survive */
    IORWLockUnlock(fRw);

    if (rc == kIOReturnSuccess) {
        AMDHV_STAT_INC(vmMaps);
        AMDHV_DBG("VM map: space %u uva 0x%llx -> gpa 0x%llx, %llu KiB, perm %u", space,
                (unsigned long long)uva, (unsigned long long)gpa, (unsigned long long)(size / 1024), perm);
    } else {
        AMDHV_STAT_INC(vmMapFailures);
        AMDHV_WARN("VM map failed (0x%x): space %u uva 0x%llx gpa 0x%llx size 0x%llx", rc, space,
                 (unsigned long long)uva, (unsigned long long)gpa, (unsigned long long)size);
    }
    return rc;
}

IOReturn com_amdhv_AMDHVVmShared::unmap(uint32_t space, uint64_t gpa, uint64_t size)
{
    const uint64_t limit = fNpt.gpaLimit();
    if (size == 0 || gpa >= limit ||
        size > limit - gpa)
        return kIOReturnBadArgument;

    /*
     * HVF clients unmap sub-page MMIO ranges: QEMU's TPM TIS uses 0xfed45000, 0x400
     * bytes. Apple's framework rounds those to whole pages; do the same here instead
     * of refusing with HV_BAD_ARGUMENT (which aborts the guest's device setup).
     * Unmapping a page that was never mapped is a no-op in Npt::unmap().
     */
    const uint64_t first = gpa & ~(uint64_t)0xFFF;
    const uint64_t last  = (gpa + size + 0xFFF) & ~(uint64_t)0xFFF;

    kickAll();
    IORWLockWrite(fRw);
    amdhv::npt::Table *table = tableFor(space);
    const int slot           = table ? lazySlot(table) : -1;
    if (!table || slot < 0 || !splitLazyAt(slot, first) || !splitLazyAt(slot, last)) {
        const IOReturn rc = table && slot >= 0 ? kIOReturnNoMemory : kIOReturnBadArgument;
        IORWLockUnlock(fRw);
        return rc;
    }
    for (uint64_t page = table->nextMapped(first, last); page < last;
         page = table->nextMapped(page + 4096, last)) {
        void *owner = table->unmap(page);
        if (owner) {
            fPagesMapped--;
            AMDHV_STAT_ADD(vmPagesMapped, -1);
            dropPage(static_cast<Backing *>(owner));
        }
    }
    dropLazyRange(slot, first, last);   /* registrations for the unmapped interval go with it */
    fTlbGen++;                     /* the unmapped pages must not stay in any vCPU's TLB */
    IORWLockUnlock(fRw);

    AMDHV_STAT_INC(vmUnmaps);
    return kIOReturnSuccess;
}

IOReturn com_amdhv_AMDHVVmShared::protect(uint32_t space, uint64_t gpa, uint64_t size, uint32_t flags)
{
    uint32_t perm = flags;
    const uint64_t limit = fNpt.gpaLimit();
    if (!amdhv::npt::normalizePerm(&perm) || size == 0 || ((gpa | size) & 0xFFF) ||
        gpa >= limit || size > limit - gpa)
        return kIOReturnBadArgument;

    kickAll();
    IORWLockWrite(fRw);
    amdhv::npt::Table *table = tableFor(space);
    if (!table) {
        IORWLockUnlock(fRw);
        return kIOReturnBadArgument;
    }
    const int slot = lazySlot(table);
    if (slot < 0) {
        IORWLockUnlock(fRw);
        return kIOReturnBadArgument;
    }
    /* Coverage and write checks first, so a failure changes nothing. Installed pages always sit
     * inside a registration (fault-in installs from one), so the sorted registrations alone
     * decide coverage; an already-prepared chunk wired read-only decides the write check. */
    IOReturn rc     = kIOReturnSuccess;
    uint64_t cursor = gpa;
    for (LazyReg *r = fLazy[slot]; r && cursor < gpa + size && rc == kIOReturnSuccess; r = r->next) {
        if (r->gpa + r->size <= cursor)
            continue;
        if (r->gpa > cursor) {
            rc = kIOReturnNotFound;
            break;
        }
        if ((perm & amdhv::npt::PERM_W) && r->chunk->prepared && !r->chunk->wiredForWriting())
            /* faultInLazyGpa() falls back to a read-only wiring when the buffer cannot be pinned
             * for writing.  Letting protect() add PERM_W afterwards would give the guest a write into
             * memory the client itself could not write (e.g. a read-only firmware image). */
            rc = kIOReturnNotPermitted;
        cursor = r->gpa + r->size < gpa + size ? r->gpa + r->size : gpa + size;
    }
    if (rc == kIOReturnSuccess && cursor < gpa + size)
        rc = kIOReturnNotFound;
    if (rc == kIOReturnSuccess && (!splitLazyAt(slot, gpa) || !splitLazyAt(slot, gpa + size)))
        rc = kIOReturnNoMemory;
    if (rc == kIOReturnSuccess) {
        for (LazyReg *r = fLazy[slot]; r; r = r->next)
            if (r->gpa >= gpa && r->gpa + r->size <= gpa + size)
                r->perm = perm;    /* registrations not yet faulted in take the new rights with them */
        for (uint64_t off = 0; off < size; off += 4096)
            table->protect(gpa + off, perm);    /* NOT_MAPPED for pages not faulted in yet: fine */
        AMDHV_STAT_INC(vmProtects);
    }
    fTlbGen++;                     /* permissions changed: a stale TLB entry would keep the old rights */
    IORWLockUnlock(fRw);
    return rc;
}

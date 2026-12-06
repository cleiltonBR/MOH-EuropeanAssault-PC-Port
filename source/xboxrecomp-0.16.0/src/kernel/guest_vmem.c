#include "guest_vmem.h"
#include "xbox_memory_layout.h"
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#include <windows.h>   /* GetSystemInfo: host page size */
#else
#include <unistd.h>   /* sysconf(_SC_PAGESIZE) */
#endif

#define VMEM_PAGE           4096u

#define MEM_COMMIT_FLAG     0x1000u
#define MEM_RESERVE_FLAG    0x2000u
#define MEM_DECOMMIT_FLAG   0x4000u
#define MEM_RELEASE_FLAG    0x8000u
#define MEM_FREE_STATE      0x10000u
#define MEM_PRIVATE_TYPE    0x20000u

/* winnt.h defines these on Windows builds; only fill in what is missing. */
#ifndef STATUS_INVALID_PARAMETER
#define STATUS_INVALID_PARAMETER       0xC000000Du
#endif
#ifndef STATUS_NO_MEMORY
#define STATUS_NO_MEMORY               0xC0000017u
#endif
#define STATUS_CONFLICTING_ADDRESSES   0xC0000018u

static int extvma_commit(uint32_t start, uint32_t end);

typedef struct {
    uint32_t owner;           /* VA of the reservation this page belongs to, 0 = free */
    uint16_t state;           /* 0 = free, MEM_RESERVE_FLAG or MEM_COMMIT_FLAG */
    uint16_t protect;
    uint32_t reserve_protect; /* protection the reservation was created with */
} guest_page_t;

static guest_page_t *s_pages;   /* one entry per page from s_lo to s_top */
static uint32_t s_mirror_lo;    /* first address that aliases low memory */
static uint32_t s_lo;           /* first tracked address: the top of the mirrors */
static uint32_t s_top;          /* end of what the host let us reserve */
static ptrdiff_t s_offset;      /* host address minus guest address */
static SRWLOCK s_lock = SRWLOCK_INIT;

static uint32_t page_index(uint32_t va) { return (va - s_lo) / VMEM_PAGE; }

int guest_vmem_active(void) { return s_pages != NULL; }

/* Some titles map their own modules into the extended user range instead of
 * going through NtAllocateVirtualMemory. Back those pages on their first
 * access, while keeping ordinary addresses outside this range untouched. */
int guest_vmem_handle_fault(uint32_t address)
{
    uint32_t start, page;
    guest_page_t *entry;
    int handled = 0;

    if (!s_pages || address < s_lo || address >= s_top)
        return 0;

    start = address & ~(VMEM_PAGE - 1);
    page = page_index(start);
    AcquireSRWLockExclusive(&s_lock);
    entry = &s_pages[page];
    if (entry->state != MEM_COMMIT_FLAG) {
        if (extvma_commit(start, start + VMEM_PAGE)) {
            if (!entry->owner)
                entry->owner = start;
            entry->state = (uint16_t)MEM_COMMIT_FLAG;
            entry->protect = entry->reserve_protect
                ? (uint16_t)entry->reserve_protect : 0x04;
            handled = 1;
            fprintf(stderr, "  Extended VMA: demand-committed guest page 0x%08X\n",
                    start);
        }
    }
    ReleaseSRWLockExclusive(&s_lock);
    return handled;
}

/* How far up from `host` the host address space is free, at most `limit`
 * bytes. The guest's user range and the host's are not the same thing: with the
 * guest image mapped at 0x10000, guest 0x7FFD0000 is host 0x7FFE0000, which on
 * Windows is KUSER_SHARED_DATA, so a straight reservation of the whole range
 * fails outright. */
static size_t host_free_run(uintptr_t host, size_t limit)
{
    uintptr_t cur = host;

    while (cur - host < limit) {
        MEMORY_BASIC_INFORMATION mbi;
        if (!VirtualQuery((void *)cur, &mbi, sizeof mbi) || mbi.State != MEM_FREE)
            break;
        cur = (uintptr_t)mbi.BaseAddress + mbi.RegionSize;
    }
    return cur - host < limit ? cur - host : limit;
}

/* Reserve the host range for [s_lo, s_top). The mirrors are the last thing the
 * layout maps, so right after them is when a fixed host address is most likely
 * to still be free; asked for lazily, deep into boot, the range was taken by
 * something else nearly every run. MEM_RESERVE only: commits happen where a
 * title commits, as on the console. */
int guest_vmem_init(ptrdiff_t offset, uint64_t mirror_lo, uint64_t mirror_top)
{
    size_t bytes;
    void *host;

    if (s_pages || !getenv("RECOMP_EXT_VMA"))
        return 0;
    if (mirror_top >= GUEST_VMEM_TOP) {
        fprintf(stderr, "  Extended VMA: the mirrors reach 0x%llX, past user space;"
                        " nothing above them to track\n",
                (unsigned long long)mirror_top);
        return 0;
    }

    s_offset = offset;
    s_mirror_lo = (uint32_t)mirror_lo;
    s_lo = (uint32_t)mirror_top;
    host = (void *)((uintptr_t)s_lo + (uintptr_t)offset);

    bytes = host_free_run((uintptr_t)host, GUEST_VMEM_TOP - s_lo) & ~(size_t)0xFFFF;
    if (bytes && !VirtualAlloc(host, bytes, MEM_RESERVE, PAGE_NOACCESS))
        bytes = 0;
    if (!bytes) {
        fprintf(stderr, "  Extended VMA: could not reserve host memory at %p (error %lu);"
                        " the tracker stays off\n", host, GetLastError());
        return 0;
    }
    s_top = s_lo + (uint32_t)bytes;
    s_pages = calloc(bytes / VMEM_PAGE, sizeof s_pages[0]);
    if (!s_pages) {
        VirtualFree(host, 0, MEM_RELEASE);
        fprintf(stderr, "  Extended VMA: out of memory for the page table\n");
        return 0;
    }
    fprintf(stderr, "  Extended VMA: reserved %u MB at %p, guest 0x%08X..0x%08X%s\n",
            (unsigned)(bytes / (1024 * 1024)), host, s_lo, s_top,
            s_top < GUEST_VMEM_TOP ? " (the host has something above that)" : "");
    return 1;
}

void guest_vmem_shutdown(void)
{
    if (s_pages)
        VirtualFree((void *)((uintptr_t)s_lo + (uintptr_t)s_offset), 0, MEM_RELEASE);
    free(s_pages);
    s_pages = NULL;
}

/* Commits [start, end) of the host reservation. Zeroes the pages, as
 * VirtualAlloc does.
 *
 * The guest commits in 4 KB pages, but the host need not: Android 15+ and
 * macOS arm64 use 16 KB pages (Playbook cap. 4). A 4 KB commit is a host
 * mprotect underneath (the POSIX VirtualAlloc shim), and mprotect on a
 * 4 KB slice that is not host-page aligned fails with EINVAL -- so three
 * of every four guest pages in this range could not commit at all on a
 * 16 KB host. Widen the commit to the host pages the range touches, the
 * "coarse host pages" fix: the tracker above still accounts in 4 KB
 * pages, and the reservation itself is 64 KB aligned, so the widened
 * range never leaves it. */
static size_t host_page_size(void)
{
    static size_t page = 0;
    if (!page) {
#if defined(_WIN32)
        SYSTEM_INFO si;
        GetSystemInfo(&si);
        page = si.dwPageSize ? (size_t)si.dwPageSize : 4096;
#else
        long p = sysconf(_SC_PAGESIZE);
        page = p > 0 ? (size_t)p : 4096;
#endif
    }
    return page;
}

static int extvma_commit(uint32_t start, uint32_t end)
{
    void *host = (void *)((uintptr_t)start + (uintptr_t)s_offset);
    size_t hpage = host_page_size();
    uintptr_t hstart = (uintptr_t)host & ~(hpage - 1);
    uintptr_t hend = ((uintptr_t)host + (uintptr_t)(end - start)
                      + hpage - 1) & ~(hpage - 1);

    if (!VirtualAlloc((void *)hstart, (SIZE_T)(hend - hstart), MEM_COMMIT,
                      PAGE_READWRITE)) {
        fprintf(stderr, "guest_vmem: failed to commit %p (%u bytes, error %lu)\n",
                host, end - start, GetLastError());
        return 0;
    }
    return 1;
}

/* True when every page in [start, end) is free. */
static int range_is_free(uint32_t start, uint32_t end)
{
    uint32_t p;
    for (p = page_index(start); p < page_index(end); ++p) {
        if (s_pages[p].state != 0)
            return 0;
    }
    return 1;
}

/* True when every page in [start, end) belongs to one reservation. */
static int range_owned_by(uint32_t start, uint32_t end, uint32_t owner)
{
    uint32_t p;
    if (!owner)
        return 0;
    for (p = page_index(start); p < page_index(end); ++p) {
        if (s_pages[p].owner != owner)
            return 0;
    }
    return 1;
}

static int allocate_locked(uint32_t *base, uint32_t *size, uint32_t alloc_type,
                           uint32_t protect, uint32_t *status)
{
    uint32_t requested_base = *base;
    uint32_t requested_size = *size;
    uint32_t start, end, p, owner;
    int is_reserve = (alloc_type & MEM_RESERVE_FLAG) != 0;
    int is_commit  = (alloc_type & MEM_COMMIT_FLAG) != 0;
    uint64_t end64;

    /* Between the start of the mirrors and the top of them, every address is
     * physical RAM seen again: there is no distinct memory to hand out, and a
     * title that reserved there would zero live data at the wrapped address
     * (confirmed: it wiped .rdata). Above s_top the host would not give us the
     * range. Refuse both cleanly, so the caller's own address-mismatch retry
     * picks a real address. */
    if (requested_base < s_lo || (requested_base >= s_top && requested_base < GUEST_VMEM_TOP)) {
        *status = STATUS_CONFLICTING_ADDRESSES;
        return 1;
    }

    *status = STATUS_INVALID_PARAMETER;
    if (!requested_size || (!is_reserve && !is_commit))
        return 1;

    /* A commit's base lands on a real page; a reservation's base rounds down
     * to the 64 KiB allocation granule. */
    start = requested_base & ~(is_reserve ? 0xFFFFu : (VMEM_PAGE - 1));
    end64 = (uint64_t)requested_base + requested_size;
    end64 = (end64 + VMEM_PAGE - 1) & ~(uint64_t)(VMEM_PAGE - 1);
    if (start < s_lo || end64 > s_top || end64 <= start)
        return 1;
    end = (uint32_t)end64;

    if (is_reserve) {
        if (!range_is_free(start, end)) {
            *status = STATUS_CONFLICTING_ADDRESSES;
            return 1;
        }
        if (is_commit && !extvma_commit(start, end)) {
            *status = STATUS_NO_MEMORY;
            return 1;
        }
        owner = start;
        for (p = page_index(start); p < page_index(end); ++p) {
            s_pages[p].owner = owner;
            s_pages[p].state = (uint16_t)(is_commit ? MEM_COMMIT_FLAG : MEM_RESERVE_FLAG);
            s_pages[p].reserve_protect = protect;
            s_pages[p].protect = (uint16_t)(is_commit ? protect : 0);
        }
    } else {
        /* MEM_COMMIT alone: every page must already belong to one reservation. */
        owner = s_pages[page_index(start)].owner;
        if (!range_owned_by(start, end, owner)) {
            *status = STATUS_CONFLICTING_ADDRESSES;
            return 1;
        }
        if (!extvma_commit(start, end)) {
            *status = STATUS_NO_MEMORY;
            return 1;
        }
        for (p = page_index(start); p < page_index(end); ++p) {
            s_pages[p].state = (uint16_t)MEM_COMMIT_FLAG;
            s_pages[p].protect = (uint16_t)protect;
        }
    }

    *base = start;
    *size = end - start;
    *status = 0;
    return 1;
}

/* Backport experiment: rePOP's "anywhere" first-fit (FulGerNet/rePOP,
 * guest_vmem_allocate, 0.13.1). RECOMP_VMEM_ANYWHERE (default 0 since
 * round 9; "1" enables the experiment): a base==0 pure MEM_RESERVE
 * request — how the retail CRT reserves growing heap segments — is
 * placed first-fit, 64 KiB aligned, in the extended-VMA range above
 * the RAM mirrors ([s_lo, s_top), up to 0x7FFE0000) instead of falling
 * through to the bump heap in low RAM, where the CRT heap currently
 * lands at 0x00F81090 and freezes on a corrupted free-list (bin 26,
 * flink 0x0003118D). The question this answers in one device test:
 * is the corruption placement-dependent? If the freeze follows the
 * heap above the mirrors, the writer is guest code and a runtime
 * pivot would reproduce it; if the freeze disappears, placement was
 * the cause and the backport stays. Round 9 gated it off by default:
 * the 17:40 device test crashed on INICIAR JOGO with a build
 * containing the backport, and the same test showed the game newly
 * calling HalReturnToFirmware(2) instead of continuing to D3D init
 * -- the backport is the only guest-visible change that could have
 * flipped that early file-open outcome. The abort itself is a host
 * thread in the HalReturnToFirmware exit path, not a VMEM failure,
 * and the experiment is untouched: set RECOMP_VMEM_ANYWHERE=1 to
 * run it once the crash is cleared. One deliberate deviation from
 * rePOP: if no free range fits, this returns "not handled" so the
 * caller falls back to the bump heap (today's behaviour) instead of
 * failing the reservation with STATUS_NO_MEMORY — a hard fail at heap
 * creation would kill boot before the experiment starts. The 16 KB
 * host-page commit widening in extvma_commit() is untouched (rePOP
 * 0.13.1 lacks it; losing it would regress 16 KB-page phones). */
static int vmem_anywhere_enabled(void)
{
    static int cached = -1;
    if (cached < 0) {
        const char *v = getenv("RECOMP_VMEM_ANYWHERE");
        /* Round 9: default OFF. The 17:40 device test crashed on
         * INICIAR JOGO with a build containing the backport, and the
         * game newly called HalReturnToFirmware(2) instead of
         * continuing to D3D init -- the backport is the only
         * guest-visible change that could have flipped that early
         * file-open outcome. Off by default until the crash is
         * cleared, so the next test isolates the variable; "=1"
         * still runs the experiment. */
        cached = (v && strcmp(v, "0") != 0) ? 1 : 0;
    }
    return cached;
}

int guest_vmem_allocate(uint32_t *base, uint32_t *size, uint32_t alloc_type,
                        uint32_t protect, uint32_t *status)
{
    int handled;

    /* base = 0 means "anywhere", and anything below the mirrors is the heap's.
     * With RECOMP_VMEM_ANYWHERE, a base==0 pure MEM_RESERVE is the
     * exception: it is placed above the mirrors (see vmem_anywhere_enabled). */
    int anywhere = vmem_anywhere_enabled()
        && *base == 0 && alloc_type == MEM_RESERVE_FLAG;
    if (!s_pages || (!anywhere && *base < s_mirror_lo))
        return 0;
    AcquireSRWLockExclusive(&s_lock);
    if (anywhere) {
        uint64_t rounded = ((uint64_t)*size + VMEM_PAGE - 1)
            & ~(uint64_t)(VMEM_PAGE - 1);
        uint32_t candidate;
        int placed = 0;
        handled = 1;
        *status = *size ? STATUS_NO_MEMORY : STATUS_INVALID_PARAMETER;
        if (rounded && rounded <= (uint64_t)(s_top - s_lo)) {
            for (candidate = (s_lo + 0xFFFFu) & ~0xFFFFu;
                 (uint64_t)candidate + rounded <= s_top;
                 candidate += 0x10000u) {
                if (range_is_free(candidate,
                                  candidate + (uint32_t)rounded)) {
                    uint32_t chosen = candidate, amount = *size;
                    allocate_locked(&chosen, &amount, alloc_type, protect,
                                    status);
                    if (!*status) {
                        *base = chosen;
                        *size = amount;
                        placed = 1;
                        fprintf(stderr,
                                "  [VMEM] anywhere-reserve: base=0x%08X "
                                "size=0x%08X (RECOMP_VMEM_ANYWHERE)\n",
                                *base, *size);
                        fflush(stderr);
                    }
                    break;
                }
            }
        }
        if (!placed) {
            /* Deviation from rePOP (see above): no free range above the
             * mirrors — fall back to the bump heap instead of failing the
             * reservation. The missing [VMEM] line plus a heap at
             * 0x00F81090 proves placement was impossible on this device. */
            fprintf(stderr,
                    "  [VMEM] anywhere-reserve: no free range for size=0x%08X "
                    "above the mirrors; falling back to the bump heap\n",
                    *size);
            fflush(stderr);
            handled = 0;
        }
    } else {
        handled = allocate_locked(base, size, alloc_type, protect, status);
    }
    ReleaseSRWLockExclusive(&s_lock);
    return handled;
}

static int free_locked(uint32_t *base, uint32_t *size, uint32_t free_type,
                       uint32_t *status)
{
    uint32_t start, end, p, owner;
    uint64_t end64;

    *status = STATUS_INVALID_PARAMETER;
    if (*base < s_lo || *base >= s_top)
        return 1;

    start = *base & ~(VMEM_PAGE - 1);
    owner = s_pages[page_index(start)].owner;
    if (!owner)
        return 1;

    if (free_type == MEM_RELEASE_FLAG) {
        /* Release names the exact reservation base and frees all of it; *size
         * must be 0 per the NT contract. */
        if (*size || *base != owner)
            return 1;
        end = start;
        while (end < s_top && s_pages[page_index(end)].owner == owner)
            end += VMEM_PAGE;
    } else if (free_type == MEM_DECOMMIT_FLAG) {
        if (!*size)
            return 1;
        end64 = (uint64_t)*base + *size;
        end64 = (end64 + VMEM_PAGE - 1) & ~(uint64_t)(VMEM_PAGE - 1);
        if (end64 > s_top)
            return 1;
        end = (uint32_t)end64;
        if (!range_owned_by(start, end, owner))
            return 1;
    } else {
        return 1;
    }

    for (p = page_index(start); p < page_index(end); ++p) {
        if (s_pages[p].state == MEM_COMMIT_FLAG)
            memset((void *)((uintptr_t)s_lo + (uintptr_t)s_offset
                            + (size_t)p * VMEM_PAGE), 0, VMEM_PAGE);
        if (free_type == MEM_RELEASE_FLAG) {
            memset(&s_pages[p], 0, sizeof s_pages[p]);
        } else {
            s_pages[p].state = (uint16_t)MEM_RESERVE_FLAG;
            s_pages[p].protect = 0;
        }
    }

    *base = start;
    *size = end - start;
    *status = 0;
    return 1;
}

int guest_vmem_free(uint32_t *base, uint32_t *size, uint32_t free_type,
                    uint32_t *status)
{
    int handled;

    if (!s_pages || *base < s_mirror_lo)
        return 0;
    AcquireSRWLockExclusive(&s_lock);
    handled = free_locked(base, size, free_type, status);
    ReleaseSRWLockExclusive(&s_lock);
    return handled;
}

/* A region nothing can be allocated in, reported as reserved. */
static void reserved_region(uint32_t info[7], uint32_t lo, uint32_t hi)
{
    info[0] = lo;                       /* BaseAddress */
    info[1] = lo;                       /* AllocationBase */
    info[2] = 0;                        /* AllocationProtect */
    info[3] = hi - lo;                  /* RegionSize */
    info[4] = MEM_RESERVE_FLAG;         /* State */
    info[5] = 0;                        /* Protect */
    info[6] = MEM_PRIVATE_TYPE;         /* Type */
}

int guest_vmem_query(uint32_t address, uint32_t info[7])
{
    guest_page_t first;
    uint32_t start, end;

    if (!s_pages || address < s_mirror_lo || address >= GUEST_VMEM_TOP)
        return 0;

    /* The mirrors are never tracked, so left alone a query reports them as one
     * free region, and a title's own address-space scanner (which uses this
     * query to find free space) keeps proposing an address inside it, being
     * refused, and proposing it again -- forever, on the title this came from.
     * Report them as reserved and the scanner moves past the top on its very
     * next query. The same goes for anything the host would not give us. */
    if (address < s_lo) {
        reserved_region(info, s_mirror_lo, s_lo);
        return 1;
    }
    if (address >= s_top) {
        reserved_region(info, s_top, GUEST_VMEM_TOP);
        return 1;
    }

    AcquireSRWLockExclusive(&s_lock);
    start = address & ~(VMEM_PAGE - 1);
    first = s_pages[page_index(start)];
    end = start + VMEM_PAGE;
    while (end < s_top) {
        const guest_page_t *next = &s_pages[page_index(end)];
        if (next->owner != first.owner || next->state != first.state ||
            next->protect != first.protect)
            break;
        end += VMEM_PAGE;
    }
    ReleaseSRWLockExclusive(&s_lock);

    info[0] = start;                                        /* BaseAddress */
    info[1] = first.owner;                                  /* AllocationBase */
    info[2] = first.reserve_protect;                        /* AllocationProtect */
    info[3] = end - start;                                  /* RegionSize */
    info[4] = first.state ? first.state : MEM_FREE_STATE;   /* State */
    info[5] = first.protect;                                /* Protect */
    info[6] = first.state ? MEM_PRIVATE_TYPE : 0;           /* Type */
    return 1;
}

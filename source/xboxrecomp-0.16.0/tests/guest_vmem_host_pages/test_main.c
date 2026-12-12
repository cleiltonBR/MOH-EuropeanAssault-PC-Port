/* _POSIX_C_SOURCE before any include: setenv/nanosleep under -std=c11. */
#define _POSIX_C_SOURCE 200809L

/* guest_vmem must commit a 4 KB guest page on a 16 KB host.
 *
 * The guest commits in 4 KB pages, but Android 15+ and macOS arm64 use
 * 16 KB host pages (Playbook cap. 4). Underneath, a commit is a host
 * mprotect, and mprotect on a 4 KB slice that is not host-page aligned
 * fails with EINVAL -- so a commit of a single guest page in the middle
 * of a host page could not succeed at all on those hosts. The fix widens
 * each commit to the host pages it touches; the tracker above still
 * accounts in 4 KB pages.
 *
 * The test reserves a 64 KB range without committing it, then commits one
 * 4 KB page at +0x1000 inside it: on a 16 KB host that page starts 4 KB
 * into a host page, which is exactly the misaligned case. On a 4 KB host
 * the same steps pass with or without the fix, so this also guards the
 * rounding against regressions there. A write through the host mapping
 * proves the page is really committed, and a query proves the neighbour
 * is still only reserved -- the widening must not change what the
 * tracker reports.
 *
 * POSIX only: the probe reservation uses mmap, and the fixed-address
 * reservation below inherits the race the layout code documents (another
 * thread could take the probed range in the gap); losing it reports
 * "skipped", not failure.
 */
#include "guest_vmem.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/mman.h>

/* The generated title provides these; a regression harness has no title. */
typedef void (*recomp_func_t)(void);
recomp_func_t recomp_lookup(uint32_t xbox_va) { (void)xbox_va; return NULL; }
recomp_func_t recomp_lookup_manual(uint32_t xbox_va) { (void)xbox_va; return NULL; }

/* Allocation-type and state flags, as in guest_vmem.c. */
#define MEM_COMMIT_FLAG   0x1000u
#define MEM_RESERVE_FLAG  0x2000u
#define MEM_RELEASE_FLAG  0x8000u

static int failures;

static void check(int ok, const char *what)
{
    printf("  %-58s %s\n", what, ok ? "PASS" : "FAIL");
    if (!ok) failures++;
}

int main(void)
{
    /* Keep the tracked range small (16 MB): guest_vmem_init reserves the
     * whole free run from the range start to the top of user space, and a
     * run that long from an arbitrary probe address would collide with
     * mappings above it (MAP_FIXED_NOREPLACE refuses a partly occupied
     * range). The probe below guarantees the 16 MB above its base is
     * free, which is all this range needs. */
    const uint32_t s_lo = 0x7F000000u;
    const uint32_t mirror_lo = 0x04000000u;
    const size_t probe_len = 64u * 1024u * 1024u;
    void *probe = mmap(NULL, probe_len, PROT_NONE,
                       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    ptrdiff_t offset;
    uint32_t base, size, status, info[7];
    int handled;

    setvbuf(stdout, NULL, _IONBF, 0);
    printf("host page size %ld\n", sysconf(_SC_PAGESIZE));

    if (probe == MAP_FAILED) {
        printf("skipped: could not probe a free host range\n");
        return 0;
    }
    munmap(probe, probe_len);
    offset = (ptrdiff_t)(uintptr_t)probe - (ptrdiff_t)s_lo;

    setenv("RECOMP_EXT_VMA", "1", 1);
    if (!guest_vmem_init(offset, mirror_lo, s_lo)) {
        printf("skipped: the probed host range was taken before init\n");
        return 0;
    }

    /* Reserve 64 KB at s_lo + 0x10000, without committing it. */
    base = s_lo + 0x10000u;
    size = 0x10000u;
    handled = guest_vmem_allocate(&base, &size, MEM_RESERVE_FLAG, 0x04,
                                  &status);
    check(handled && status == 0 && base == s_lo + 0x10000u,
          "reserve 64K without commit");
    if (!handled || status != 0) {
        printf("FAIL: %d failure(s)\n", failures ? failures : 1);
        guest_vmem_shutdown();
        return 1;
    }

    /* Commit one 4 KB page at +0x1000 inside it: 4 KB into a host page
     * on a 16 KB host, host-page aligned on a 4 KB host. */
    base = s_lo + 0x11000u;
    size = 0x1000u;
    handled = guest_vmem_allocate(&base, &size, MEM_COMMIT_FLAG, 0x04,
                                  &status);
    check(handled && status == 0,
          "commit one 4K page at a non-host-page-aligned address");
    if (handled && status == 0) {
        volatile uint8_t *host =
            (volatile uint8_t *)((uintptr_t)base + (uintptr_t)offset);
        *host = 0xA5;
        check(*host == 0xA5, "committed page is writable through the host mapping");
    }

    /* The widening is host-side only: the next page is still reserved. */
    handled = guest_vmem_query(s_lo + 0x12000u, info);
    check(handled && info[4] == MEM_RESERVE_FLAG,
          "neighbour page still reserved, not committed");

    base = s_lo + 0x10000u;
    size = 0;
    handled = guest_vmem_free(&base, &size, MEM_RELEASE_FLAG, &status);
    check(handled && status == 0, "release the reservation");
    guest_vmem_shutdown();

    printf("%s: %d failure(s)\n", failures ? "FAIL" : "PASS", failures);
    return failures ? 1 : 0;
}

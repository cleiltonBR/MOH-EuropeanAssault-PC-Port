/* test_main.c -- host tests for the round-8 heap auditors
 * (android/app/src/main/cpp/heap_audit.c).
 *
 * The 16:57 device log (round 7 APK, head fcb7d5f3) proved the CRT heap's
 * free lists are corrupt: "[HEAP] bin 26 flink out of range at node
 * 0x0003118D (heap 0x00F81090) CONFIRMED (2 samples)". 0x0003118D is a
 * guest code address (inside sub_00031170) that the allocator can never
 * write into a flink slot -- free() only ever stores heap pointers
 * there -- so the value is corruption, not a misread. These tests pin
 * the auditors on a fake heap with the real layout (bins at heap+0x180,
 * 8 bytes each; flink node+0, blink node+4, size-word header node-8;
 * region-descriptor list headed at heap+0x38):
 *  - the bin-26 regression verbatim (bad flink 0x0003118D): the message
 *    must name the NODE address holding the bad link, not only the bad
 *    value -- the round-7 message printed only the value, which is
 *    what sent round 8 down the wrong path (is the node a heap block
 *    or foreign data?).
 *  - all 128 bins are scanned (round 7 stopped at the first anomaly,
 *    so bins 27..127 were never checked in the 16:57 log).
 *  - the region-descriptor list (sub_001F19DF's heap-grow walk, the
 *    prime spin suspect after round 8 ruled out the bin walks):
 *    NULL-terminated OK, cyclic, and out-of-range flink.
 *  - blink/header consistency, zero-size headers, unreadable nodes.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "heap_audit.h"

#define MAPPED 0x10000u
#define HEAP_BASE 0x1000u

static uint8_t g_heap[MAPPED];
static int g_failures = 0;
static int g_checks = 0;

static int fake_read(uint32_t va, uint32_t* out, void* ctx)
{
    (void)ctx;
    if (va < 4 || (uint64_t)va + 4 > MAPPED)
        return 0;
    memcpy(out, g_heap + va, 4);
    return 1;
}

/* Round 23: fake write for moh_heap_repair_bin0 -- counts writes so a
 * test can prove the repair wrote exactly the intended slot (and, for
 * the lock case, that the lock slot itself was never written). */
static int g_writes = 0;

static int fake_write(uint32_t va, uint32_t value, void* ctx)
{
    (void)ctx;
    if (va < 4 || (uint64_t)va + 4 > MAPPED)
        return 0;
    memcpy(g_heap + va, &value, 4);
    ++g_writes;
    return 1;
}

static uint32_t r32(uint32_t va)
{
    uint32_t v = 0;
    memcpy(&v, g_heap + va, 4);
    return v;
}

static void w32(uint32_t va, uint32_t v)
{
    memcpy(g_heap + va, &v, 4);
}

static uint32_t bin_head(int bin)
{
    return HEAP_BASE + 0x180u + (uint32_t)bin * 8u;
}

/* Empty every bin (head points at itself) and clear the region head.
 * Round 24: the blink invariant is part of "well-formed" now (the
 * repair restores it), so an empty bin's head blink is itself too. */
static void reset_heap(void)
{
    memset(g_heap, 0, sizeof(g_heap));
    for (int b = 0; b < 128; ++b) {
        w32(bin_head(b), bin_head(b));
        w32(bin_head(b) + 4, bin_head(b));
    }
    w32(HEAP_BASE + 0x38u, 0);
}

/* Link a well-formed 2-node circular list in `bin` at nodes n1, n2:
 * head -> n1 -> n2 -> head; blinks n1 <- head, n2 <- n1, head <- n2;
 * headers hold a nonzero size word (bin units, like the real
 * allocator's node-8). Round 24: the head's blink (the tail node) is
 * part of the list now, so a well-formed list sets it. */
static void link_bin_2(int bin, uint32_t n1, uint32_t n2, uint32_t units)
{
    const uint32_t head = bin_head(bin);
    w32(head, n1);
    w32(n1, n2);
    w32(n2, head);
    w32(n1 + 4, head);
    w32(n2 + 4, n1);
    w32(head + 4, n2);
    w32(n1 - 8, units);
    w32(n2 - 8, units);
}

static void check(int cond, const char* name)
{
    ++g_checks;
    if (cond) {
        printf("  PASS %s\n", name);
    } else {
        ++g_failures;
        printf("  FAIL %s\n", name);
    }
}

static void check_contains(const char* hay, const char* needle,
                           const char* name)
{
    ++g_checks;
    if (strstr(hay, needle) != NULL) {
        printf("  PASS %s\n", name);
    } else {
        ++g_failures;
        printf("  FAIL %s (missing \"%s\" in \"%s\")\n", name, needle, hay);
    }
}

int main(void)
{
    char out[640];

    printf("case 1: clean heap (bin 26 well-formed, region list empty)\n");
    reset_heap();
    link_bin_2(26, HEAP_BASE + 0x1000u, HEAP_BASE + 0x1200u, 26);
    check(moh_heap_audit_bins(fake_read, NULL, HEAP_BASE, MAPPED,
                              out, sizeof(out)) == 0, "bins clean");
    check_contains(out, "free lists OK", "bins clean message");
    check(moh_heap_audit_slist(fake_read, NULL, HEAP_BASE + 0x38u, MAPPED,
                               "[REGION]", out, sizeof(out)) == 0,
          "region list empty OK");
    check_contains(out, "list empty", "region empty message");

    printf("case 2: the 16:57 regression -- bin 26 flink 0x0003118D\n");
    reset_heap();
    link_bin_2(26, HEAP_BASE + 0x1000u, HEAP_BASE + 0x1200u, 26);
    /* Corrupt n2's flink with the literal value from the device log:
     * a guest code address (inside sub_00031170), out of the heap
     * window -- the allocator can never write this into a flink. */
    w32(HEAP_BASE + 0x1200u, 0x0003118Du);
    check(moh_heap_audit_bins(fake_read, NULL, HEAP_BASE, MAPPED,
                              out, sizeof(out)) == 1,
          "bin 26 anomaly detected");
    check_contains(out, "bin 26", "message names bin 26");
    check_contains(out, "flink out of range", "message names the defect");
    check_contains(out, "0x0003118D", "message carries the bad value");
    check_contains(out, "0x00002200",
                   "message names the NODE address (0x1000+0x1200)");
    check_contains(out, "blink 0x00002000",
                   "message dumps the node's blink (n1)");
    check_contains(out, "header 0x0000001A",
                   "message dumps the node's size header (26 units)");

    printf("case 3: all bins scanned -- corrupt bin 26 AND bin 100\n");
    reset_heap();
    link_bin_2(26, HEAP_BASE + 0x1000u, HEAP_BASE + 0x1200u, 26);
    w32(HEAP_BASE + 0x1200u, 0x0003118Du);
    link_bin_2(100, HEAP_BASE + 0x1400u, HEAP_BASE + 0x1600u, 100);
    w32(HEAP_BASE + 0x1600u, 0xDEADBEEFu);
    check(moh_heap_audit_bins(fake_read, NULL, HEAP_BASE, MAPPED,
                              out, sizeof(out)) == 1,
          "first anomaly still reported");
    check_contains(out, "bin 26", "first anomaly is bin 26");
    check_contains(out, "+1 more corrupt bin",
                   "extra corrupt bins counted");
    check_contains(out, "100", "extra bin number listed");

    printf("case 4: cyclic bin list (n1 <-> n2, never returns to head)\n");
    reset_heap();
    link_bin_2(26, HEAP_BASE + 0x1000u, HEAP_BASE + 0x1200u, 26);
    w32(HEAP_BASE + 0x1200u, HEAP_BASE + 0x1000u); /* n2 -> n1: cycle */
    check(moh_heap_audit_bins(fake_read, NULL, HEAP_BASE, MAPPED,
                              out, sizeof(out)) == 1, "cycle detected");
    check_contains(out, "CYCLIC", "message names the cycle");

    printf("case 5: zero-size block header in bin 26\n");
    reset_heap();
    link_bin_2(26, HEAP_BASE + 0x1000u, HEAP_BASE + 0x1200u, 26);
    w32(HEAP_BASE + 0x1000u - 8, 0);
    check(moh_heap_audit_bins(fake_read, NULL, HEAP_BASE, MAPPED,
                              out, sizeof(out)) == 1,
          "zero-size header detected");
    check_contains(out, "zero-size block header", "message names it");

    printf("case 6: blink inconsistent in bin 26\n");
    reset_heap();
    link_bin_2(26, HEAP_BASE + 0x1000u, HEAP_BASE + 0x1200u, 26);
    w32(HEAP_BASE + 0x1200u + 4, HEAP_BASE + 0x1400u); /* n2 blink -> odd */
    check(moh_heap_audit_bins(fake_read, NULL, HEAP_BASE, MAPPED,
                              out, sizeof(out)) == 1,
          "blink inconsistency detected");
    check_contains(out, "blink inconsistent", "message names it");

    printf("case 7: region list well-formed (3 nodes, NULL-terminated)\n");
    reset_heap();
    const uint32_t r1 = HEAP_BASE + 0x2000u;
    const uint32_t r2 = HEAP_BASE + 0x2100u;
    const uint32_t r3 = HEAP_BASE + 0x2200u;
    w32(HEAP_BASE + 0x38u, r1);
    w32(r1, r2);
    w32(r2, r3);
    w32(r3, 0);
    check(moh_heap_audit_slist(fake_read, NULL, HEAP_BASE + 0x38u, MAPPED,
                               "[REGION]", out, sizeof(out)) == 0,
          "region list OK");
    check_contains(out, "3 nodes", "message counts the nodes");
    check_contains(out, "NULL-terminated", "message names the terminator");

    printf("case 8: region list CYCLIC (r3 -> r2, never reaches NULL)\n");
    reset_heap();
    w32(HEAP_BASE + 0x38u, r1);
    w32(r1, r2);
    w32(r2, r3);
    w32(r3, r2); /* r3 -> r2: cycle, the sub_001F19DF spin */
    check(moh_heap_audit_slist(fake_read, NULL, HEAP_BASE + 0x38u, MAPPED,
                               "[REGION]", out, sizeof(out)) == 1,
          "region cycle detected");
    check_contains(out, "CYCLIC", "message names the cycle");
    check_contains(out, "spins here forever", "message names the effect");

    printf("case 9: region list flink out of range\n");
    reset_heap();
    w32(HEAP_BASE + 0x38u, r1);
    w32(r1, 0x0003118Du); /* the same foreign code address */
    check(moh_heap_audit_slist(fake_read, NULL, HEAP_BASE + 0x38u, MAPPED,
                               "[REGION]", out, sizeof(out)) == 1,
          "region bad flink detected");
    check_contains(out, "flink 0x0003118D out of range",
                   "message names the bad flink");
    check_contains(out, "0x00003000",
                   "message names the node holding it (r1)");

    printf("case 10: region head slot unreadable\n");
    reset_heap();
    check(moh_heap_audit_slist(fake_read, NULL, MAPPED + 0x100u, MAPPED,
                               "[REGION]", out, sizeof(out)) == 1,
          "unreadable head slot detected");
    check_contains(out, "head slot", "message names the head slot");

    printf("case 11: bin 0 (large-block bin) well-formed -- the bin the\n"
           "  allocator's own post-Enter walks actually traverse\n");
    reset_heap();
    link_bin_2(0, HEAP_BASE + 0x1000u, HEAP_BASE + 0x1800u, 0x400);
    check(moh_heap_audit_bins(fake_read, NULL, HEAP_BASE, MAPPED,
                              out, sizeof(out)) == 0, "bin 0 clean");

    printf("case 12: flink self-link -- the 18:19 spin shape (round 10)\n");
    reset_heap();
    link_bin_2(26, HEAP_BASE + 0x1000u, HEAP_BASE + 0x1200u, 26);
    w32(HEAP_BASE + 0x1000u, HEAP_BASE + 0x1000u); /* n1 flink -> self */
    check(moh_heap_audit_flink_cycles(fake_read, NULL, HEAP_BASE, MAPPED,
                                      out, sizeof(out)) == 1,
          "self-link cycle detected");
    check_contains(out, "bin 26", "cycle message names bin 26");
    check_contains(out, "0x00002000",
                   "cycle message names the cycle node (n1)");
    check_contains(out, "len 1", "cycle length is 1");
    check_contains(out, "spins here forever",
                   "cycle message names the effect");

    printf("case 13: 2-node flink cycle with zero headers -- the 18:19\n"
           "  device shape (zero-size header AND a cycle)\n");
    reset_heap();
    link_bin_2(26, HEAP_BASE + 0x1000u, HEAP_BASE + 0x1200u, 26);
    w32(HEAP_BASE + 0x1200u, HEAP_BASE + 0x1000u); /* n2 -> n1: cycle */
    w32(HEAP_BASE + 0x1000u - 8, 0); /* n1 header zeroed */
    w32(HEAP_BASE + 0x1200u - 8, 0); /* n2 header zeroed */
    check(moh_heap_audit_bins(fake_read, NULL, HEAP_BASE, MAPPED,
                              out, sizeof(out)) == 1,
          "zero-size header still detected");
    check_contains(out, "zero-size block header", "message names it");
    check_contains(out, "flink 0x00002200",
                   "node dump prints the node's flink (n2)");
    check(moh_heap_audit_flink_cycles(fake_read, NULL, HEAP_BASE, MAPPED,
                                      out, sizeof(out)) == 1,
          "2-node cycle detected despite zero headers");
    check_contains(out, "len 2", "cycle length is 2");

    printf("case 14: clean heap -- no flink cycle\n");
    reset_heap();
    link_bin_2(26, HEAP_BASE + 0x1000u, HEAP_BASE + 0x1200u, 26);
    check(moh_heap_audit_flink_cycles(fake_read, NULL, HEAP_BASE, MAPPED,
                                      out, sizeof(out)) == 0,
          "no cycle on clean heap");
    check_contains(out, "no flink cycle", "clean cycle message");

    printf("case 15: well-formed circular list is NOT a cycle\n");
    reset_heap();
    link_bin_2(26, HEAP_BASE + 0x1000u, HEAP_BASE + 0x1200u, 26);
    check(moh_heap_audit_flink_cycles(fake_read, NULL, HEAP_BASE, MAPPED,
                                      out, sizeof(out)) == 0,
          "circular-to-head list is well-formed");

    printf("case 16: bin 26 chain leaves the heap into a readable\n"
           "  region that cycles -- the 22:23 device shape (round 11)\n");
    reset_heap();
    link_bin_2(26, HEAP_BASE + 0x1000u, HEAP_BASE + 0x1200u, 26);
    w32(HEAP_BASE + 0x1200u, 0x800u); /* n2 flink -> below the heap */
    w32(0x800u, 0x900u);
    w32(0x900u, 0x800u); /* 2-node cycle outside the heap */
    check(moh_heap_audit_flink_cycles(fake_read, NULL, HEAP_BASE, MAPPED,
                                      out, sizeof(out)) == 1,
          "out-of-heap cycle detected");
    check_contains(out, "OUTSIDE the heap", "message names the location");
    check_contains(out, "0x00000800", "message names the cycle node");
    check_contains(out, "len 2", "cycle length is 2");
    check_contains(out, "0x00002200",
                   "message names the node holding the bad flink (n2)");

    printf("case 17: bin 26 chain leaves the heap and ends unreadable\n");
    reset_heap();
    link_bin_2(26, HEAP_BASE + 0x1000u, HEAP_BASE + 0x1200u, 26);
    w32(HEAP_BASE + 0x1200u, 0x800u); /* n2 flink -> below the heap */
    w32(0x800u, 0x900u);
    w32(0x900u, 0xF0000u); /* then unreadable */
    check(moh_heap_audit_flink_cycles(fake_read, NULL, HEAP_BASE, MAPPED,
                                      out, sizeof(out)) == 1,
          "out-of-heap trace reported");
    check_contains(out, "HEAP-TRACE", "message is a trace, not a cycle");
    check_contains(out, "leaves the heap", "message names the hop");
    check_contains(out, "0x00000800", "trace names the first hop");
    check_contains(out, "unreadable at 0x000F0000",
                   "trace names where the walk ends");

    printf("case 18: resolve_base -- naive candidate is correct\n");
    reset_heap();
    /* blocked_cs 0x00001580, lock slot at heap+0x580 holds it, so the
     * naive base (blocked_cs - 0x580 = HEAP_BASE) is the true base. */
    w32(HEAP_BASE + 0x580u, HEAP_BASE + 0x580u);
    check(moh_heap_resolve_base(fake_read, NULL, HEAP_BASE + 0x580u) ==
              HEAP_BASE,
          "naive base accepted when the slot holds the CS");

    printf("case 19: resolve_base -- the 17:40 regression (round 23)\n");
    reset_heap();
    /* blocked_cs 0x00001610; the naive base 0x00001090 is wrong (its
     * +0x580 slot holds 0); the true base HEAP_BASE is 0x90 lower --
     * the slot at HEAP_BASE+0x580 holds blocked_cs. */
    w32(HEAP_BASE + 0x580u, HEAP_BASE + 0x610u);
    check(moh_heap_resolve_base(fake_read, NULL, HEAP_BASE + 0x610u) ==
              HEAP_BASE,
          "true base found 0x90 below the naive candidate");
    check(moh_heap_resolve_base(fake_read, NULL, HEAP_BASE + 0x610u) !=
              HEAP_BASE + 0x90u,
          "naive base is NOT returned");

    printf("case 20: resolve_base -- blocked_cs is not a heap lock\n");
    reset_heap();
    /* No slot in the window holds blocked_cs (the round-19 false
     * positive shape: a KeWaitForMultipleObjects lock). */
    check(moh_heap_resolve_base(fake_read, NULL, HEAP_BASE + 0x610u) == 0,
          "no base when no lock slot holds the CS");
    check(moh_heap_resolve_base(fake_read, NULL, 0) == 0,
          "blocked_cs 0 resolves to nothing");

    printf("case 21: repair_bin0 -- well-formed 1-node list, no write\n");
    reset_heap();
    link_bin_2(0, HEAP_BASE + 0x1000u, HEAP_BASE + 0x1800u, 0x400);
    g_writes = 0;
    check(moh_heap_repair_bin0(fake_read, fake_write, NULL, HEAP_BASE,
                               MAPPED, out, sizeof(out)) == 0,
          "well-formed list needs no repair");
    check(g_writes == 0, "no write on a well-formed list");
    check_contains(out, "well-formed", "message says well-formed");

    printf("case 22: repair_bin0 -- self-cycle cut at the node\n");
    reset_heap();
    link_bin_2(0, HEAP_BASE + 0x1000u, HEAP_BASE + 0x1800u, 0x400);
    w32(HEAP_BASE + 0x1000u, HEAP_BASE + 0x1000u); /* n1 flink -> self */
    g_writes = 0;
    /* Round 24: the cut leaves head -> n1 -> head, so the head's blink
     * (n2, no longer in the list) is also wrong and gets fixed: 1 cut
     * + 1 blink fix = 2 writes. */
    check(moh_heap_repair_bin0(fake_read, fake_write, NULL, HEAP_BASE,
                               MAPPED, out, sizeof(out)) == 2,
          "self-cycle repaired");
    check(g_writes == 2, "exactly two writes (cut + head blink)");
    check(r32(HEAP_BASE + 0x1000u) == bin_head(0),
          "n1 flink rewritten to the bin head");
    check(r32(bin_head(0) + 4) == HEAP_BASE + 0x1000u,
          "head blink fixed to the last node (n1)");
    check_contains(out, "cycle", "message names the cycle");

    printf("case 23: repair_bin0 -- out-of-range flink cut (0x0003118D)\n");
    reset_heap();
    link_bin_2(0, HEAP_BASE + 0x1000u, HEAP_BASE + 0x1800u, 0x400);
    w32(HEAP_BASE + 0x1800u, 0x0003118Du); /* n2 flink -> code address */
    g_writes = 0;
    check(moh_heap_repair_bin0(fake_read, fake_write, NULL, HEAP_BASE,
                               MAPPED, out, sizeof(out)) == 1,
          "out-of-range flink repaired");
    check(g_writes == 1, "exactly one write");
    check(r32(HEAP_BASE + 0x1800u) == bin_head(0),
          "n2 flink rewritten to the bin head");
    check_contains(out, "0x0003118D", "message names the bad flink");

    printf("case 24: repair_bin0 -- flink to the heap lock is cut at\n"
           "  the node pointing at it, never at the lock itself\n");
    reset_heap();
    link_bin_2(0, HEAP_BASE + 0x1000u, HEAP_BASE + 0x1800u, 0x400);
    w32(HEAP_BASE + 0x1800u, HEAP_BASE + 0x580u); /* n2 -> lock slot */
    w32(HEAP_BASE + 0x580u, HEAP_BASE + 0x610u); /* lock holds a CS */
    g_writes = 0;
    check(moh_heap_repair_bin0(fake_read, fake_write, NULL, HEAP_BASE,
                               MAPPED, out, sizeof(out)) == 1,
          "flink-to-lock repaired");
    check(g_writes == 1, "exactly one write");
    check(r32(HEAP_BASE + 0x1800u) == bin_head(0),
          "n2 flink rewritten to the bin head");
    check(r32(HEAP_BASE + 0x580u) == HEAP_BASE + 0x610u,
          "lock slot itself untouched");

    printf("case 25: repair_bin0 -- empty bin, no write\n");
    reset_heap();
    g_writes = 0;
    check(moh_heap_repair_bin0(fake_read, fake_write, NULL, HEAP_BASE,
                               MAPPED, out, sizeof(out)) == 0,
          "empty bin needs no repair");
    check(g_writes == 0, "no write on an empty bin");

    /* Round 24: the 19:02 device log proves one cut was not enough --
     * the same node still had blink=0 after the cut, and bins 2, 4, 5,
     * 6 were corrupt too -- and the walk's cursor (eax=0) was already
     * past the cut, so the list repair alone cannot free the walk. */
    printf("case 26: repair_bin0 -- flink cut + blink fix together\n");
    reset_heap();
    link_bin_2(0, HEAP_BASE + 0x1000u, HEAP_BASE + 0x1800u, 0x400);
    w32(HEAP_BASE + 0x1800u, 0x0003118Du); /* n2 flink -> code address */
    w32(HEAP_BASE + 0x1000u + 4, 0); /* n1 blink zeroed */
    g_writes = 0;
    check(moh_heap_repair_bin0(fake_read, fake_write, NULL, HEAP_BASE,
                               MAPPED, out, sizeof(out)) == 2,
          "cut + blink fix repaired");
    check(g_writes == 2, "exactly two writes");
    check(r32(HEAP_BASE + 0x1800u) == bin_head(0),
          "n2 flink rewritten to the bin head");
    check(r32(HEAP_BASE + 0x1000u + 4) == bin_head(0),
          "n1 blink restored to the head");
    check_contains(out, "0x0003118D", "message names the bad flink");
    check_contains(out, "blink fix", "message names the blink fix");

    printf("case 27: repair_bin0 -- blink-only fix, flinks clean\n");
    reset_heap();
    link_bin_2(0, HEAP_BASE + 0x1000u, HEAP_BASE + 0x1800u, 0x400);
    w32(HEAP_BASE + 0x1000u + 4, 0); /* n1 blink zeroed */
    w32(bin_head(0) + 4, 0); /* head blink zeroed */
    g_writes = 0;
    check(moh_heap_repair_bin0(fake_read, fake_write, NULL, HEAP_BASE,
                               MAPPED, out, sizeof(out)) == 2,
          "blink-only repair");
    check(g_writes == 2, "exactly two writes");
    check(r32(HEAP_BASE + 0x1000u + 4) == bin_head(0),
          "n1 blink restored to the head");
    check(r32(bin_head(0) + 4) == HEAP_BASE + 0x1800u,
          "head blink restored to the last node (n2)");

    printf("case 28: repair_bin0 -- flink to the 3067 sentinel is cut\n"
           "  at the node, sentinel untouched\n");
    reset_heap();
    link_bin_2(0, HEAP_BASE + 0x1000u, HEAP_BASE + 0x1800u, 0x400);
    w32(HEAP_BASE + 0x1800u, HEAP_BASE + 0x08u); /* n2 -> sentinel */
    w32(HEAP_BASE + 0x08u, 0xDEADBEEFu); /* sentinel holds a value */
    g_writes = 0;
    check(moh_heap_repair_bin0(fake_read, fake_write, NULL, HEAP_BASE,
                               MAPPED, out, sizeof(out)) == 1,
          "flink-to-sentinel repaired");
    check(g_writes == 1, "exactly one write");
    check(r32(HEAP_BASE + 0x1800u) == bin_head(0),
          "n2 flink rewritten to the bin head");
    check(r32(HEAP_BASE + 0x08u) == 0xDEADBEEFu,
          "sentinel slot itself untouched");

    printf("case 29: repair_all_bins -- corrupt bins 2 and 4 fixed,\n"
           "  bin 0 skipped (its own detailed line)\n");
    reset_heap();
    link_bin_2(0, HEAP_BASE + 0x1000u, HEAP_BASE + 0x1800u, 0x400);
    link_bin_2(2, HEAP_BASE + 0x2000u, HEAP_BASE + 0x2800u, 0x400);
    link_bin_2(4, HEAP_BASE + 0x3000u, HEAP_BASE + 0x3800u, 0x400);
    w32(HEAP_BASE + 0x2800u, 0x0003118Du); /* bin 2 n2 flink bad */
    w32(HEAP_BASE + 0x3000u, 0); /* bin 4 n1 flink null */
    g_writes = 0;
    /* Bin 2: 1 cut. Bin 4: 1 cut (head -> head, list emptied) + 1 blink
     * fix (the head's blink still named n2, no longer in the list). */
    check(moh_heap_repair_all_bins(fake_read, fake_write, NULL, HEAP_BASE,
                                   MAPPED, out, sizeof(out)) == 3,
          "two bins repaired");
    check(g_writes == 3, "exactly three writes");
    check(r32(HEAP_BASE + 0x2800u) == bin_head(2),
          "bin 2 n2 flink rewritten to its head");
    check(r32(HEAP_BASE + 0x3000u) == bin_head(4),
          "bin 4 n1 flink rewritten to its head");
    check(r32(bin_head(4) + 4) == HEAP_BASE + 0x3000u,
          "bin 4 head blink fixed to the last node (n1)");
    check(r32(HEAP_BASE + 0x1000u) == HEAP_BASE + 0x1800u,
          "bin 0 untouched by the all-bins repair");
    check_contains(out, "2,4", "message names the repaired bins");

    printf("case 30: walk_rescue_needed -- the cursor gate\n");
    check(moh_heap_walk_rescue_needed(0, bin_head(0), bin_head(0)) == 1,
          "eax=0 in the walk needs rescue (the 19:02 log)");
    check(moh_heap_walk_rescue_needed(bin_head(0), bin_head(0),
                                      bin_head(0)) == 0,
          "eax already the head needs no rescue");
    check(moh_heap_walk_rescue_needed(HEAP_BASE + 0x1000u, bin_head(0),
                                      bin_head(0)) == 1,
          "valid node in a cycle past the cut needs rescue");
    check(moh_heap_walk_rescue_needed(0, bin_head(2), bin_head(0)) == 0,
          "ecx is another bin's head: not the bin-0 walk");
    check(moh_heap_walk_rescue_needed(0, 0, bin_head(0)) == 0,
          "ecx=0: not in the walk");

    printf("case 31: repair_bin0 -- flink to ANOTHER bin's head is cut\n"
           "  at the node, the foreign head untouched (round 29: the\n"
           "  08:38 log's bins 4 and 7 were cross-linked by a repair\n"
           "  pass that treated heads as list nodes)\n");
    reset_heap();
    /* bin 0: head -> n1 -> bin 4 head (corrupt: a head is never a
     * free block); bin 4 stays empty, its head self-pointing. */
    w32(bin_head(0), HEAP_BASE + 0x1000u);
    w32(HEAP_BASE + 0x1000u, bin_head(4));
    w32(HEAP_BASE + 0x1000u + 4, bin_head(0));
    w32(bin_head(0) + 4, HEAP_BASE + 0x1000u);
    w32(HEAP_BASE + 0x1000u - 8, 0x400);
    g_writes = 0;
    check(moh_heap_repair_bin0(fake_read, fake_write, NULL, HEAP_BASE,
                               MAPPED, out, sizeof(out)) == 1,
          "flink-to-bin-head repaired");
    check(g_writes == 1, "exactly one write");
    check(r32(HEAP_BASE + 0x1000u) == bin_head(0),
          "n1 flink rewritten to its own bin head");
    check(r32(bin_head(4)) == bin_head(4),
          "foreign bin head untouched (still self-pointing)");
    check_contains(out, "0x000011A0", "message names the bad flink");

    printf("case 32: audit flags a bin whose first flink is another\n"
           "  bin's head (the 08:38 log's bin 26 shape)\n");
    reset_heap();
    w32(bin_head(0), bin_head(7)); /* bin 0 head -> bin 7 head */
    check(moh_heap_audit_bins(fake_read, NULL, HEAP_BASE, MAPPED,
                              out, sizeof(out)) == 1,
          "head-in-chain anomaly detected");
    check_contains(out, "bin 0", "message names bin 0");
    check_contains(out, "CYCLIC", "message names the cycle");

    printf("%d checks, %d failures\n", g_checks, g_failures);
    return g_failures ? 1 : 0;
}

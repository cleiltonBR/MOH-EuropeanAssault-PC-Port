/* heap_audit.c -- read-only auditors for the guest CRT heap's metadata.
 * See heap_audit.h for the round-8/round-10 background. Pure C11, no
 * platform dependencies: the heartbeat in native_entry.cpp passes
 * heapMem32 as the reader, the host test passes a fake heap. */
#include "heap_audit.h"

#include <stdio.h>
#include <string.h>

typedef struct {
    int bin;            /* bin the anomaly is in (-1 for the slist audit) */
    const char* why;    /* static reason string */
    uint32_t node;      /* node address the bad link lives at (0 if n/a) */
    uint32_t value;     /* the bad value read (0 if n/a) */
} moh_heap_anomaly;

static int in_heap_range(uint32_t va, uint32_t heap_base,
                         uint32_t mapped_size)
{
    return va >= heap_base &&
           (uint64_t)va < (uint64_t)heap_base + (uint64_t)mapped_size;
}

/* One bin's walk. Returns 1 and fills `an` on anomaly, 0 when the bin's
 * list is well-formed (empty, or a circle returning to its head). Ported
 * from the round-7 auditor in native_entry.cpp (same layout checks:
 * flink range/alignment, blink range/alignment/consistency, non-zero
 * header size word, Floyd cycle detection, 8192-step bound). */
static int audit_one_bin(moh_heap_read32_fn read, void* ctx,
                         uint32_t heap_base, uint32_t mapped_size,
                         int bin, uint32_t* total_nodes,
                         moh_heap_anomaly* an)
{
    const uint32_t head = heap_base + 0x180u + (uint32_t)bin * 8u;
    uint32_t flink = 0;
    if (!read(head, &flink, ctx)) {
        an->bin = bin;
        an->why = "head unreadable";
        an->node = head;
        an->value = 0;
        return 1;
    }
    if (flink == head) return 0; /* empty bin */
    if (!in_heap_range(flink, heap_base, mapped_size) || (flink & 7u)) {
        an->bin = bin;
        an->why = "first flink out of range";
        an->node = head;
        an->value = flink;
        return 1;
    }
    /* Floyd's tortoise-and-hare on the flink chain. The lists are
     * circular by design (the chain returns to the head), so the walk
     * stops as soon as EITHER pointer lands on the head -- a real cycle
     * is one the pointers meet on WITHOUT touching the head. */
    uint32_t slow = flink, fast = flink;
    uint32_t steps = 0;
    while (steps < 8192) {
        /* Header of the node we are about to follow: a zero size word
         * would make the sub_001F1E0F remainder loop subtract 0
         * forever. Checked here (before advancing) so the FIRST node
         * in the bin is validated too -- the round-7 loop checked the
         * header only after advancing, which skipped it. */
        uint32_t header = 0;
        if (!read(slow - 8, &header, ctx) || (header & 0xFFFFu) == 0) {
            an->bin = bin;
            an->why = "zero-size block header";
            an->node = slow;
            an->value = header;
            return 1;
        }
        uint32_t next_slow = 0;
        if (!read(slow, &next_slow, ctx)) {
            an->bin = bin;
            an->why = "unreadable node";
            an->node = slow;
            an->value = 0;
            return 1;
        }
        if (!in_heap_range(next_slow, heap_base, mapped_size) ||
            (next_slow & 7u)) {
            an->bin = bin;
            an->why = "flink out of range";
            an->node = slow;
            an->value = next_slow;
            return 1;
        }
        slow = next_slow;
        if (slow == head) return 0; /* completed the circle: well-formed */
        ++(*total_nodes);
        /* Blink consistency on this real node: its blink's flink must
         * point back at it. */
        uint32_t blink = 0, blink_flink = 0;
        if (!read(slow + 4, &blink, ctx)) {
            an->bin = bin;
            an->why = "unreadable blink";
            an->node = slow;
            an->value = 0;
            return 1;
        }
        if (!in_heap_range(blink, heap_base, mapped_size) ||
            (blink & 7u)) {
            an->bin = bin;
            an->why = "blink out of range";
            an->node = slow;
            an->value = blink;
            return 1;
        }
        if (!read(blink, &blink_flink, ctx) || blink_flink != slow) {
            an->bin = bin;
            an->why = "blink inconsistent";
            an->node = slow;
            an->value = blink;
            return 1;
        }
        /* Hare: two steps, each checked; landing on the head ends the
         * walk well-formed. */
        int done = 0;
        for (int h = 0; h < 2 && !done; ++h) {
            uint32_t next_fast = 0;
            if (!read(fast, &next_fast, ctx)) {
                an->bin = bin;
                an->why = "unreadable node (hare)";
                an->node = fast;
                an->value = 0;
                return 1;
            }
            if (!in_heap_range(next_fast, heap_base, mapped_size) ||
                (next_fast & 7u)) {
                an->bin = bin;
                an->why = "flink out of range (hare)";
                an->node = fast;
                an->value = next_fast;
                return 1;
            }
            fast = next_fast;
            if (fast == head) done = 1;
        }
        if (done) return 0;
        if (slow == fast) {
            an->bin = bin;
            an->why = "CYCLIC free list";
            an->node = slow;
            an->value = 0;
            return 1;
        }
        ++steps;
    }
    an->bin = bin;
    an->why = "runaway list";
    an->node = head;
    an->value = 0;
    return 1;
}

int moh_heap_audit_bins(moh_heap_read32_fn read, void* ctx,
                        uint32_t heap_base, uint32_t mapped_size,
                        char* out, size_t out_len)
{
    uint32_t total_nodes = 0;
    moh_heap_anomaly first;
    memset(&first, 0, sizeof(first));
    int first_found = 0;
    int extra_bins = 0;
    int extra_list[4];
    int extra_count = 0;

    for (int bin = 0; bin < 128; ++bin) {
        moh_heap_anomaly an;
        memset(&an, 0, sizeof(an));
        if (!audit_one_bin(read, ctx, heap_base, mapped_size, bin,
                           &total_nodes, &an))
            continue;
        if (!first_found) {
            first = an;
            first_found = 1;
        } else {
            ++extra_bins;
            if (extra_count < 4) extra_list[extra_count++] = bin;
        }
    }
    if (!first_found) {
        snprintf(out, out_len,
                 "[HEAP] free lists OK: 128 bins walked, %u nodes, no cycle,"
                 " no bad link, no zero-size header (heap 0x%08X)",
                 total_nodes, heap_base);
        return 0;
    }
    /* Dump the corrupt node's neighbours when readable: flink, blink
     * and header say whether the node looks like a genuine free block
     * with one overwritten word, or like user data / a foreign struct.
     * Round 10: the flink is printed too -- the 18:19 log's bin-26 line
     * had blink and header but not the flink, and the flink is the word
     * that decides whether the allocator spins on this node (a
     * self-linked flink with a zero header loops forever at
     * loc_001F2EE5 -> loc_001F2F10). */
    char node_dump[160] = {0};
    if (first.node != 0) {
        uint32_t flink = 0, blink = 0, header = 0;
        const int has_flink = read(first.node, &flink, ctx);
        const int has_blink = read(first.node + 4, &blink, ctx);
        const int has_header = read(first.node - 8, &header, ctx);
        if (has_flink || has_blink || has_header) {
            snprintf(node_dump, sizeof(node_dump), " (node flink 0x%08X%s"
                     " blink 0x%08X header 0x%08X%s%s)",
                     has_flink ? flink : 0,
                     has_flink ? "" : " unreadable",
                     has_blink ? blink : 0, has_header ? header : 0,
                     has_blink ? "" : " blink unreadable",
                     has_header ? "" : " header unreadable");
        }
    }
    if (extra_bins > 0) {
        char extras[96] = {0};
        size_t off = 0;
        for (int i = 0; i < extra_count; ++i)
            off += (size_t)snprintf(extras + off,
                                    sizeof(extras) - off, "%s%d",
                                    i ? "," : "", extra_list[i]);
        snprintf(out, out_len,
                 "[HEAP] bin %d %s at node 0x%08X value 0x%08X%s"
                 " (heap 0x%08X) (+%d more corrupt bin%s%s%s)",
                 first.bin, first.why, first.node, first.value, node_dump,
                 heap_base, extra_bins, extra_bins == 1 ? "" : "s",
                 extra_count ? ": " : "", extras);
    } else {
        snprintf(out, out_len,
                 "[HEAP] bin %d %s at node 0x%08X value 0x%08X%s"
                 " (heap 0x%08X)",
                 first.bin, first.why, first.node, first.value, node_dump,
                 heap_base);
    }
    return 1;
}

int moh_heap_audit_slist(moh_heap_read32_fn read, void* ctx,
                         uint32_t head_slot_va, uint32_t mapped_size,
                         const char* what, char* out, size_t out_len)
{
    uint32_t first = 0;
    if (!read(head_slot_va, &first, ctx)) {
        snprintf(out, out_len, "%s head slot 0x%08X unreadable",
                 what, head_slot_va);
        return 1;
    }
    if (first == 0) {
        snprintf(out, out_len, "%s list empty: OK (head slot 0x%08X)",
                 what, head_slot_va);
        return 0;
    }
    /* Floyd's tortoise-and-hare. A NULL flink terminates the list; a
     * flink outside the mapped window (or misaligned) is corruption;
     * tortoise meeting hare off the terminator is a cycle. */
    uint32_t slow = first, fast = first;
    uint32_t steps = 0;
    uint32_t nodes = 0;
    while (steps < 8192) {
        uint32_t next_slow = 0;
        if (!read(slow, &next_slow, ctx)) {
            snprintf(out, out_len, "%s unreadable node 0x%08X",
                     what, slow);
            return 1;
        }
        if (next_slow == 0) {
            snprintf(out, out_len,
                     "%s list OK: %u nodes, NULL-terminated (head slot"
                     " 0x%08X)", what, nodes + 1, head_slot_va);
            return 0;
        }
        if (next_slow >= mapped_size || (next_slow & 3u)) {
            snprintf(out, out_len,
                     "%s flink 0x%08X out of range at node 0x%08X"
                     " (head slot 0x%08X)", what, next_slow, slow,
                     head_slot_va);
            return 1;
        }
        slow = next_slow;
        ++nodes;
        int done = 0;
        for (int h = 0; h < 2 && !done; ++h) {
            uint32_t next_fast = 0;
            if (!read(fast, &next_fast, ctx)) {
                snprintf(out, out_len, "%s unreadable node 0x%08X (hare)",
                         what, fast);
                return 1;
            }
            if (next_fast == 0) {
                snprintf(out, out_len,
                         "%s list OK: %u nodes, NULL-terminated (head slot"
                         " 0x%08X)", what, nodes + 1, head_slot_va);
                return 0;
            }
            if (next_fast >= mapped_size || (next_fast & 3u)) {
                snprintf(out, out_len,
                         "%s flink 0x%08X out of range at node 0x%08X"
                         " (hare, head slot 0x%08X)", what, next_fast,
                         fast, head_slot_va);
                return 1;
            }
            fast = next_fast;
        }
        if (slow == fast) {
            snprintf(out, out_len,
                     "%s CYCLIC list: walk from head slot 0x%08X never"
                     " reaches NULL (met at node 0x%08X after %u nodes)"
                     " -- the guest spins here forever",
                     what, head_slot_va, slow, nodes);
            return 1;
        }
        ++steps;
    }
    snprintf(out, out_len,
             "%s runaway list: >8192 nodes without NULL terminator"
             " (head slot 0x%08X)", what, head_slot_va);
    return 1;
}

/* One flink step for the cycle audit: read the flink at `node`, return
 * 1 with *next set, or 0 when the chain leaves the heap window (bad
 * link -- the bin auditor's job), is misaligned, or is unreadable. A
 * step that lands on the bin head ends the chain well-formed. */
static int cycle_step(moh_heap_read32_fn read, void* ctx, uint32_t node,
                      uint32_t heap_base, uint32_t mapped_size,
                      uint32_t* next)
{
    uint32_t v = 0;
    if (!read(node, &v, ctx))
        return 0;
    if (!in_heap_range(v, heap_base, mapped_size) || (v & 7u))
        return 0;
    *next = v;
    return 1;
}

/* Round 11: follow a flink that left the heap window, the way the
 * GUEST walk does. The guest reads MEM32(eax) unconditionally, so a
 * corrupt flink into .text (bin 26's 0x0003118D in the 16:57 log)
 * keeps the walk going through code bytes as if they were pointers,
 * while the in-heap Floyd above stops at that hop and reports "no
 * cycle" -- which is how round 10's "[HEAP-CYCLE] no flink cycle"
 * coexisted with a thread provably spinning in a flink walk.
 * Returns 1 and formats `out` when the out-of-heap walk either
 * cycles or can be traced to an end; 0 when the walk cannot be
 * followed at all (the bin auditor already reports that flink). */
static int trace_out_of_heap(moh_heap_read32_fn read, void* ctx,
                             uint32_t start, char* out, size_t out_len,
                             int bin, uint32_t from_node)
{
    uint32_t slow = start, fast = start;

    /* Floyd over readable guest memory only: no range check, only
     * read success and 8-alignment (as cycle_step), bounded so a
     * runaway walk ends. */
    for (int i = 0; i < 8192; ++i) {
        uint32_t ns, nf, nff;
        if (!read(slow, &ns, ctx) || (ns & 7u) != 0)
            break;
        if (!read(fast, &nf, ctx) || (nf & 7u) != 0)
            break;
        if (!read(nf, &nff, ctx) || (nff & 7u) != 0)
            break;
        slow = ns;
        fast = nff;
        if (slow == fast) {
            uint32_t entry = start;
            uint32_t len = 1, cur;
            while (entry != slow) {
                uint32_t ne, ns2;
                if (!read(entry, &ne, ctx) || !read(slow, &ns2, ctx))
                    break;
                entry = ne;
                slow = ns2;
            }
            cur = entry;
            while (1) {
                uint32_t nx;
                if (!read(cur, &nx, ctx))
                    break;
                cur = nx;
                if (cur == entry)
                    break;
                if (++len > 8192)
                    break;
            }
            snprintf(out, out_len,
                     "[HEAP-CYCLE] bin %d flink cycle OUTSIDE the heap at "
                     "node 0x%08X (len %u) via out-of-range flink "
                     "0x%08X from node 0x%08X -- the guest walk follows "
                     "this flink out of the heap and spins there",
                     bin, entry, len, start, from_node);
            return 1;
        }
    }
    /* No cycle: trace the path the guest walk actually takes, from the
     * out-of-heap hop until the walk ends. */
    {
        uint32_t cur = start;
        uint32_t hops = 0;
        char end[40];
        for (;;) {
            uint32_t nx;
            if (!read(cur, &nx, ctx)) {
                snprintf(end, sizeof(end), "unreadable at 0x%08X", cur);
                break;
            }
            if ((nx & 7u) != 0) {
                snprintf(end, sizeof(end), "misaligned flink 0x%08X", nx);
                break;
            }
            cur = nx;
            if (++hops >= 8192) {
                snprintf(end, sizeof(end), "runaway (>8192 hops)");
                break;
            }
        }
        snprintf(out, out_len,
                 "[HEAP-TRACE] bin %d flink leaves the heap at node "
                 "0x%08X -> 0x%08X (%u hops, ends %s) -- the guest walk "
                 "follows this path",
                 bin, from_node, start, hops, end);
        return 1;
    }
}

int moh_heap_audit_flink_cycles(moh_heap_read32_fn read, void* ctx,
                               uint32_t heap_base, uint32_t mapped_size,
                               char* out, size_t out_len)
{
    for (int bin = 0; bin < 128; ++bin) {
        const uint32_t head = heap_base + 0x180u + (uint32_t)bin * 8u;
        uint32_t first = 0;
        if (!read(head, &first, ctx))
            continue; /* unreadable head: the bin auditor reports it */
        if (first == head)
            continue; /* empty bin */
        if (!in_heap_range(first, heap_base, mapped_size) ||
            (first & 7u)) {
            /* Bad first flink: the bin auditor reports it -- but trace
             * where the guest walk goes from it when it is readable. */
            uint32_t probe = 0;
            if (read(first, &probe, ctx) &&
                trace_out_of_heap(read, ctx, first, out, out_len, bin,
                                  head))
                return 1;
            continue;
        }
        /* Floyd on the flink chain, ignoring headers entirely. A step
         * landing on the head ends the chain well-formed (circular by
         * design); a step that fails ends it as not-a-cycle. */
        uint32_t slow = first, fast = first;
        int found = 0;
        for (uint32_t steps = 0; steps < 8192 && !found; ++steps) {
            uint32_t next_slow = 0, next_fast = 0;
            if (!cycle_step(read, ctx, slow, heap_base, mapped_size,
                            &next_slow))
                break;
            slow = next_slow;
            if (slow == head)
                break;
            if (!cycle_step(read, ctx, fast, heap_base, mapped_size,
                            &next_fast))
                break;
            fast = next_fast;
            if (fast == head)
                break;
            if (!cycle_step(read, ctx, fast, heap_base, mapped_size,
                            &next_fast))
                break;
            fast = next_fast;
            if (fast == head)
                break;
            if (slow == fast)
                found = 1;
        }
        if (!found) {
            /* Round 11: the in-heap Floyd stops at the first
             * out-of-range flink, but the GUEST walk follows it.
             * Walk the chain again to find that hop and trace where
             * the guest actually goes. */
            uint32_t cur = first;
            for (int i = 0; i < 8192; ++i) {
                uint32_t flink = 0;
                if (!read(cur, &flink, ctx) || (flink & 7u) != 0)
                    break; /* unreadable/misaligned: bin auditor's job */
                if (flink == head)
                    break; /* well-formed: back to head */
                if (!in_heap_range(flink, heap_base, mapped_size)) {
                    uint32_t probe = 0;
                    if (read(flink, &probe, ctx) &&
                        trace_out_of_heap(read, ctx, flink, out, out_len,
                                          bin, cur))
                        return 1;
                    break;
                }
                cur = flink;
            }
            continue;
        }
        /* Cycle entry (Floyd phase 2) and length. */
        uint32_t entry = first, probe = slow;
        while (entry != probe) {
            uint32_t n1 = 0, n2 = 0;
            if (!cycle_step(read, ctx, entry, heap_base, mapped_size,
                            &n1) ||
                !cycle_step(read, ctx, probe, heap_base, mapped_size,
                            &n2))
                break;
            entry = n1;
            probe = n2;
        }
        uint32_t len = 1;
        uint32_t walk = entry;
        while (len < 8192) {
            uint32_t n = 0;
            if (!cycle_step(read, ctx, walk, heap_base, mapped_size,
                            &n))
                break;
            walk = n;
            if (walk == entry)
                break;
            ++len;
        }
        /* Does the cycle contain the bin head? A cycle through the
         * head is the allocator's own well-formed circle -- but the
         * walk above already ended well-formed in that case, so a
         * cycle found here never contains the head; report it plainly
         * for the reader. */
        snprintf(out, out_len,
                 "[HEAP-CYCLE] bin %d flink cycle at node 0x%08X"
                 " (len %u, head 0x%08X not in cycle) -- the allocator"
                 " spins here forever (sub_001F2CC5 loc_001F2EE5 ->"
                 " loc_001F2F10)",
                 bin, entry, len, head);
        return 1;
    }
    snprintf(out, out_len,
             "[HEAP-CYCLE] no flink cycle in 128 bins (heap 0x%08X)",
             heap_base);
    return 0;
}

uint32_t moh_heap_resolve_base(moh_heap_read32_fn read, void* ctx,
                               uint32_t blocked_cs)
{
    if (blocked_cs == 0)
        return 0;
    const uint32_t naive = blocked_cs - 0x580u;
    /* The true base B satisfies MEM32(B+0x580) == blocked_cs. Scan
     * outward from the naive candidate in 0x10 steps: the lock slot
     * is 0x90 below the naive candidate in the 17:40 log, and a
     * +-0x1000 window covers any plausible layout error with margin.
     * A base whose lock slot does not hold blocked_cs is not the
     * heap for this CS -- returning 0 keeps the auditor from
     * auditing a random object (the round-19 false positive). */
    for (uint32_t d = 0; d <= 0x1000u; d += 0x10u) {
        uint32_t v = 0;
        if (d == 0) {
            if (read(naive + 0x580u, &v, ctx) && v == blocked_cs)
                return naive;
            continue;
        }
        if (naive >= d &&
            read(naive - d + 0x580u, &v, ctx) && v == blocked_cs)
            return naive - d;
        if (read(naive + d + 0x580u, &v, ctx) && v == blocked_cs)
            return naive + d;
    }
    return 0;
}

int moh_heap_repair_bin0(moh_heap_read32_fn read, moh_heap_write32_fn write,
                         void* ctx, uint32_t heap_base,
                         uint32_t mapped_size, char* out, size_t out_len)
{
    const uint32_t head = heap_base + 0x180u;
    const uint32_t lockSlot = heap_base + 0x580u;
    uint32_t first = 0;
    if (!read(head, &first, ctx)) {
        snprintf(out, out_len,
                 "[HEAP-REPAIR] bin 0 head unreadable at 0x%08X"
                 " (heap 0x%08X) -- no repair", head, heap_base);
        return 0;
    }
    if (first == head) {
        snprintf(out, out_len,
                 "[HEAP-REPAIR] bin 0 list empty, well-formed"
                 " (heap 0x%08X) -- no repair", heap_base);
        return 0;
    }
    /* Walk the chain with a bounded visited set. `prev` is the node
     * whose flink we followed to reach `cur`; a bad `cur` means
     * prev's flink is the corrupt link, and cutting it (prev -> head)
     * is what terminates the walk: the guest reaches prev on its
     * current lap (cycle case) or before it leaves the list
     * (out-of-range case) and exits to the head. The lock slot is
     * treated as an invalid node, so a flink pointing at the lock is
     * cut at the node that points at it -- the lock itself is never
     * written, and prev can never become the lock (it is only ever
     * set to a node that passed every check below). */
    uint32_t visited[512];
    uint32_t nvisited = 0;
    uint32_t prev = head;
    uint32_t cur = first;
    for (;;) {
        if (cur == head) {
            snprintf(out, out_len,
                     "[HEAP-REPAIR] bin 0 list well-formed (%u node%s),"
                     " no repair (heap 0x%08X)", nvisited,
                     nvisited == 1 ? "" : "s", heap_base);
            return 0;
        }
        uint32_t next = 0;
        if (cur == lockSlot ||
            !in_heap_range(cur, heap_base, mapped_size) ||
            (cur & 7u) || !read(cur, &next, ctx)) {
            if (!write(prev, head, ctx)) {
                snprintf(out, out_len,
                         "[HEAP-REPAIR] bin 0 bad flink 0x%08X at node"
                         " 0x%08X but the write failed -- no repair",
                         cur, prev);
                return 0;
            }
            snprintf(out, out_len,
                     "[HEAP-REPAIR] bin 0: cut bad flink 0x%08X at"
                     " node 0x%08X -> head 0x%08X (heap 0x%08X)",
                     cur, prev, head, heap_base);
            return 1;
        }
        for (uint32_t i = 0; i < nvisited; ++i) {
            if (visited[i] == cur) {
                if (!write(prev, head, ctx)) {
                    snprintf(out, out_len,
                             "[HEAP-REPAIR] bin 0 cycle at node"
                             " 0x%08X (%u nodes) but the write failed"
                             " -- no repair", cur, nvisited);
                    return 0;
                }
                snprintf(out, out_len,
                         "[HEAP-REPAIR] bin 0: cut cycle link at node"
                         " 0x%08X (cycle re-enters 0x%08X, %u nodes)"
                         " -> head 0x%08X (heap 0x%08X)",
                         prev, cur, nvisited, head, heap_base);
                return 1;
            }
        }
        if (nvisited >= 512u) {
            /* Over-long list: bound the walk by truncating here --
             * the backstop, so no bin-0 walk can run unbounded. */
            if (!write(prev, head, ctx)) {
                snprintf(out, out_len,
                         "[HEAP-REPAIR] bin 0 over-long list (>512"
                         " nodes) but the write failed -- no repair");
                return 0;
            }
            snprintf(out, out_len,
                     "[HEAP-REPAIR] bin 0: truncated over-long list"
                     " (>512 nodes) at node 0x%08X -> head 0x%08X"
                     " (heap 0x%08X)", prev, head, heap_base);
            return 1;
        }
        visited[nvisited++] = cur;
        prev = cur;
        cur = next;
    }
}

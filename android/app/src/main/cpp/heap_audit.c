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

/* Round 24: a flink value that can never be a list node. The heap lock
 * slot (heap+0x580) was already one; the 3067 sentinel (heap+0x08) is
 * another -- loc_001F3067 links a removed node into the list anchored
 * at heap+8/heap+0xC, so a flink pointing at heap+8 means the list
 * contains the descriptor's own scratch slot, never a real free block
 * (a block header at heap+0 would overlap the descriptor). Both are
 * cut at the node that points at them, never written.
 *
 * Round 29: the whole header [heapBase, heapBase+0x580) is not a list
 * node either. The 08:38 log's bins 4 and 7 were both repaired in the
 * same round and their heads (0x00F811A0, 0x00F811B8) ended up
 * cross-linked into the string-table bucket chains -- a repair pass
 * had written MEM32(prev) = head while a bin head sat in the chain
 * as a "node", so the next bin's cut linked head-to-head. A bin head
 * is the list anchor, never a free block: an empty bin's flink points
 * to itself by design, and a head inside a chain is the corrupt value
 * itself. Rejecting the header range here means repair_one_bin cuts
 * AT the node that points at a head (prev -> head) instead of ever
 * treating the head as a node or writing through it. */
static int bin_link_bad(uint32_t cur, uint32_t heap_base,
                        uint32_t mapped_size)
{
    /* Round 29: the header is [heap_base, heap_base+0x580] -- bin
     * heads live at heap+0x180..heap+0x580 and the lock slot at
     * heap+0x580 itself. A head is never a free block, so a flink
     * pointing at or below the lock slot is bad and gets cut at its
     * predecessor. (The 3067 sentinel at heap+0x08 is inside the
     * same range, so it stays covered.) */
    return cur <= heap_base + 0x580u ||
           !in_heap_range(cur, heap_base, mapped_size) || (cur & 7u);
}

typedef struct {
    int cuts;        /* flink cuts made */
    int blink_fixes; /* blink slots corrected */
    int nodes;       /* nodes in the final clean chain */
    int well_formed; /* 1 when the chain closes on the head, blinks fixed */
} moh_heap_bin_repair;

/* Append one cut description to `detail` ("cut <bad> at <node>"), safe
 * against a full buffer. */
static void detail_append(char* detail, size_t detail_len,
                          const char* piece)
{
    size_t used = strlen(detail);
    if (used + 1 >= detail_len)
        return;
    if (used > 0)
        strncat(detail, "; ", detail_len - used - 1);
    strncat(detail, piece, detail_len - strlen(detail) - 1);
}

/* Repair one bin's flink chain and blink fields. `detail` (when
 * non-NULL) receives a "; "-separated list of the cuts made, for the
 * caller's summary line. Returns the number of fixes (flink cuts +
 * blink fixes) on success, or -1 when the bin could not be made
 * well-formed (unreadable head, a write that failed, or still corrupt
 * after 4 cut rounds); `res` then holds the partial progress.
 *
 * Pass 1 cuts bad flinks until the chain closes on the head. One cut
 * truncates the chain at prev, so the re-trace only re-validates
 * links the first trace already passed -- the loop is a re-verify,
 * not a second repair -- and it ends after at most 4 rounds.
 * Pass 2 restores the blink invariant on the now-clean chain: each
 * node's blink is its predecessor, the head's blink the last node
 * (or the head itself when empty). The allocator's tail-unlink
 * paths (sub_001F2CC5 loc_001F2EC4 / loc_001F2D3C) take the last
 * node from the head's blink, so a stale blink hands them a foreign
 * block. Only slots the trace validated as list nodes (or the head)
 * are written; the heap lock is never one. */
static int repair_one_bin(moh_heap_read32_fn read, moh_heap_write32_fn write,
                          void* ctx, uint32_t heap_base,
                          uint32_t mapped_size, int bin,
                          char* detail, size_t detail_len,
                          moh_heap_bin_repair* res)
{
    const uint32_t head = heap_base + 0x180u + (uint32_t)bin * 8u;
    res->cuts = 0;
    res->blink_fixes = 0;
    res->nodes = 0;
    res->well_formed = 0;
    if (detail && detail_len)
        detail[0] = '\0';
    uint32_t first = 0;
    if (!read(head, &first, ctx))
        return -1; /* unreadable head: the auditor reports it */
    int clean = 0;
    for (int round = 0; round < 4 && !clean; ++round) {
        uint32_t visited[512];
        uint32_t nvisited = 0;
        uint32_t prev = head;
        uint32_t cur = first;
        int cut_made = 0;
        for (;;) {
            if (cur == head) {
                clean = 1;
                break;
            }
            uint32_t next = 0;
            if (bin_link_bad(cur, heap_base, mapped_size) ||
                !read(cur, &next, ctx)) {
                if (!write(prev, head, ctx))
                    return -1; /* write failed */
                if (detail && detail_len) {
                    char piece[64];
                    snprintf(piece, sizeof(piece),
                             "cut 0x%08X at 0x%08X", cur, prev);
                    detail_append(detail, detail_len, piece);
                }
                ++res->cuts;
                cut_made = 1;
                break;
            }
            int seen = 0;
            for (uint32_t i = 0; i < nvisited; ++i)
                if (visited[i] == cur) {
                    seen = 1;
                    break;
                }
            if (seen) {
                if (!write(prev, head, ctx))
                    return -1;
                if (detail && detail_len) {
                    char piece[80];
                    snprintf(piece, sizeof(piece),
                             "cut cycle at 0x%08X (re-enters 0x%08X)",
                             prev, cur);
                    detail_append(detail, detail_len, piece);
                }
                ++res->cuts;
                cut_made = 1;
                break;
            }
            if (nvisited >= 512u) {
                if (!write(prev, head, ctx))
                    return -1;
                if (detail && detail_len) {
                    char piece[64];
                    snprintf(piece, sizeof(piece),
                             "truncated over-long list at 0x%08X", prev);
                    detail_append(detail, detail_len, piece);
                }
                ++res->cuts;
                cut_made = 1;
                break;
            }
            visited[nvisited++] = cur;
            prev = cur;
            cur = next;
        }
        if (clean)
            break;
        if (!cut_made)
            return -1; /* trace that neither closes nor cuts */
        if (!read(head, &first, ctx))
            return -1;
    }
    if (!clean)
        return -1; /* still corrupt after 4 cut rounds */
    /* Pass 2: blink invariant on the now-clean chain. */
    {
        uint32_t nodes[512];
        int nnodes = 0;
        uint32_t cur = first;
        while (cur != head && nnodes < 512) {
            nodes[nnodes++] = cur;
            uint32_t next = 0;
            if (!read(cur, &next, ctx))
                return -1;
            cur = next;
        }
        if (cur != head)
            return -1; /* chain changed under us; do not write blinks */
        res->nodes = nnodes;
        for (int i = 0; i < nnodes; ++i) {
            uint32_t want = (i == 0) ? head : nodes[i - 1];
            uint32_t got = 0;
            if (!read(nodes[i] + 4u, &got, ctx))
                continue; /* unreadable blink slot: leave it */
            if (got != want && write(nodes[i] + 4u, want, ctx))
                ++res->blink_fixes;
        }
        uint32_t want_head_blink = nnodes ? nodes[nnodes - 1] : head;
        uint32_t got_head_blink = 0;
        if (read(head + 4u, &got_head_blink, ctx) &&
            got_head_blink != want_head_blink &&
            write(head + 4u, want_head_blink, ctx))
            ++res->blink_fixes;
    }
    res->well_formed = 1;
    return res->cuts + res->blink_fixes;
}

int moh_heap_repair_bin0(moh_heap_read32_fn read, moh_heap_write32_fn write,
                         void* ctx, uint32_t heap_base,
                         uint32_t mapped_size, char* out, size_t out_len)
{
    char detail[256] = {0};
    moh_heap_bin_repair res;
    int rc = repair_one_bin(read, write, ctx, heap_base, mapped_size, 0,
                            detail, sizeof(detail), &res);
    if (rc < 0) {
        snprintf(out, out_len,
                 "[HEAP-REPAIR] bin 0: no repair possible / still corrupt"
                 " (heap 0x%08X)", heap_base);
        return -1;
    }
    if (rc == 0) {
        snprintf(out, out_len,
                 "[HEAP-REPAIR] bin 0 list well-formed (%d node%s),"
                 " no repair (heap 0x%08X)", res.nodes,
                 res.nodes == 1 ? "" : "s", heap_base);
        return 0;
    }
    char line[512];
    int n = snprintf(line, sizeof(line), "[HEAP-REPAIR] bin 0: ");
    if (detail[0] != '\0')
        n += snprintf(line + n, sizeof(line) - n, "%s; ", detail);
    n += snprintf(line + n, sizeof(line) - n,
                  "%d blink fix%s; well-formed (%d node%s)"
                  " (heap 0x%08X)", res.blink_fixes,
                  res.blink_fixes == 1 ? "" : "es", res.nodes,
                  res.nodes == 1 ? "" : "s", heap_base);
    (void)n;
    snprintf(out, out_len, "%s", line);
    return rc;
}

/* Round 24: repair bins 1-127 the same way as bin 0. The 19:02 device
 * log proves bins 2, 4, 5, 6 (and more) are corrupt while the spin is
 * in bin 0 -- the next malloc of a different size searches one of
 * those bins instead (a 16-byte request searches bin 2, a 48-byte one
 * bin 3), so leaving them means the next round is the same freeze in
 * another bin. Bin 0 is skipped here: it has its own detailed line
 * from moh_heap_repair_bin0, which the heartbeat logs first. Returns
 * the total fixes, or -1 when any bin could not be made well-formed;
 * `out` gets one compact summary line naming the bins touched. */
int moh_heap_repair_all_bins(moh_heap_read32_fn read,
                             moh_heap_write32_fn write, void* ctx,
                             uint32_t heap_base, uint32_t mapped_size,
                             char* out, size_t out_len)
{
    int total = 0, touched = 0, incomplete = 0;
    int first_touched[8];
    int n_first = 0;
    for (int bin = 1; bin < 128; ++bin) {
        moh_heap_bin_repair res;
        int rc = repair_one_bin(read, write, ctx, heap_base, mapped_size,
                                bin, NULL, 0, &res);
        if (rc < 0) {
            ++incomplete;
            continue;
        }
        if (rc == 0)
            continue;
        total += rc;
        ++touched;
        if (n_first < 8)
            first_touched[n_first++] = bin;
    }
    if (touched == 0 && incomplete == 0) {
        snprintf(out, out_len,
                 "[HEAP-REPAIR] bins 1-127 well-formed, no repair"
                 " (heap 0x%08X)", heap_base);
        return 0;
    }
    char bins[64] = {0};
    int n = 0;
    for (int i = 0; i < n_first; ++i)
        n += snprintf(bins + n, sizeof(bins) - n, "%s%d",
                      i ? "," : "", first_touched[i]);
    if (touched > n_first)
        n += snprintf(bins + n, sizeof(bins) - n, ",+%d more",
                      touched - n_first);
    (void)n;
    snprintf(out, out_len,
             "[HEAP-REPAIR] bins %s: %d fix%s across %d bin%s%s"
             " (heap 0x%08X)", bins, total, total == 1 ? "" : "es",
             touched, touched == 1 ? "" : "s",
             incomplete ? "; some bins unrepairable" : "", heap_base);
    return incomplete ? -1 : total;
}

/* Round 24: whether the bin-0 search walk's cursor needs rescuing.
 * The walk (sub_001F2CC5 loc_001F3117-001F312C, recomp_0014.c:
 * 20633-20640) exits on the next iteration only when its cursor
 * (eax) is the bin-0 head (ecx) -- or when the size check passes,
 * which a walk frozen for 6+ seconds evidently never does. The
 * 19:02 log proves the failure mode: the walk followed the chain
 * through node 0x00F85E50, whose flink was 0, so eax fell to 0 and
 * now spins reading MEM16(0xFFFFFFF8) / MEM32(0), both below the
 * 0xFFFD size it wants. The round-23 list repair fixed that flink
 * at t=+190 s, ~60 s after the fall, but the cursor was already 0:
 * repairing the list cannot rescue a walk whose cursor is past the
 * cut. The caller gates this on frozen-6s + the sampler naming the
 * allocator (a legitimate walk over <=512 nodes takes microseconds,
 * so a 6 s spin is stuck whatever eax holds) and then writes eax =
 * head, which reproduces the walk's own "bin 0 exhausted" exit
 * (loc_001F3130 -> loc_001F3067 -> return of the grown block in
 * [ebp-56]) -- the path the original code takes whenever bin 0 is
 * empty. Returns 1 when the cursor cannot exit on the next
 * iteration, 0 when it is already the head. */
int moh_heap_walk_rescue_needed(uint32_t eax, uint32_t ecx, uint32_t head)
{
    return ecx == head && eax != head;
}

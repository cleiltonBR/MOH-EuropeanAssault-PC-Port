/* heap_audit.c -- read-only auditors for the guest CRT heap's metadata.
 * See heap_audit.h for the round-8 background. Pure C11, no platform
 * dependencies: the heartbeat in native_entry.cpp passes heapMem32 as
 * the reader, the host test passes a fake heap. */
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
    /* Dump the corrupt node's neighbours when readable: blink and header
     * say whether the node looks like a genuine free block with one
     * overwritten word, or like user data / a foreign struct. */
    char node_dump[128] = {0};
    if (first.node != 0) {
        uint32_t blink = 0, header = 0;
        const int has_blink = read(first.node + 4, &blink, ctx);
        const int has_header = read(first.node - 8, &header, ctx);
        if (has_blink || has_header) {
            snprintf(node_dump, sizeof(node_dump), " (node blink 0x%08X"
                     " header 0x%08X%s%s)",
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

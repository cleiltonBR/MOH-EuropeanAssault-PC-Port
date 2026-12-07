/* heap_audit.h -- read-only auditors for the guest CRT heap's metadata.
 *
 * Round 8 (2026-12-06): the 16:57 device log proved the heap's free lists
 * are corrupt -- bin 26 has a node whose flink is 0x0003118D, a guest code
 * address the allocator can never write into a flink slot (free() only
 * ever stores heap pointers there) -- and the allocator's own walks only
 * cover bin 0's list, which the round-7 auditor had already validated.
 * The spin is therefore not in a bin walk: malloc reaches the heap-grow
 * path (sub_001F2470 -> sub_001F19DF), whose two unbounded loops walk the
 * heap's REGION-descriptor list headed at heap+0x38, a list no auditor
 * had ever checked. These auditors are pure C over a read callback so
 * the host test suite (tests/heap_audit) can pin them with a fake heap:
 * the bin auditor names the corrupt node (address, bad value, blink and
 * header) instead of only the bad value, scans all 128 bins instead of
 * stopping at the first anomaly, and the slist auditor covers the
 * region-descriptor list that sub_001F19DF walks.
 *
 * Round 10 (2026-12-06): the 18:19 device log CORRECTS round 8 twice.
 * First, the region list is EMPTY, not cyclic -- sub_001F19DF is
 * exonerated; the spin is back in the allocator itself. Second, the
 * corruption is not one bad flink: 22+ bins have ZERO-SIZE headers at
 * their first node (bin 26: node 0x00F811C0, header 0, blink
 * 0x00F811A0). The generated code proves why that spins: in
 * sub_001F2CC5 the bin-0 walk at loc_001F2EE5 reads the next node's
 * 16-bit size header and, when it is below the requested size, takes
 * the small-block path at loc_001F2F10 (ecx = MEM32(ecx), back to the
 * loop head WITHOUT advancing edx). A zero header always takes that
 * path, so a flink cycle whose nodes all have zero headers spins
 * forever in pure guest code -- no icall, no progress, exactly the
 * frozen heartbeat. The round-8 auditor stopped at the zero header and
 * never followed the flink, so it could not see the cycle; the v3
 * auditor below walks the flink chains IGNORING headers and reports
 * the cycle itself, and the bin auditor's node dump now prints the
 * node's flink too (the one word the 18:19 log was missing).
 *
 * All functions are read-only and allocation-free. They return 1 and
 * fill `out` with "[HEAP] ..." / "[REGION] ..." / "[HEAP-CYCLE] ..."
 * on the first anomaly (plus a count of further corrupt bins for the
 * bin audit), or 0 with a clean summary. `read` returns 1 and stores
 * the dword at guest VA `va`, or 0 when the address is unreadable
 * (out of the mapped window). */
#ifndef MOH_HEAP_AUDIT_H
#define MOH_HEAP_AUDIT_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef int (*moh_heap_read32_fn)(uint32_t va, uint32_t* out, void* ctx);
typedef int (*moh_heap_write32_fn)(uint32_t va, uint32_t value, void* ctx);

/* Round 23 (2026-12-07): the 17:40 device log CORRECTS the heap base
 * the auditor had used since round 7. The allocator passes
 * MEM32(heap+0x580) as the critical-section argument
 * (sub_001F2CC5, loc_001F2D0E, recomp_0014.c), so the true base B
 * satisfies MEM32(B+0x580) == blocked_cs -- the old derivation
 * B = blocked_cs - 0x580 assumed the slot holds itself. In the
 * 17:40 log blocked_cs = 0x00F81610, so the old base was 0x00F81090
 * while the only slot in the dumped region holding 0x00F81610 at a
 * +0x580 offset is 0x00F81580 -- the true base is 0x00F81000, 0x90
 * lower. Consequence: the "bins 110-114 corruption" was an artifact
 * of the wrong base (auditor bin N = true bin N+18; the auditor's
 * bin-110 head IS the true heap's lock slot, its flink the CS
 * address), and the true bin-0 head is 0x00F81180 with one node at
 * 0x00F83418 -- the list the spinning second bin-0 walk
 * (recomp_0014.c:20633-20640, loc_001F3117-001F312C) actually follows.
 * moh_heap_resolve_base finds B by the lock-slot invariant; the
 * repair below traces the TRUE bin-0 list and cuts the first bad
 * flink back to its head, which is what lets that walk exit.
 * The alloc gate in native_entry.cpp had the same blind spot: it
 * matched the sampler's frame-LR function (sub_002BED7C, the
 * allocator's caller) and never the PC's function (sub_001F2CC5),
 * so no alloc_heap/alloc_size/alloc_flags was ever published while
 * frozen in the allocator. */

/* Audit the CRT heap's 128 small-bin free lists. Heads are at
 * heap_base+0x180, 8 bytes each (flink, blink); a free block's flink is
 * at node+0, blink at node+4, size-word header at node-8 (see
 * sub_001F2CC5 / sub_001F1E0F in the recompiled game). */
int moh_heap_audit_bins(moh_heap_read32_fn read, void* ctx,
                        uint32_t heap_base, uint32_t mapped_size,
                        char* out, size_t out_len);

/* Audit one NULL-terminated singly-linked guest list (flink at node+0).
 * head_slot_va is the guest VA of the slot holding the first node's
 * address (0 = empty list). `what` names the list in the message, e.g.
 * "[REGION]". Valid flinks are 0 (terminator) or a 4-aligned guest VA
 * inside the mapped window. */
int moh_heap_audit_slist(moh_heap_read32_fn read, void* ctx,
                         uint32_t head_slot_va, uint32_t mapped_size,
                         const char* what, char* out, size_t out_len);

/* Round 10: audit the flink chains of all 128 bins IGNORING the block
 * headers. The bin auditor above stops at the first zero-size header,
 * but the spin in sub_001F2CC5's loc_001F2EE5 loop is a flink CYCLE
 * whose nodes have zero headers (a zero header always takes the
 * small-block path at loc_001F2F10, which advances ecx = MEM32(ecx)
 * without advancing edx -- a cycle there spins forever). A chain that
 * returns to its bin head is well-formed (circular by design); a chain
 * that leaves the heap window, is unreadable, or runs past the step
 * bound is not a cycle and is left to the bin auditor -- this function
 * only reports genuine cycles. Returns 1 with "[HEAP-CYCLE] bin N
 * flink cycle at node 0x... (len M, head in cycle: yes/no) -- the
 * allocator spins here forever" on the first cycle found, 0 with a
 * clean summary otherwise. */
int moh_heap_audit_flink_cycles(moh_heap_read32_fn read, void* ctx,
                               uint32_t heap_base, uint32_t mapped_size,
                               char* out, size_t out_len);

/* Round 23: resolve the CRT heap's true base from a blocked critical
 * section. The allocator passes MEM32(heap+0x580) as the CS argument,
 * so the true base B is the VA whose +0x580 slot holds blocked_cs.
 * Scans outward from the naive candidate (blocked_cs - 0x580) in
 * 0x10 steps up to +-0x1000 and returns the first base whose lock
 * slot holds blocked_cs, or 0 when no slot in the window does (then
 * blocked_cs is not a heap lock and nothing may be audited). */
uint32_t moh_heap_resolve_base(moh_heap_read32_fn read, void* ctx,
                               uint32_t blocked_cs);

/* Round 23: repair bin 0's flink chain on the TRUE heap so the
 * allocator's bin-0 search walks (sub_001F2CC5 loc_001F3031 /
 * loc_001F3109 / loc_001F3240, recomp_0014.c) terminate. Traces the
 * chain from the bin-0 head (heap+0x180) with a bounded visited set
 * (512 nodes). On the first bad link -- a flink outside the heap
 * window, misaligned, unreadable, pointing at the heap lock, closing
 * a cycle that does not include the head, or a list longer than 512
 * nodes -- rewrites THAT link's slot to the head through `write` and
 * returns 1 with "[HEAP-REPAIR] bin 0: ...". Returns 0 with a
 * "[HEAP-REPAIR] ..." message when the list is well-formed (closes
 * on the head) or no repair was possible (unreadable head, failed
 * write). The write is always a single 4-byte flink store to a slot
 * the trace already validated as a list node; the heap lock slot
 * (heap+0x580) is NEVER written -- a flink pointing at it is cut at
 * the node that points at it, not at the lock. A bailed malloc is
 * not affected by the cut itself: the walk that was spinning either
 * exits to the head (and the allocator proceeds to its normal
 * split/return path with the block it already found) or, if the
 * list was well-formed, the repair changes nothing and the freeze
 * persists visibly -- the repair never returns a corrupt block, it
 * only ever removes a link the allocator could not have followed
 * to a valid block.
 *
 * Round 24 (2026-12-07): the 19:02 device log proves the round-23
 * repair is NECESSARY but NOT SUFFICIENT. The repair fired
 * ("[HEAP-REPAIR] bin 0: cut bad flink 0x00000000 at node
 * 0x00F85E50 -> head 0x00F81180") yet the thread stayed in the
 * allocator for 100+ s after, at identical registers (eax=0,
 * ecx=0x00F81180, edx=0xFFFFFFFD). The walk's cursor (eax) had
 * already fallen off the list through that null flink BEFORE the
 * repair (freeze from t=+132 s, repair at t=+190 s) and now spins
 * reading MEM16(0xFFFFFFF8) / MEM32(0), both below the 0xFFFD size
 * it wants -- edx=0xFFFFFFFD is the split remainder underflowing:
 * the block being split had a zero-size header, so remainder =
 * 0 - 3 = -3, and the walk searches bin 0 for a block >= 0xFFFD
 * units. Repairing the list cannot rescue a walk whose cursor is
 * past the cut, so round 24 adds the cursor rescue below
 * (moh_heap_walk_rescue_needed + the heartbeat's eax=head write)
 * and completes the list repair itself: it now cuts EVERY bad
 * flink (re-tracing to well-formed), restores the blink invariant
 * (each node's blink is its predecessor, the head's blink the last
 * node -- the tail-unlink paths read it), treats the 3067 sentinel
 * (heap+0x08) as an invalid node like the lock, and repairs bins
 * 1-127 too (the log proves bins 2, 4, 5, 6 corrupt; the next
 * malloc of a different size searches one of them).
 * Return value, all repair entry points: the number of fixes
 * (flink cuts + blink fixes) on success, 0 when already
 * well-formed, -1 when the bin(s) could not be made well-formed
 * (unreadable head, a write that failed, or still corrupt after
 * 4 cut rounds); `out` always gets one "[HEAP-REPAIR] ..." line. */
int moh_heap_repair_bin0(moh_heap_read32_fn read, moh_heap_write32_fn write,
                         void* ctx, uint32_t heap_base,
                         uint32_t mapped_size, char* out, size_t out_len);

/* Round 24: repair bins 1-127 the same way as bin 0 (see above).
 * Bin 0 is skipped: it has its own detailed line from
 * moh_heap_repair_bin0. Returns the total fixes, 0 when all bins
 * are already well-formed, -1 when any bin could not be made
 * well-formed; `out` gets one compact summary line. */
int moh_heap_repair_all_bins(moh_heap_read32_fn read,
                             moh_heap_write32_fn write, void* ctx,
                             uint32_t heap_base, uint32_t mapped_size,
                             char* out, size_t out_len);

/* Round 24: whether the bin-0 search walk's cursor needs rescuing.
 * Returns 1 when the walk's cursor (eax) cannot exit on the next
 * iteration: ecx is the bin-0 head (the thread is in the walk) and
 * eax is not the head. The caller gates this on frozen-6s + the
 * sampler naming the allocator and then writes eax = head. See
 * heap_audit.c for the full mechanism. */
int moh_heap_walk_rescue_needed(uint32_t eax, uint32_t ecx, uint32_t head);

#ifdef __cplusplus
}
#endif

#endif /* MOH_HEAP_AUDIT_H */

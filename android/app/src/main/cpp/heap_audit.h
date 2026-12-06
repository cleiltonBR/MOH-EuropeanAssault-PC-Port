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

#ifdef __cplusplus
}
#endif

#endif /* MOH_HEAP_AUDIT_H */

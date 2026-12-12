# guest_vmem on a host with pages wider than the guest's

The guest commits in 4 KB pages; Android 15+ and Apple Silicon hosts use
16 KB pages. A commit is a host `mprotect` underneath, and `mprotect` on a
4 KB slice that is not host-page aligned fails with `EINVAL` -- so a
single guest page in the middle of a host page could not commit at all on
those hosts. `extvma_commit` widens each commit to the host pages it
touches; the tracker still accounts in 4 KB pages.

```sh
cmake -S tests/guest_vmem_host_pages -B build/guest-vmem-host-pages
cmake --build build/guest-vmem-host-pages
ctest --test-dir build/guest-vmem-host-pages --output-on-failure
```

## What it guarantees

- A 4 KB page committed at +0x1000 inside a reserved 64 KB range -- 4 KB
  into a host page on a 16 KB host -- commits and is writable through the
  host mapping.
- The widening is host-side only: the neighbouring page still reports as
  reserved, not committed.
- On a 4 KB host the same steps pass, so the rounding cannot regress the
  common case.

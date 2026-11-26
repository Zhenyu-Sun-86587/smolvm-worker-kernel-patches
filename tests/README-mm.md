# Extended K1 memory tests

Run `smolvm-cow-k1 --extended-mm` as root inside the disposable K1 guest. The guest provides active swap, NUMA memory nodes 0 and 1, and a cgroup v2 subtree with the memory controller enabled for its children. Set `SMOLVM_COW_TEST_CGROUP` to that dedicated subtree. The default invocation keeps the normal K1 TAP output.

The swap case requires a real swap entry on the donor, checks that the strict import left the original destination empty, and retries after refaulting the donor. The private reclaim case uses `MADV_PAGEOUT` on the two CoW copies after they diverge. Both copies must show swap entries, preserve their data after refault, and remain isolated on subsequent writes.

The shared reclaim case moves only the two selftest peers into a new leaf before they allocate the mapping. It requires both peers to report the same nonresident swap slot on a previously shared page and checks that `memory.swap.current` increased. It then faults both mappings back in, verifies bidirectional write isolation, and checks the target after the donor exits. The coordinator stays outside the leaf, requests at most four 16 KiB passes of `memory.reclaim` with `swappiness=max`, and removes the leaf after the peers exit.

The migration case moves a shared CoW folio between the guest's NUMA nodes with `move_pages` and checks both mappings' placement and write isolation. It samples placement before and after the move. A transient migration entry during `IMPORT` remains uncovered.

The sub-PMD THP case uses the guest's 64 KiB anonymous THP policy. The donor allocates a folio and sets `MADV_NOHUGEPAGE` before the import. The test reads the donor's own page metadata to confirm that one compound head and fifteen consecutive tails still span the range. Strict import must return `EOPNOTSUPP`, leave the placeholder empty, and accept a subsequent import of ordinary 4 KiB pages into that placeholder.

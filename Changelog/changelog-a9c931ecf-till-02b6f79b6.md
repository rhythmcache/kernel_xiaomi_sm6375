# Changelog: a9c931ecf → 02b6f79b6

## Features
- **ZRAM Modernization & Android 17 Support:**
  - Backport `ZRAM_PP_SLOT` post-processing framework, batched writeback (`wb_batch_size`), and `compressed_writeback` (`426f9671`)
  - Backport Android 17 per-process writeback and prefetch ioctls (`CONFIG_ZRAM_ANDROID_IOCTL`) with `xarray` prefetch cache (`7269d93c`)
  - Split `zcomp` into separate per-CPU compression (`cstream`) and decompression (`dstream`) streams with `rw_semaphore` locking, idle-stream borrowing, singleton recompression stream, and shared `shared_dtfm` + lockless `down_read()` decompression for stateless codecs (`lz4`, `lz4hc`, `lzo`, `lzo-rle`) (`de415869`)
  - Add `r` (recompressed) and `n` (`ZRAM_INCOMPRESSIBLE`) flags to debugfs `block_state` (`e1b3ca47`)
- **Memory Management, Maple Tree & Per-VMA Locking:**
  - Implement `CONFIG_PER_VMA_LOCK` (Phases 1–3) with RCU VMA freeing, `lock_vma_under_rcu()` fast path, sleeping/swap/file-backed/shmem/private-write faults, `madvise` (`MADV_DONTNEED`/`MADV_FREE`), `userfaultfd`, and `binder` support (`21746818`..`481e944f`, `724dffc8`, `672404d4`, `f9d37b90`)
  - Sync `maple_tree` to pre-sheaf Linux `6.17-rc1` (`a8541957e7b1`) with `v7.4` fixes (`8d897a06`..`6b8225c8`), and rewrite `vma_merge()` / `vma_expand()` / `vma_shrink()` / `__mt_dup()` around `vma_iterator` (`1ab4b150`..`075c63b9`)
  - Backport `PG_anon_exclusive` & ARM64 `PTE_SWP_EXCLUSIVE` (`7f8a5a8b`..`d5d5bfc5`), `FOLL_PIN`, `pin_user_pages*()`, `write_protect_seq` early-COW, `FAULT_FLAG_UNSHARE`, and `UFFDIO_MOVE` swap PTE / `move_pages()` support (`cf1004f1`..`17f49c7c`, `75c08a53`..`f49a504e`, `03f6c936`..`952ba413`)
  - Backport MGLRU & cgroup v2 `memory.reclaim` proactive reclaim, `memory.peak`, `memory.swap.peak`, and proportional memcg pressure (`b994d013`..`7cac2637`)
  - Backport `process_mrelease()` syscall (`45d3fa16`), `DAMON` core (`1dcf941d`, `2563e10e`), and DMA-BUF heaps framework + system heap (`7d43bf92`..`d140a2b8`)
- **Scheduler (EEVDF, DELAY_DEQUEUE, PSI):**
  - Wire up Linux `6.6.y` EEVDF scheduler and enable `DELAY_DEQUEUE` / `DELAY_ZERO` by default (`e7bb0859`..`74d39727`)
  - Backport upstream PSI (`sched/psi`) `ONCPU` tracking, `CPU_FULL`, and cgroup switching optimizations (`514a68e2`..`59ff734a`)
- **Networking, IPA & BPF:**
  - Enable `IPA3` TX NAPI in `blair` DTS (`10df3790`), add TX NAPI completion barriers (`97cd4b19`), and gate `techpack/datarmnet` in-tree build on `CONFIG_IPA3` (`8d99e4a9`)
  - Backport `v7.4` `sch_fq` modernization (`63c55445`), per-CPU deferred skb freeing (`80ee2c8a`), TCP autotuning/GRO controls (`79fa86d7`), small `skb->head` slab cache (`d7605c21`), conntrack hashing/GC (`27011583`), UDP frag0 GRO & USO (`7979117b`, `15803936`), and `v7.4` BPF + ARM64 JIT optimizations (`79d353a2`..`0ac35e81`)
- **Syscalls, Entropy & Security:**
  - Backport `futex_waitv()` (`567330f0`) and `faccessat2()` (`5915317e`) syscalls for ARM64
  - Backport `LRNG` v59 (`5c836091`..`65b296a2`) and `CAP_CHECKPOINT_RESTORE` (`1730d977`)
  - Update KernelSU (`v3.3.2` / UAPI 7), atomic-safe SELinux `*_gfp` helpers (`11562945`), and SUSFS `[uprobes]` VMA hiding + `SUSFS_LOG{I,E}_RL` fix (`98a2b526`, `5a2ae622`)

## Performance
- **ZRAM Hot Paths:** Convert hot zram counters to per-CPU `zram_pcpu_stats`, fold `zram_accessed()` into existing `zram_slot_lock()` sections, release `cstrm` early on `ZRAM_HUGE` writes, use `copy_page()` for full-page reads, and add `bitmap_cursor` for $O(1)$ amortized writeback block allocation (`de415869`)
- **KGSL & Techpack:** Backport CLO graphics-kernel Tier-1 Batch K1/K2 optimizations (`50206b59`, `3dc9df8c`) and `datarmnet` transmit-path locking (`7cec9f23`)

## Drivers & Filesystems
- Backport F2FS GC/defrag page-private migration tracking, unpinned section priority, `fsync`/`checkpoint`/`discard` livelock & deadlock fixes (`5909593d`..`dc41bdca`, `f7033686`)
- Pin DMA user memory with `FOLL_LONGTERM` / `iov_iter_extract_pages` in `kgsl`, `xdp`, `fuse`, `frame_vector`, and `direct-io`/`bio` (`2cab1e70`..`5362c9c8`)
- Backport `dataipa`/`datarmnet` Tier-1 fixes, `ipa_pm` deadlock & coal bounds checks, NAT table validation, `gsi` invalid channel bounds check, and `ipa3` `sys->len` leak fix (`25f0d72f`, `34c60368`, `99eb3a97`, `79076551`, `b4631ac2`)
- Backport `aw882xx` audio APR topology check, ACF safety, workqueue teardown, and sync start fixes (`235c4328`, `2e9d3384`)
- Trigger kernel panic on watchdog bark (`0a663f50`)

## Fixes
- Fix ZRAM preemptible `zcomp` stream handling (`25bb3aa3`), partial writeback UAF & stale `disksize` OOB (`6ef6b4fe`), `recompress_store()` `pp_in_progress` & `type=` validation, `zram_recompress()` `ZRAM_INCOMPRESSIBLE` marking, and `reset`/`init_lock` races (`de415869`)
- Fix `zsmalloc` handle size class lookup and drop class lock before freeing zspage (`4f324742`, `b748521f`)
- Fix `binder` transaction UAF and concurrent page installation / shrinker lock-order (`fd6d3ebe`, `3cd5c39c`)
- Fix threaded NAPI wakeup race (`5318c9c8`), `xt_quota2` realtime timestamp skb write (`355abc08`), and revert `tcp_bbr` instrumentation (`b49fa9b3`)
- Backport `RCU_LAZY` Tier-1 fixes and `call_rcu_hurry()` callers (`12fd6ad0`), plus `mm/memory` / `userfaultfd` / `mremap` locking and swap-retry fixes (`bfc654cd`..`2a786215`, `90e3950d`..`461279e1`)

## Config/Defconfig
- Enable `CONFIG_HZ_250=y` (`3be97504`), `CONFIG_PER_VMA_LOCK=y` (`e4a64ff8`), `CONFIG_ZRAM_WRITEBACK=y` & `CONFIG_ZRAM_MEMORY_TRACKING=y` (`face2f0b`), `CONFIG_DMABUF_HEAPS_SYSTEM=y` (`d0c46472`), `CONFIG_LRNG=y` (`4a2dc232`), `TraceFS` (`04dfafe2`), and enforce 691.2 MHz minimum on Silver cluster (`544a8a01`)
- Keep `DAMON` disabled (`cecd0fdd`) and disable debug/tracing/debugfs options in `veux_defconfig` (`db20f7b9`, `4e0d9206`)

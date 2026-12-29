# Address translation in Scarab

The CMP model accepts `--tlb_mode perfect`, `fixed_walk` and `timed_walk`. The default `perfect` runs the legacy memory path. Both modeled modes translate instruction fetches, loads and stores. Memtrace and Pin share the MMU. A model run can use the usual Golden Cove parameters, for example

```sh
cp src/PARAMS.golden_cove /path/to/run/PARAMS.in
cd /path/to/run
/path/to/scarab --frontend memtrace --cbp_trace_r0 /path/to/trace.zip \
  --ibtb_mech ittage --roi_marker_dump 0 --tlb_mode timed_walk
```

Both modeled modes use one application page size for all code and data in a run. Use `--va_page_size_bytes 4096` (default) or `--va_page_size_bytes 2097152` (2 MiB). This selects a simulated mapping policy independently of the host's page sizes. Set TLB capacity and associativity separately. In `--tlb_mode fixed_walk`, the walker uses `--tlb_fixed_walk_cycles` after admission at either page size and bypasses the prefix caches and PTE reads.

## Reference configuration

| Structure | Default |
|---|---|
| Address space | 48 VA bits, four levels, 4 KiB pages, 512 eight-byte entries per table |
| L1 ITLB | 128 entries, 4 ways, one cycle, one lookup port, eight distinct outstanding misses |
| L1 DTLB | 64 entries, 4 ways, one cycle, eight distinct outstanding misses, shared by loads and stores |
| L2 TLB | Per-core unified STLB, 1,024 entries, 8 ways, eight cycles, one lookup per cycle and 16 miss slots |
| Walk engine | Four walkers, one new walk per cycle. The fixed control charges 150 cycles per walk |
| Page-walk caches | Fully associative LRU prefix arrays of 4, 8 and 16 entries, probed in parallel at 1, 1 and 2 cycles. The deepest hit supplies the table base |

Set `--itlb_repl`, `--dtlb_repl` or `--stlb_repl` to `lru`, `tree_plru`, `srrip`, `drrip`, `brrip`, `random` or `itp`. Tree-PLRU needs a power-of-two way count. iTP supports eight and twelve ways, with instruction insertion/data promotion parameters N=3, M=5 and N=4, M=8 respectively. For the paper geometry use `--itlb_entries 64 --stlb_entries 1536 --stlb_assoc 12 --stlb_repl itp`. The DTLB already has 64 entries. All levels default to LRU.

Use `--tlb_ideal_side i|d|both` with a modeled mode for ideal-side comparisons under the same physical layout.

## Addresses and timing

A demand maps a page on its first observed use. For a single process on core 0, the application physical address equals the low 48 bits of the virtual address. Each page-table node occupies 4 KiB at either application page size. The simulator allocates table nodes sparsely, and the walker reads the PTE at the physical address of its slot. App and table frames occupy disjoint regions. Cache/MSHR transport retains Scarab's core tag. Ramulator sees the simulated physical line and applies its configured DRAM capacity mapping. Physically indexed cache conflicts, DRAM locality and IPC depend on this assumed layout. The trace does not supply the original frame placement.

Process identities in an interleaved core-sharded memtrace are distinct. A separate sorted address scan reserves private frame numbers for such inputs while leaving mapping visibility demand-driven. Independent input shards use separate address spaces. Explicit shared frames can be supplied through the functional page-table interface. Resident user pages have assumed read, write and execute access unless explicit mapping attributes are supplied. The model uses synthetic page tables and the benchmark's application reference stream. A capture of OS page faults, permission changes, shootdowns, accessed/dirty-bit writes or huge-page promotion would require additional inputs. `tlb_invalidate` is available to a caller with a known invalidation.

The frontend waits for instruction translation before delivering a fetch target through either the I-cache or the uop cache. A fetch target may contain an observed prefix and a fabricated speculative suffix. The MMU handles each touched page according to the evidence for that page. The DTLB takes dynamic operand addresses after address generation and uses recorded operand sizes when present. A miss parks the op until it can re-enter the data stage.

An on-path operand crossing a 4 KiB boundary gets the same cache-line fragment handling in both configurations. For example, an eight-byte load at `0x400ffc` touches two cache lines. It needs two translations with 4 KiB pages and one with 2 MiB pages. The data stage services extra fragments serially before the first line wakes the operation. [Data-stage timing](../src/dcache_stage.c)

Each timed walk probes the prefix arrays and issues dependent eight-byte PTE reads as 64-byte physical cache-line requests. The reads compete for L1D ports, MSHRs, cache capacity, writebacks and DRAM service. A returning PTE line can satisfy several walkers. Functional warmup trains the TLBs and PWCs and places PTEs in the data hierarchy. It groups instruction translations once per macroinstruction and page. A fabricated access to an unknown mapping and a virtual ordinary cache prefetch lacking resident translation are counted separately.

## Implementation

The reference TLB and page-walk-cache (PWC) geometry follows Mazumdar et al., Table I. The walker issue width, miss slots and prefix lookup latencies are simulator timing choices. The core and memory hierarchy come from the selected Scarab parameters. [Mazumdar et al., §III and Table I](https://prachatos.github.io/files/doa.pdf#page=3)

| Structure | Key and payload | Implementation |
|---|---|---|
| Functional page table | A simulated physical table-page base selects an array of 512 eight-byte PTEs. An intermediate entry holds the next table's frame. A leaf holds the application frame and access flags. | A sparse radix tree backed by `std::unordered_map<Addr, Page>`, with `Page` defined as `std::array<Addr, 512>`. The page directory's large-page bit marks a 2 MiB leaf. [Page-table code](../src/memory/page_table.cc) |
| L1 ITLB, L1 DTLB and unified STLB | The address-space ID (ASID) and virtual page number (VPN) select a complete leaf translation. The payload includes the frame and permission bits. | Each core owns three set-associative Scarab `Cache` objects. A hit updates replacement state. Evicting a translation leaves the functional mapping intact. [Cache library](../src/libs/cache_lib.h) · [Translation arrays](../src/memory/tlb.cc) |
| Page-walk caches | The ASID and the top 9, 18 or 27 bits of the VPN select an intermediate table's physical base. | Each non-leaf level has a fully associative LRU `Cache` per core. The deepest matching prefix supplies the starting point for the rest of the walk. [Prefix lookup](../src/memory/tlb.cc) · [Partial-translation caching](https://www.cs.rice.edu/CS/Architecture/docs/barr-isca10.pdf) |
| Outstanding translations | A miss record holds the ASID, VPN, walk level, current table base, PTE address, ready cycle, state and waiting sides. | A per-core `std::list<Miss>` tracks requests under the configured slot limits. A fetch or memory operation carries a `Tlb_Access` ticket across retries. [Miss and walker state](../src/memory/tlb.cc) · [Access ticket](../src/memory/tlb.h) |

### Following a demand miss

1. The frontend looks up the instruction page in the ITLB, or the data stage looks up the operand page in the DTLB. Each hit combines the frame with the page offset. A hot single-page DTLB hit can overlap the data-cache lookup. A cross-page operand needs a translation for each page it touches.
2. On an L1 miss, a request can join an outstanding translation for the same ASID and VPN, including a request from the other side. A new miss competes for the shared STLB lookup port. An STLB hit fills the waiting L1 side or sides. An STLB miss enters the walk queue.
3. A timed walker probes the non-leaf PWCs in parallel and pays the longest enabled probe latency. Each matched level skips a read for that level and all its ancestors. The PWC outcome counters identify the deepest match selected.
4. For each remaining level, the walker extracts the corresponding nine-bit index and computes `pte_address = table_base + 8 * index`. It issues a physical read of the containing 64-byte line through L1D, including for instruction walks. A busy port or full memory queue causes a retry. Walkers waiting on the same physical line can share the request. When the timed response arrives, the functional tree supplies the PTE value. [Read path and fill callback](../src/dcache_stage.c)
5. An intermediate result populates its PWC and identifies the child table for the next read. A completed demand leaf fills the STLB and each waiting L1 TLB. A returning PTE cache line also occupies ordinary cache capacity and can displace application data. A known invalidation clears the affected cached translations and prefixes and invalidates outstanding work for that mapping. [Walker completion and invalidation](../src/memory/tlb.cc)

The root (PML4) points to a page-directory-pointer table (PDP), which points to a page directory (PD). A PD entry points to a page table (PT) for 4 KiB mappings or directly to the application frame for 2 MiB mappings. The last four columns give the number of PTE reads required for each prefix lookup outcome.

| Page size | VPN / offset bits | Leaf | Default probe latency | PWC miss | Root hit | PDP hit | PD hit |
|---|---|---|---:|---:|---:|---:|---:|
| 4 KiB | 36 / 12 | PT | 2 cycles | 4 | 3 | 2 | 1 |
| 2 MiB | 27 / 21 | PD | 1 cycle | 3 | 2 | 1 | — |

### Ordinary cache configuration in the reference campaign

The Golden Cove parameter file configures a 32 KiB eight-way L1I, a 48 KiB twelve-way L1D with a four-cycle access, a 2 MiB sixteen-way L2, and a 3 MiB twelve-way LLC per core. Lines are 64 bytes. The campaign uses the victim-filled LLC policy. A walker read served by DRAM fills L2 and L1D, and an L2 eviction can populate the LLC. DRAM timing comes from two-channel DDR5 in Ramulator 2. Other Scarab configurations can give the same sequence of PTE reads a different service time. [Golden Cove cache and memory parameters](../src/PARAMS.golden_cove)

### Adjacent-page validation

The deterministic 4 KiB test starts with cold translation structures and uses timed walks. Each row continues from the state left by the preceding row. [Test sequence and assertions](../src/test/tlb_model_test.cc)

| Demand access | Expected behavior | Additional logical PTE reads |
|---|---|---:|
| Load `0x400000` | Cold DTLB, STLB and PWCs. Read one PTE at each of four levels. | 4 |
| Load `0x400008` | The address has a different byte offset in the same page. The DTLB supplies its translation. | 0 |
| Load `0x401000` | The next 4 KiB page shares all three upper indices. The deepest PWC supplies the leaf-table base. The two leaf entries occupy adjacent eight-byte slots in the same cache line, so the leaf read hits L1D. | 1 |
| Fetch `0x400000` | The ITLB is cold for this page. The unified STLB already has the translation installed by the first load. | 0 |

The test checks five cumulative PTE reads and one PTE L1D hit after the third access, then an instruction-side STLB hit and two cumulative walk starts after the fourth. The PWC explains the three skipped levels. The resident physical line explains the service time of the remaining read.

The 2 MiB test checks three reads for a cold fetch and an ITLB hit near the end of that page. An eight-byte load straddling the next 2 MiB boundary hits the STLB for its first page. A PDP hit leaves one PD entry to read for its second page. The test also checks warmup, frame alignment, invalidation through a different offset and remapping.

An independent 700-reference LRU oracle checked per-source hits and walk counts. A controlled Pin and memtrace program produced 131 walks and 137 PTE reads in each frontend. A small-cache integration run recorded 70 L1D displacements of application data by PTE fills and 75 in the opposite direction. Native Broadwell page-capacity sweeps provided a qualitative comparison for the capacity transitions. Cycle-level accuracy on Golden Cove would require calibration on that processor.

## Measurements and tests

`memory.stat.0.csv` contains translation events split by fetch, load and store. Use the measured instruction denominator for MPKI. `TLB_WALK_START` and `TLB_WALK_COMPLETE` can differ at an instruction cutoff. `TLB_PTW_READ` counts logical PTE reads including line merges. `TLB_PTW_BYTES` counts bytes returned from below L1D. `TLB_PTW_DRAM` counts completed lower-level PTE fills served from memory. `TLB_PTW_EVICTS_DATA` and `TLB_DATA_EVICTS_PTW` count physical L1D displacements. The optional `--tlb_shadow_l1d 1` tracks an LRU L1D without PTE allocations to diagnose later demand misses. The shadow receives the observed allocation stream and does not rerun the pipeline. `TLB_FETCH_L1_HIT` includes hits on mapped speculative fetches. Native PMU events and simulated lookup counts use different attribution rules.

### Translation stalls

Scarab samples each condition once per core cycle. Divide by `NODE_CYCLE` for the fraction of measured cycles. These stalls can overlap progress elsewhere in the pipeline. Estimating the runtime saved by eliminating translation requires a separate comparison with ideal translation. [Fetch](../src/icache_stage.c) · [Retirement](../src/node_stage.c) · [Cycle accounting](../src/memory/tlb.cc)

| Counter | Condition |
|---|---|
| `TLB_ITLB_STALL_CYCLES` | The on-path fetch target at the head of the queue has reached its normal lookup time, both fetch outputs are empty, and translation of a demand page is still pending. Waiting only on a speculative suffix is excluded. |
| `TLB_LOAD_RETIRE_STALL_CYCLES`, `TLB_STORE_RETIRE_STALL_CYCLES` | Nothing retires, and an on-path load or store at the head of the reorder buffer still awaits translation after a poll that cycle. This excludes operations with a pending recovery or redirect, cycles without a poll and cache-line service after translation. |
| `TLB_STALL_OVERLAP_CYCLES` | Fetch and retirement both meet their stall conditions in the same cycle. |
| `TLB_STALL_ANY_CYCLES` | The union of the three stall conditions, equal to fetch + load + store − overlap. Only one operation can head the reorder buffer. |

The broader `TLB_IFETCH_BLOCKED` counts unsuccessful fetch translation polls even during the normal lookup latency. `TLB_DATA_BLOCKED` counts cycles with a nonempty translation wait queue, including operations that can wait while older instructions retire.

### Page-walk activity

Each walk is attributed to its first requester (`FETCH`, `LOAD` or `STORE`), including speculative requests to mapped pages. Later merges retain that attribution. `TLB_WALK_COMPLETE_*` counts completed walks. `TLB_WALK_SERVICE_*` sums their elapsed cycles from walker admission to completion, excluding time queued for a slot. Divide service by completions for mean walk latency when the count is nonzero.

`TLB_WALK_ACTIVE_*` counts cycles with at least one occupied walker for that requester type. `TLB_WALK_PENDING_*` sums occupied slots each cycle. Two concurrent load walks contribute one active cycle and two pending cycles. Different types can be active together. These samples include the admission cycle and exclude the completion cycle. The aggregate `TLB_WALK_ACTIVE_CYCLES` and `TLB_WALK_PENDING_CYCLES` sample **before** new admissions. [Counter definitions](../src/memory/memory.stat.def)

### Running the tests

From the checkout, after building an optimized or Debug CMake Makefiles configuration, use

```sh
python3 src/test/run_tlb_model_test.py /path/to/build
python3 src/test/check_tlb_legacy.py /path/to/original/run /path/to/disabled/run
```

The exact-timing harness links the simulator's MMU and cache replacement code and substitutes a deterministic PTE memory adapter. The integrated tests use the real cache and Ramulator path. `src/test/tlb_frontends.s` runs as a static, freestanding Pin and DynamoRIO fixture. `src/test/tlb_pages.c` and `src/test/run_tlb_calibration.py` provide instruction-page rings, dependent data-page chases and mixed capacity sweeps. The calibration runner accepts `capture`, `simulate` and `native`. Supply the same compiled binary, iteration count and output directory to all three.

EIP predicts virtual instruction lines and tracks their issue, fills and evictions by physical cache line. Core-sharded traces containing multiple processes exercise this distinction even when both processes use the same virtual addresses.

To test FDIP, D-JOLT, FNL+MMA and EIP separately, run
`python3 src/test/check_tlb_iprefetch.py /path/to/scarab /path/to/two-pid-trace.zip`.
Supply a core-sharded memtrace that interleaves processes on overlapping virtual pages and exercises instruction-cache hits and fills.

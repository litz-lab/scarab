## What this PR does

This PR adds a two-level TLB and a page-table walker to Scarab’s memtrace and Pin execution-driven frontends. Enable `--tlb_mode timed_walk` to measure how long instruction fetches, loads, and stores wait for translation and how page-table reads affect the data caches. The default is `--tlb_mode perfect`.

## Reference specifications

| Component | Configuration |
|---|---|
| Address space | 48-bit virtual addresses, 4 KiB pages, four page-table levels |
| L1 TLBs | 128-entry ITLB and 64-entry DTLB, both four-way with a one-cycle lookup |
| Second-level TLB (STLB) | 1,024 entries per core, eight-way, shared by instruction and data requests. Eight-cycle lookup, one lookup per cycle |
| Page-walk caches | Three fully associative LRU caches with 4, 8, and 16 entries. Parallel probes take two cycles |
| Walkers | Four per core, with up to one new walk per cycle |

Each TLB uses LRU replacement by default, and its policy can be configured independently. Scarab also supports fixed page-walk latency (`--tlb_mode fixed_walk`). When a request misses both TLB levels, it waits for a walker. The walker then spends a fixed number of cycles on the translation (150 by default, configurable with `--tlb_fixed_walk_cycles`) and fills the TLBs. TLB lookups and time spent waiting for a walker add to this delay. The `timed_walk` mode used for the suite results below instead determines walk latency from page-walk cache probes and the PTE reads that remain. [Configuration options](https://github.com/litz-lab/scarab/blob/8c1e51b2a1d9626ead4df1adc9df5f1147cbfa32/docs/tlb.md#reference-configuration)

## Design

Before the frontend can deliver instructions from a fetch target, it needs the translation for each instruction page that target covers. If a translation is still pending, the target waits in the fetch queue, even when the micro-op cache already has the decoded instructions. Loads and stores consult the data TLB after the core has computed the operand’s virtual address. On a hit, a single-page access can overlap translation with the L1 data-cache lookup. On a miss, the operation waits for the translation before it resumes in the data-cache stage. [Implementation guide](https://github.com/litz-lab/scarab/blob/8c1e51b2a1d9626ead4df1adc9df5f1147cbfa32/docs/tlb.md#addresses-and-timing)

**Address mapping.** The campaign memtraces provide virtual addresses. Scarab builds a sparse four-level page table as the program first accesses each page. For an ordinary single-process run on core 0, it uses **identity mapping** for application pages. Virtual page number `0x400`, for example, maps to physical frame number `0x400`, with the byte offset preserved. The page tables themselves occupy a separate simulated physical region. Sniper uses the recorded physical address when one is available. Otherwise, with address randomization off by default, it keeps the low 48 virtual address bits and adds an application or core tag above them. For an ordinary user address with a zero tag, this also gives an identity mapping. [Scarab mapping](https://github.com/litz-lab/scarab/blob/ace9fbd7488a1e37505b3baec1ff61fc16610fa5/PR-description.md#address-mapping) · [Sniper translation code](https://github.com/snipersim/snipersim/blob/7500506e593f316f751d52008679a0eefec534d7/common/trace_frontend/trace_thread.cc#L241-L287) · [Sniper default](https://github.com/snipersim/snipersim/blob/7500506e593f316f751d52008679a0eefec534d7/config/base.cfg#L549)

## Data

[Download workload results (CSV, 13 MB)](https://raw.githubusercontent.com/litz-lab/scarab/608b81fb3fbb2ce6a7446fe9c0e16dbe28137062/weighted-by-workload.csv) · [Download suite averages (CSV)](https://raw.githubusercontent.com/litz-lab/scarab/608b81fb3fbb2ce6a7446fe9c0e16dbe28137062/suite-averages.csv)

### Workload averages by suite

The Golden Cove memtrace campaign compared legacy and timed translation on **8,162 paired windows across 4,344 workloads**, using campaign base `28faed3`. For each workload, both modes use the same valid windows. We renormalized their SimPoint weights over those windows and computed workload IPC from weighted cycles per instruction.

| Suite | Workloads | IPC, legacy → timed | IPC change | ITLB miss % / MPKI | DTLB miss % / MPKI | STLB miss % / MPKI | Walks / 1k inst. |
|---|---:|---:|---:|---:|---:|---:|---:|
| SPECint 2017 | 20 | 2.282 → 2.209 | -4.5% | 0.06% / 0.16 | 3.02% / 12.24 | 18.97% / 1.05 | 1.05 |
| SPECfp 2017 | 16 | 1.873 → 1.838 | -2.2% | &lt;0.01% / &lt;0.01 | 2.33% / 12.04 | 32.17% / 0.45 | 0.45 |
| Datacenter | 7 | 1.558 → 1.431 | -9.4% | 5.10% / 20.50 | 2.45% / 12.54 | 34.28% / 5.92 | 5.92 |
| Google | 12 | 1.837 → 1.558 | -16.7% | 0.46% / 0.81 | 5.80% / 21.07 | 28.00% / 2.19 | 2.19 |
| Geekbench | 13 | 1.940 → 1.891 | -3.0% | 0.11% / 0.26 | 2.19% / 7.79 | 11.02% / 0.46 | 0.46 |
| AgentCPU | 4,246 | 1.494 → 1.407 | -9.8% | 0.63% / 3.39 | 1.39% / 5.50 | 41.85% / 1.70 | 1.70 |
| GAP | 30 | 0.671 → 0.620 | -12.0% | &lt;0.01% / &lt;0.01 | 14.05% / 44.95 | 68.60% / 30.67 | 30.67 |

Each workload counts once in its suite. The two IPC values are arithmetic means, and the percentage change comes from the geometric mean of the workload timed/legacy IPC ratios. Each TLB column shows the local miss rate (misses per lookup at that TLB) and MPKI (misses per 1,000 measured instructions) in timed mode. The last column counts completed walks per 1,000 measured instructions. AgentCPU entries represent individual process workloads.

The IPC comparison also includes differences in physical placement and cache-prefetch behavior. The detailed results show where PTE reads were served and how application demand misses changed at L1D, L2 and LLC. [Walk latency and PTE reads](https://github.com/litz-lab/scarab/blob/ace9fbd7488a1e37505b3baec1ff61fc16610fa5/PR-description.md#workload-averages-by-suite) · [Data-cache comparisons](https://github.com/litz-lab/scarab/blob/ace9fbd7488a1e37505b3baec1ff61fc16610fa5/PR-description.md#ordinary-cache-misses-and-page-table-traffic)

## Implementation details

| Event | How Scarab handles it |
|---|---|
| An instruction or data request hits in its L1 TLB | Scarab looks up the address-space ID and virtual page number in the ITLB for a fetch or the DTLB for a load or store. A hit updates that TLB’s replacement state. Scarab checks the cached permissions and combines the physical frame with the original 12-bit page offset. |
| An L1 TLB misses | If this core is already translating the same page for the same address space, the request joins that translation. A fetch and a load can therefore share one STLB lookup and, if needed, one walk. A new translation needs a free miss slot and waits its turn for the STLB port. |
| The shared STLB resolves the lookup | On a hit, the STLB updates its replacement state and copies the translation into each L1 TLB that requested it. For example, a load alone fills the DTLB, while a fetch and load that joined the same request fill both L1s. On a miss, the request enters the queue for a walker. |
| A walker checks the page-walk caches | Each cache uses the address-space ID and a virtual page prefix (the upper 9, 18 or 27 bits). The deepest matching prefix supplies the physical base of the next page table. A shallow, middle or deep hit leaves three, two or one page-table entries (PTEs) to read. If all three caches miss, the walker starts at the root and reads all four entries in order. |
| A walker needs a PTE | The walker uses the table base and the index for that level to locate the eight-byte PTE. It requests the containing 64-byte line through L1D, including for instruction translations. A busy cache port or full request queue causes a retry. A miss proceeds down the ordinary cache hierarchy. In this configuration, a DRAM return fills L2 and L1D, and a later L2 eviction can populate the LLC. |
| Two walkers need the same PTE line | Different virtual pages can have entries on the same physical cache line. If a read of that line is already outstanding on this core, the second walker can share the request. When the line returns, each walker reads its own entry from the functional page table. The counters record two logical reads even when one line request serves both. |
| A PTE returns | An intermediate PTE gives the walker the child table’s physical base. The walker caches that base under the corresponding virtual prefix and uses it for the next read. A leaf PTE gives the final application frame and permissions. The completed walk installs that translation in the STLB and in each participating L1 TLB. |
| A TLB entry is evicted | Each TLB chooses its own replacement victim. The STLB is non-victim, so an L1 eviction simply discards that local copy. An STLB eviction also leaves any existing L1 copies usable. The mapping stays in the page table and a later walk can recover it. |

**Two neighboring pages**

The test issues three loads in sequence with 4 KiB pages. The TLBs and page-walk caches start empty.

| Load address | What the lookup finds | Additional PTE reads |
|---|---|---:|
| `0x400000` | The DTLB, STLB and page-walk caches all miss. The walker reads one entry at each of the four levels and fills the translation for this page. | 4 |
| `0x400008` | This address is eight bytes farther into the same page. The DTLB already holds the finished translation. | 0 |
| `0x401000` | This is the next page, so it needs its own translation. The page-walk cache remembers the base of the leaf table from the first walk, which lets the walker skip the three upper levels. It still reads this page’s leaf PTE. That read hits L1D because the first walk fetched the 64-byte line containing both eight-byte leaf entries. | 1 |

The page-walk cache determines **which entries the walker still has to read**. The data caches determine **where those remaining reads are served**. [Walker implementation](https://github.com/litz-lab/scarab/blob/8c1e51b2a1d9626ead4df1adc9df5f1147cbfa32/src/memory/tlb.cc) · [Radix page table](https://github.com/litz-lab/scarab/blob/8c1e51b2a1d9626ead4df1adc9df5f1147cbfa32/src/memory/page_table.cc) · [Test assertions](https://github.com/litz-lab/scarab/blob/8c1e51b2a1d9626ead4df1adc9df5f1147cbfa32/src/test/tlb_model_test.cc#L84-L93)

## What this PR does

This PR adds a two-level TLB and a page-table walker for instruction fetches, loads, and stores in Scarab’s memtrace and Pin frontends. Three modes control how Scarab times translation.

- `--tlb_mode perfect` (default) uses Scarab’s legacy path.
- `--tlb_mode fixed_walk --tlb_fixed_walk_cycles 150` uses a **fixed page-walk latency**. After a miss in both TLB levels, a walker spends 150 cycles on the walk by default. TLB lookups and any wait for a free walker add to that delay. The walk bypasses the page-walk caches and generates no timed page-table reads.
- `--tlb_mode timed_walk` uses the page-walk caches and sends the remaining page-table entry (PTE) reads through the data caches and memory. The suite results below use this mode.

## Reference specifications

| Component | Configuration |
|---|---|
| Address space | 48-bit virtual addresses, 4 KiB pages, four page-table levels |
| L1 TLBs | 128-entry instruction TLB (ITLB) and 64-entry data TLB (DTLB), both four-way with a one-cycle lookup |
| Shared second-level TLB (STLB) | 1,024 entries per core, eight-way, eight-cycle lookup, one lookup per cycle |
| Page-walk caches | Three fully associative LRU caches of 4, 8, and 16 entries, probed in parallel in two cycles |
| Walkers | Four per core, with one new walk admitted per cycle |

Each TLB’s replacement policy is configurable and defaults to LRU. [Configuration options](https://github.com/litz-lab/scarab/blob/8c1e51b2a1d9626ead4df1adc9df5f1147cbfa32/docs/tlb.md#reference-configuration)

## Design

The frontend waits for a fetch target’s instruction pages to be translated before delivering its instructions, even on a micro-op cache hit. Loads and stores look up the operand page after address generation. A single-page DTLB hit can overlap the L1D lookup. On a miss, the operation waits for translation. [Implementation guide](https://github.com/litz-lab/scarab/blob/8c1e51b2a1d9626ead4df1adc9df5f1147cbfa32/docs/tlb.md#addresses-and-timing)

Scarab builds a sparse radix page table on demand and keeps page-table frames in a separate physical region. A single process on core 0 uses **identity mapping** for application pages. When two processes in a core-sharded memtrace load `0x400008` on the same core, legacy mode probes the same L1D line for both because it tags the trace address with the simulated core ID. With the TLB enabled, each process has its own address-space ID (ASID), page-table root, and private frames. The two loads reach different physical lines, both at byte offset 8. Threads with the same PID in that shard share their mapping. Sniper’s trace frontend also preserves an ordinary 48-bit user address when there is no recorded physical mapping, the application or core tag is zero, and address randomization is off (its default). [Scarab mapping](https://github.com/litz-lab/scarab/blob/ace9fbd7488a1e37505b3baec1ff61fc16610fa5/PR-description.md#address-mapping) · [Sniper translation code](https://github.com/snipersim/snipersim/blob/7500506e593f316f751d52008679a0eefec534d7/common/trace_frontend/trace_thread.cc#L241-L287) · [Sniper default](https://github.com/snipersim/snipersim/blob/7500506e593f316f751d52008679a0eefec534d7/config/base.cfg#L549)

## Data

[Download workload results (CSV, 13 MB)](https://raw.githubusercontent.com/litz-lab/scarab/608b81fb3fbb2ce6a7446fe9c0e16dbe28137062/weighted-by-workload.csv) · [Download suite averages (CSV)](https://raw.githubusercontent.com/litz-lab/scarab/c5a2ad4a5703d8c2e449f7d105165cef3f04b9b0/suite-averages.csv)

### Workload averages by suite

The Golden Cove memtrace campaign compared `perfect` and `timed_walk` on **8,162 paired windows across 4,344 workloads** (campaign base `28faed3`). Both modes exclude the same 410 AgentCPU Rust-tool windows that failed validation. For each workload, we renormalized the SimPoint weights over the retained windows and calculated IPC from weighted cycles per instruction.

| Suite | Workloads | IPC, legacy → timed | IPC change | Δ core cycles / 1k inst. | ITLB miss % / MPKI | DTLB miss % / MPKI | STLB miss % / MPKI | Walks / 1k inst. | Cycles / walk |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| SPECint 2017 | 20 | 2.282 → 2.209 | -4.5% | +34.5 | 0.06% / 0.16 | 3.02% / 12.24 | 18.97% / 1.05 | 1.05 | 37.3 |
| SPECfp 2017 | 16 | 1.873 → 1.838 | -2.2% | +15.4 | &lt;0.01% / &lt;0.01 | 2.33% / 12.04 | 32.17% / 0.45 | 0.45 | 46.8 |
| Datacenter | 7 | 1.558 → 1.431 | -9.4% | +257.4 | 5.10% / 20.50 | 2.45% / 12.54 | 34.28% / 5.92 | 5.92 | 27.6 |
| Google | 12 | 1.837 → 1.558 | -16.7% | +124.3 | 0.46% / 0.81 | 5.80% / 21.07 | 28.00% / 2.19 | 2.19 | 80.2 |
| Geekbench | 13 | 1.940 → 1.891 | -3.0% | +19.4 | 0.11% / 0.26 | 2.19% / 7.79 | 11.02% / 0.46 | 0.46 | 48.0 |
| AgentCPU | 4,246 | 1.494 → 1.407 | -9.8% | +270.6 | 0.63% / 3.39 | 1.39% / 5.50 | 41.85% / 1.70 | 1.70 | 71.0 |
| GAP | 30 | 0.671 → 0.620 | -12.0% | +394.0 | &lt;0.01% / &lt;0.01 | 14.05% / 44.95 | 68.60% / 30.67 | 30.67 | 54.7 |

Suite IPCs are arithmetic means. IPC change uses the geometric mean of the workload timed/legacy ratios. **Δ core cycles / 1k inst.** is the mean of `1,000 × (timed CPI − legacy CPI)` across paired workloads. It includes changes in physical placement and cache-prefetch behavior. **Cycles / walk** measures walker service time, which can overlap useful execution. Isolating the execution cost of translation requires a matched ideal-translation run. The TLB columns give local miss rate and misses per 1,000 instructions (MPKI). AgentCPU’s −9.8% summarizes IPC across 4,246 separately replayed traces. A single agent task can contribute many of them, including shell invocations and compiler threads. [Core cycles and page-walk time](https://github.com/litz-lab/scarab/blob/c5a2ad4a5703d8c2e449f7d105165cef3f04b9b0/PR-description.md#core-cycles-and-page-walk-time) · [Data-cache comparisons](https://github.com/litz-lab/scarab/blob/ace9fbd7488a1e37505b3baec1ff61fc16610fa5/PR-description.md#ordinary-cache-misses-and-page-table-traffic)

## Implementation details

| Event | What happens |
|---|---|
| L1 TLB hit | The ITLB or DTLB checks permissions, updates replacement state, and combines the cached frame with the page offset. |
| L1 TLB miss | Same-core requests for the same address space and virtual page can share an outstanding translation, including across instruction and data accesses. A new miss needs a free slot and the STLB lookup port. |
| STLB lookup | A hit updates the STLB’s replacement state and fills each L1 TLB that joined the request. A miss queues a walk. The STLB is non-victim. Each TLB evicts its own copy independently, and the page-table mapping persists. |
| Page-walk cache lookup | The walker checks the upper 9, 18, and 27 bits of the virtual page number for that address space. The deepest match supplies the next table’s base. A shallow, middle, or deep hit leaves three, two, or one PTE reads. A full miss requires four. |
| PTE read | The walker requests the 64-byte line containing the eight-byte PTE through L1D, retrying if a port or queue is busy. Same-core walkers can share a request for the same physical line. Each still counts its own logical PTE read. |
| PTE return | An intermediate entry supplies the child table’s base, which the walker caches under its virtual prefix. A leaf fills the STLB and participating L1 TLBs. In the reference configuration, a line served by DRAM fills L2 and L1D and can displace application data. An L2 eviction can populate the LLC. |

**Adjacent-page test.** Starting cold, a load at `0x400000` reads four PTEs. A load at `0x400008` stays on the same page and hits the DTLB, so it reads none. The next page, `0x401000`, needs its own leaf PTE. The page-walk cache remembers the leaf table’s base, skipping three reads. L1D serves the one remaining read because both leaf entries share the line fetched by the first walk. [Walker implementation](https://github.com/litz-lab/scarab/blob/8c1e51b2a1d9626ead4df1adc9df5f1147cbfa32/src/memory/tlb.cc) · [Radix page table](https://github.com/litz-lab/scarab/blob/8c1e51b2a1d9626ead4df1adc9df5f1147cbfa32/src/memory/page_table.cc) · [Test assertions](https://github.com/litz-lab/scarab/blob/8c1e51b2a1d9626ead4df1adc9df5f1147cbfa32/src/test/tlb_model_test.cc#L84-L93)

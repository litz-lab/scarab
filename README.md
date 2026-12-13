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

TLB replacement defaults to LRU and is configurable per level. The `fixed_walk` control charges 150 cycles after walker allocation. [Configuration options](https://github.com/litz-lab/scarab/blob/8c1e51b2a1d9626ead4df1adc9df5f1147cbfa32/docs/tlb.md#reference-configuration)

## Design

The ITLB gates instruction delivery. Loads and stores consult the DTLB after address generation. A sparse radix tree supplies mappings and permissions on first observed demand. The walker issues physical reads through L1D to time each page-table access. Single-process runs on core 0 use identity application frames, with a separate physical region for page tables. [Implementation guide](https://github.com/litz-lab/scarab/blob/8c1e51b2a1d9626ead4df1adc9df5f1147cbfa32/docs/tlb.md) · [Address mapping](https://github.com/litz-lab/scarab/blob/ace9fbd7488a1e37505b3baec1ff61fc16610fa5/PR-description.md#address-mapping) · [Sniper’s trace-replay mapping](https://github.com/snipersim/snipersim/blob/main/common/trace_frontend/trace_thread.cc#L225-L269)

## Data

[Download workload results (CSV, 13 MB)](https://raw.githubusercontent.com/litz-lab/scarab/608b81fb3fbb2ce6a7446fe9c0e16dbe28137062/weighted-by-workload.csv) · [Download suite averages (CSV)](https://raw.githubusercontent.com/litz-lab/scarab/608b81fb3fbb2ce6a7446fe9c0e16dbe28137062/suite-averages.csv)

The Golden Cove memtrace campaign compared legacy and timed translation on **8,162 paired windows across 4,344 workloads**, using campaign base `28faed3`. Each workload uses the same valid windows in both modes, with SimPoint weights renormalized over those windows. The IPC difference also reflects address placement and cache-prefetch behavior.

GAP averaged 30.67 completed walks per 1,000 instructions, compared with 1.70 for AgentCPU. The tables give miss rates and MPKI for all three TLBs and before/after values for L1D, L2, and LLC. [TLB and walk results](https://github.com/litz-lab/scarab/blob/ace9fbd7488a1e37505b3baec1ff61fc16610fa5/PR-description.md#workload-averages-by-suite) · [Data-cache comparisons](https://github.com/litz-lab/scarab/blob/ace9fbd7488a1e37505b3baec1ff61fc16610fa5/PR-description.md#ordinary-cache-misses-and-page-table-traffic)

<details>
<summary>IPC and completed page walks by suite</summary>

| Suite | Workloads | Legacy IPC | Timed IPC | IPC change | Walks / 1,000 instructions |
|---|---:|---:|---:|---:|---:|
| SPECint 2017 | 20 | 2.282 | 2.209 | -4.5% | 1.05 |
| SPECfp 2017 | 16 | 1.873 | 1.838 | -2.2% | 0.45 |
| Datacenter | 7 | 1.558 | 1.431 | -9.4% | 5.92 |
| Google | 12 | 1.837 | 1.558 | -16.7% | 2.19 |
| Geekbench | 13 | 1.940 | 1.891 | -3.0% | 0.46 |
| AgentCPU | 4,246 | 1.494 | 1.407 | -9.8% | 1.70 |
| GAP | 30 | 0.671 | 0.620 | -12.0% | 30.67 |

Suite IPCs are arithmetic means. IPC change uses the geometric mean of workload timed/legacy IPC ratios. Each measured workload counts once. AgentCPU measures individual process workloads.

</details>

## Implementation details

| Event | Lookup and update |
|---|---|
| L1 TLB hit | Look up the address-space ID and virtual page number, update replacement state, check permissions, and combine the cached frame with the 12-bit page offset. |
| L1 TLB miss | Join an outstanding translation for the same address space and page on this core, or allocate a miss record for an STLB lookup. A fetch and a load can share the same translation. Full miss slots cause a retry. |
| STLB hit or miss | A hit updates STLB replacement state and fills each L1 side that joined. A miss queues a walk. The STLB is non-victim. Evicting from either level removes only that copy. The radix-tree mapping persists. |
| Page-walk cache probe | Probe the upper 9, 18, and 27 bits of the virtual page number for this address space. The deepest hit supplies the next table’s physical base. A full miss leaves four dependent page-table entry (PTE) reads. Shallow, middle, and deep hits leave three, two, and one. |
| PTE read and line merge | Read the 64-byte physical line containing the eight-byte PTE through L1D, even for instruction walks. Same-core walkers can share an outstanding request for the same line. An L1D miss goes to L2, LLC, or DRAM. In this configuration, a DRAM return fills L2 and L1D. An L2 eviction can populate the LLC. |
| PTE return and fill | An intermediate PTE supplies the child table’s base and installs its prefix in the corresponding page-walk cache. A leaf fills the STLB and each participating L1 TLB. |

The adjacent-page test checks the difference between a prefix hit and a data-cache hit. A cold load reads four PTEs. A repeat on the same page hits the DTLB. On the next page, the deepest prefix hit leaves one leaf PTE to read, and that read hits L1D because the adjacent entries share a line. [Walker implementation](https://github.com/litz-lab/scarab/blob/8c1e51b2a1d9626ead4df1adc9df5f1147cbfa32/src/memory/tlb.cc) · [Radix page table](https://github.com/litz-lab/scarab/blob/8c1e51b2a1d9626ead4df1adc9df5f1147cbfa32/src/memory/page_table.cc) · [Test and expected results](https://github.com/litz-lab/scarab/blob/8c1e51b2a1d9626ead4df1adc9df5f1147cbfa32/docs/tlb.md#adjacent-page-validation)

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

Each TLB’s replacement policy is configurable and defaults to LRU. [Configuration options](https://github.com/litz-lab/scarab/blob/496919e05650fbdfb8003d6bd0ddc24dc9ffa60d/docs/tlb.md#reference-configuration)

## Design

The frontend waits for a fetch target’s instruction pages to be translated before delivering its instructions, even on a micro-op cache hit. Loads and stores look up the operand page after address generation. A single-page DTLB hit can overlap the L1D lookup. On a miss, the operation waits for translation. [Implementation guide](https://github.com/litz-lab/scarab/blob/496919e05650fbdfb8003d6bd0ddc24dc9ffa60d/docs/tlb.md#addresses-and-timing)

Scarab builds a sparse radix page table on demand. It allocates the nodes needed for each virtual page and reuses them for neighboring pages. The tree retains a mapping when a TLB or PWC evicts an entry. Each node holds 512 eight-byte entries in a separate physical region. A single process on core 0 uses **identity mapping** for application pages. When two processes in a core-sharded memtrace load `0x400008` on the same core, legacy mode probes the same L1D line for both because it tags the trace address with the simulated core ID. With the TLB enabled, each process has its own address-space ID (ASID), page-table root, and private frames. The two loads reach different physical lines, both at byte offset 8. Threads with the same PID in that shard share their mapping. Sniper’s trace frontend also preserves an ordinary 48-bit user address when there is no recorded physical mapping, the application or core tag is zero, and address randomization is off (its default). [Scarab mapping](https://github.com/litz-lab/scarab/blob/17ddcf6d6865a0c1b74adb243c5a85a52cab0bd6/PR-description.md#address-mapping) · [Sniper translation code](https://github.com/snipersim/snipersim/blob/7500506e593f316f751d52008679a0eefec534d7/common/trace_frontend/trace_thread.cc#L241-L287) · [Sniper default](https://github.com/snipersim/snipersim/blob/7500506e593f316f751d52008679a0eefec534d7/config/base.cfg#L549)

## Data

[Download workload results (CSV)](https://raw.githubusercontent.com/litz-lab/scarab/17ddcf6d6865a0c1b74adb243c5a85a52cab0bd6/weighted-by-workload.csv) · [Download suite averages (CSV)](https://raw.githubusercontent.com/litz-lab/scarab/17ddcf6d6865a0c1b74adb243c5a85a52cab0bd6/suite-averages.csv)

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

Suite IPCs are arithmetic means. IPC change uses the geometric mean of the workload timed/legacy ratios. **Δ core cycles / 1k inst.** is the mean of `1,000 × (timed CPI − legacy CPI)` across paired workloads. It includes changes in physical placement and cache-prefetch behavior. **Cycles / walk** measures walker service time, which can overlap useful execution. Isolating the execution cost of translation requires a matched ideal-translation run. The TLB columns give local miss rate and misses per 1,000 instructions (MPKI). AgentCPU’s −9.8% summarizes IPC across 4,246 separately replayed traces. A single agent task can contribute many of them, including shell invocations and compiler threads. [Core cycles and page-walk time](https://github.com/litz-lab/scarab/blob/17ddcf6d6865a0c1b74adb243c5a85a52cab0bd6/PR-description.md#core-cycles-and-page-walk-time)

<details>
<summary>Measured TLB miss and walk counts across all paired timed windows</summary>

| Suite | ITLB misses | DTLB misses | STLB misses | Completed walks |
| --- | ---: | ---: | ---: | ---: |
| SPECint 2017 | 535,492 | 23,158,506 | 1,675,183 | 1,675,200 |
| SPECfp 2017 | 12,764 | 13,880,209 | 810,977 | 810,997 |
| Datacenter | 4,915,438 | 8,855,423 | 1,872,573 | 1,872,579 |
| Google | 970,968 | 25,106,242 | 2,620,471 | 2,620,490 |
| Geekbench | 529,052 | 21,203,943 | 1,346,621 | 1,346,640 |
| AgentCPU | 45,294,299 | 455,019,041 | 16,642,946 | 16,643,255 |
| GAP | 1,045 | 76,062,746 | 48,422,188 | 48,422,299 |

These totals sum events in the simulated windows. The main table reports SimPoint-weighted workload rates. An STLB lookup and its walk completion can fall in different measurement windows.

</details>

### Page-walk-cache outcomes

For a 4 KiB page, the walker follows the **level-4 page map (PML4, the root) → page-directory-pointer table (PDPT, labeled PDP below) → page directory (PD) → page table (PT)**. The leaf page-table entry (PTE) supplies the physical frame. A PDP hit supplies the address of the page directory, leaving two entries to read. A PD hit supplies the address of the page table, leaving only the leaf PTE. [Intel’s four-level paging diagram](https://cdrdv2-public.intel.com/825758/253668-sdm-vol-3a.pdf#page=122)

| Suite | Root hit % | PDP hit % | PD hit % | Full miss % | PTE reads / walk | Reads skipped (%) |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| SPECint 2017 | 0.00 | 27.82 | 72.18 | 0.00 | 1.28 | 68.0 |
| SPECfp 2017 | &lt;0.01 | 8.25 | 91.75 | 0.00 | 1.08 | 72.9 |
| Datacenter | &lt;0.01 | 14.37 | 85.63 | &lt;0.01 | 1.14 | 71.4 |
| Google | 5.94 | 54.34 | 39.51 | 0.22 | 1.67 | 58.3 |
| Geekbench | 0.01 | 5.86 | 94.13 | 0.00 | 1.06 | 73.5 |
| AgentCPU | 0.24 | 11.10 | 88.37 | 0.29 | 1.12 | 71.9 |
| GAP | 1.46 | 39.07 | 59.47 | 0.00 | 1.42 | 64.5 |

Each timed probe contributes to one outcome according to its deepest match. A root, PDP, or PD hit skips one, two, or three of four dependent PTE reads. **Reads skipped** divides those savings by four per probe. **PTE reads / walk** counts logical reads issued per completed walk. Issue and completion can straddle a measurement boundary. The reference PWCs skipped 58.3% of the four reads on Google and 71.9% on AgentCPU.

Each per-core page-walk cache holds child-table pointers keyed by ASID and virtual prefix. One root, PDP, or PD entry covers a 512 GiB, 1 GiB, or 2 MiB region, respectively. The 16 PD entries can point into 16 regions spanning 32 MiB (8,192 possible 4 KiB pages). A PD hit still needs the page’s own leaf PTE. Regions at different depths can overlap. [Allocation, reach and eviction test](https://github.com/litz-lab/scarab/blob/ef91a3e946a355de46e5396c611eb7dcd6e28dce/PR-description.md#page-table-allocation-and-prefix-coverage)

### Instruction and data cache misses

On-path demand MPKI, legacy → timed. L1I counts instruction fetches. L1D, MLC and LLC count application data accesses. Walker traffic appears below.

| Suite | L1I | L1D | MLC (L2) | LLC |
| --- | ---: | ---: | ---: | ---: |
| SPECint 2017 | 0.49 → 0.44 | 25.87 → 26.25 | 3.97 → 4.00 | 1.47 → 1.48 |
| SPECfp 2017 | 0.04 → 0.04 | 91.10 → 91.79 | 16.04 → 16.06 | 2.01 → 2.04 |
| Datacenter | 20.04 → 18.30 | 122.93 → 124.18 | 8.11 → 7.43 | 3.25 → 2.99 |
| Google | 0.62 → 1.02 | 49.25 → 50.13 | 8.33 → 8.40 | 5.31 → 5.38 |
| Geekbench | 0.28 → 0.24 | 36.75 → 37.12 | 3.15 → 3.15 | 0.99 → 1.04 |
| AgentCPU | 3.58 → 4.03 | 44.52 → 44.35 | 7.81 → 7.72 | 4.89 → 4.86 |
| GAP | &lt;0.01 → &lt;0.01 | 117.15 → 116.41 | 40.75 → 41.19 | 32.55 → 32.97 |

<details>
<summary>Local cache miss rates (%) and page-table traffic</summary>

| Suite | L1I | L1D | MLC (L2) | LLC |
| --- | ---: | ---: | ---: | ---: |
| SPECint 2017 | 1.68 → 1.52 | 6.30 → 6.39 | 38.78 → 38.39 | 61.19 → 61.11 |
| SPECfp 2017 | 0.44 → 0.49 | 17.85 → 17.98 | 48.00 → 48.07 | 22.36 → 22.60 |
| Datacenter | 17.39 → 15.66 | 17.04 → 17.35 | 24.13 → 22.63 | 49.75 → 49.90 |
| Google | 2.55 → 4.06 | 13.68 → 13.95 | 53.24 → 52.37 | 62.91 → 62.91 |
| Geekbench | 0.85 → 0.77 | 10.43 → 10.53 | 38.20 → 37.92 | 32.66 → 33.12 |
| AgentCPU | 7.14 → 7.93 | 11.60 → 11.56 | 60.59 → 59.19 | 48.07 → 48.33 |
| GAP | 0.02 → 0.03 | 37.32 → 37.11 | 79.03 → 79.13 | 58.84 → 58.90 |

**PTE events per 1,000 instructions in timed mode.** The three service levels count physical PTE-line fills. Walkers sharing a line can generate multiple logical reads.

| Suite | L1D hits | Walker line merges | Served by MLC | Served by LLC | Served by DRAM | PTE fills evicting L1D data |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| SPECint 2017 | 0.616 | 0.006 | 0.723 | 0.053 | 0.034 | 0.670 |
| SPECfp 2017 | 0.325 | 0.018 | 0.064 | 0.007 | 0.054 | 0.123 |
| Datacenter | 4.552 | 0.032 | 0.616 | 0.251 | 0.656 | 1.393 |
| Google | 1.306 | 0.131 | 1.563 | 0.257 | 0.467 | 1.779 |
| Geekbench | 0.159 | 0.005 | 0.330 | 0.004 | 0.008 | 0.281 |
| AgentCPU | 0.974 | 0.029 | 0.124 | 0.010 | 0.843 | 0.234 |
| GAP | 19.097 | 1.564 | 19.475 | 5.820 | 2.501 | 15.819 |

</details>

### Memory latency and MSHR pressure

| Suite | Memory-served L1D fill (cycles) | L1I+D entries | MLC entries | Cache file full / kI | DRAM admission retries / kI | PTE read retries / kI (timed) |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| SPECint 2017 | 210.2 → 213.5 | 0.95 → 0.93 | 0.95 → 0.93 | 1.015 → 1.805 | 0.810 → 1.683 | 0.055 |
| SPECfp 2017 | 252.2 → 258.3 | 2.87 → 2.81 | 3.53 → 3.43 | 108.784 → 61.420 | 27.392 → 34.031 | 2.042 |
| Datacenter | 213.5 → 205.7 | 5.89 → 4.73 | 5.76 → 4.42 | 155.972 → 132.873 | 0.234 → 0.235 | 0.173 |
| Google | 254.1 → 294.5 | 3.88 → 3.69 | 4.13 → 3.91 | 376.134 → 544.089 | 18.596 → 36.433 | 5.423 |
| Geekbench | 284.4 → 389.4 | 1.20 → 1.44 | 1.13 → 1.37 | 237.400 → 431.544 | 8.841 → 28.948 | 0.448 |
| AgentCPU | 222.8 → 227.6 | 4.82 → 3.55 | 4.39 → 3.17 | 765.459 → 745.978 | 27.150 → 29.699 | 0.172 |
| GAP | 234.7 → 238.0 | 3.95 → 3.68 | 4.88 → 4.56 | 309.428 → 159.809 | 2.454 → 4.559 | 28.049 |

Legacy → timed. Memory latency runs from request emission through L1D fill for on-path, memory-served, non-PTE requests. The two occupancy columns give mean resident lines per uncore cycle in the named miss and writeback buffers. Rejections count attempts per 1,000 instructions and can count the same request repeatedly. DRAM admission includes controller backpressure. The PTE column counts failed walker read attempts at either the L1D port or request admission. These buffers carry all traffic. Isolating PTE-only occupancy or core stall cycles caused by MSHR contention would require additional instrumentation. [Counter definitions and aggregation](https://github.com/litz-lab/scarab/blob/17ddcf6d6865a0c1b74adb243c5a85a52cab0bd6/PR-description.md#memory-latency-and-mshr-pressure)

### What varies across workloads

- **GAP.** On GAP’s uniform-random graph input, betweenness centrality (`bc_urand`) and PageRank (`pr_urand`) both averaged about two PTE reads per walk. Betweenness centrality walked less often (63 vs. 168 walks per 1,000 instructions), yet fetched more PTE lines from DRAM (18.0 vs. 4.8 per 1,000). Its walks averaged 106 cycles versus 45 for PageRank. IPC fell 40.7% and 11.5%, respectively.
- **Google and Datacenter.** The difference in walk time persists across workloads. The median Google workload averaged 78 cycles per walk, compared with 32 in Datacenter. More page-table reads remained after a Google page-walk-cache lookup. The median workload issued 1.68 PTE reads per walk on Google and 1.07 on Datacenter.
- **Datacenter’s instruction-side misses.** `xgboost` recorded 34.9 walks per 1,000 instructions against a suite median of 1.38. Instruction fetches accounted for 89% of its STLB misses.
- **AgentCPU.** The median process trace had 0.40 walks per 1,000 instructions. Of the 254 traces with at least 10, 249 came from the Rust `build-script-build` tool and had a median of 6,279 measured instructions. This concentration matters when interpreting suite averages that give every process trace equal weight. [Per-workload measurements](https://raw.githubusercontent.com/litz-lab/scarab/17ddcf6d6865a0c1b74adb243c5a85a52cab0bd6/weighted-by-workload.csv)

## Implementation details

| Event | What happens |
|---|---|
| L1 TLB hit | The ITLB or DTLB checks permissions, updates replacement state, and combines the cached frame with the page offset. |
| L1 TLB miss | Same-core requests for the same address space and virtual page can share an outstanding translation, including across instruction and data accesses. A new miss needs a free slot and the STLB lookup port. |
| STLB lookup | A hit updates the STLB’s replacement state and fills each L1 TLB that joined the request. A miss queues a walk. The STLB is non-victim. Each TLB evicts its own copy independently, and the page-table mapping persists. |
| Page-walk cache lookup | The walker checks the upper 9, 18, and 27 bits of the virtual page number for that address space. The deepest match supplies the next table’s base and updates only that PWC entry’s recency. A shallow, middle, or deep hit leaves three, two, or one PTE reads. A full miss requires four. |
| PTE read | The walker requests the 64-byte line containing the eight-byte PTE through L1D, retrying if a port or queue is busy. Same-core walkers can share a request for the same physical line. Each still counts its own logical PTE read. |
| PTE return | An intermediate PTE supplies the child table’s base. The walker inserts a missing prefix into that level’s PWC and uses LRU when the array is full. A leaf fills the STLB and participating L1 TLBs. In the reference configuration, a line served by DRAM fills L2 and L1D and can displace application data. An L2 eviction can populate the LLC. |

**Adjacent-page test.** Starting cold, a load at `0x400000` reads four PTEs. A load at `0x400008` stays on the same page and hits the DTLB, so it reads none. The next page, `0x401000`, needs its own leaf PTE. The page-walk cache remembers the leaf table’s base, skipping three reads. L1D serves the one remaining read because both leaf entries share the line fetched by the first walk. [Walker implementation](https://github.com/litz-lab/scarab/blob/496919e05650fbdfb8003d6bd0ddc24dc9ffa60d/src/memory/tlb.cc) · [Radix page table](https://github.com/litz-lab/scarab/blob/496919e05650fbdfb8003d6bd0ddc24dc9ffa60d/src/memory/page_table.cc) · [Test assertions](https://github.com/litz-lab/scarab/blob/496919e05650fbdfb8003d6bd0ddc24dc9ffa60d/src/test/tlb_model_test.cc#L84-L93)

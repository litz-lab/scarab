# Campaign results and model details

[PR overview and implementation details](README.md) · [Workload averages by suite](#workload-averages-by-suite) · [Complete workload CSV](https://raw.githubusercontent.com/litz-lab/scarab/tlb-pr-materials/weighted-by-workload.csv) · [Suite averages CSV](https://raw.githubusercontent.com/litz-lab/scarab/tlb-pr-materials/suite-averages.csv)

[Implementation guide](https://github.com/litz-lab/scarab/blob/8c1e51b2a1d9626ead4df1adc9df5f1147cbfa32/docs/tlb.md) · [Cache miss rates and MPKI](#ordinary-cache-misses-and-page-table-traffic)

Scarab can time instruction fetch, load and store translations in both memtrace and Pin execution-driven runs. Existing configurations use `--tlb_mode perfect`. To enable the reference, add `--tlb_mode timed_walk` to a Golden Cove run. The fixed-latency control (`--tlb_mode fixed_walk`) charges 150 cycles once a walker is allocated. The isolated cold-translation test takes 159 cycles including the L1 and STLB lookups. Inside a modeled configuration, `--tlb_ideal_side i|d|both` can idealize either side or both.

With a Golden Cove `PARAMS.in` in the run directory, a memtrace example is

```sh
scarab --frontend memtrace --cbp_trace_r0 trace.zip --ibtb_mech ittage --roi_marker_dump 0 --tlb_mode timed_walk
```

## Reference configuration

| Component | Reference configuration |
|---|---|
| Address space | 48-bit VA, 4 KiB pages, four-level sparse radix tree |
| Split L1 TLBs | ITLB 128 entries, DTLB 64 entries, both four-way and one cycle |
| Unified second-level TLB (STLB) | Per core, 1,024 entries, eight ways, eight cycles, one lookup per cycle |
| Walker and page-walk caches (PWCs) | Four walkers, one new walk per cycle. Three fully associative prefix caches with 4 / 8 / 16 entries and 1 / 1 / 2-cycle probes |

LRU is the default at all three TLBs. Options include tree-PLRU, SRRIP, DRRIP, BRRIP, random and iTP. Tree-PLRU requires power-of-two associativity. iTP supports 8 or 12 ways and works with the reference STLB. Selecting iTP for either four-way L1 requires changing its associativity. An STLB hit fills the requesting L1. On a miss, the deepest matching virtual-page prefix skips zero to three levels. The remaining one to four dependent PTE reads go through L1D as physical cache lines and contend with ordinary data for cache space and memory service. A completed walk fills the STLB and each L1 side that joined it. Canceling a requester releases its ticket and a previously joined side can still receive the fill. The TLB and PWC geometry follows Mazumdar et al. Walker concurrency and issue width are modeling choices. [Implementation, timing and worked example](https://github.com/litz-lab/scarab/blob/172e413/docs/tlb.md) · [Mazumdar et al., §III](https://prachatos.github.io/files/doa.pdf#page=3)

### Page-table allocation and prefix coverage

Scarab allocates a 4 KiB radix node (512 eight-byte entries) when a demand or functional warmup first needs that path. Each ASID has a separate root. The simulator derives a table page’s physical base from its ASID and virtual prefix. Sibling mappings reuse their existing nodes. TLB and PWC replacements leave the backing tree intact. Explicit invalidation clears the leaf and its covering cache entries. The model keeps intermediate table pages until reset. The synthetic mapping models resident pages and omits OS page-allocation and fault latency.

For a 4 KiB page, the walker follows the **level-4 page map (PML4, the root) → page-directory-pointer table (PDPT, labeled PDP in the counters) → page directory (PD) → page table (PT)**. The leaf page-table entry (PTE) supplies the physical frame. A **PDP hit** supplies the address of the page directory, leaving the directory entry and the leaf PTE to read. A **PD hit** supplies the address of the page table, leaving only the leaf PTE. [Intel’s four-level paging diagram](https://cdrdv2-public.intel.com/825758/253668-sdm-vol-3a.pdf#page=122)

Each per-core page-walk cache holds child-table pointers keyed by ASID and virtual prefix. One root, PDP, or PD entry covers a 512 GiB, 1 GiB, or 2 MiB region, respectively. The 16 PD entries can point into 16 regions spanning 32 MiB (8,192 possible 4 KiB pages). A PD hit still needs the page’s own leaf PTE. Regions at different depths can overlap.

| Prefix | Entries per core | VA span per entry | Maximum span within this level | Reads left |
|---|---:|---:|---:|---:|
| Root (9 bits) | 4 | 512 GiB | 2 TiB | 3 |
| PDP (18 bits) | 8 | 1 GiB | 8 GiB | 2 |
| PD (27 bits) | 16 | 2 MiB | 32 MiB | 1 |

The three arrays use independent, fully associative LRU replacement. Only the deepest match updates its recency. Returned intermediate PTEs insert missing prefixes into their respective arrays. The returning leaf fills the TLBs. Each prefix holds one pointer regardless of the number of mapped leaves in its region.

A focused test fills each PWC, touches an older prefix, and introduces one more region. A fresh leaf under the recently touched prefix still hits. A fresh leaf under the evicted prefix falls back one level. The test checks the remaining read count for each outcome.

### What a demand translation updates

Each core has a split L1 ITLB/DTLB and a unified, **non-victim STLB**. A TLB entry holds the application frame and permission bits for an address-space ID (ASID) and virtual page number (VPN). L1 and STLB contents can overlap. Each level chooses its own replacement victim.

| Event | What happens |
|---|---|
| First observed demand for a page | The simulator materializes a leaf in the sparse radix tree. The demand still goes through the timed TLB lookup. A speculative access to an unknown page leaves the tree alone. |
| L1 ITLB or DTLB hit | Check the leaf permissions, combine the frame with the 12-bit page offset, and update that L1's replacement state. The request finishes at L1. |
| L1 miss | Join a live request on this core for the same ASID and VPN, or allocate a miss record and schedule a shared STLB lookup. Instruction and data requests can join the same translation. A request retries if the required miss slot or lookup port is busy. |
| STLB hit | Update STLB replacement state and fill each L1 side that joined the request. A fetch alone fills the ITLB, a load or store alone fills the DTLB, and a merged I/D request fills both. |
| STLB miss | Queue a walk. The reference admits one new walk per cycle and runs up to four at once. In timed mode the walker probes the three PWCs with virtual-page prefixes, budgeted at two cycles in parallel. The deepest matching prefix supplies the physical base of the next table and updates the selected PWC entry’s LRU state. From a total PWC miss, shallow hit, middle hit, or deepest hit, respectively, four, three, two, or one dependent PTE reads remain. |
| PTE read or return | The walker requests the 64-byte physical line containing its eight-byte PTE through L1D, including for instruction fetches. An L1D hit pays the data-cache latency. A miss uses the ordinary L2, LLC and DRAM path. Busy ports and full queues cause a retry. Same-core walkers awaiting the same physical line can share one timed request. The cache hierarchy determines contention, residency and return time. When the read completes, each walker obtains its eight-byte PTE value from the simulator’s functional radix tree. In the Golden Cove reference, a DRAM return fills L2 and L1D, and an L2 eviction can populate the victim-filled LLC. |
| Intermediate PTE or leaf | An intermediate PTE adds its virtual prefix and child-table physical base to the corresponding PWC if absent. The next read depends on that base. A leaf fills the STLB and each participating L1 side. Fixed-walk mode instead waits the configured latency, reads the functional leaf, and fills the same TLBs. |
| Eviction or explicit invalidation | An L1 eviction discards that local copy. An STLB eviction leaves existing L1 copies usable. Neither eviction changes the radix tree. A PWC eviction discards one cached prefix. The unit-tested `tlb_invalidate` API unmaps the leaf, clears matching TLB entries and covering prefixes across cores, and invalidates outstanding work for that ASID and VPN. OS shootdown events are outside the campaign replay. |

The two merges have different keys and counters. An L1 miss that joins a live request for the same **translation** increments the fetching, loading or storing side's TLB merge counter. A walker joining a read of the same **PTE cache line** increments `TLB_PTW_LINE_MERGE`. Both walkers still count a logical PTE read. The adjacent-page test illustrates the distinction between the PWC and L1D: the deepest PWC hit skips three levels, and the one remaining leaf PTE hits L1D because the adjacent entries share a line. [Demand walk and fill logic](https://github.com/litz-lab/scarab/blob/172e413/src/memory/tlb.cc#L140-L267) · [L1D PTE read](https://github.com/litz-lab/scarab/blob/172e413/src/dcache_stage.c#L1214-L1225)

## Address mapping

The trace supplies virtual addresses. Scarab constructs resident mappings on first observed demand and uses a separate layout for page-table nodes. Ordinary single-process, core-0 runs use identity application frames. Interleaved processes get private frames. Physical cache conflicts, DRAM locality and IPC depend on this placement. Huge pages, OS faults and migration are outside the reference model. Sniper also uses an identity fallback for ordinary user addresses with application ID zero when a recorded physical mapping is unavailable and address randomization is off. [Sniper replay source](https://github.com/snipersim/snipersim/blob/main/common/trace_frontend/trace_thread.cc#L225-L269) · [Sniper defaults](https://github.com/snipersim/snipersim/blob/main/config/base.cfg#L506-L509)

## Correctness checks

- In the deterministic walker harness, a cold load, a same-page load and an adjacent-page load required **4, 0 and 1** additional PTE reads. The adjacent leaf hit L1D. A subsequent fetch hit the shared STLB. An independent 700-reference LRU check agreed with the hit and walk counters.
- The same Pin and memtrace fixture produced **131 walks and 137 PTE reads** in each frontend. Cold and warm legacy checks matched all **12,889** pre-existing deterministic fields each. The timed checks matched all **13,189** retained fields from the campaign on each trace.
- EIP predicts virtual instruction lines and tracks cache fills and evictions by physical line. The two-process reproducer asserted at instruction 44,889 before the fix and completed all 45,063 instructions with it.

## Workload results

The Golden Cove memtrace campaign retained **8,162 paired windows from 8,572 eligible**. Validation excluded 410 windows across 244 AgentCPU Rust-tool workloads from both modes. One additional registered Google Delta window lacked a measurement interval. Of 4,383 listed workloads, 4,344 have paired IPC and 39 have coverage records only.

Both modes use the same validated windows for each workload. We renormalize their SimPoint weights, calculate cycles per measured instruction for each window, then invert weighted CPI to obtain workload IPC. The denominator is `NODE_INST_COUNT_FETCHED`, counted at retirement for instructions marked as fetched. Rates use weighted events and probes. IPC change includes the modeled address placement and cache-prefetch behavior.

### Workload averages by suite

The suite table includes workloads with partial coverage. AgentCPU’s **−9.8%** is the geometric-mean IPC change across 4,246 measured process workloads, of which 4,066 are Rust-tool workloads. Restricting the calculation to the 4,041 workloads with full listed weight gives **−10.2%**. These are process-level results for this inventory. Estimating session slowdown also requires process frequencies and the session critical path. Isolating page-walk cost requires a matched control that holds address layout and cache-prefetch handling fixed.

| Suite | Workloads with IPC / listed | Paired / eligible windows | Legacy IPC | Timed IPC | IPC change¹ | Δ core cycles / 1k inst. | L1 ITLB miss % / MPKI | L1 DTLB miss % / MPKI | Unified STLB miss % / MPKI | Walks / kI | Walker service cycles / completed walk | Logical PTE reads / completed walk |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| SPECint 2017 | 20 / 20 | 156 / 156 | 2.282 | 2.209 | -4.5% | +34.5 | 0.06% / 0.16 | 3.02% / 12.24 | 18.97% / 1.05 | 1.05 | 37.3 | 1.28 |
| SPECfp 2017 | 16 / 16 | 164 / 164 | 1.873 | 1.838 | -2.2% | +15.4 | <0.01% / <0.01 | 2.33% / 12.04 | 32.17% / 0.45 | 0.45 | 46.8 | 1.08 |
| Datacenter | 7 / 7 | 110 / 110 | 1.558 | 1.431 | -9.4% | +257.4 | 5.10% / 20.50 | 2.45% / 12.54 | 34.28% / 5.92 | 5.92 | 27.6 | 1.14 |
| Google | 12 / 12 | 119 / 119 | 1.837 | 1.558 | -16.7% | +124.3 | 0.46% / 0.81 | 5.80% / 21.07 | 28.00% / 2.19 | 2.19 | 80.2 | 1.67 |
| Geekbench | 13 / 13 | 352 / 352 | 1.940 | 1.891 | -3.0% | +19.4 | 0.11% / 0.26 | 2.19% / 7.79 | 11.02% / 0.46 | 0.46 | 48.0 | 1.06 |
| AgentCPU | 4,246 / 4,285 | 7,069 / 7,479 | 1.494 | 1.407 | -9.8% | +270.6 | 0.63% / 3.39 | 1.39% / 5.50 | 41.85% / 1.70 | 1.70 | 71.0 | 1.12 |
| GAP | 30 / 30 | 192 / 192 | 0.671 | 0.620 | -12.0% | +394.0 | <0.01% / <0.01 | 14.05% / 44.95 | 68.60% / 30.67 | 30.67 | 54.7 | 1.42 |

Each timed TLB cell gives **local miss rate / MPKI**. Local miss rate divides misses by lookups at that TLB. MPKI divides misses by measured instructions and multiplies by 1,000. DTLB pools load and store events before division. STLB pools fetch, load and store events that reach the shared level after same-page merging. Legacy `perfect` bypasses the TLBs and walker, so a legacy TLB miss rate has no denominator.

**Logical PTE reads per completed walk** measures the radix entries still read after probing the page-walk caches. The deepest prefix hit leaves one leaf read and a full prefix-cache miss leaves four reads. Reading an entry that hits L1D or joins an outstanding line request still counts.

¹ Suite IPCs are arithmetic means across workloads with a valid pair. Suite IPC change is 100 × (geometric mean of the workload timed/legacy IPC ratios − 1). Each workload counts once. Other suite columns are arithmetic means of defined workload metrics. Walker service cycles run from walker allocation through leaf consumption. The L1/STLB lookup and waiting for a free walker occur before that interval. A workload with zero completed walks contributes to walks/kI and has undefined service cycles and PTE reads per completed walk. DTLB MPKI combines loads and stores. The local STLB miss percentage is 100 × (issued STLB lookups − resolved STLB hits) / issued STLB lookups. Events crossing a window boundary can make its numerator differ from the count of resolved misses. The PTE-reads-per-walk column divides logical PTE reads issued in the interval by walks completed in the interval. MPKI and kI use 1,000 measured instructions.

### Core cycles and page-walk time

**Δ core cycles / 1k inst.** is the mean of the paired workload differences, each computed as `1,000 × (timed CPI − legacy CPI)`. It measures the net change in execution time, including changes in physical address placement and cache-prefetch behavior. To isolate the cost of enabling demand translation under the same layout, the comparison would use `timed_walk` with `--tlb_ideal_side both` as the control. The all-suite campaign ran legacy and timed modes.

Walker service time covers allocation through completion. Walks can overlap one another and useful core work. For Google, the sum of service cycles across completed walks averaged 171.3 per 1,000 instructions, and at least one walker was active for 132.3 cycles per 1,000 instructions. For GAP the corresponding values were 1,512.0 and 685.2. A matched ideal-translation run would show how much of that work extended execution time.

Two full-coverage workloads illustrate why walk frequency and percentage IPC change can rank workloads differently.

| Workload | Walks / 1k inst. | Cycles / walk | Legacy core cycles / 1k inst. | Δ core cycles / 1k inst. | IPC change |
|---|---:|---:|---:|---:|---:|
| `sierra.a.4` | 1.24 | 101.1 | 514.0 | +110.4 | -17.7% |
| `bfs_urand` | 18.80 | 21.1 | 3,095.4 | +224.9 | -6.8% |

The GAP workload adds more cycles per 1,000 instructions, but it also starts from a much longer baseline execution time. Google’s workload has the larger proportional IPC loss. The suite IPC changes are geometric means of the individual workload IPC ratios.

### Ordinary cache misses and page-table traffic

Both tables compare the same paired windows and show **legacy → timed (timed minus legacy)**. L1D, L2 and L3/LLC follow on-path application data demand. At the unified L2 and LLC, this selects load and store requests (`DFETCH` and `DSTORE`). Instruction fetches, prefetches, writebacks and the walker’s PTE requests are outside these data-demand counters. The CSVs also give L1I instruction-fetch results and combined instruction-plus-data demand at each unified level.

**Local miss rate** is 100 × weighted misses / weighted (hits + misses) at that cache. Changes in parentheses are percentage points, calculated before rounding. A workload with no local probes in either configuration is omitted from that level’s paired rate average.

| Suite | L1D miss % (Δ pp) | L2 data miss % (Δ pp) | L3/LLC data miss % (Δ pp) |
|---|---:|---:|---:|
| SPECint 2017 | 6.30 → 6.39 (+0.09) | 38.78 → 38.39 (-0.39) | 61.19 → 61.11 (-0.09) |
| SPECfp 2017 | 17.85 → 17.98 (+0.13) | 48.00 → 48.07 (+0.07) | 22.36 → 22.60 (+0.24) |
| Datacenter | 17.04 → 17.35 (+0.31) | 24.13 → 22.63 (-1.50) | 49.75 → 49.90 (+0.15) |
| Google | 13.68 → 13.95 (+0.26) | 53.24 → 52.37 (-0.87) | 62.91 → 62.91 (+0.00369) |
| Geekbench | 10.43 → 10.53 (+0.10) | 38.20 → 37.92 (-0.28) | 32.66 → 33.12 (+0.47) |
| AgentCPU | 11.60 → 11.56 (-0.05) | 60.59 → 59.19 (-1.40) | 48.07 → 48.33 (+0.26) |
| GAP | 37.32 → 37.11 (-0.21) | 79.03 → 79.13 (+0.09) | 58.84 → 58.90 (+0.06) |

**MPKI** uses on-path demand misses per 1,000 measured instructions. Each suite value is the arithmetic mean across paired workloads. The last column directly counts L1D application lines displaced by incoming PTE lines in timed mode, per 1,000 instructions.

| Suite | L1D MPKI (Δ) | L2 data MPKI (Δ) | L3/LLC data MPKI (Δ) | PTE fills evicting L1D data / kI |
|---|---:|---:|---:|---:|
| SPECint 2017 | 25.87 → 26.25 (+0.38) | 3.97 → 4.00 (+0.03) | 1.47 → 1.48 (+0.01) | 0.670 |
| SPECfp 2017 | 91.10 → 91.79 (+0.69) | 16.04 → 16.06 (+0.02) | 2.01 → 2.04 (+0.03) | 0.123 |
| Datacenter | 122.93 → 124.18 (+1.25) | 8.11 → 7.43 (-0.69) | 3.25 → 2.99 (-0.27) | 1.393 |
| Google | 49.25 → 50.13 (+0.88) | 8.33 → 8.40 (+0.08) | 5.31 → 5.38 (+0.06) | 1.779 |
| Geekbench | 36.75 → 37.12 (+0.37) | 3.15 → 3.15 (-0.0015) | 0.99 → 1.04 (+0.04) | 0.281 |
| AgentCPU | 44.52 → 44.35 (-0.17) | 7.81 → 7.72 (-0.09) | 4.89 → 4.86 (-0.03) | 0.234 |
| GAP | 117.15 → 116.41 (-0.75) | 40.75 → 41.19 (+0.44) | 32.55 → 32.97 (+0.41) | 15.819 |

A PTE fill can evict an application line that is never reused. The legacy-to-timed comparison also includes changes in address placement, cache-prefetch handling and pipeline timing. The optional no-PTE L1D shadow was disabled throughout this campaign, so its zero counter supplies no estimate of extra demand misses. The data cache counters use `DCACHE` (L1D), `MLC` (L2) and `L1` (LLC in this Golden Cove configuration). [L2 and LLC request counters](https://github.com/litz-lab/scarab/blob/172e413/src/memory/memory.c#L1129-L1395) · [L1D displacement counter](https://github.com/litz-lab/scarab/blob/172e413/src/dcache_stage.c#L1073-L1079)

The walker probes L1D for every PTE line, including instruction translations. The timed rates below show where those reads were served. L1D hits and line merges count logical reads. L2, LLC and DRAM count physical fills from each level. Issues and returns can fall in different measurement intervals.

| Suite (events / kI) | Logical PTE reads | L1D hits | Line merges | L2 fills | LLC fills | DRAM fills |
|---|---:|---:|---:|---:|---:|---:|
| SPECint 2017 | 1.432 | 0.616 | 0.006 | 0.723 | 0.053 | 0.034 |
| SPECfp 2017 | 0.467 | 0.325 | 0.018 | 0.064 | 0.007 | 0.054 |
| Datacenter | 6.108 | 4.552 | 0.032 | 0.616 | 0.251 | 0.656 |
| Google | 3.723 | 1.306 | 0.131 | 1.563 | 0.257 | 0.467 |
| Geekbench | 0.506 | 0.159 | 0.005 | 0.330 | 0.004 | 0.008 |
| AgentCPU | 1.980 | 0.974 | 0.029 | 0.124 | 0.010 | 0.843 |
| GAP | 48.457 | 19.097 | 1.564 | 19.475 | 5.820 | 2.501 |

### Memory latency and MSHR pressure

Memory latency runs from request emission through L1D fill for on-path, memory-served, non-PTE requests. The two occupancy columns give mean resident lines per uncore cycle in the named miss and writeback buffers. Rejections count attempts per 1,000 instructions and can count the same request repeatedly. DRAM admission includes controller backpressure. The PTE column counts failed walker read attempts at either the L1D port or request admission.

| Suite | Memory-served L1D fill (cycles) | L1I+D entries | MLC entries | Cache file full / kI | DRAM admission retries / kI | PTE read retries / kI (timed) |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| SPECint 2017 | 210.2 → 213.5 | 0.95 → 0.93 | 0.95 → 0.93 | 1.015 → 1.805 | 0.810 → 1.683 | 0.055 |
| SPECfp 2017 | 252.2 → 258.3 | 2.87 → 2.81 | 3.53 → 3.43 | 108.784 → 61.420 | 27.392 → 34.031 | 2.042 |
| Datacenter | 213.5 → 205.7 | 5.89 → 4.73 | 5.76 → 4.42 | 155.972 → 132.873 | 0.234 → 0.235 | 0.173 |
| Google | 254.1 → 294.5 | 3.88 → 3.69 | 4.13 → 3.91 | 376.134 → 544.089 | 18.596 → 36.433 | 5.423 |
| Geekbench | 284.4 → 389.4 | 1.20 → 1.44 | 1.13 → 1.37 | 237.400 → 431.544 | 8.841 → 28.948 | 0.448 |
| AgentCPU | 222.8 → 227.6 | 4.82 → 3.55 | 4.39 → 3.17 | 765.459 → 745.978 | 27.150 → 29.699 | 0.172 |
| GAP | 234.7 → 238.0 | 3.95 → 3.68 | 4.88 → 4.56 | 309.428 → 159.809 | 2.454 → 4.559 | 28.049 |

For each retained window we subtracted the warmup snapshot, when present, from the final cumulative counter. Workload ratios divide SimPoint-weighted per-instruction event counts. Suite comparisons use the arithmetic mean of workload ratios defined in both configurations. The suite CSV records the number of contributing workloads. Raw TLB miss and completed-walk totals sum the measured windows without SimPoint extrapolation.

`DATA_LD_MEM_CYCLES_ONPATH / DATA_LD_MEM_ACCESSES_ONPATH` measures time from emission through L1D fill for requests served beyond the MLC and LLC. This includes queueing, DRAM service and return time. The L1D fill path accounts for PTEs separately. A workload needs at least one qualifying fill in each mode to contribute a latency. [Fill accounting](https://github.com/litz-lab/scarab/blob/496919e05650fbdfb8003d6bd0ddc24dc9ffa60d/src/dcache_stage.c#L1098-L1116)

`MLC_QUEUE_OCCUPANCY / L1_CYCLE` samples the core I/D miss and writeback files. `L1_QUEUE_OCCUPANCY / L1_CYCLE` samples the MLC miss and writeback files. A line can be resident at both levels while outstanding. The cache-file-full rate sums `REJECTED_QUEUE_MLC` and `REJECTED_QUEUE_L1`. Separate CSV columns identify the two stages and attempts denied by the prefetch demand reserve. `REJECTED_QUEUE_MEM` includes a full memory-side file or rejection by the DRAM backend. These buffers carry all traffic. Isolating PTE-only occupancy or core stall cycles caused by MSHR contention would require additional instrumentation. [Occupancy sampling](https://github.com/litz-lab/scarab/blob/496919e05650fbdfb8003d6bd0ddc24dc9ffa60d/src/memory/memory.c#L946-L978) · [Files and line counts](https://github.com/litz-lab/scarab/blob/496919e05650fbdfb8003d6bd0ddc24dc9ffa60d/src/memory/memory.c#L1781-L1799) · [Memory admission](https://github.com/litz-lab/scarab/blob/496919e05650fbdfb8003d6bd0ddc24dc9ffa60d/src/memory/memory.c#L2542-L2556)

The PWC percentages average across workloads with at least one probe. The suite CSV field `mean_timed_pwc_upper_reads_skipped_pct_of_four` averages 100 × (root hits + 2 × PDP hits + 3 × PD hits) / (4 × probes). These counters describe reuse during a walk. The fraction of the process’s entire page table represented at a moment in time would require a snapshot of the mapped prefixes and cache contents. [PWC selection and fill](https://github.com/litz-lab/scarab/blob/496919e05650fbdfb8003d6bd0ddc24dc9ffa60d/src/memory/tlb.cc#L162-L208)

### Page-walk-cache outcomes and translation counts

Each timed probe contributes to one outcome according to its deepest match. A root, PDP, or PD hit skips one, two, or three of four dependent PTE reads. **Reads skipped** divides those savings by four per probe. **PTE reads / walk** counts logical reads issued per completed walk. Issue and completion can straddle a measurement boundary. The reference PWCs skipped 58.3% of the four reads on Google and 71.9% on AgentCPU.

| Suite | Root hit % | PDP hit % | PD hit % | Full miss % | PTE reads / walk | Reads skipped (%) |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| SPECint 2017 | 0.00 | 27.82 | 72.18 | 0.00 | 1.28 | 68.0 |
| SPECfp 2017 | &lt;0.01 | 8.25 | 91.75 | 0.00 | 1.08 | 72.9 |
| Datacenter | &lt;0.01 | 14.37 | 85.63 | &lt;0.01 | 1.14 | 71.4 |
| Google | 5.94 | 54.34 | 39.51 | 0.22 | 1.67 | 58.3 |
| Geekbench | 0.01 | 5.86 | 94.13 | 0.00 | 1.06 | 73.5 |
| AgentCPU | 0.24 | 11.10 | 88.37 | 0.29 | 1.12 | 71.9 |
| GAP | 1.46 | 39.07 | 59.47 | 0.00 | 1.42 | 64.5 |

**Measured totals over paired timed windows**

| Suite | ITLB misses | DTLB misses | STLB misses | Completed walks |
| --- | ---: | ---: | ---: | ---: |
| SPECint 2017 | 535,492 | 23,158,506 | 1,675,183 | 1,675,200 |
| SPECfp 2017 | 12,764 | 13,880,209 | 810,977 | 810,997 |
| Datacenter | 4,915,438 | 8,855,423 | 1,872,573 | 1,872,579 |
| Google | 970,968 | 25,106,242 | 2,620,471 | 2,620,490 |
| Geekbench | 529,052 | 21,203,943 | 1,346,621 | 1,346,640 |
| AgentCPU | 45,294,299 | 455,019,041 | 16,642,946 | 16,643,255 |
| GAP | 1,045 | 76,062,746 | 48,422,188 | 48,422,299 |

### Representative workloads

Each example has full listed weight and is closest to its suite’s median timed/legacy IPC ratio among fully covered workloads. Ties use the workload identifier.

| Suite · workload | Paired / listed (weight) | Legacy → timed IPC | IPC change | L1 ITLB miss % / MPKI | L1 DTLB miss % / MPKI | Unified STLB miss % / MPKI | Walks / kI | Walker service cycles / completed walk | Logical PTE reads / completed walk |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| SPECint 2017 · `gcc_r_2` | 19 / 19 (100%) | 1.813 → 1.738 | -4.1% | 0.16% / 0.52 | 2.81% / 12.42 | 8.38% / 0.51 | 0.51 | 30.6 | 1.42 |
| SPECfp 2017 · `bwaves_r` | 11 / 11 (100%) | 0.946 → 0.937 | -0.9% | <0.01% / <0.01 | 0.34% / 2.25 | 52.57% / 0.53 | 0.53 | 47.4 | 1.00 |
| Datacenter · `xgboost` | 12 / 12 (100%) | 0.069 → 0.064 | -7.8% | 11.25% / 88.27 | 1.81% / 5.81 | 93.79% / 34.94 | 34.94 | 34.0 | 1.00 |
| Google · `sierra.a.4` | 10 / 10 (100%) | 1.945 → 1.601 | -17.7% | 0.61% / 1.06 | 4.43% / 14.48 | 27.22% / 1.24 | 1.24 | 101.1 | 1.68 |
| Geekbench · `structure_motion` | 33 / 33 (100%) | 1.623 → 1.591 | -2.0% | <0.01% / <0.01 | 0.68% / 3.32 | 25.14% / 0.10 | 0.10 | 40.0 | 1.01 |
| AgentCPU · `coderust_bat2393_tools_tr_215` | 1 / 1 (100%) | 0.743 → 0.692 | -6.9% | 0.31% / 1.45 | 0.84% / 2.76 | 94.64% / 0.93 | 0.93 | 65.8 | 1.04 |
| GAP · `bfs_urand` | 7 / 7 (100%) | 0.323 → 0.301 | -6.8% | <0.01% / <0.01 | 17.64% / 49.22 | 42.30% / 18.80 | 18.80 | 21.1 | 1.18 |

### Reading the complete data

The complete download has 8,766 rows, one per workload and configuration, and retains all 123 original columns. The appended fields give combined TLB and cache miss metrics. Cache deltas appear on timed rows as timed minus legacy, in percentage points (`delta_*_local_miss_pp`) or MPKI (`delta_*_miss_mpki`). The appended TLB fields apply to timed rows. A workload key is `(suite, subsuite, workload)`. Use `paired_weight / original_listed_weight` for coverage. Empty measurements indicate missing pairs or undefined ratios. The historical export includes columns for experimental translation prefetchers that were disabled in these runs. The review implements demand translation.

The per-workload file includes separate fetch/load/store L1 TLB and STLB rates, deepest PWC hit or miss, logical reads by radix level, L1D hits, merged requests, fills served by L2/LLC/DRAM, latency buckets, translation blocking and PTE/data evictions in both directions. Fetch lookups can include mapped speculative accesses. The suite CSV additionally gives the arithmetic mean of per-workload IPC changes, full/partial coverage counts and sample counts for metrics with undefined observations in any suite (`n_defined_*`). For the new cache metrics, `n_paired_*` counts workloads with the metric defined in both configurations. Each comparison uses that same set for both means and their difference.

## Revisions

The campaign used upstream `28faed3`, translation implementation `52da6ee`, and later the operation-pool fix from `5fffd73`. Reused pilot runs retain their original builds. The later executable’s SHA-256 is `08732b92d06f6b0203cd1916a726ee690bea9fbb866e307f9419421be2deaff6`. The review branch forked from upstream `efb3d80` and includes the separate fetch-queue accounting prerequisite `d856d4c`. It targets `litz-lab/scarab:main`. The behavioral checks used `172e413`. Commit `8c1e51b` formats two EIP signatures. The full campaign used the earlier binaries identified above.

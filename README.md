# Model demand TLBs and cacheable page walks in Scarab

[Open the prefilled GitHub PR form with main as the base][open-pr] · [Full PR description to review or copy](PR-description.md)

Scarab can time instruction fetch, load and store translations in both memtrace and Pin execution-driven runs. Existing configurations use `--tlb_mode perfect`. To enable the reference, add `--tlb_mode timed_walk` to a Golden Cove run. The fixed-latency control (`--tlb_mode fixed_walk`) charges 150 cycles once a walker is allocated. The isolated cold-translation test takes 159 cycles including the L1 and STLB lookups. Inside a modeled configuration, `--tlb_ideal_side i|d|both` can idealize either side or both.

With a Golden Cove `PARAMS.in` in the run directory, a memtrace example is

```sh
scarab --frontend memtrace --cbp_trace_r0 trace.zip --ibtb_mech ittage --roi_marker_dump 0 --tlb_mode timed_walk
```

[Workload averages by suite](#workload-averages-by-suite) · [Complete workload CSV](https://raw.githubusercontent.com/litz-lab/scarab/tlb-pr-materials/weighted-by-workload.csv) · [Suite averages CSV](https://raw.githubusercontent.com/litz-lab/scarab/tlb-pr-materials/suite-averages.csv)

## Reference configuration

| Component | Reference configuration |
|---|---|
| Address space | 48-bit VA, 4 KiB pages, four-level sparse radix tree |
| Split L1 TLBs | ITLB 128 entries, DTLB 64 entries, both four-way and one cycle |
| Unified second-level TLB (STLB) | Per core, 1,024 entries, eight ways, eight cycles, one lookup per cycle |
| Walker and page-walk caches (PWCs) | Four walkers, one new walk per cycle. Three fully associative prefix caches with 4 / 8 / 16 entries and 1 / 1 / 2-cycle probes |

LRU is the default at all three TLBs. Options include tree-PLRU, SRRIP, DRRIP, BRRIP, random and iTP. Tree-PLRU requires power-of-two associativity. iTP supports 8 or 12 ways and works with the reference STLB. Selecting iTP for either four-way L1 requires changing its associativity. An STLB hit fills the requesting L1. On a miss, the deepest matching virtual-page prefix skips zero to three levels. The remaining one to four dependent PTE reads go through L1D as physical cache lines and contend with ordinary data for cache space and memory service. A completed walk fills the STLB and each L1 side that joined it. Canceling a requester releases its ticket and a previously joined side can still receive the fill. The TLB and PWC geometry follows Mazumdar et al. Walker concurrency and issue width are modeling choices. [Implementation, timing and worked example](https://github.com/litz-lab/scarab/blob/172e413/docs/tlb.md) · [Mazumdar et al., §III](https://prachatos.github.io/files/doa.pdf#page=3)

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

The Golden Cove memtrace campaign retained **8,162 paired windows from 8,572 eligible**. Validation excluded 410 timed windows across 244 AgentCPU Rust-tool workloads. All 410 runs exited with status zero. Of those, 409 had a short measurement interval. Window 4932 completed its interval but failed the load STLB counter check (45,335 hits and 45,334 lookups). The model counts lookups at issue and hits at resolution, so the events for one access can fall on opposite sides of an interval boundary. One additional registered Google Delta window lacked the measurement interval. Of 4,383 listed workloads, 4,344 have paired IPC and 39 have coverage records only.

Both modes use the same validated windows for each workload. We renormalize their SimPoint weights, calculate cycles per measured instruction for each window, then invert weighted CPI to obtain workload IPC. The denominator is `NODE_INST_COUNT_FETCHED`, counted at retirement for instructions marked as fetched. Rates use weighted events and probes. IPC change includes the modeled address placement and cache-prefetch behavior.

### Workload averages by suite

The suite table includes workloads with partial coverage. AgentCPU’s **−9.8%** is the geometric-mean IPC change across 4,246 measured process workloads, of which 4,066 are Rust-tool workloads. Restricting the calculation to the 4,041 workloads with full listed weight gives **−10.2%**. These are process-level results for this inventory. Estimating session slowdown also requires process frequencies and the session critical path. Isolating page-walk cost requires a matched control that holds address layout and cache-prefetch handling fixed.

| Suite | Workloads with IPC / listed | Paired / eligible windows | Legacy IPC | Timed IPC | IPC change¹ | L1 ITLB miss % / MPKI | L1 DTLB miss % / MPKI | Unified STLB miss % / MPKI | Walks / kI | Walker service cycles / completed walk | Logical PTE reads / completed walk |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| SPECint 2017 | 20 / 20 | 156 / 156 | 2.282 | 2.209 | -4.5% | 0.06% / 0.16 | 3.02% / 12.24 | 18.97% / 1.05 | 1.05 | 37.3 | 1.28 |
| SPECfp 2017 | 16 / 16 | 164 / 164 | 1.873 | 1.838 | -2.2% | <0.01% / <0.01 | 2.33% / 12.04 | 32.17% / 0.45 | 0.45 | 46.8 | 1.08 |
| Datacenter | 7 / 7 | 110 / 110 | 1.558 | 1.431 | -9.4% | 5.10% / 20.50 | 2.45% / 12.54 | 34.28% / 5.92 | 5.92 | 27.6 | 1.14 |
| Google | 12 / 12 | 119 / 119 | 1.837 | 1.558 | -16.7% | 0.46% / 0.81 | 5.80% / 21.07 | 28.00% / 2.19 | 2.19 | 80.2 | 1.67 |
| Geekbench | 13 / 13 | 352 / 352 | 1.940 | 1.891 | -3.0% | 0.11% / 0.26 | 2.19% / 7.79 | 11.02% / 0.46 | 0.46 | 48.0 | 1.06 |
| AgentCPU | 4,246 / 4,285 | 7,069 / 7,479 | 1.494 | 1.407 | -9.8% | 0.63% / 3.39 | 1.39% / 5.50 | 41.85% / 1.70 | 1.70 | 71.0 | 1.12 |
| GAP | 30 / 30 | 192 / 192 | 0.671 | 0.620 | -12.0% | <0.01% / <0.01 | 14.05% / 44.95 | 68.60% / 30.67 | 30.67 | 54.7 | 1.42 |

Each timed TLB cell gives **local miss rate / MPKI**. Local miss rate divides misses by lookups at that TLB. MPKI divides misses by measured instructions and multiplies by 1,000. DTLB pools load and store events before division. STLB pools fetch, load and store events that reach the shared level after same-page merging. Legacy `perfect` bypasses the TLBs and walker, so a legacy TLB miss rate has no denominator.

**Logical PTE reads per completed walk** measures the radix entries still read after probing the page-walk caches. The deepest prefix hit leaves one leaf read and a full prefix-cache miss leaves four reads. Reading an entry that hits L1D or joins an outstanding line request still counts.

¹ Suite IPCs are arithmetic means across workloads with a valid pair. Suite IPC change is 100 × (geometric mean of the workload timed/legacy IPC ratios − 1). Each workload counts once. Other suite columns are arithmetic means of defined workload metrics. Walker service cycles run from walker allocation through leaf consumption. The L1/STLB lookup and waiting for a free walker occur before that interval. A workload with zero completed walks contributes to walks/kI and has undefined service cycles and PTE reads per completed walk. DTLB MPKI combines loads and stores. The local STLB miss percentage is 100 × (issued STLB lookups − resolved STLB hits) / issued STLB lookups. Events crossing a window boundary can make its numerator differ from the count of resolved misses. The PTE-reads-per-walk column divides logical PTE reads issued in the interval by walks completed in the interval. MPKI and kI use 1,000 measured instructions.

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

The campaign used upstream `28faed3`, translation implementation `52da6ee`, and later the operation-pool fix from `5fffd73`. Reused pilot runs retain their original builds. The later executable’s SHA-256 is `08732b92d06f6b0203cd1916a726ee690bea9fbb866e307f9419421be2deaff6`. The review branch forked from upstream `efb3d80` and includes the separate fetch-queue accounting prerequisite `d856d4c`. It targets `litz-lab/scarab:main`. The tested code branch head is `172e413`. The full campaign used the earlier binaries identified above.

[open-pr]: https://github.com/litz-lab/scarab/compare/main...tlb-reference-identity?quick_pull=1&title=Model+demand+TLBs+and+cacheable+page+walks+in+Scarab&body=Scarab+can+time+demand+translation+for+fetch,+load+and+store+in+memtrace+and+Pin.+The+default+is+%60perfect%60.+Use+%60--tlb_mode+timed_walk%60+for+cacheable+page+walks.+The+%60fixed_walk%60+control+spends+150+cycles+after+walker+allocation+%28159+end+to+end+in+the+isolated+cold+test%29.%0A%0A%2A%2ALookup+and+fill%2A%2A%0A%0A-+Split+L1+ITLB/DTLB,+128/64+entries,+4+ways,+1+cycle.+A+hit+checks+permissions+and+updates+replacement+state.+Same-core+L1+misses+for+the+same+ASID+and+VPN+can+share+a+translation+across+I+and+D.%0A-+Unified+non-victim+STLB,+1,024+entries,+8+ways,+8+cycles.+A+hit+fills+each+participating+L1.+A+miss+queues+a+walk.+L1+eviction+discards+the+local+copy.+STLB+eviction+leaves+resident+L1+copies+usable.+The+backing+mapping+survives+both.%0A-+Four+walkers+can+run+concurrently,+with+one+new+walk+per+cycle.+Three+parallel+prefix+caches+%284/8/16+entries%29+leave+4/3/2/1+dependent+reads+on+a+full+miss+or+shallow/middle/deep+hit.+Intermediate+PTEs+populate+the+corresponding+prefix+cache.+The+leaf+fills+the+STLB+and+participating+L1s.%0A-+PTE+reads+use+64-byte+physical+lines+through+L1D+and+the+ordinary+memory+hierarchy.+Busy+resources+retry.+Walkers+can+share+a+line+request.+The+caches+determine+timing+and+residency.+On+return+each+walker+reads+its+eight-byte+PTE+from+the+functional+radix+tree.%0A%0ALRU+is+the+default.+iTP+requires+8+or+12+ways.+Explicit+invalidation+is+unit-tested.+Campaign+traces+do+not+replay+OS+shootdowns.+The+model+uses+48-bit+VAs,+4+KiB+pages+and+identity+application+frames+for+ordinary+core-0+single-process+runs.%0A%0A%2A%2AChecks.%2A%2A+Cold/same/adjacent+pages+required+4/0/1+PTE+reads.+Pin+and+memtrace+each+recorded+131+walks+and+137+reads.+Cold+and+warm+checks+each+matched+12,889+legacy+and+13,189+retained+timed+fields.+The+EIP+fix+passed+its+45,063-instruction+two-process+test.%0A%0A%2A%2ASuite+workload+averages.%2A%2A+Each+workload+counts+once+after+SimPoint+weighting.+The+IPC+change+uses+the+geometric+mean+of+timed/legacy+workload+IPC+ratios.%0A%0A%7C+Suite+%7C+Workloads+%7C+Mean+IPC+legacy+/+timed+%7C+Geomean+IPC+change+%7C+Walks/kI+%7C+ITLB+%25+/+MPKI+%7C+DTLB+%25+/+MPKI+%7C+STLB+%25+/+MPKI+%7C%0A%7C---%7C---%3A%7C---%3A%7C---%3A%7C---%3A%7C---%3A%7C---%3A%7C---%3A%7C%0A%7C+SPECint+2017+%7C+20+%7C+2.282+/+2.209+%7C+-4.5%25+%7C+1.05+%7C+0.06%25+/+0.16+%7C+3.02%25+/+12.24+%7C+18.97%25+/+1.05+%7C%0A%7C+SPECfp+2017+%7C+16+%7C+1.873+/+1.838+%7C+-2.2%25+%7C+0.45+%7C+%3C0.01%25+/+%3C0.01+%7C+2.33%25+/+12.04+%7C+32.17%25+/+0.45+%7C%0A%7C+Datacenter+%7C+7+%7C+1.558+/+1.431+%7C+-9.4%25+%7C+5.92+%7C+5.10%25+/+20.50+%7C+2.45%25+/+12.54+%7C+34.28%25+/+5.92+%7C%0A%7C+Google+%7C+12+%7C+1.837+/+1.558+%7C+-16.7%25+%7C+2.19+%7C+0.46%25+/+0.81+%7C+5.80%25+/+21.07+%7C+28.00%25+/+2.19+%7C%0A%7C+Geekbench+%7C+13+%7C+1.940+/+1.891+%7C+-3.0%25+%7C+0.46+%7C+0.11%25+/+0.26+%7C+2.19%25+/+7.79+%7C+11.02%25+/+0.46+%7C%0A%7C+AgentCPU+%7C+4,246+%7C+1.494+/+1.407+%7C+-9.8%25+%7C+1.70+%7C+0.63%25+/+3.39+%7C+1.39%25+/+5.50+%7C+41.85%25+/+1.70+%7C%0A%7C+GAP+%7C+30+%7C+0.671+/+0.620+%7C+-12.0%25+%7C+30.67+%7C+%3C0.01%25+/+%3C0.01+%7C+14.05%25+/+44.95+%7C+68.60%25+/+30.67+%7C%0A%0ATimed+TLBs+report+local+miss+%25+and+misses+per+1,000+instructions+%28MPKI%29.+Legacy+bypasses+the+TLBs.+A+walk+reads+one+to+four+logical+PTEs+after+the+prefix-cache+probe.+A+read+can+hit+L1D+or+share+an+outstanding+line.%0A%0A%2A%2AApplication+data+cache+changes.%2A%2A+Each+cell+gives+timed+minus+legacy+for+on-path+loads+and+stores,+as+local+miss-rate+change+in+percentage+points+/+MPKI+change.+Shared+L2+and+L3/LLC+count+data+requests.+%5BBefore/after+values,+PTE+service+and+L1D+evictions%5D%28https%3A//github.com/litz-lab/scarab/blob/tlb-pr-materials/PR-description.md%23ordinary-cache-misses-and-page-table-traffic%29%0A%0A%7C+Suite+%7C+L1D+%CE%94+pp+/+MPKI+%7C+L2+%CE%94+pp+/+MPKI+%7C+L3/LLC+%CE%94+pp+/+MPKI+%7C%0A%7C---%7C---%3A%7C---%3A%7C---%3A%7C%0A%7C+SPECint+2017+%7C+%2B0.09+/+%2B0.38+%7C+-0.39+/+%2B0.03+%7C+-0.09+/+%2B0.01+%7C%0A%7C+SPECfp+2017+%7C+%2B0.13+/+%2B0.69+%7C+%2B0.07+/+%2B0.02+%7C+%2B0.24+/+%2B0.03+%7C%0A%7C+Datacenter+%7C+%2B0.31+/+%2B1.25+%7C+-1.50+/+-0.69+%7C+%2B0.15+/+-0.27+%7C%0A%7C+Google+%7C+%2B0.26+/+%2B0.88+%7C+-0.87+/+%2B0.08+%7C+%2B0.00369+/+%2B0.06+%7C%0A%7C+Geekbench+%7C+%2B0.10+/+%2B0.37+%7C+-0.28+/+-0.0015+%7C+%2B0.47+/+%2B0.04+%7C%0A%7C+AgentCPU+%7C+-0.05+/+-0.17+%7C+-1.40+/+-0.09+%7C+%2B0.26+/+-0.03+%7C%0A%7C+GAP+%7C+-0.21+/+-0.75+%7C+%2B0.09+/+%2B0.44+%7C+%2B0.06+/+%2B0.41+%7C%0A%0A8,162+of+8,572+eligible+windows+paired.+All+410+excluded+runs+exited+successfully.+409+had+short+intervals+and+one+failed+a+counter+check+%2845,335+load+STLB+hits,+45,334+lookups%29.+Walker+service+cycles+cover+allocation+through+leaf+consumption.+TLB+lookup+and+walker+queue+time+occur+earlier.%0A%0AAgentCPU%E2%80%99s+%E2%88%929.8%25+covers+4,246+processes,+including+4,066+Rust+tools.+The+4,041+with+full+weight+give+%E2%88%9210.2%25.+Session+slowdown+and+isolated+page-walk+cost+require+separate+measurements.+Cache+and+IPC+differences+include+physical+placement,+cache-prefetch+behavior+and+translation+timing.%0A%0A%5BFull+description,+Sniper+mapping,+methodology+and+workload+examples%5D%28https%3A//github.com/litz-lab/scarab/blob/tlb-pr-materials/PR-description.md%29+%C2%B7+%5BWorkload+CSV%5D%28https%3A//raw.githubusercontent.com/litz-lab/scarab/tlb-pr-materials/weighted-by-workload.csv%29+%C2%B7+%5BSuite+CSV%5D%28https%3A//raw.githubusercontent.com/litz-lab/scarab/tlb-pr-materials/suite-averages.csv%29%0A%0ACampaign+fork+%6028faed3%60,+model+%6052da6ee%60,+later+fix+%605fffd73%60.+Review+fork+%60efb3d80%60,+prerequisite+%60d856d4c%60,+source+tested+at+%60172e413%60.

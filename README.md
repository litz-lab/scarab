# Model demand TLBs and cacheable page walks in Scarab

[Open the prefilled GitHub PR form with main as the base][open-pr]

Scarab can time instruction fetch, load and store translations in both memtrace and Pin execution-driven runs. Existing configurations use `--tlb_mode perfect`. To enable the reference, add `--tlb_mode timed_walk` to a Golden Cove run. The fixed-latency control uses `--tlb_mode fixed_walk` (150 cycles per walk). Inside a modeled configuration, `--tlb_ideal_side i|d|both` can idealize either side or both.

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

LRU is the default at all three TLBs. Options include tree-PLRU, SRRIP, DRRIP, BRRIP, random and iTP. An STLB hit fills the requesting L1. On a miss, the deepest matching virtual-page prefix skips zero to three levels. The remaining one to four dependent PTE reads go through L1D as physical cache lines and contend with ordinary data for cache space and memory service. A completed walk fills the STLB and waiting L1s. The TLB and PWC geometry follows Mazumdar et al. Walker concurrency and issue width are modeling choices. [Implementation, timing and worked example](https://github.com/litz-lab/scarab/blob/b53455c/docs/tlb.md) · [Mazumdar et al., §III](https://prachatos.github.io/files/doa.pdf#page=3)

### What a demand translation updates

Each core has a split L1 ITLB/DTLB and a unified, **non-victim STLB**. A TLB entry holds the application frame and permission bits for an address-space ID (ASID) and virtual page number (VPN). L1 and STLB contents can overlap. Each level chooses its own replacement victim.

| Event | What happens |
|---|---|
| First observed demand for a page | The simulator materializes a leaf in the sparse radix tree. The demand still goes through the timed TLB lookup. A speculative access to an unknown page leaves the tree alone. |
| L1 ITLB or DTLB hit | Check the leaf permissions, combine the frame with the 12-bit page offset, and update that L1's replacement state. The request finishes at L1. |
| L1 miss | Join a live request on this core for the same ASID and VPN, or allocate a miss record and schedule a shared STLB lookup. Instruction and data requests can join the same translation. A request retries if the required miss slot or lookup port is busy. |
| STLB hit | Update STLB replacement state and fill each L1 side that joined the request. A fetch alone fills the ITLB, a load or store alone fills the DTLB, and a merged I/D request fills both. |
| STLB miss | Queue a walk. The reference admits one new walk per cycle and runs up to four at once. In timed mode the walker probes the three PWCs with virtual-page prefixes, budgeted at two cycles in parallel. The deepest matching prefix supplies the physical base of the next table and updates the selected PWC entry’s LRU state. From a total PWC miss, shallow hit, middle hit, or deepest hit, respectively, four, three, two, or one dependent PTE reads remain. |
| PTE read or return | The walker requests the 64-byte physical line containing its eight-byte PTE through L1D, including for instruction fetches. An L1D hit pays the data-cache latency. A miss uses the ordinary L2, LLC and DRAM path. Busy ports and full queues cause a retry. Walkers already awaiting the same physical line on the same core can share one fill, and each consumes its own PTE. In the Golden Cove reference, a DRAM return fills L2 and L1D, and an L2 eviction can populate the victim-filled LLC. |
| Intermediate PTE or leaf | An intermediate PTE adds its virtual prefix and child-table physical base to the corresponding PWC if absent. The next read depends on that base. A leaf fills the STLB and each participating L1 side. Fixed-walk mode instead waits the configured latency, reads the functional leaf, and fills the same TLBs. |
| Eviction or explicit invalidation | An L1 eviction discards that local copy. An STLB eviction leaves existing L1 copies usable. Neither eviction changes the radix tree. A PWC eviction discards one cached prefix. An explicit invalidation unmaps the leaf, clears matching TLB entries and covering prefixes across cores, and invalidates outstanding work for that ASID and VPN. |

The two merges have different keys and counters. A second request for the same **translation** increments the fetching, loading or storing side's TLB merge counter. A walker joining a read of the same **PTE cache line** increments `TLB_PTW_LINE_MERGE`. Both walkers still count a logical PTE read. The adjacent-page test illustrates the distinction between the PWC and L1D: the deepest PWC hit skips three levels, and the one remaining leaf PTE hits L1D because the adjacent entries share a line. [Demand walk and fill logic](https://github.com/litz-lab/scarab/blob/b53455c/src/memory/tlb.cc#L140-L267) · [L1D PTE read](https://github.com/litz-lab/scarab/blob/b53455c/src/dcache_stage.c#L1214-L1225)

## Address mapping

The trace supplies virtual addresses. Scarab constructs resident mappings on first observed demand and uses a separate layout for page-table nodes. Ordinary single-process, core-0 runs use identity application frames. Interleaved processes get private frames. Physical cache conflicts, DRAM locality and IPC depend on this placement. Huge pages, OS faults and migration are outside the reference model. Sniper also uses an identity fallback for ordinary user addresses with application ID zero when a recorded physical mapping is unavailable and address randomization is off. [Sniper replay source](https://github.com/snipersim/snipersim/blob/main/common/trace_frontend/trace_thread.cc#L225-L269) · [Sniper defaults](https://github.com/snipersim/snipersim/blob/main/config/base.cfg#L506-L509)

## Correctness checks

- A cold load, a same-page load and an adjacent-page load required **4, 0 and 1** additional PTE reads. The adjacent leaf hit L1D. A subsequent fetch hit the shared STLB. An independent 700-reference LRU check agreed with the hit and walk counters.
- The same Pin and memtrace fixture produced **131 walks and 137 PTE reads** in each frontend. Cold and warm legacy checks matched all **12,889** pre-existing deterministic fields each. The timed checks matched all **13,189** retained fields from the campaign on each trace.
- EIP predicts virtual instruction lines and tracks cache fills and evictions by physical line. The two-process reproducer asserted at instruction 44,889 before the fix and completed all 45,063 instructions with it.

## Workload results

The Golden Cove memtrace campaign retained **8,162 paired windows from 8,572 eligible**. All 410 reference failures came from 244 AgentCPU Rust-tool workloads. One additional registered Google Delta window lacked the measurement interval. Of 4,383 listed workloads, 4,344 have paired IPC and 39 have coverage records only.

Both modes use the same validated windows for each workload. We renormalize their SimPoint weights, calculate cycles per measured instruction for each window, then invert weighted CPI to obtain workload IPC. The denominator is `NODE_INST_COUNT_FETCHED`, counted at retirement for instructions marked as fetched. Rates use weighted events and probes. IPC change includes the modeled address placement and cache-prefetch behavior.

### Workload averages by suite

The suite table includes workloads with partial coverage. AgentCPU counts each measured process workload once, so its mean describes this workload inventory. A session-level estimate would also need the execution frequency and critical path of its processes.

| Suite | Workloads with IPC / listed | Paired / eligible windows | Legacy IPC | Timed IPC | IPC change¹ | L1 I / D MPKI | STLB miss | Walks / kI | Cycles / walk | PTEs / walk |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| SPECint 2017 | 20 / 20 | 156 / 156 | 2.282 | 2.209 | -4.5% | 0.16 / 12.24 | 19.0% | 1.05 | 37.3 | 1.28 |
| SPECfp 2017 | 16 / 16 | 164 / 164 | 1.873 | 1.838 | -2.2% | 0.00 / 12.04 | 32.2% | 0.45 | 46.8 | 1.08 |
| Datacenter | 7 / 7 | 110 / 110 | 1.558 | 1.431 | -9.4% | 20.50 / 12.54 | 34.3% | 5.92 | 27.6 | 1.14 |
| Google | 12 / 12 | 119 / 119 | 1.837 | 1.558 | -16.7% | 0.81 / 21.07 | 28.0% | 2.19 | 80.2 | 1.67 |
| Geekbench | 13 / 13 | 352 / 352 | 1.940 | 1.891 | -3.0% | 0.26 / 7.79 | 11.0% | 0.46 | 48.0 | 1.06 |
| AgentCPU | 4,246 / 4,285 | 7,069 / 7,479 | 1.494 | 1.407 | -9.8% | 3.39 / 5.50 | 41.9% | 1.70 | 71.0 | 1.12 |
| GAP | 30 / 30 | 192 / 192 | 0.671 | 0.620 | -12.0% | 0.00 / 44.95 | 68.6% | 30.67 | 54.7 | 1.42 |

¹ Suite IPCs are arithmetic means across workloads with a valid pair. Suite IPC change is 100 × (geometric mean of the workload timed/legacy IPC ratios − 1). Each workload counts once. Other suite columns are arithmetic means of defined workload metrics. A workload with zero walks contributes to walks/kI and has undefined cycles/walk and PTEs/walk. DTLB MPKI combines loads and stores. The local STLB miss percentage uses STLB lookups as its denominator. MPKI and kI use 1,000 measured instructions.

### Representative workloads

Each example has full listed weight and is closest to its suite’s median timed/legacy IPC ratio among fully covered workloads. Ties use the workload identifier.

| Suite · workload | Paired / listed (weight) | Legacy → timed IPC | IPC change | L1 I / D MPKI | STLB miss | Walks / kI | Cycles / walk | PTEs / walk |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| SPECint 2017 · `gcc_r_2` | 19 / 19 (100%) | 1.813 → 1.738 | -4.1% | 0.52 / 12.42 | 8.4% | 0.51 | 30.6 | 1.42 |
| SPECfp 2017 · `bwaves_r` | 11 / 11 (100%) | 0.946 → 0.937 | -0.9% | 0.00 / 2.25 | 52.6% | 0.53 | 47.4 | 1.00 |
| Datacenter · `xgboost` | 12 / 12 (100%) | 0.069 → 0.064 | -7.8% | 88.27 / 5.81 | 93.8% | 34.94 | 34.0 | 1.00 |
| Google · `sierra.a.4` | 10 / 10 (100%) | 1.945 → 1.601 | -17.7% | 1.06 / 14.48 | 27.2% | 1.24 | 101.1 | 1.68 |
| Geekbench · `structure_motion` | 33 / 33 (100%) | 1.623 → 1.591 | -2.0% | 0.00 / 3.32 | 25.1% | 0.10 | 40.0 | 1.01 |
| AgentCPU · `coderust_bat2393_tools_tr_215` | 1 / 1 (100%) | 0.743 → 0.692 | -6.9% | 1.45 / 2.76 | 94.6% | 0.93 | 65.8 | 1.04 |
| GAP · `bfs_urand` | 7 / 7 (100%) | 0.323 → 0.301 | -6.8% | 0.00 / 49.22 | 42.3% | 18.80 | 21.1 | 1.18 |

### Reading the complete data

The complete download has 8,766 rows, one per workload and configuration, and all 123 original columns. A workload key is `(suite, subsuite, workload)`. Use `paired_weight / original_listed_weight` for coverage. Empty measurements indicate missing pairs or undefined ratios. The historical export includes columns for experimental translation prefetchers that were disabled in these runs. The review implements demand translation.

The per-workload file includes separate fetch/load/store L1 and STLB rates, deepest PWC hit or miss, logical reads by radix level, L1D hits, merged requests, fills served by L2/LLC/DRAM, latency buckets, translation blocking and PTE/data evictions in both directions. Fetch lookups can include mapped speculative accesses. The suite CSV additionally gives the arithmetic mean of per-workload IPC changes, full/partial coverage counts and sample counts for metrics with undefined observations in any suite (`n_defined_*`).

## Revisions

The campaign used upstream `28faed3`, translation implementation `52da6ee`, and later the operation-pool fix from `5fffd73`. Reused pilot runs retain their original builds. The later executable’s SHA-256 is `08732b92d06f6b0203cd1916a726ee690bea9fbb866e307f9419421be2deaff6`. The review uses upstream `efb3d80` plus the separate accounting prerequisite `d856d4c`. The simulator source validated at `172e413` is identical to the source in this review.

[open-pr]: https://github.com/litz-lab/scarab/compare/main...tlb-reference-identity?quick_pull=1&title=Model+demand+TLBs+and+cacheable+page+walks+in+Scarab&body=Demand+translation+for+fetch,+load+and+store+on+memtrace+and+Pin.+The+default+is+perfect.+Use+timed_walk+for+cacheable+page+walks+or+fixed_walk+for+the+150-cycle+control.%0A%0A%2A%2ALookup,+fill+and+eviction%2A%2A%0A-+The+split+L1+ITLB/DTLB+have+128/64+entries,+four+ways,+one+cycle.+A+hit+checks+permissions,+returns+frame+plus+page+offset+and+updates+local+replacement+state.+On+a+miss,+same-core+requests+for+the+same+ASID+and+VPN+can+join+one+outstanding+translation+across+I+and+D.%0A-+The+unified+STLB+has+1,024+entries,+eight+ways,+eight+cycles.+A+hit+updates+replacement+state+and+fills+each+participating+L1.+A+miss+queues+a+walk.+The+STLB+is+non-victim.+L1+eviction+discards+the+local+copy.+After+STLB+eviction,+resident+L1+copies+remain+usable.+The+backing+page+mapping+survives+both.%0A-+Four+walkers,+one+new+walk+per+cycle.+Three+parallel+prefix+caches+%284/8/16+entries%29+select+the+deepest+match.+A+full+miss+or+a+shallow/middle/deep+hit+leaves+4/3/2/1+dependent+PTE+reads.+Each+intermediate+PTE+can+fill+its+prefix+cache.+The+leaf+fills+the+STLB+and+all+participating+L1s.%0A-+Eight-byte+PTEs+use+64-byte+physical+lines+through+L1D,+including+instruction+walks.+L1D+hits+pay+cache+latency.+Misses+use+the+ordinary+L2/LLC/DRAM+path.+Busy+resources+retry.+Different+translations+can+merge+on+one+outstanding+PTE+line+and+consume+different+entries+from+its+fill.%0A%0A%2A%2AMapping+and+validation.%2A%2A+48-bit+VAs,+4+KiB+pages,+synthetic+four-level+tables,+identity+application+frames+for+ordinary+core-0+single-process+runs.+Physical+layout+can+affect+IPC.+Cold/same/adjacent+pages+needed+4/0/1+PTE+reads.+Pin+and+memtrace+each+produced+131+walks+and+137+reads.+Cold+and+warm+checks+each+matched+12,889+legacy+and+13,189+timed+fields.+The+separate+EIP+fix+passed+its+45,063-instruction+two-process+test.%0A%0A%2A%2ASuite+workload+averages%2A%2A%0A%0A%7C+Suite+%7C+Workloads+%7C+Mean+IPC+legacy+/+timed+%7C+Geomean+IPC+change+%7C+Walks/kI+%7C%0A%7C---%7C---:%7C---:%7C---:%7C---:%7C%0A%7C+SPECint+2017+%7C+20+%7C+2.282+/+2.209+%7C+-4.5%25+%7C+1.05+%7C%0A%7C+SPECfp+2017+%7C+16+%7C+1.873+/+1.838+%7C+-2.2%25+%7C+0.45+%7C%0A%7C+Datacenter+%7C+7+%7C+1.558+/+1.431+%7C+-9.4%25+%7C+5.92+%7C%0A%7C+Google+%7C+12+%7C+1.837+/+1.558+%7C+-16.7%25+%7C+2.19+%7C%0A%7C+Geekbench+%7C+13+%7C+1.940+/+1.891+%7C+-3.0%25+%7C+0.46+%7C%0A%7C+AgentCPU+%7C+4,246+%7C+1.494+/+1.407+%7C+-9.8%25+%7C+1.70+%7C%0A%7C+GAP+%7C+30+%7C+0.671+/+0.620+%7C+-12.0%25+%7C+30.67+%7C%0A%0AWithin+a+workload,+IPC+is+the+reciprocal+of+CPI+weighted+over+paired+SimPoints.+Each+measured+workload+counts+once+per+suite.+8,162+of+8,572+eligible+windows+paired.%0A%0A%5BWorkload+CSV%5D%28https://raw.githubusercontent.com/litz-lab/scarab/tlb-pr-materials/weighted-by-workload.csv%29+%C2%B7+%5BSuite+CSV%5D%28https://raw.githubusercontent.com/litz-lab/scarab/tlb-pr-materials/suite-averages.csv%29+%C2%B7+%5BReference,+Sniper+mapping,+validation+and+examples%5D%28https://github.com/litz-lab/scarab/blob/tlb-pr-materials/README.md%23what-a-demand-translation-updates%29+%C2%B7+%5BWalker+source%5D%28https://github.com/litz-lab/scarab/blob/b53455c/src/memory/tlb.cc%29%0A%0ACampaign+base+28faed3,+model+52da6ee,+later+fix+5fffd73.+Review+fork+point+efb3d80,+prerequisite+d856d4c,+simulator+source+tested+at+172e413.

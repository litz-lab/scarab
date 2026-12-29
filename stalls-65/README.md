# Translation stalls and page-size sensitivity

[Scarab PR 847](https://github.com/litz-lab/scarab/pull/847) · December 2026

Two experiments address [the review request](https://github.com/litz-lab/scarab/pull/847#issuecomment-8029095624). The first compares whole-program hardware measurements with weighted 4 KiB trace windows for **65 inputs**. The second compares **12 of those inputs** in Scarab with translation disabled, with 4 KiB pages and with 2 MiB pages. Maxwell used 4 KiB pages throughout.

## Translation stalls on 65 inputs

Scarab observed translation blocking fetch or retirement for **4.65% of cycles on average** and **2.86% at the median**. Load translation was the largest contributor on 59 inputs. The two systems measure delay differently, so the columns below answer distinct questions.

| Source | Maxwell estimated delay, % of cycles | Scarab observed stalls, % of cycles | Maxwell cycles per 1,000 instructions | Scarab cycles per 1,000 instructions |
|---|---:|---:|---:|---:|
| Instruction fetch | 0.092 | 0.047 | 0.67 | 0.26 |
| Load | 11.773 | 4.157 | 135.86 | 120.48 |
| Store | 1.886 | 0.449 | 23.83 | 13.11 |
| Combined, counting overlap once | Unavailable | **4.653** | Unavailable | **133.84** |

Each column averages per-input values. The median combined stall count was 23.79 cycles per 1,000 instructions. The mean is higher because several graph inputs have long stall times per instruction.

### What Scarab counts

- **Fetch.** `TLB_ITLB_STALL_CYCLES` counts cycles when both fetch outputs are empty and the head fetch target still awaits a required on-path translation after its ordinary lookup time. Waiting only on speculative instructions does not qualify.
- **Retirement.** `TLB_LOAD_RETIRE_STALL_CYCLES` and `TLB_STORE_RETIRE_STALL_CYCLES` count cycles with no retirement when the oldest instruction is a load or store whose translation poll failed that cycle. Recovery, redirect and cache-line service after translation are excluded.
- **Overlap.** `TLB_STALL_ANY_CYCLES` equals the sum of those three counts minus `TLB_STALL_OVERLAP_CYCLES`. Only one instruction can head the reorder buffer. Work elsewhere in the pipeline can continue during a stage stall. The combined count does not measure the speedup available from eliminating translation.

### What Maxwell estimates

On Maxwell (Intel Xeon Bronze 3106), a single grouped user-mode `perf stat` pass recorded the following seven programmable events plus cycles and instructions for each single-threaded input. The estimates follow Intel's Skylake Xeon formulas. Divide each numerator by unhalted cycles for a fraction or by retired instructions in thousands for cycles per thousand instructions.

| Estimate | Numerator |
|---|---|
| [Instruction proxy](https://github.com/intel/perfmon/blob/main/SKX/metrics/skylakex_metrics.json#L3093-L3111) | `ICACHE_TAG.STALLS` |
| [Load delay](https://github.com/intel/perfmon/blob/main/SKX/metrics/skylakex_metrics.json#L4518-L4549) | `min(9 × load_hit + load_active, max(mem_any − l1d_miss, 0))` |
| [Store delay](https://github.com/intel/perfmon/blob/main/SKX/metrics/skylakex_metrics.json#L6357-L6393) | `9 × store_hit + store_active` |

- `load_hit` and `store_hit` are `DTLB_LOAD_MISSES.STLB_HIT:c1` and `DTLB_STORE_MISSES.STLB_HIT:c1`. Raw encodings `r1002008` and `r1002049` set CMASK to one and count cycles with at least one hit.
- `load_active` and `store_active` are `DTLB_LOAD_MISSES.WALK_ACTIVE` and `DTLB_STORE_MISSES.WALK_ACTIVE`.
- `mem_any` and `l1d_miss` are `CYCLE_ACTIVITY.CYCLES_MEM_ANY` and `CYCLE_ACTIVITY.CYCLES_L1D_MISS`.

The [instruction event](https://github.com/intel/perfmon/blob/main/SKX/events/skylakex_core.json#L2943-L2973) includes L1 instruction-cache tag stalls. The data estimates allow for potential delay even when older instructions can retire. These counters do not identify overlap across the three estimates, so the hardware total is unavailable.

The load cap limited **20 inputs**, including 17 of 29 GAP inputs. On `pr_urand`, the two cycle-activity counters gave a slightly negative difference, so Intel's formula returned zero despite load walks being active for 99.20% of cycles. We retained and flagged this input. Removing it changes the load-delay versus load-retirement rank correlation from 0.452 to 0.448. On `mcf_r`, load walk activity was similar (2.26% on Maxwell and 2.12% in Scarab), yet the nine-cycle STLB term added 18.07 points to Intel's estimate. The resulting hardware estimate was 20.33%, while load translation blocked simulated retirement for 2.60% of cycles.

### How closely does translation activity agree?

| Mean share of cycles | Maxwell | Scarab | Spearman ρ |
|---|---:|---:|---:|
| Load STLB hit | 1.104% | 0.593% | 0.954 |
| Store STLB hit | 0.133% | 0.055% | 0.870 |
| Load walk active | 15.051% | 11.188% | 0.952 |
| Store walk active | 0.687% | 0.241% | 0.818 |

An active cycle has at least one walker occupied by that request type. Scarab attributes a merged walk to its first requester. A one-port STLB with a fixed eight-cycle lookup can complete at most one lookup per cycle, so the simulated hit counts equal hit cycles here. The earlier hardware study counted individual STLB hits on 32 inputs. This pass measured load and store hit **cycles** on all 65.

Scarab generally ranks inputs with high load translation activity similarly to Maxwell, although the mean levels differ. Load walk activity on `bfs_urand` was 42.12% on Maxwell and 7.28% in Scarab. The gap can reflect differences in simulation and sampling. These data cannot separate those effects.

| Suite | Inputs | Scarab combined stall share | Maxwell load walk active | Scarab load walk active | Largest Scarab stall share |
|---|---:|---:|---:|---:|---|
| SPECint | 20 | 3.23% | 3.39% | 2.24% | omnetpp_r, 8.40% |
| SPECfp | 16 | 1.16% | 0.92% | 1.96% | lbm_r, 3.64% |
| GAP | 29 | 7.56% | 30.89% | 22.45% | tc_urand, 28.89% |

All nine inputs exceeding 10% simulated stalls were GAP inputs. The three largest were `tc_urand` (28.89%), `bc_urand` (22.77%) and `bc_twitter` (19.43%).

## Three-way comparison on 12 inputs

We matched 90 SimPoints from four inputs per suite, comprising 30 SPECint, 43 SPECfp and 17 GAP windows. The two timed runs use identical TLB geometry and one uniform page size for code and data. They isolate page-size sensitivity at fixed TLB capacity. The simulated configuration does not model mixed page sizes or dedicated large-page TLBs.

| Metric | No modeled TLB | Timed 4 KiB | Timed 2 MiB |
|---|---:|---:|---:|
| Geometric mean IPC relative to legacy | 1.000 | 0.917 | 0.986 |
| IPC change relative to legacy | — | −8.27% | −1.39% |
| Median load DTLB misses per 1,000 instructions | — | 10.206 | 0.125 |
| Median STLB misses per 1,000 instructions | — | 0.761 | 0.00046 |
| Median PTE reads per 1,000 instructions | — | 1.043 | 0.00046 |
| Median translation stall share | — | 3.294% | 0.019% |

The archived `--tlb_mode perfect` control uses legacy address scrambling for memory requests and legacy cache-prefetch behavior. Timed translation uses identity mapping for application pages here. Legacy IPC provides a system baseline. It does not bound performance or isolate the cost of translation. At 2 MiB, `bc_road` and `mcf_r` slightly exceeded legacy IPC (+0.28% and +0.09%), while `fotonik3d_r` remained 9.47% below it. Dashes and blank translation metrics indicate that legacy mode bypasses the model.

All 12 inputs gained IPC at 2 MiB relative to 4 KiB. The **median paired gain was 4.00%** and the **geometric mean gain was 7.50%**. PageRank gained 0.29% on the road graph and 56.80% on the uniform-random graph. On `pr_urand`, load DTLB misses per thousand instructions remained high (179.21 to 139.56), while STLB misses dropped from 166.875 to 0.00038 as the same STLB covered more memory. Three windows carrying 98.56% of the input weight each gained over 57%. Omitting this input as a sensitivity check gives a 3.87% geometric mean gain and a 3.99% median. On the instruction side, `gcc_r` fell from 0.565 ITLB misses per thousand instructions to zero in the measured intervals.

### Page-walk checks

A cold walk needs four dependent reads at 4 KiB and three at 2 MiB. At 2 MiB the page directory (PD) supplies the leaf, so there is no child page table (PT) or PD-prefix lookup. Across the 90 warmed 2 MiB windows, 58 recorded completed walks. The raw totals show **18,988 completed walks**, 18,988 PD reads, zero PT reads and zero PD-prefix hits. The 11,393 page-directory-pointer prefix hits left one read each and the 7,595 root prefix hits left two each, accounting for 26,583 logical reads. Neither page size recorded a full prefix-cache miss after warmup on this panel. Cold-walk depth was tested separately.

## Configuration, aggregation and validation

The [model tests](https://github.com/litz-lab/scarab/blob/4bff24865b0193052df65430c1c47fbb4d1e4be0/src/test/tlb_model_test.cc#L121-L215) exercise the 2 MiB leaf, cross-page accesses, invalidation, merged walks and simultaneous stalls. [Scarab’s documentation](https://github.com/litz-lab/scarab/blob/4bff24865b0193052df65430c1c47fbb4d1e4be0/docs/tlb.md#translation-stalls) gives the precise counter conditions.

- **Timed runs.** The Golden Cove core used the Skylake Xeon sensitivity settings. These include a 128-entry 8-way ITLB, 64-entry 4-way DTLB, 1,536-entry 12-way STLB and two concurrent walkers. The reference configuration elsewhere in the PR has four walkers. The measured build uses base `496919e` plus the source patch identified by SHA-256 prefix `b63c020bc2`. The source diff matches [the published simulator revision](https://github.com/litz-lab/scarab/tree/4bff24865b0193052df65430c1c47fbb4d1e4be0/src). The [verification record](verified.json) gives the executable hash.
- **Legacy control.** The earlier `--tlb_mode perfect` campaign used upstream base `28faed3` with the operation-pool fix `5fffd73`. Its executable SHA-256 is `08732b92d06f6b0203cd1916a726ee690bea9fbb866e307f9419421be2deaff6`. All 90 controls matched trace paths, window IDs, weights, Golden Cove parameter files, warmup and instruction limits. The page-size comparison reuses 90 of the 504 timed 4 KiB windows.
- **Aggregation.** For each window we subtracted totals at the 50-million-instruction warmup boundary from final totals for a nominal 10 million measured instructions. We divided each count by the window's own measured `NODE_INST_COUNT_FETCHED`, then weighted the rates by normalized SimPoint weight. IPC is the reciprocal of weighted cycles per instruction (CPI). A cycle share divides weighted events per instruction by weighted CPI. Means across inputs give each input equal weight. Spearman correlations assign tied values their mean rank.
- **Validation.** All 504 timed 4 KiB windows reproduced their archived cycle counts and all common counters. All 65 hardware inputs passed output checks and showed 4 KiB pages in sampled mappings with transparent huge pages disabled. All 585 hardware readings ran for 100% of the measurement interval. Three attempts that ran out of memory were replaced by validated retries. Each input has one accepted hardware pass, so the study does not estimate run-to-run variance.

## Data files

| Files | Contents |
|---|---|
| [Three-way IPC](ipc-three-way.csv), [three-way metrics](metrics-three-way.csv), [three-way windows](windows-three-way.csv) | 12 input comparisons, 36 configuration summaries and 270 measured intervals. Cache counters use on-path accesses. L2 and LLC correspond to Scarab's MLC and L1 counters. |
| [Page sizes](page-size.csv), [simulated inputs](simulated.csv), [timed windows](windows.csv) | Paired page-size effects, 77 input configurations and raw deltas for the 594 timed windows. |
| [Paired systems](paired.csv), [stall summaries](stalls.csv), [correlations](summary.csv) | 65 hardware and simulator pairs, per-suite delay statistics and workload rankings. |
| [Hardware events](native-events.csv), [hardware estimates](native.csv), [flagged measurements](native-anomalies.csv) | Event names and encodings, raw counts, running percentages, estimates and validation notes. |
| [Formula components](components.csv), [cap sensitivity](load-sensitivity.csv) | The uncapped index is nine times the STLB hit-cycle share plus walk activity, expressed per 100 cycles. It can exceed 100. Only Maxwell supplies the two counters needed for the load cap. |

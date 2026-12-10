# Address translation in Scarab

The CMP model accepts `--tlb_mode perfect`, `fixed_walk` and `timed_walk`. The default `perfect` runs the legacy memory path. Both modeled modes translate instruction fetches, loads and stores. Memtrace and Pin share the MMU. A model run can use the usual Golden Cove parameters, for example

```sh
cp src/PARAMS.golden_cove /path/to/run/PARAMS.in
cd /path/to/run
/path/to/scarab --frontend memtrace --cbp_trace_r0 /path/to/trace.zip \
  --ibtb_mech ittage --roi_marker_dump 0 --tlb_mode timed_walk
```

## Reference configuration

| Structure | Default |
|---|---|
| Address space | 48 VA bits, four levels, 4 KiB pages, 512 eight-byte entries per table |
| L1 ITLB | 128 entries, 4 ways, one cycle, one lookup port, eight distinct outstanding misses |
| L1 DTLB | 64 entries, 4 ways, one cycle, eight distinct outstanding misses, shared by loads and stores |
| L2 TLB | Per-core unified STLB, 1,024 entries, 8 ways, eight cycles, one lookup per cycle and 16 miss slots |
| Walk engine | Four walkers, one new walk per cycle. The fixed control charges 150 cycles per walk |
| Page-walk caches | Fully associative LRU prefix arrays of 4, 8 and 16 entries, probed in parallel at 1, 1 and 2 cycles. The deepest hit supplies the table base |
| Next-VPN | Off on both sides. Each enabled side has a 64-entry FIFO completion buffer with two-cycle lookup and one write per cycle. The shared issue queue holds 16 candidates and issues up to one per cycle |

Set `--itlb_repl`, `--dtlb_repl` or `--stlb_repl` to `lru`, `tree_plru`, `srrip`, `drrip`, `brrip`, `random` or `itp`. Tree-PLRU needs a power-of-two way count. iTP supports eight and twelve ways, with instruction insertion/data promotion parameters N=3, M=5 and N=4, M=8 respectively. For the paper geometry use `--itlb_entries 64 --stlb_entries 1536 --stlb_assoc 12 --stlb_repl itp`. The DTLB already has 64 entries. All levels default to LRU.

Use `--tlb_ideal_side i|d|both` with a modeled mode for ideal-side comparisons under the same physical layout. Set `--itlb_prefetch next_vpn` and `--dtlb_prefetch next_vpn` independently. On a demand STLB miss the predictor proposes one successor. A prefetch requires a previously materialized mapping, even if the trace contains a later reference to that VPN. The last walker is reserved for demand when the walker count exceeds one. On a single walker queued demand has priority. A demand colliding with a prefetch promotes the outstanding walk.

## Addresses and timing

A demand maps a page on its first observed use. Application frames default to identity for the single process. `--tlb_mapping seeded --tlb_mapping_seed N` selects a reproducible bijection. `--tlb_table_seed N` independently selects the table-frame layout. The simulator allocates table nodes sparsely, and the walker reads the PTE at the physical address of its slot. App and table frames occupy disjoint regions. Cache/MSHR transport retains Scarab's core tag. Ramulator sees the simulated physical line and applies its configured DRAM capacity mapping.

Process identities in an interleaved core-sharded memtrace are distinct. A separate sorted address scan reserves private frame numbers for such inputs while leaving mapping visibility demand-driven. Independent input shards use separate address spaces. Explicit shared frames can be supplied through the functional page-table interface. Resident user pages have assumed read, write and execute access unless explicit mapping attributes are supplied. The model uses synthetic page tables and the benchmark's application reference stream. A capture of OS page faults, permission changes, shootdowns, accessed/dirty-bit writes or huge-page promotion would require additional inputs. `tlb_invalidate` is available to a caller with a known invalidation.

The ITLB gates distribution from the fetch queue on both I-cache and uop-cache paths. A fetch target may contain an observed prefix and a fabricated speculative suffix. The MMU handles each touched page according to the evidence for that page. The DTLB takes dynamic operand addresses after address generation and uses recorded operand sizes when present. A miss parks the op until it can re-enter the data stage. Page-spanning accesses can reach discontiguous frames. Extra cache-line fragments complete before the first-line access wakes the architectural operation. This serial fragment service is a timing assumption.

Each timed walk probes the prefix arrays and issues dependent eight-byte PTE reads as 64-byte physical cache-line requests. The reads compete for L1D ports, MSHRs, cache capacity, writebacks and DRAM service. A returning PTE line can satisfy several walkers. Functional warmup trains the TLBs and PWCs, places PTEs in the data hierarchy and uses already visible addresses for next-VPN. It groups instruction translations once per macroinstruction and page. A fabricated access to an unknown mapping and a virtual ordinary cache prefetch lacking resident translation are counted separately.

## Measurements and tests

`memory.stat.0.csv` contains translation events split by fetch, load and store. Use the measured instruction denominator for MPKI. `TLB_WALK_START` and `TLB_WALK_COMPLETE` can differ at an instruction cutoff. `TLB_PTW_READ` counts logical PTE reads including line merges. `TLB_PTW_BYTES` counts bytes returned from below L1D. `TLB_PTW_DRAM` counts completed lower-level PTE fills served from memory. `TLB_PTW_EVICTS_DATA` and `TLB_DATA_EVICTS_PTW` count physical L1D displacements. The optional `--tlb_shadow_l1d 1` tracks an LRU L1D without PTE allocations to diagnose later demand misses. The shadow receives the observed allocation stream and does not rerun the pipeline. `TLB_FETCH_L1_HIT` includes hits on mapped speculative fetches. Native PMU events and simulated lookup counts use different attribution rules.

From the checkout, after building an optimized or Debug CMake Makefiles configuration, use

```sh
python3 src/test/run_tlb_model_test.py /path/to/build
python3 src/test/check_tlb_legacy.py /path/to/original/run /path/to/disabled/run
```

The exact-timing harness links the simulator's MMU and cache replacement code and substitutes a deterministic PTE memory adapter. The integrated tests use the real cache and Ramulator path. `src/test/tlb_frontends.s` runs as a static, freestanding Pin and DynamoRIO fixture. `src/test/tlb_pages.c` and `src/test/run_tlb_calibration.py` provide instruction-page rings, dependent data-page chases and mixed capacity sweeps. The calibration runner accepts `capture`, `simulate` and `native`. Supply the same compiled binary, iteration count and output directory to all three.

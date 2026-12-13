This PR adds an opt-in model for instruction and data address translation in Scarab’s memtrace and Pin frontends. Existing configurations use `--tlb_mode perfect`. Use `--tlb_mode timed_walk` to model TLB misses and cacheable page walks.

**Files**

- [Implementation guide](https://github.com/litz-lab/scarab/blob/8c1e51b2a1d9626ead4df1adc9df5f1147cbfa32/docs/tlb.md) · [TLB and walker code](https://github.com/litz-lab/scarab/blob/8c1e51b2a1d9626ead4df1adc9df5f1147cbfa32/src/memory/tlb.cc) · [Radix page table](https://github.com/litz-lab/scarab/blob/8c1e51b2a1d9626ead4df1adc9df5f1147cbfa32/src/memory/page_table.cc)
- [Results by suite](https://github.com/litz-lab/scarab/blob/608b81fb3fbb2ce6a7446fe9c0e16dbe28137062/PR-description.md#workload-averages-by-suite) · [L1D, L2 and LLC comparisons](https://github.com/litz-lab/scarab/blob/608b81fb3fbb2ce6a7446fe9c0e16dbe28137062/PR-description.md#ordinary-cache-misses-and-page-table-traffic)
- [Download suite averages (CSV)](https://raw.githubusercontent.com/litz-lab/scarab/608b81fb3fbb2ce6a7446fe9c0e16dbe28137062/suite-averages.csv) · [Download all workload results (CSV, 13 MB)](https://raw.githubusercontent.com/litz-lab/scarab/608b81fb3fbb2ce6a7446fe9c0e16dbe28137062/weighted-by-workload.csv)

**Reference model.** Each core has a 128-entry ITLB, a 64-entry DTLB and a shared 1,024-entry second-level TLB (STLB), all using LRU by default. An STLB hit fills the requesting L1 TLB. An STLB miss starts a four-level walk for a 4 KiB page. Three page-walk caches can skip upper levels. The remaining PTE reads go through L1D, L2, LLC and DRAM as needed. Up to four walks can overlap. The EIP change keeps its virtual instruction predictions associated with the correct physical cache lines.

**Validation.** A cold page, a repeat access and an adjacent page required 4, 0 and 1 additional PTE reads. The same test program produced 131 walks and 137 PTE reads in both frontends. Cold and warm runs with translation disabled reproduced the legacy counters.

**Results.** The Golden Cove memtrace comparison covers 4,344 workloads and 8,162 paired windows on campaign base `28faed3`. Within each workload, both modes use the same windows and renormalized SimPoint weights. The timed configuration also changes address placement and cache-prefetch behavior, so the IPC difference includes those effects. Ordinary single-process runs on core 0 use identity application frames. [Mapping assumptions and Sniper comparison](https://github.com/litz-lab/scarab/blob/608b81fb3fbb2ce6a7446fe9c0e16dbe28137062/PR-description.md#address-mapping)

<details>
<summary>IPC and completed page walks by suite</summary>

| Suite | Workloads | Legacy IPC | Timed IPC | IPC change | Timed walks / 1,000 instructions |
|---|---:|---:|---:|---:|---:|
| SPECint 2017 | 20 | 2.282 | 2.209 | -4.5% | 1.05 |
| SPECfp 2017 | 16 | 1.873 | 1.838 | -2.2% | 0.45 |
| Datacenter | 7 | 1.558 | 1.431 | -9.4% | 5.92 |
| Google | 12 | 1.837 | 1.558 | -16.7% | 2.19 |
| Geekbench | 13 | 1.940 | 1.891 | -3.0% | 0.46 |
| AgentCPU | 4,246 | 1.494 | 1.407 | -9.8% | 1.70 |
| GAP | 30 | 0.671 | 0.620 | -12.0% | 30.67 |

Suite IPCs are arithmetic means. IPC change is the geometric mean of workload timed/legacy ratios, expressed as a percentage change. Each measured workload counts once. AgentCPU rows represent individual process workloads.

</details>

# Maxwell and Scarab comparison on 65 verified workload inputs

Collection closed on December 20, 2026. The cohort contains 20 SPECint, 16 SPECfp and 29 GAP inputs. The graphs for sssp_urand matched, but its trace-code check was pending at closure. Its measurements are archived separately from this comparison.

Maxwell measured the registered single-thread command on a Skylake core with 4 KiB application pages. Scarab used instruction-weighted SimPoints and a Golden Cove core model. The primary comparison uses Skylake TLB geometry and two walker slots. Each workload contributes the median of its available hardware passes. Each suite statistic gives each included workload equal weight.

![Maxwell and Scarab IPC and walk rates for 65 verified inputs](comparison.png)

## Workload order and absolute error

The correlations are Spearman rank correlations. The last two columns give the median absolute percentage error per input relative to Maxwell. Walk rates count completed walks per 1,000 instructions.

| Suite | Inputs | IPC ρ | Total walks ρ | Load walks ρ | Store walks ρ | Fetch walks ρ | IPC error | Total walk error |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| All | 65 | 0.948 | 0.967 | 0.962 | 0.790 | 0.496 | 27.8% | 13.3% |
| SPECint | 20 | 0.950 | 0.983 | 0.986 | 0.873 | 0.800 | 18.2% | 16.2% |
| SPECfp | 16 | 0.818 | 0.906 | 0.850 | 0.665 | 0.460 | 30.6% | 95.9% |
| GAP | 29 | 0.925 | 0.984 | 0.985 | 0.875 | -0.008 | 31.4% | 8.2% |

## Translation settings on the same 65 inputs

| Scarab settings | IPC ρ | IPC error | Total walks ρ | Total walk error |
|---|---:|---:|---:|---:|
| Research reference | 0.945 | 27.9% | 0.970 | 29.2% |
| Skylake TLB geometry | 0.945 | 27.9% | 0.967 | 13.3% |
| Two walker slots | 0.948 | 27.8% | 0.970 | 29.2% |
| Skylake TLB geometry and two slots | 0.948 | 27.8% | 0.967 | 13.3% |

## Interpretation and available counters

Scarab reports fewer store walks than Maxwell on 60 of 65 inputs. SPECfp has a total-walk rank correlation above 0.90 but a median absolute percentage error above 95%. For example, fotonik3d_r measures 0.83 walks per 1,000 instructions on Maxwell and 3.00 in Scarab. Small hardware rates can also inflate percentage errors.

The cohort contains 199 accepted hardware passes. 37 inputs have three primary measurements and 28 have one. Walks and IPC are available for every input. STLB and service statistics use the inputs and repeats available in the corresponding counter group.

| Hardware counter group | Inputs | Accepted passes |
|---|---:|---:|
| IPC and completed walks | 65 | 139 |
| Second-level TLB hits | 32 | 36 |
| Load walk service | 2 | 6 |
| Store walk service | 2 | 6 |
| Instruction walk service | 2 | 6 |
| Memory events | 2 | 6 |

All six groups were collected in triplicate for mcf_r and pr_road. Active walk cycles can overlap execution. Cycles per walk divide pending walker cycles by completions. Individual page-walk-cache hits and cache levels serving PTEs are reported by Scarab alone. A blank simulator cell in the detailed data indicates that a comparable counter or defined denominator was unavailable.

## Data

- [All 65 workload measurements](workloads.csv) and [SimPoint and code-match coverage](coverage.csv)
- [Suite correlations, averages and errors](suite-comparisons.csv) and [simulated IPC and walk-rate sensitivity](simulator-sensitivity.csv)
- [Detailed counters, including repeat ranges](counter-comparisons.csv) and [raw hardware events by pass](raw-events.csv)
- [Weighted simulated counters for four configurations](by-workload.csv) and [per-SimPoint data](by-window.csv)

"""Exercise instruction-cache prefetchers on an interleaved multi-process trace."""
import argparse
import csv
from pathlib import Path
import shutil
import subprocess
from tempfile import TemporaryDirectory

parser = argparse.ArgumentParser()
parser.add_argument("scarab", type=Path)
parser.add_argument("trace", type=Path, help="core-sharded memtrace ZIP with interleaved processes using overlapping virtual pages")
args = parser.parse_args()
binary = args.scarab.resolve()
trace = args.trace.resolve()
params = Path(__file__).resolve().parents[1] / "PARAMS.golden_cove"

prefetchers = ("fdip", "djolt", "fnlmma", "eip")
required = {"ICACHE_HIT_total_count", "ICACHE_FILL_total_count", "TLB_WALK_COMPLETE_total_count"}
for selected in prefetchers:
    with TemporaryDirectory() as tmp:
        case = Path(tmp)
        shutil.copyfile(params, case / "PARAMS.in")
        cmd = [str(binary), "--frontend", "memtrace", "--cbp_trace_r0", str(trace),
               "--inst_limit", "100000", "--ibtb_mech", "ittage", "--roi_marker_dump", "0",
               "--tlb_mode", "timed_walk",
               "--wp_collect_stats", "1"]
        for name in prefetchers:
            cmd.extend(["--" + name + "_enable", "1" if name == selected else "0"])
        subprocess.run(cmd, cwd=case, check=True, stdout=subprocess.DEVNULL, timeout=120)
        with (case / "memory.stat.0.csv").open() as stats:
            exercised = {row[0] for row in csv.reader(stats)
                         if len(row) == 3 and row[0] in required and int(row[2]) > 0}
        if exercised != required:
            raise SystemExit(f"{selected}: trace did not exercise {sorted(required - exercised)}")
        print(f"{selected}: passed with timed translation")

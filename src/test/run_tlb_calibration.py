"""Capture, simulate or measure the same deterministic x86 page-capacity sweep."""
import argparse
import csv
import os
from pathlib import Path
import shutil
import subprocess

p = argparse.ArgumentParser()
p.add_argument("action", choices=("native", "capture", "simulate"))
p.add_argument("directory", type=Path)
p.add_argument("--program", required=True, type=Path)
p.add_argument("--dr", type=Path, help="DynamoRIO distribution")
p.add_argument("--scarab", type=Path)
p.add_argument("--params", type=Path)
p.add_argument("--cpu", type=int, default=0)
p.add_argument("--iterations", type=int, default=32768)
a = p.parse_args()
root = a.directory.resolve()
root.mkdir(parents=True, exist_ok=True)
exe = a.program.resolve()


def simulate(case, path):
    shutil.copyfile(a.params, case / "PARAMS.in")
    args = [str(a.scarab.resolve()), "--frontend", "memtrace", "--cbp_trace_r0", str(path),
            "--ibtb_mech", "ittage", "--roi_marker_dump", "0", "--tlb_mode", "timed_walk"]
    with (case / "sim.log").open("w") as out:
        subprocess.run(args, cwd=case, stdout=out, stderr=subprocess.STDOUT, check=True)
    counters = {}
    for filename in ("core.stat.0.csv", "memory.stat.0.csv"):
        with (case / filename).open() as inp:
            for row in csv.reader(inp):
                if len(row) == 3:
                    counters[row[0]] = row[2].strip()
    return [counters[key] for key in ("Cumulative_Instructions", "Cumulative_Cycles",
             "TLB_FETCH_STLB_HIT_count", "TLB_LOAD_STLB_HIT_count", "TLB_FETCH_STLB_LOOKUP_count",
             "TLB_LOAD_STLB_LOOKUP_count", "TLB_WALK_COMPLETE_count")]


def native(case, argv):
    values = {}
    for kind, prefix in (("i", "itlb_misses"), ("d", "dtlb_load_misses")):
        events = ["instructions:u", "cycles:u", prefix + ".stlb_hit_4k:u", prefix + ".walk_completed_4k:u"]
        dest = case / ("perf-" + kind + ".csv")
        with dest.open("w") as out:
            subprocess.run(["taskset", "-c", str(a.cpu), "perf", "stat", "-r", "3", "-x,",
                            "-e", ",".join(events), "--", *argv], stdout=subprocess.DEVNULL,
                           stderr=out, check=True, env={**os.environ, "LC_ALL": "C"})
        for row in csv.reader(dest.open()):
            if len(row) >= 6 and row[2] in events:
                values[row[2]] = int(row[0])
    return [values[k] for k in ("instructions:u", "cycles:u", "itlb_misses.stlb_hit_4k:u",
            "dtlb_load_misses.stlb_hit_4k:u", "itlb_misses.walk_completed_4k:u",
            "dtlb_load_misses.walk_completed_4k:u")]


def capture(case, argv):
    dr = a.dr.resolve()
    with (case / "capture.log").open("w") as out:
        subprocess.run([str(dr / "bin64/drrun"), "-t", "drcachesim", "-offline", "-outdir", ".",
                        "--", *argv], cwd=case, stdout=out, stderr=out, check=True)
        directory, = case.glob("drmemtrace*.dir")
        subprocess.run([str(dr / "tools/bin64/drcachesim"), "-indir", str(directory),
                        "-simulator_type", "basic_counts"], cwd=case, stdout=out, stderr=out, check=True)


headers = {"simulate": ["instructions", "cycles", "i_stlb_hits", "read_stlb_hits",
                        "i_stlb_lookups", "read_stlb_lookups", "all_walks"],
           "native": ["instructions", "cycles", "i_stlb_hits", "read_stlb_hits",
                      "i_4k_walks", "read_4k_walks"], "capture": []}
with (root / (a.action + ".csv")).open("w") as out:
    writer = csv.writer(out)
    writer.writerow(["mode", "pages", *headers[a.action]])
    for mode in ("d", "i", "m"):
        for pages in (16, 128, 512):
            case = root / (mode + str(pages))
            case.mkdir(exist_ok=True)
            argv = [str(exe), mode, str(pages), str(a.iterations)]
            if a.action == "native":
                row = native(case, argv)
            elif a.action == "capture":
                capture(case, argv)
                row = []
            else:
                path, = case.glob("drmemtrace*.dir/trace/drmemtrace*.zip")
                row = simulate(case, path)
            writer.writerow([mode, pages, *row])
            out.flush()

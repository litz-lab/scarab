"""Run the focused MMU tests against the objects in a built CMake Makefiles tree."""
import argparse
import json
from pathlib import Path
import shlex
import subprocess
import tempfile

parser = argparse.ArgumentParser()
parser.add_argument("build", type=Path)
args = parser.parse_args()
build = args.build.resolve()
source = Path(__file__).resolve().with_name("tlb_model_test.cc")
commands = json.loads((build / "compile_commands.json").read_text())
entry = next(e for e in commands if e["file"].endswith("/memory/tlb.cc"))
compiler = shlex.split(entry["command"])
link = shlex.split((build / "CMakeFiles/scarab.dir/link.txt").read_text())
with tempfile.TemporaryDirectory() as directory:
    tmp = Path(directory)
    compiler[compiler.index("-o") + 1] = str(tmp / "test.o")
    compiler[compiler.index("-c") + 1] = str(source)
    subprocess.run(compiler, cwd=build, check=True)
    pos = next(i for i, value in enumerate(link) if value.endswith("/main.c.o"))
    subprocess.run(["objcopy", "--redefine-sym", "main=scarab_normal_main",
                    link[pos], str(tmp / "main.o")], cwd=build, check=True)
    link[pos:pos+1] = [str(tmp / "main.o"), str(tmp / "test.o"),
                       "-Wl,--wrap=dcache_read_pte", "-Wl,--wrap=cmp_warm_pte"]
    link[link.index("-o") + 1] = str(tmp / "test")
    subprocess.run(link, cwd=build, check=True)
    subprocess.run([str(tmp / "test")], cwd=build, check=True)

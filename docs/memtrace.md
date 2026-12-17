# Trace Frontends

## Memtrace Frontend
Scarab supports simulating instruction and memory address traces in the memtrace format,
obtained with dynamorio. Memtraces contain basic block (BBL) PC addresses of all executed
BBLs and memory addresses of all instructions accessing main memory. To simulate a
memtrace, scarab needs to be provided with the trace and a module.log file that contains
the absolute paths to the traced binary and all referenced libraries.

## PT Frontend
Scarab supports simulating instruction traces obtained with Intel Processor Trace (PT).
To simulate a PT trace, scarab needs to be provided with the trace file and the absolute
paths to the trace file.

## Scarab Trace Frontend
Scarab traces are made by replaying a pinball, so a trace and a replay of its pinball run the
same instructions. A trace holds the code pages and only what the code does not determine: branch
outcomes, indirect targets and memory addresses (src/pin/pinball_trace/pinball_trace_format.h).

##### Compiling the Trace Frontend
1. Install additional dependencies: snappy, dl, config++, z, rt, pthread
2. $ make (from the main scarab directory)

##### Capturing Memtraces
0. Build DynamoRIO's tracing tools (`make` builds only the parts of DynamoRIO that scarab links)
$ make -C <SCARAB_BUILD_DIR>/deps/dynamorio
1. Trace a workload
$ <SCARAB_BUILD_DIR>/deps/dynamorio/bin64/drrun -c <SCARAB_BUILD_DIR>deps/dynamorio/clients/lib64/release/libdrmemtrace.so -offline -trace_after_instrs 1M -exit_after_tracing 1G -- <TRACED_WORKLOAD>
2. Copy binaries and shared libs and convert trace 
$ sh run_portabilize_trace.sh (run from the directory that contains the drmemtrace.* directory).

##### Simulating Memtraces with Scarab
$ scarab
--frontend memtrace --fetch_off_path_ops 0
--cbp_trace_r0=<TRACE_DIRECTORY>

##### Simulating PT traces with Scarab
$ scarab
--frontend pt --fetch_off_path_ops 0
--cbp_trace_r0=<TRACE_DIRECTORY>

##### Making a Scarab trace from a pinball
Use the PIN tool in src/pin/pinball_trace, built with PIN_ROOT set to the pinkit directory of an
SDE kit. Run it with sde64: under plain pin most replays crash. The trace may be gzipped.
$ <SDE>/sde64 -p -xyzzy -p -reserve_memory -p <PINBALL>.address -t64 pinball_trace.so
-replay -replay:basename <PINBALL> -xsave 0 -trace_out <TRACE_FILE> -- <SDE>/intel64/nullapp

##### Simulating Scarab traces
$ scarab
--frontend scarab_trace
--cbp_trace_r0=<TRACE_FILE>

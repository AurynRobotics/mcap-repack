# mcap-repack in C++

Implements [SPEC.md](../SPEC.md). It needs CMake, a C++20 compiler, `libzstd` and `liblz4` (with pkg-config).
The tests and the benchmark also need GNU time (`/usr/bin/time`, package `time` on Debian and Ubuntu).

    cmake -S . -B build && cmake --build build -j4
    build/mcap-repack in.mcap out.mcap
    make -C bench build/verify    # the checks need it
    tests/check.sh in.mcap        # converts and runs `verify`, which compares all content, reads the output through
                                  # its summary and runs `mcap doctor`; then the same with --run-bytes 0
    tests/run.sh                  # tests with small synthetic files: about 10 s, needs 2.5 GB of memory
    RUN_BIG=1 tests/run.sh        # also an attachment above 4 GiB: 45 s more, 4.2 GB of memory, 5 GB in $OUT_DIR

`tests/check.sh` and `tests/run.sh` use the programs `$MCAP_REPACK` (default `build/mcap-repack`), `$VERIFY` (default
`bench/build/verify`) and `$MCAP` (default `mcap` on the PATH). Their temporary output is in `$OUT_DIR` (default
`/tmp`). `tests/make_files.py` makes the synthetic files, `tests/check_layout.py` tests the layout
rules; they need the Python packages `mcap`, `lz4` and `zstandard`.

`mcap` must be the official MCAP CLI (https://mcap.dev/guides/cli); if it is not the `mcap` on the PATH, set `MCAP` to its
path. The tests pass with the Go version, v0.0.62; `doctor` of the Rust version 0.3.0 rejects some of the synthetic files.

`third_party/mcap/` is a copy of the MCAP C++ library from the fork https://github.com/facontidavide/mcap, with the
local changes listed in [LOCAL_CHANGES.md](../third_party/mcap/LOCAL_CHANGES.md).

The output is written to `<output>.mcap-repack-tmp.XXXXXX` (a unique name) and renamed when it is complete and on the disk. A
killed process leaves this file; the next run with the same output removes it.

## When it stops

The converter stops at everything that it cannot carry over or cannot trust: a message, exit code 1, no output file.
SPEC.md has the list, in "When the converter stops". The usual case is a recording with no footer, because the robot lost
power. Repair it first, then convert the result:

    mcap recover <file> -o <fixed>

## Runs: --run-bytes

`--run-bytes N` (default 8388608, 0 = off) makes the chunks of light topics neighbours in the file, so that a consumer
that reads only those topics from object storage needs few range requests. The rules are in SPEC.md, rule 8.

- Why 8 MiB: for a reader that fetches at most 8 MiB in one request, 4 MiB needs about 65% more requests, and 16 MiB gives
  almost nothing more. Runs do not change the file size. (Extra schema copies can add a few kB.) These figures depend on the
  recording and on the reader. `bench/` measures file sizes and local read times, not range requests.
- `--run-bytes 0` writes each chunk when its batch is closed.
- The buffer of the run is reserved at the start: N, but at most 64 MiB, plus 1 MiB for the last chunk, which goes over N.

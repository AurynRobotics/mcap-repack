# bench: verifier and benchmark of the converter

**Build** (g++, zstd and lz4 with headers; for `reader_upstream` a checkout of
https://github.com/foxglove/mcap, for the upstream headers; `verify` uses the MCAP library of `../third_party`).
The benchmark and `../tests/run.sh` also need GNU time (`/usr/bin/time`, package `time` on Debian and Ubuntu).

    cd bench && make MCAP_REPO=<checkout of foxglove/mcap>    # MCAP_REF=main
    make test                                                # tests verify; needs the Python packages mcap, lz4 and zstandard
    python3 test_bench.py                                    # tests that bench.py keeps your files; needs zstandard

This makes `build/reader_upstream`, `build/reader_fork` (a copy of the fork https://github.com/facontidavide/mcap, in
`third_party/mcap_fork`) and `build/verify`. The benchmark also needs the `mcap` CLI (`--mcap-cli`, default `mcap` on
the PATH). It must be the official MCAP CLI (https://mcap.dev/guides/cli); `--mcap-cli` names another path. `verify`
and `make test` find this CLI through the environment variable `MCAP_CLI` (default `mcap` on the PATH); `bench.py`
sets it from `--mcap-cli`.

**Run everything** (first write `manifest.local.txt` like `manifest.example.txt`):

    python3 bench.py --manifest manifest.local.txt \
      --cpp ../build/mcap-repack --out <output folder>

Do not run other heavy programs at the same time. The result is `results.jsonl` (every measurement) and `report.md`.
Start the same command again after an interruption: good measurements are not repeated, failed ones are. A new
converter binary or a changed variant is measured again. For other parameters or readers use a new output folder. The
converter runs once for each line of `variants.txt`: `<label> <converter arguments...>`. `{orig}` is the zstd level of
the original, found by compressing one of its chunks again at the levels 1 to 12, 19 and -1 to -7: the level with the
nearest size wins (Python package `zstandard`). Another level of the original, for example 15, gives the nearest of
these. `--cpp` names the converter. Without it, only the originals are measured. The report shows each variant as
`cpp-<label>`. In the labels, `r0` is `--run-bytes 0` (no runs) and `r8` is runs of 8 MiB. Give `--run-bytes` in every
line, so that no label depends on the default.

**Verify one file:** `build/verify <original> <repacked> [--large-threshold N]`: one line for each check, exit 0 if
all pass. It fails when a message, a schema, a channel, a metadata record or an attachment is not the same byte for
byte, or when the profile or the `library` rule of SPEC.md is wrong. It checks the order of the metadata records, of
the attachments, and of the messages within each channel. It compares schemas and channels by id and does not check
their order. It checks the layout, the CRCs and the structure (one header, no data after the DataEnd record, no
unknown bytes at the end of a record). It checks that every index and offset of the summary leads to the right record
and that the statistics are right. It reads the output a second time as a consumer does, from the summary and in log
time order through the indexes, and compares the messages. It also runs `mcap doctor`. `doctor` rejects a file whose
schemas or channels are only in the summary, so a converter must also write the channels without messages in the data
section.

How the figures are taken:

- **Same disk.** The original is read from a copy in the work folder, where the repacked files are. The work folder
  (`--work`, default `<out>/work`) needs 3 times the size of the largest file and 2 GB more.
  The files of one recording are in a new folder `<work>/bench-*`, which `bench.py` removes at the end. With `--keep` the
  repacked files stay there. A killed run can leave its folder: remove it yourself.
- **Warm:** one run that is not counted, then the minimum of `--runs`. **Cold:** `fsync` and
  `posix_fadvise(DONTNEED)` before each run, then the minimum. After each eviction `mincore` counts the pages still in
  the cache (`resident_after_evict`); above 1% the measurement is a failure.
- Repeats stop when one measurement has taken 60 s. `mcap cat` is measured warm only. The time of a reader includes
  opening the file and reading the summary; the time of `mcap cat` is of the process.
- `small-topics` reads all topics with a mean message size under `--large-threshold`. The `-fileorder` variant skips, by
  the chunk index, the chunks without these topics (the library's own file-order read decompresses every chunk).
- The converter runs once, with its input in the cache. Since it syncs its
  output before the rename, its time includes the write to the disk.
- The peak memory of each reader is in `results.jsonl` (`peak_rss_kb`), not in the report.
- The report lists a read that did not give the same number of messages and bytes as the original.
- An original without zstd gets level 1. Its sizes are not comparable, and its read times mix layout and codec.

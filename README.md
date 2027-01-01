# mcap-repack

`mcap-repack` rewrites an [MCAP](https://mcap.dev) recording so that one topic can be read without reading the whole
file. It groups the messages into new chunks and compresses the chunks again. No message is decoded or changed: every
message, attachment and metadata record of the input is in the output, with every schema and channel.

![Before: five chunks, each with messages of all topics. After: each large message alone in its chunk, then a run with one chunk for each small topic.](docs/layout.svg)

## Why

A recorder writes messages in the order in which they arrive, so a chunk of the file holds a mix of topics. To read
one topic, a reader must fetch and decompress every chunk that has a message of it, camera images included. For a topic
with a steady rate, such as an IMU, that is almost the whole file.

After a repack:

- a chunk holds the messages of one channel (in most files a topic has one channel);
- the chunks of the small topics are neighbours in the file, in runs of about 8 MiB, so a reader of these topics needs
  few byte ranges, which matters most on object storage;
- a large message (a payload of 100,000 bytes or more) is alone in its chunk, so a reader never decompresses an image
  to get at the messages around it.

![Ratios measured on our own recordings; they are in the text below.](docs/benchmark.svg)

These are ratios that we measured on our own recordings, in three separate tests. They depend on the recording: on
how many topics it has, and on how large the large messages are. Measure on your own files before you rely on them:
`bench/` has the programs for the read times. The bytes and the requests came from a separate test of a reader that
fetches byte ranges; `bench/` does not count them.

- **One small topic.** A read of one small topic from a set of recordings was 17 times faster on the repacked files
  (local disk, cold cache).
- **Bytes and requests.** To read all the small topics of one recording, a reader that fetches byte ranges needed the
  whole file before the repack. After it, the reader needed 13 times less data, in 10 times fewer requests.
- **The cost.** After a repack, the messages of different channels are not stored in time order any more, so a reader
  that wants everything in time order must merge the chunks with the index. We measured this with the reader of our
  fork of the MCAP library, [facontidavide/mcap](https://github.com/facontidavide/mcap/tree/feature/parallel-reader),
  which decompresses chunks in parallel and merges them; with time we will try to merge it upstream. For recordings
  that already used zstd, a full read of the repacked file from a warm cache took 1.12 times the time of the original
  in one thread, and 0.96 times in parallel. These are means: in one thread, single recordings went from 0.96 to 1.46.
- **If the original does not use zstd.** For recordings that did not use zstd, most of them not compressed, a full read
  from a warm cache took 2.14 times the time of the original in one thread, and 1.16 times in parallel. These ratios
  include the change of compression: the repacked file must be decompressed.

## Build

64-bit Linux only for now. You need CMake 3.16 or newer, make, a C++20 compiler (GCC 11 or newer), pkg-config, and
the development packages of zstd and LZ4 (`libzstd-dev` and `liblz4-dev` on Debian and Ubuntu).

    cmake -S . -B build
    cmake --build build
    build/mcap-repack input.mcap output.mcap

## Use

    mcap-repack <input.mcap> <output.mcap> [options]

Sizes are in bytes.

| Option | Default | Meaning |
|---|---|---|
| `--batch-bytes N` | `100000` | Small messages of one channel are collected until their payloads reach this size, or until there are 8,192 of them; then they become one chunk. |
| `--large-threshold N` | `100000` | A message with a payload of this size or more gets a chunk of its own. |
| `--run-bytes N` | `8388608` | The chunks of small messages are written together in sorted runs of about this size. `0` turns runs off. |
| `--zstd-level N` | `1` | The zstd level of the output chunks: -7 to -1, or 1 to 19. |

One more option, for comparisons only, is in [SPEC.md](SPEC.md).

On success the converter prints one line of JSON on standard output, with the number of messages and chunks and the
sizes of the two files, and exits with 0. On any error it prints a message on standard error and exits with 1. It
writes no partial output, and an older output file stays as it was. So test the exit code, not the presence of the
file. (One rare exception is in SPEC.md, "The output file".)

What to know before you use it:

- **The input is never changed.** The output is written to a temporary file beside the output path and renamed when it
  is complete and on the disk. The input and the output cannot be the same file.
- **An output file that exists is replaced,** but only when the conversion succeeds. A symbolic link at the output
  path is replaced by a regular file; the file that it points to is not touched.
- **The input must be a complete, closed MCAP file.** The converter stops at anything that it cannot carry over or
  cannot trust: a missing footer, a wrong CRC, an unknown record. A recording that was cut off, for example because the
  robot lost power, must be repaired first with the [official MCAP CLI](https://mcap.dev/guides/cli), a separate
  program: `mcap recover <file> -o <fixed>`.
- **Pipes and devices are not supported.** The input and the output are regular files.
- **Memory.** The converter reads the input once, as a stream, and needs little memory for normal recordings: a
  synthetic file of 3 GB with 4 million messages was converted in 12 s with 48 MB. The largest record sets the peak: an
  attachment is in memory once (one of 4 GiB needs 4.2 GiB), a large message up to four times.
- **The output uses zstd,** also when the input uses LZ4. A chunk that zstd makes less than 2% smaller, such as one
  JPEG image, or a chunk of less than 1,024 bytes, is stored without compression.
- **A topic with messages on both sides of the threshold gets shorter runs.** A large message ends the run that holds
  chunks of its own channel. If the messages of a topic are near 100 kB, move `--large-threshold` away from their size.
- **Read the output through its index.** Within one channel the messages keep the order of the input. Across channels
  the order in the file changes, so a tool that reads the file from the first byte to the last does not see the
  messages in time order. Messages of different channels with the same log time can come out in another order, also
  through the index.

The exact rules, what is preserved, and the full list of the cases in which the converter stops are in
[SPEC.md](SPEC.md). The tests and the verifier are described in [docs/development.md](docs/development.md) and
[bench/README.md](bench/README.md).

## License

MIT, see [LICENSE](LICENSE). The two vendored copies of the MCAP library, in `third_party/mcap` and
`bench/third_party/mcap_fork`, are also under the MIT license. Their license files are beside them, with the one of
the interval tree that the library adapts.

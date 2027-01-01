# Local changes of the vendored MCAP library

This is a copy of the MCAP C++ library from the fork https://github.com/facontidavide/mcap (branch
`feature/parallel-reader`), with the local changes listed here. No single commit of the fork is equal to the copy. The
nearest commits are `d24ab678c` (`main`) for the reader, the writer and the types, and `7d38e781d` for the parallel reader.

One change is only in this copy, and not in `bench/third_party/mcap_fork`:

- `reader.inl`, `LZ4Reader::decompressAll`: `skipChecksums` is 0. The copy in `bench/` sets it to 1, so it does not verify
  the checksums of an LZ4 frame. Reason: this tool writes a new file. A chunk can have no MCAP CRC, and then the checksum
  of the frame is the only one that shows damaged data. Without this change, damaged data would get a new, valid CRC in
  the output.

Make this change again after each update of the copy. The test `lz4-content-checksum` in `tests/` fails without it.

These changes are in both copies. Most are marked "local patch" in the code:

- `reader.hpp`, `reader.inl`: 64-bit file offsets on 32-bit POSIX targets; `IReadable::supportsConcurrentRead`; an LZ4
  `decompressAll` that writes into a buffer of the caller; `ParseChunk` rejects a chunk above 2 GiB, and a chunk without
  compression whose two sizes are not equal.
- `reader.inl`, `writer.inl`, `concurrent_file_reader.hpp`, `local_utf8_path.hpp`: file names are UTF-8 on Windows too.
- `parallel_reader.hpp`, `parallel_reader.inl`: `decompressInto` is public and static, and decompresses LZ4 without a
  temporary buffer. The default limit for the size of a chunk is the one of `McapReader`.
- `message_byte_store.hpp`, `unchunked_payload_store.hpp`: earlier versions of the files in commit `c2a1b870e`.
- `mcap.hpp` is not in the copy.

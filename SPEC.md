# mcap-repack: specification

`mcap-repack` rewrites an MCAP file with a chunk layout that is faster to read selectively.
The converter in `src/` (C++) implements this page. `bench/` verifies and measures it.

## Command line

    mcap-repack <input.mcap> <output.mcap> [--batch-bytes N] [--large-threshold N] [--zstd-level N]
                [--window-secs F] [--run-bytes N]

| Option | Default | Meaning |
|---|---|---|
| `--batch-bytes` | `100000` | A batch of small messages is closed when the sum of its payloads reaches this size. |
| `--large-threshold` | `100000` | A message with a payload of this many bytes or more is "large". |
| `--zstd-level` | `1` | The zstd level of the chunks: -7 to -1 (the fast levels) or 1 to 19. 0 is not valid. |
| `--window-secs` | `0` (off) | For comparison only. If above 0, a batch is also closed by time, see rule 5. Fractions are allowed. |
| `--run-bytes` | `8388608` | Chunks of small messages are written together in sorted runs of about this many bytes, see rule 8. 0 = off. |

A value that is not valid gives a message on stderr and a non-zero exit code: not a number, `--zstd-level` outside its
range, a size of 0 for `--batch-bytes` or `--large-threshold`, a size above 1 GiB (1073741824) for `--batch-bytes`,
`--large-threshold` or `--run-bytes`, a negative run size, a window other than 0 that is below 0.001 s or too large for
a 64-bit number of nanoseconds.
Exit code 0 on success. On any error: a message on stderr, a non-zero exit code, and no output file (see "When the
converter stops"; "The output file" has one exception).
On success, one line of JSON on stdout: `{"messages":N,"chunks":N,"large_chunks":N,"input_bytes":N,"output_bytes":N}`.

## Layout rules

1. A chunk holds messages of exactly one channel.
2. A large message is alone in its chunk. Before it is written, the open batch of its channel is closed.
3. Small messages of one channel are collected in a batch. A message is added to the batch; then, if the sum
   of the payloads in the batch is `--batch-bytes` or more, or if the batch has 8192 messages, the batch is closed.
   The limit of 8192 messages is fixed. It bounds the memory for empty and very small messages. So a batch is never
   closed by time: a channel with little data has few chunks, and each can span a long time.
4. A batch becomes one chunk at the moment it is closed. With `--run-bytes 0` the chunk is written to the file at
   once; otherwise it goes to the pending run (rule 8). At the end of the input, the open
   batches are closed in the order in which they were opened. The order of the messages of one channel is
   the order of the input file.
5. Only with `--window-secs` above 0: window index = floor((log_time - T0) / window), where T0 is the log time
   of the first message read. A batch is also closed when the next message of its channel is in another
   window. When a message arrives whose window index is higher than every window index seen before, all open
   batches are closed first, in the order in which they were opened.
6. A chunk is compressed with zstd at `--zstd-level` (the default, 1, is the default of the MCAP C++ writer).
   As the MCAP C++ writer does, a chunk is stored without compression when its records are smaller than
   1024 bytes, or when zstd makes it less than 2% smaller (uncompressed size / compressed size < 1.02).
   Chunk CRC on.
7. The converter reads the input once, as a stream, in file order. Memory use is the sum of these parts:
   - The open batches: for each channel at most `--batch-bytes`, one small message, and about 50 bytes for each of at
     most 8192 messages.
   - The pending run: `--run-bytes` and its last chunk, which can go over the limit.
   - The largest record of the input, more than once. A large message is in memory up to four times: the input chunk,
     compressed and uncompressed, and the output chunk, uncompressed and compressed. Measured: one message of 200 MB
     (that compresses well) used 622 MB. An attachment is in memory once: one of 300 MB used 312 MB, one of 4 GiB used
     4.2 GiB.
   - The indexes of the chunks, attachments and metadata records, which are written at the end. They grow with the number
     of these records, so with the size of the file.
8. Only with `--run-bytes` above 0: a run is a group of chunks of small messages that are neighbours in the file, so
   that a reader of the light topics needs few byte ranges. The chunk of a closed batch, with its message index
   record, is added to the pending run in memory.
   - Order inside a run: by the mean payload size of the messages of the channel, smallest first, then by channel
     id. The mean is of all messages of the channel read so far, large ones included. Chunks of the same channel
     keep the order in which they were closed.
   - The pending run is written when its size (compressed chunks and message indexes) is `--run-bytes` or more,
     and at the end of the input.
   - A large message is not part of a run: its chunk is written at once. If its channel has a chunk in the pending
     run, which includes the batch that rule 2 has just closed, the run is written first. So the order of the
     messages of one channel is still the order of the input file.
   - Metadata records and attachments are written at once, so they can come before a run that was already pending.
   - A schema is in the file before the first channel that uses it. While a schema is only in the pending run, each
     further channel that needs it gets its own copy in its first chunk. So runs can add copies of schema records.
     The summary has one more copy of each schema and channel record.

## What is preserved

- Every message: channel, sequence, log time, publish time, payload bytes. No message is decoded.
- Schema, channel, metadata and attachment records, byte for byte. So the order of the pairs in a metadata map and a
  key that is there twice are kept too. Metadata records keep their order, and attachments keep theirs. An attachment
  of 4 GiB or more is permitted. If the input has more than one record for a schema or channel, the output has the bytes
  of the first one.
- The header's profile.
- The output has a full summary: statistics, chunk indexes, message indexes, summary offsets.

## What is not preserved

- The order of messages across channels in the file. A reader must use the index to read in log-time order. Messages of
  different channels with the same log time can change their relative order. Within one channel the order is kept.
- The header's `library`. It becomes `<original text>; repacked by mcap-repack`, or only `repacked by mcap-repack` if the
  original is empty.
- The CRCs of the chunks, of the data section (DataEnd) and of the summary are computed again. The output always has them,
  also when the input does not.

## When the converter stops

The output loses nothing of the input, and the converter does not drop or accept something in silence. What it cannot
carry over, or cannot trust, stops the run: a message, a non-zero exit code, no output file. There is no option to go on.

What it cannot carry over:

- A record with an unknown opcode, at top level or in a chunk. The private opcodes (0x80 and above) are included. The
  message gives the opcode and the offset.
- A record in a chunk that is not a schema, a channel or a message.
- Unknown fields (bytes) at the end of a record that is not copied byte for byte: the header, a chunk, DataEnd, the
  footer, the statistics, and every index and summary offset.
- An id of a schema or a channel that is defined again with a different meaning. The same meaning is: for a schema, the
  same name, encoding and data; for a channel, the same schema id, topic, message encoding and metadata pairs. The keys
  can be in any order (the Go tools write the summary copy of a channel with sorted keys). If a key is there more than
  once, its values must be the same, in the same order.
- A message whose chunk would be larger than 2 GiB (uncompressed). The readers cannot open such a chunk.

What it cannot trust:

- A schema record with the id 0. A message whose channel, or the schema of its channel, is not defined before it. A
  channel with a schema that is nowhere in the file. (Schema id 0 in a channel means: no schema.) `mcap recover` makes
  such a file convertible, but it drops a channel with no messages.
- A CRC that is not 0 and is wrong: of a chunk, an attachment, the data section or the summary. A wrong checksum in a
  zstd or LZ4 frame.
- A chunk with an unknown compression, with a wrong size, or above 2 GiB.
- No DataEnd record, no footer, a wrong magic at the start or the end, or bytes after the closing magic (for example two
  files in one). For a recording that was cut off, the message names the way out: `mcap recover <file> -o <fixed>`.
- A record in the wrong section: data after the DataEnd record, an index before it, a second header.
- A statistics record with a count that is not the count of the records read: messages, messages of each channel (if
  present), attachments, metadata records, chunks. Or one that names a channel twice, or a channel that the file does
  not define. The counts of schemas and channels are not compared, because writers count them in different ways:
  rosbag2 counts only those that have a message.
- A record that cannot be parsed, indexes and summary offsets included. The message gives the record type and the offset.
- A message index that does not belong to the chunk before it: it does not follow a chunk or another message index of
  that chunk, or it has entries for a channel that has no message in the chunk or already has its index. A damaged
  opcode can make a chunk look like a message index.

The indexes and the time ranges of the input are made again. Their values are not used and not compared.

## The output file

The output path must have a file name: not empty, not `.` or `..`, and no `/` at the end. An output that exists must be a
regular file or a symlink. If not, the converter stops before it changes anything. An output that is a symlink is replaced
by a regular file. The target of the link is not changed.

The output is written to `<output>.mcap-repack-tmp.XXXXXX` in the same folder, where `XXXXXX` is unique for each run. When
it is complete, it is synced to the disk and renamed, and the folder is synced. An older output file stays as it was until the
rename. On an error before the rename the converter removes its temporary file.

After the rename the converter never removes the output. If the sync of the folder fails then, the message is "the output
is complete, but the folder could not be synced", the exit code is not 0, and the output stays. A file system that cannot
sync a folder is not an error. The converter must be able to read the folder: if not, it stops at the start.

A process that is killed leaves its temporary file. The next run with the same output removes it: at its start, a run
removes each regular file in the folder with the name `<output>.mcap-repack-tmp.` plus exactly six letters or digits
(A-Z, a-z, 0-9), if no process holds its lock (`flock`). A running converter holds that lock. No other file is touched.
The input, and the file that an older output leads to, are never removed, whatever their names are.

## Limits

- A file with no CRC and no statistics cannot be fully protected against flipped bits. One more coincidence is known: a
  message outside a chunk, after a chunk without an index, whose opcode flips to that of a message index.
- On NFS a stale temporary file may stay, because the lock test opens the file read-only.

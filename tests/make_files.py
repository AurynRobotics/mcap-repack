#!/usr/bin/env python3
"""make_files.py <folder>: makes small synthetic MCAP files for run.sh.

good/NAME.mcap: files that must be converted. bad/NAME.mcap: files that must stop the run; bad/NAME.txt is a regular
expression for the error message. The files are written from raw bytes, because a library cannot make most of them.
Only good/library-*.mcap come from the Python package mcap: they test that both sides compute the same CRCs.
"""
import os, random, struct, sys, zlib

import lz4.frame
import zstandard
from mcap.writer import CompressionType, Writer

MAGIC = b"\x89MCAP0\r\n"
HEADER, FOOTER, SCHEMA, CHANNEL, MESSAGE, CHUNK, MESSAGE_INDEX, CHUNK_INDEX, ATTACHMENT = range(1, 10)
ATTACHMENT_INDEX, STATISTICS, METADATA, METADATA_INDEX, SUMMARY_OFFSET, DATA_END = range(0x0A, 0x10)


class Record(bytes):
    inner = ()  # the records of a chunk


def rec(opcode, content):
    return Record(bytes([opcode]) + struct.pack("<Q", len(content)) + content)


def text(value):
    value = value if isinstance(value, bytes) else value.encode()
    return struct.pack("<I", len(value)) + value


def pairs(items):
    return text(b"".join(text(k) + text(v) for k, v in items))


def header(profile="test", library="maker 1.0", extra=b""):
    return rec(HEADER, text(profile) + text(library) + extra)


def schema(id=1, name="S", data=b"int32 x"):
    return rec(SCHEMA, struct.pack("<H", id) + text(name) + text("ros2msg") + text(data))


def channel(id=1, schema_id=1, topic="/a", metadata=()):
    return rec(CHANNEL, struct.pack("<HH", id, schema_id) + text(topic) + text("cdr") + pairs(metadata))


def message(channel_id=1, i=0, data=b"data", time=None):
    time = 10**9 + i * 10**6 if time is None else time
    return rec(MESSAGE, struct.pack("<HIQQ", channel_id, i, time, 10**9 + i) + data)


def metadata(name="info", items=(("k", "v"),)):
    return rec(METADATA, text(name) + pairs(items))


def attachment(name="file.txt", data=b"hello", crc=None):
    content = struct.pack("<QQ", 5, 6) + text(name) + text("text/plain") + struct.pack("<Q", len(data)) + data
    return rec(ATTACHMENT, content + struct.pack("<I", zlib.crc32(content) if crc is None else crc))


def chunk(*records, compression="", crc=None, compress=None, size=None, extra=b""):
    raw = b"".join(records)
    if compress is None:
        compress = {"": bytes, "zstd": zstandard.compress, "lz4": lz4.frame.compress}[compression]
    packed = compress(raw)
    times = [struct.unpack_from("<Q", r, 9 + 6)[0] for r in records if r[0] == MESSAGE and len(r) >= 31] or [0]
    chunk = rec(CHUNK, struct.pack("<QQQI", min(times), max(times), len(raw) if size is None else size,
                                   zlib.crc32(raw) if crc is None else crc) + text(compression) +
                struct.pack("<Q", len(packed)) + packed + extra)
    chunk.inner = records
    return chunk


def statistics(records, change=None, extra=b""):
    flat = [r for record in records for r in (record, *record.inner)]
    ids = lambda opcode: {r[9:11] for r in flat if r[0] == opcode}
    count = lambda opcode: sum(r[0] == opcode for r in flat)
    messages = [struct.unpack_from("<HIQ", r, 9) for r in flat if r[0] == MESSAGE]
    times = [m[2] for m in messages] or [0]
    channels = {}
    for m in messages:
        channels[m[0]] = channels.get(m[0], 0) + 1
    fields = dict(messages=len(messages), schemas=len(ids(SCHEMA)), channels=len(ids(CHANNEL)),
                  attachments=count(ATTACHMENT), metadata=count(METADATA), chunks=count(CHUNK), start=min(times),
                  end=max(times), per_channel=channels)
    fields.update(change or {})
    *numbers, channels = fields.values()
    items = channels.items() if isinstance(channels, dict) else channels
    return rec(STATISTICS, struct.pack("<QHIIIIQQ", *numbers) +
               text(b"".join(struct.pack("<HQ", *item) for item in items)) + extra)


def build(*records, head=None, data_crc=None, summary_crc=None, summary=True, change=None, data_end=True, footer=True,
          magic=MAGIC, late=(), extra=(b"", b"")):
    """extra: bytes at the end of the DataEnd record and of the footer. data_crc, summary_crc: None = the right one. change: wrong fields of the statistics. late: records after DataEnd."""
    data = MAGIC + (header() if head is None else head) + b"".join(records)
    out = data
    if data_end:
        out += rec(DATA_END, struct.pack("<I", zlib.crc32(data) if data_crc is None else data_crc) + extra[0])
    tail = b"".join(late) + (statistics(records, change) if summary else b"")
    if footer:
        tail += bytes([FOOTER]) + struct.pack("<QQQ", 20 + len(extra[1]), len(out) if summary else 0, 0)
        tail += struct.pack("<I", zlib.crc32(tail) if summary_crc is None else summary_crc) + extra[1]
        tail += magic
    return out + tail


def good_files():
    a, b, c = channel(1, 1, "/a", [("z", "1"), ("b", "2"), ("a", "3"), ("b", "4")]), channel(2, 1, "/b"), channel(3, 0, "/c")
    big = random.Random(1).randbytes(150_000)
    yield "mixed", build(
        metadata("first", [("z", "1"), ("a", "2"), ("z", "3")]), attachment("one.bin", big),
        schema(), schema(7, "NoChannel"), channel(9, 1, "/no-messages"),
        chunk(schema(), a, *[message(1, i, b"a%d" % i) for i in range(300)], compression="zstd"),
        metadata("second", []), attachment("two.txt", b""),
        chunk(a, b, *[message(1 + i % 2, 300 + i, b"b" * 900) for i in range(300)], message(1, 600, big), compression="lz4"),
        rec(MESSAGE_INDEX, struct.pack("<HI", 1, 0)),
        chunk(c, *[message(3, 700 + i, b"") for i in range(50)]),
        attachment("one.bin", b"the same name again"),
        *[message(1 + i % 3, 800 + i, b"not in a chunk") for i in range(100)], message(2, 900, big), message(2, 899, b"old"),
        chunk(), metadata("first", [("the same name", "again")]), attachment("last", b"\0" * 1000))
    yield "no-crcs", build(attachment(crc=0), schema(), a, chunk(message(), compression="lz4", crc=0), data_crc=0,
                           summary_crc=0, summary=False, head=header("", ""))
    yield "no-channel", build()
    yield "only-metadata", build(metadata(), attachment())
    yield "no-message", build(schema(), a, b)
    yield "statistics-without-channels", build(schema(), a, message(), change=dict(per_channel={}))
    # rosbag2 (Humble, Jazzy) does not count a schema or a channel without messages; /b is silent.
    yield "silent-channel", build(schema(), schema(2), a, channel(2, 2, "/b"), message(), change=dict(schemas=1, channels=1))
    # The C++ writer with noRepeatedChannels: the silent channel is counted, but no record defines it.
    yield "silent-channel-not-defined", build(schema(), a, message(), change=dict(channels=2, per_channel={1: 1}))
    yield "max-log-time", build(schema(), a, b, message(1, 0), message(1, 1, time=2**64 - 1), message(2, 2, time=2**64 - 1))
    # The Go tools sort the keys in the summary copy of a channel.
    yield "summary-channel-sorted", build(schema(), a, message(), late=[
        schema(), channel(1, 1, "/a", [("a", "3"), ("b", "2"), ("b", "4"), ("z", "1")])])
    # Log times that go backwards in one batch: the first and the last message have neither the first nor the last time.
    yield "backwards", build(schema(), a, *[message(1, i, b"x", time) for i, time in enumerate([50, 90, 10, 70, 60])])
    yield "small-messages", build(schema(), a, b, chunk(*[message(1 + (i % 5 == 0), i, b"x") for i in range(25_000)],
                                                        compression="zstd"))


def bad_files():
    s, a, m = schema(), channel(), message()
    noise = random.Random(2).randbytes(2000)  # cannot be compressed, so a frame holds it as it is

    # Item 2: what cannot be carried over.
    yield "schema-redefined", "schema id 1 has two different", build(s, a, m, schema(data=b"int64 x"))
    yield "channel-redefined", "channel id 1 has two different", build(s, a, m, channel(topic="/x"))
    yield "channel-metadata-value", "channel id 1 has two different", build(
        s, channel(metadata=[("a", "1"), ("b", "2")]), m, channel(metadata=[("b", "1"), ("a", "2")]))
    yield "channel-metadata-pair", "channel id 1 has two different", build(
        s, channel(metadata=[("a", "1"), ("b", "2")]), m, channel(metadata=[("a", "1")]))
    for name, first, second in [("pair-twice", [("a", "1")], [("a", "1"), ("a", "1")]),
                                ("values-swapped", [("a", "1"), ("a", "2")], [("a", "2"), ("a", "1")])]:
        yield f"channel-metadata-{name}", "channel id 1 has two different", build(
            s, channel(metadata=first), m, channel(metadata=second))
    yield "channel-schema-id", "channel id 1 has two different", build(s, a, m, channel(schema_id=0))
    yield "channel-second-extra-field", "channel id 1 has two different", build(s, a, m, rec(CHANNEL, a[9:] + b"new"))
    yield "channel-duplicate-key", "channel id 1 has two different", build(
        s, channel(metadata=[("a", "1")]), m, channel(metadata=[("a", "1"), ("a", "2")]))
    yield "schema-id-0", "Schema record has the id 0", build(schema(0), channel(schema_id=0), m)
    yield "schema-id-0-in-chunk", "Schema record has the id 0", build(chunk(schema(0), channel(schema_id=0), m))
    yield "attachment-crc", "CRC of the attachment 'file.txt' is wrong", build(attachment(crc=1))
    short = attachment(data=b"")[9:-4]
    yield "attachment-no-crc", "uint32|no CRC field", build(rec(ATTACHMENT, short[:-8] + struct.pack("<Q", 0) + b"abc"))
    offset = len(MAGIC + header() + s + a)
    for opcode in (0x10, 0x80, 0xFF):
        where = rf"0x{opcode:02X} \(Unknown\) at offset {offset}: the opcode is not known"
        yield f"opcode-{opcode:02x}", where, build(s, a, rec(opcode, b"private"), m)
    yield "opcode-in-summary", "0x80 .*the opcode is not known", build(s, a, m, late=[rec(0x80, b"private")])
    for name, record in [("private", rec(0x80, b"x")), ("header", header()), ("metadata", metadata()),
                         ("attachment", attachment()), ("chunk", chunk(m)), ("message-index", rec(7, bytes(6))),
                         ("data-end", rec(DATA_END, bytes(4))), ("footer", rec(FOOTER, bytes(20)))]:
        yield f"in-chunk-{name}", (rf"opcode 0x{record[0]:02X} .*at offset {len(s + a)} in the chunk at offset "
                                   rf"{len(MAGIC + header())}: only schemas"), build(chunk(s, a, record, m), change=dict(
                                       attachments=0, metadata=0, chunks=1, messages=1, per_channel={}))
    yield "header-extra-field", "Header.*it has unknown fields", build(s, a, m, head=header(extra=b"new"))
    yield "chunk-extra-field", "Chunk.*it has unknown fields", build(chunk(s, a, m, extra=b"new"))
    def unreadable(opcode, where=""):
        return rf"cannot read a record with opcode 0x{opcode:02X} \(\w+\) at offset [0-9]+{where}: .*mcap recover <file> -o <fixed>"
    for name, opcode in dict(schema=SCHEMA, channel=CHANNEL, message=MESSAGE, chunk=CHUNK, attachment=ATTACHMENT,
                             metadata=METADATA, data_end=DATA_END).items():
        yield f"{name}-not-valid", unreadable(opcode), build(s, a, rec(opcode, b"x"), m, summary=False)
        if opcode in (SCHEMA, CHANNEL, MESSAGE):
            yield f"{name}-not-valid-in-chunk", unreadable(opcode, r" in the chunk at offset [0-9]+"), build(
                chunk(s, a, rec(opcode, b"x")), summary=False)
    yield "header-not-valid", unreadable(HEADER), build(s, a, m, head=rec(HEADER, b"x"))
    yield "statistics-not-valid", unreadable(STATISTICS), build(s, a, m, late=[rec(STATISTICS, b"x")])
    yield "chunk-ends-in-record", unreadable(CHUNK), build(chunk(s, a, m, b"\x05"), summary=False)
    rows = {"message-index": (MESSAGE_INDEX, 6), "chunk-index": (CHUNK_INDEX, 64), "attachment-index": (ATTACHMENT_INDEX, 48),
            "metadata-index": (METADATA_INDEX, 20), "summary-offset": (SUMMARY_OFFSET, 17)}
    for name, (opcode, size) in rows.items():
        for case, pattern, content in [("extra-field", "it has unknown fields", bytes(size) + b"new"),
                                       ("not-valid", unreadable(opcode), b"x")]:
            record = rec(opcode, content)
            yield f"{name}-{case}", pattern, (build(s, a, m, record) if opcode == MESSAGE_INDEX else
                                              build(s, a, m, late=[record]))
    yield "data-end-extra-field", "DataEnd.*it has unknown fields", build(s, a, m, extra=(b"new", b""))
    yield "footer-extra-field", unreadable(FOOTER), build(s, a, m, extra=(b"", b"new"))
    yield "statistics-extra-field", "Statistics.*it has unknown fields", build(
        s, a, m, late=[statistics([s, a, m], extra=b"new")])
    whole = chunk(s, a, m)
    # A MessageIndex that belongs to no chunk. The first one is a chunk with one damaged bit, which can be parsed.
    lost = chunk(message(data=b"x" * 15, time=1745144855611310081))
    alone = "MessageIndex.* does not belong to the chunk before it"
    index = lambda channel_id, *entries: rec(MESSAGE_INDEX, struct.pack("<H", channel_id) + text(
        b"".join(struct.pack("<QQ", *e) for e in entries)))
    yield "message-index-was-chunk", alone, build(channel(1, 0), rec(MESSAGE_INDEX, lost[9:]), summary=False, data_crc=0,
                                                  summary_crc=0)
    yield "message-index-was-second-chunk", alone, build(
        channel(1, 0), chunk(m), index(1, (10**9, 0)), rec(MESSAGE_INDEX, lost[9:]), summary=False, data_crc=0)
    yield "message-index-empty-without-chunk", alone, build(s, a, m, index(1))
    yield "message-index-after-metadata", alone, build(s, a, chunk(m), metadata(), index(1, (10**9, 0)))
    yield "message-index-twice", alone, build(s, a, chunk(m), index(1, (10**9, 0)), index(1, (10**9, 0)))
    yield "message-index-older-chunk", alone, build(
        s, a, channel(2, 1, "/b"), chunk(m), chunk(message(2)), index(1, (10**9, 0)))
    yield "message-index-other-channel", alone, build(s, a, chunk(m), index(2, (10**9, 0)))
    yield "chunk-as-message-index", "MessageIndex", build(rec(MESSAGE_INDEX, whole[9:]), summary=False, data_crc=0)
    yield "silent-channel-unknown-schema", "'/silent' refers to the unknown schema id 5.*drops a channel", build(
        s, a, m, channel(2, 5, "/silent"))
    yield "schema-after-message", "unknown schema id 1", build(a, m, s)
    yield "unknown-channel", "unknown channel id 5", build(s, a, message(5))
    yield "unknown-schema", "unknown schema id 5", build(s, channel(schema_id=5), m)
    yield "two-headers", "exactly one Header", build(s, a, header(), m)
    yield "no-header", "exactly one Header", build(s, a, m, head=b"")

    # Item 3: damaged input.
    yield "data-crc", "CRC of the data section is wrong", build(s, a, m, data_crc=1)
    yield "summary-crc", "CRC of the summary is wrong", build(s, a, m, summary_crc=1)
    yield "no-data-end", "no DataEnd record before .*Statistics", build(s, a, m, data_end=False)
    yield "no-data-end-no-summary", "no DataEnd record before .*Footer", build(s, a, m, data_end=False, summary=False)
    recover = r".*mcap recover <file> -o <fixed>"
    full = build(s, a, *[message(i=i) for i in range(100)])
    yield "no-footer", "no Footer record" + recover, build(s, a, m, footer=False)
    yield "cut-in-record", "no Footer record" + recover, full[:len(full) // 2]
    yield "cut-in-magic", "no magic bytes" + recover, full[:-3]
    yield "cut-then-zeros", "0x00 .*not known" + recover, build(s, a, m, data_end=False, summary=False, footer=False) + bytes(4096)
    yield "wrong-magic", "no magic bytes" + recover, build(s, a, m, magic=b"\x89MCAP1\r\n")
    yield "wrong-first-magic", "no magic bytes at offset 0", b"x" + full[1:]
    yield "bytes-after-magic", "1 bytes after its closing magic", full + b"\0"
    yield "two-files", f"{len(full)} bytes after its closing magic", full + full
    for name, record in [("message", m), ("chunk", chunk(m)), ("metadata", metadata()), ("attachment", attachment()),
                         ("data-end", rec(DATA_END, bytes(4)))]:
        yield f"{name}-after-data-end", "is after the DataEnd record", build(s, a, m, late=[record])
    yield "index-before-data-end", "no DataEnd record before", build(s, a, m, rec(CHUNK_INDEX, bytes(80)))
    records = [s, a, channel(2, topic="/b"), chunk(m), metadata(), attachment()]
    for name, what in dict(messages="messages", attachments="attachments", metadata="metadata records",
                           chunks="chunks").items():
        yield f"statistics-{name}", f"statistics give 7 {what}, but it has", build(*records, change={name: 7})
    yield "statistics-channel-count", "give 7 messages of channel 1,", build(*records, change=dict(per_channel={1: 7}))
    yield "statistics-channel-extra", "give 1 messages of channel 2,", build(*records, change=dict(per_channel={1: 1, 2: 1}))
    for count in 0, 1:
        yield f"statistics-channel-not-defined-{count}", "name the channel 9, which the file does not define", build(
            *records, change=dict(per_channel={1: 1, 9: count}))
    yield "statistics-channel-lost", "give 0 messages of channel 1,", build(*records, change=dict(per_channel={2: 0}))
    yield "statistics-channel-twice", "name a channel twice", build(*records, change=dict(per_channel=[(1, 1), (1, 7)]))
    yield "statistics-first-of-two", "statistics give 7 messages", build(
        *records, late=[statistics(records, dict(messages=7))])

    # Damaged chunks, item 4 included. The CRC of the chunk is 0, so only the checksum of the frame shows the damage.
    def flip(compress):
        def damaged(raw):
            packed = bytearray(compress(raw))
            packed[packed.index(noise[:16]) + 1000] ^= 1
            return bytes(packed)
        return damaged
    big = message(data=noise)
    yield "lz4-content-checksum", "lz4 decompression .*hecksum", build(chunk(s, a, big, compression="lz4", crc=0, compress=flip(
        lambda raw: lz4.frame.compress(raw, content_checksum=True))))
    yield "lz4-block-checksum", "lz4 decompression .*hecksum", build(chunk(s, a, big, compression="lz4", crc=0, compress=flip(
        lambda raw: lz4.frame.compress(raw, content_checksum=False, block_checksum=True))))
    yield "zstd-checksum", "zstd decompression .*checksum", build(chunk(s, a, big, compression="zstd", crc=0, compress=flip(
        lambda raw: zstandard.ZstdCompressor(write_checksum=True).compress(raw))))
    yield "chunk-crc", "CRC mismatch in", build(chunk(s, a, big, crc=1))
    yield "chunk-compression", "unknown chunk compression", build(chunk(s, a, m, compression="xz", compress=bytes))
    # Item 5.
    yield "input-chunk-above-2-gib", "uncompressed_size: 2147483649 exceeds 2147483648", build(
        chunk(s, a, m, compression="zstd", size=2**31 + 1))


def huge_message(path):
    """A message of 2 GiB outside a chunk: its chunk would be too large. The file is sparse."""
    with open(path, "wb") as f:
        f.write(MAGIC + header() + schema() + channel())
        f.write(bytes([MESSAGE]) + struct.pack("<QHIQQ", 22 + 2**31, 1, 0, 0, 0))
        f.seek(2**31, 1)
        f.write(rec(DATA_END, bytes(4)) + rec(FOOTER, bytes(20)) + MAGIC)


def big_attachments(folder):
    """An attachment above 4 GiB, with the right and with a wrong CRC. The files are sparse."""
    size = 2**32 + 5
    content = struct.pack("<QQ", 5, 6) + text("big") + text("") + struct.pack("<Q", size)
    crc = zlib.crc32(content)
    for _ in range(256):
        crc = zlib.crc32(bytes(2**24), crc)
    crc = zlib.crc32(b"hello", crc)
    for name, value in ("big-attachment", crc), ("big-attachment-bad", crc ^ 1):
        with open(f"{folder}/{name}.mcap", "wb") as f:
            f.write(MAGIC + header() + bytes([ATTACHMENT]) + struct.pack("<Q", len(content) + size + 4) + content)
            f.seek(2**32, 1)
            f.write(b"hello" + struct.pack("<I", value) + rec(DATA_END, bytes(4)) + rec(FOOTER, bytes(20)) + MAGIC)


def empty_messages(path, count):
    with open(path, "wb") as f:
        f.write(MAGIC + header() + schema() + channel())
        block = 10_000
        for start in range(0, count, block):
            f.write(chunk(*[message(1, i, b"") for i in range(start, start + block)], compression="zstd"))
        f.write(rec(DATA_END, bytes(4)) + rec(FOOTER, bytes(20)) + MAGIC)


def library_file(path, **options):
    out = Writer(path, chunk_size=20_000, enable_data_crcs=True, **options)
    out.start("test", "python")
    ids = [out.register_channel(t, "cdr", out.register_schema(t, "ros2msg", b"x"), {"z": "1", "a": t}) for t in "abc"]
    out.add_metadata("info", {"b": "1", "a": "2"})
    out.add_attachment(1, 2, "file", "text/plain", b"hello")
    for i in range(3000):
        out.add_message(ids[i % 2], i, b"message %d" % i, i, i)
    out.finish()


if __name__ == "__main__":
    root = sys.argv[1]
    for folder in ("good", "bad", "heavy"):
        os.makedirs(os.path.join(root, folder))
    write = lambda name, data: open(os.path.join(root, name), "wb").write(data)
    for name, data in good_files():
        write(f"good/{name}.mcap", data)
    for name, pattern, data in bad_files():
        write(f"bad/{name}.mcap", data)
        write(f"bad/{name}.txt", pattern.encode())
    for kind in CompressionType:
        library_file(f"{root}/good/library-{kind.name.lower()}.mcap", compression=kind)
    library_file(f"{root}/good/library-unchunked.mcap", use_chunking=False)
    huge_message(f"{root}/heavy/huge-message.mcap")
    empty_messages(f"{root}/heavy/empty-messages.mcap", 2_000_000)
    if os.environ.get("RUN_BIG") == "1":
        big_attachments(f"{root}/heavy")

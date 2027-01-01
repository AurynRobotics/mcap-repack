#!/usr/bin/env python3
"""Test of `verify`: python3 test_verify.py <path of verify>. Needs the Python packages mcap, lz4 and zstandard.

repack() is a slow reference converter for the layout of SPEC.md (but it compresses every chunk, also a small one).
The test breaks its output in one way at a time and checks that `verify` names the right check.
"""
import argparse, functools, json, os, shutil, struct, subprocess, sys, tempfile, zlib
from dataclasses import replace as changed

import mcap.writer
import zstandard
from mcap.reader import make_reader
from mcap.stream_reader import StreamReader
from mcap.records import Attachment, Header, Message, Metadata
from mcap.writer import CompressionType, Writer


def repack(src, dst, batch_bytes=100000, threshold=100000, level=1, window=0, edit=lambda batch: [batch],
           edit_record=lambda record: [record], edit_definitions=lambda schemas, channels: None):
    """edit: changes a batch of messages, or splits it into several batches. edit_record: the header, metadata records
    and attachments to write in place of one of them. edit_definitions: changes the schemas and channels."""
    # The library has no option for the level.
    mcap.writer.zstandard.compress = functools.partial(zstandard.compress, level=level)
    out = Writer(dst, chunk_size=1 << 40, compression=CompressionType.ZSTD, enable_data_crcs=True)
    counts = {"messages": 0, "chunks": 0, "large_chunks": 0}
    t0, newest, batches = None, 0, {}  # batches: channel id -> [window index, bytes, messages], in the order of opening

    def close(channel):
        _, _, messages = batches.pop(channel)
        for part in filter(None, edit(messages)):
            for m in part:
                out.add_message(m.channel_id, m.log_time, m.data, m.publish_time, m.sequence)
            out._Writer__finalize_chunk()
            counts["chunks"] += 1
            counts["messages"] += len(part)
            counts["large_chunks"] += len(part[0].data) >= threshold

    with open(src, "rb") as f:
        summary = make_reader(f).get_summary()
        f.seek(0)
        edit_definitions(summary.schemas, summary.channels)
        for r in StreamReader(f).records:
            if isinstance(r, Header):
                r.library += ("; " if r.library else "") + "repacked by mcap-repack"
                r, = edit_record(r)
                out.start(r.profile, r.library)
                # The library gives the ids 1, 2, 3...: register in the order of the ids, also what has no messages.
                for i, s in sorted(summary.schemas.items()):
                    assert out.register_schema(s.name, s.encoding, s.data) == i, "schema ids have a gap"
                for i, c in sorted(summary.channels.items()):
                    assert out.register_channel(c.topic, c.message_encoding, c.schema_id, c.metadata) == i
            elif isinstance(r, (Metadata, Attachment)):
                for r in edit_record(r):
                    if isinstance(r, Metadata):
                        out.add_metadata(r.name, r.metadata)
                    else:
                        out.add_attachment(r.create_time, r.log_time, r.name, r.media_type, r.data)
            elif isinstance(r, Message):
                t0 = r.log_time if t0 is None else t0
                index = (r.log_time - t0) // int(window * 1e9) if window else 0
                if index > newest:
                    newest = index
                    for channel in list(batches):
                        close(channel)
                large = len(r.data) >= threshold
                if r.channel_id in batches and (large or batches[r.channel_id][0] != index):
                    close(r.channel_id)
                batch = batches.setdefault(r.channel_id, [index, 0, []])
                batch[1] += len(r.data)
                batch[2].append(r)
                if large or batch[1] >= batch_bytes:
                    close(r.channel_id)
    for channel in list(batches):
        close(channel)
    out.finish()
    return counts


def make_original(path):
    out = Writer(path, chunk_size=300_000)
    out.start("test", "test")
    schema = out.register_schema("S", "ros2msg", b"int32 x")
    a, b, image, _empty = (out.register_channel(t, "cdr", schema, {"k": t, "a": ""}) for t in ("/a", "/b", "/image", "/empty"))
    out.add_metadata("info", {"x": "1", "a": "2"})
    out.add_metadata("more", {})
    out.add_attachment(5, 6, "file.txt", "text/plain", b"hello")
    out.add_attachment(7, 8, "file.bin", "", b"")
    for i in range(500):
        t = 10**9 + i * 20_000_000
        out.add_message(a, t, b"a%d" % i, t - 1, i)
        out.add_message(b, t + 5, b"b%d" % i, t, i)
        if i % 50 == 0:
            out.add_message(image, t + 7, bytes([i % 251]) * 150_000, t, i)
    out.finish()


def patch(path, opcode, offset, value, fix_crcs=True, nth=0):
    """Writes `value` (bytes) at `offset` in the content of the nth top-level record with this opcode, and makes the CRCs
    of the data section and of the summary right again."""
    data = bytearray(open(path, "rb").read())
    pos, section, seen = 8, 0, 0
    while pos < len(data) - 8:
        op, size = data[pos], struct.unpack_from("<Q", data, pos + 1)[0]
        content = pos + 9
        if op == opcode:
            if seen == nth:
                value = value(data[content:content + size]) if callable(value) else value
                assert data[content + offset:content + offset + len(value)] != value
                data[content + offset:content + offset + len(value)] = value
            seen += 1
        if fix_crcs and op == 0x0F:
            struct.pack_into("<I", data, content, zlib.crc32(data[:pos]))
        elif fix_crcs and op == 0x02:
            struct.pack_into("<I", data, content + 16, zlib.crc32(data[section:content + 16]))
        pos = content + size
        if op == 0x0F:
            section = pos
    assert seen > nth
    with open(path, "wb") as f:
        f.write(data)


def rebuild(path, edit):
    """Replaces the records of the summary by edit(records), with records = [[opcode, content], ...]. The footer, and each
    summary offset whose group is there, are made right again. So only the edit itself is wrong."""
    data, pos, start, records = open(path, "rb").read(), 8, 0, []
    while pos < len(data) - 8:
        op, size = data[pos], struct.unpack_from("<Q", data, pos + 1)[0]
        if start and op != 0x02:
            records.append([op, data[pos + 9:pos + 9 + size]])
        pos += 9 + size
        if op == 0x0F:
            start = pos
    records = edit(records)
    groups, offsets_start, pos = {}, 0, start
    for op, content in records:
        if op == 0x0E:
            offsets_start = offsets_start or pos
        else:
            first, length = groups.get(op, (pos, 0))
            groups[op] = first, length + 9 + len(content)
        pos += 9 + len(content)
    out = b""
    for op, content in records:
        if op == 0x0E and content[0] in groups:
            content = struct.pack("<BQQ", content[0], *groups[content[0]])
        out += struct.pack("<BQ", op, len(content)) + content
    out += struct.pack("<BQQQ", 0x02, 20, start, offsets_start)
    with open(path, "wb") as f:
        f.write(data[:start] + out + struct.pack("<I", zlib.crc32(out)) + data[-8:])


def splice(path, opcode, edit, nth=0):
    """Replaces the nth top-level record with this opcode by the bytes edit(content). Nothing else is made right."""
    data, pos, seen = open(path, "rb").read(), 8, 0
    while pos < len(data) - 8:
        end = pos + 9 + struct.unpack_from("<Q", data, pos + 1)[0]
        if data[pos] == opcode:
            if seen == nth:
                break
            seen += 1
        pos = end
    assert data[pos] == opcode
    with open(path, "wb") as f:
        f.write(data[:pos] + edit(data[pos + 9:end]) + data[end:])


def self_test(verify):
    with tempfile.TemporaryDirectory() as tmp:
        original, repacked = os.path.join(tmp, "a.mcap"), os.path.join(tmp, "b.mcap")
        make_original(original)

        def failed_checks(**env):
            r = subprocess.run([verify, original, repacked], capture_output=True, text=True, env={**os.environ, **env})
            failed = {l.split()[1].rstrip(":") for l in r.stdout.splitlines() if l.startswith("FAIL ")}
            assert (r.returncode == 0) == (not failed), r.stdout
            return failed

        def once(change):  # applies `change` to the first batch with 2 or more messages
            state = {"done": False}

            def edit(batch):
                if state["done"] or len(batch) < 2:
                    return [batch]
                state["done"] = True
                return change(batch)

            return edit

        def replace(**fields):
            def change(batch):
                m = batch[1]
                values = dict(channel_id=m.channel_id, log_time=m.log_time, data=m.data,
                              publish_time=m.publish_time, sequence=m.sequence)
                return [[batch[0], Message(**{**values, **fields}), *batch[2:]]]
            return change

        def on(kind, change):  # applies `change` to the first record of this type
            state = {"done": False}

            def edit(r):
                if state["done"] or not isinstance(r, kind):
                    return [r]
                state["done"] = True
                return change(r)

            return edit

        def field(**fields):
            return lambda r: [changed(r, **fields)]

        def swap(kind):  # writes the first record of this type after the second one
            first = []

            def edit(r):
                if not isinstance(r, kind) or len(first) == 2:
                    return [r]
                first.append(r)
                return first[::-1] if len(first) == 2 else []

            return edit

        def definition(which, **fields):  # which: 0 = a schema, 1 = a channel
            def edit(*definitions):
                definitions[which][1] = changed(definitions[which][1], **fields)
            return edit

        held = []

        def mix(batch):  # puts the first batch of small messages in the chunk of the next one, of another channel
            if len(batch) < 2:
                return [batch]
            if not held:
                held.append(batch)
                return []
            if held[0] is not None:
                batch, held[0] = held[0] + batch, None
            return [batch]

        cases = [
            ("correct file", {}, set()),
            ("one message removed", dict(edit=once(lambda b: [b[1:]])), {"message-count", "messages"}),
            ("two messages swapped", dict(edit=once(lambda b: [[b[1], b[0], *b[2:]]])), {"messages"}),
            ("payload changed", dict(edit=once(replace(data=b"zz"))), {"messages"}),
            ("sequence changed", dict(edit=once(replace(sequence=9999))), {"messages"}),
            ("publish time changed", dict(edit=once(replace(publish_time=1))), {"messages"}),
            ("log time changed", dict(edit=once(replace(log_time=10**9 + 1))), {"messages"}),
            ("metadata lost", dict(edit_record=on(Metadata, lambda r: [])), {"metadata"}),
            ("metadata name", dict(edit_record=on(Metadata, field(name="infO"))), {"metadata"}),
            ("metadata value", dict(edit_record=on(Metadata, field(metadata={"x": "1", "a": "3"}))), {"metadata"}),
            ("metadata pair lost", dict(edit_record=on(Metadata, field(metadata={"x": "1"}))), {"metadata"}),
            ("metadata pairs swapped", dict(edit_record=on(Metadata, field(metadata={"a": "2", "x": "1"}))), {"metadata"}),
            ("metadata records swapped", dict(edit_record=swap(Metadata)), {"metadata"}),
            ("attachment lost", dict(edit_record=on(Attachment, lambda r: [])), {"attachments"}),
            ("attachments swapped", dict(edit_record=swap(Attachment)), {"attachments"}),
            *[(f"attachment {k}", dict(edit_record=on(Attachment, field(**{k: v}))), {"attachments"})
              for k, v in dict(name="x", media_type="x", log_time=1, create_time=1, data=b"hellO").items()],
            ("profile changed", dict(edit_record=on(Header, field(profile="x"))), {"profile"}),
            ("library changed", dict(edit_record=on(Header, field(library="test"))), {"library"}),
            *[(f"schema {k}", dict(edit_definitions=definition(0, **{k: v})), {"schemas"})
              for k, v in dict(name="x", encoding="x", data=b"x").items()],
            *[(f"channel {k} {v}", dict(edit_definitions=definition(1, **{k: v})), {"channels"})
              for k, v in [("topic", "x"), ("message_encoding", "x"), ("schema_id", 0), ("metadata", {"k": "/a"}),
                           ("metadata", {"a": "", "k": "/a"})]],
            ("two channels in a chunk", dict(edit=mix, batch_bytes=1000), {"layout-one-channel"}),
            ("large messages batched", dict(threshold=10**9, batch_bytes=10**6), {"layout-large-alone"}),
        ]
        for name, options, expected in cases:
            repack(original, repacked, **options)
            got = failed_checks()
            print("ok  " if got == expected else "BAD ", name, "->", sorted(got) or "pass")
            assert got == expected, f"expected {sorted(expected)}"

        # One field of the output changed in place. `doctor` and the reader can see some of these too, so they do not count.
        also = {"doctor", "indexed-read"}
        one = struct.pack("<Q", 1)
        patches = [
            ("message index: offset", {"message-index"}, 0x07, 6 + 8, one),
            ("message index: time", {"message-index"}, 0x07, 6, one),
            ("message index: order", {"message-index"}, 0x07, 6, lambda index: index[22:38] + index[6:22]),
            ("message index: channel", {"message-index", "chunk-index"}, 0x07, 0, b"\x04"),
            *[(f"chunk index: {name}", {"chunk-index"}, 0x08, offset, one) for name, offset in
              dict(start=0, end=8, offset=16, length=24, message_index_offset=38, message_index_length=46,
                   compressed_size=62, uncompressed_size=70).items()],
            ("chunk: start time", {"chunk-index"}, 0x06, 0, one),
            *[(f"attachment index: {name}", {"attachment-index"}, 0x0A, offset, one) for name, offset in
              dict(offset=0, length=8, log_time=16, create_time=24, data_size=32).items()],
            ("attachment index: name", {"attachment-index"}, 0x0A, 44, b"F"),
            *[(f"metadata index: {name}", {"metadata-index"}, 0x0D, offset, value) for name, offset, value in
              [("offset", 0, one), ("length", 8, one), ("name", 20, b"I")]],
            *[(f"statistics: {name}", {"statistics"}, 0x0B, offset, b"\x63") for name, offset in
              dict(messages=0, schemas=8, channels=10, attachments=14, metadata=18, chunks=22, start=26, end=34,
                   channel_count=48).items()],
            ("summary offset: start", {"summary-offsets"}, 0x0E, 1, one),
            ("summary offset: length", {"summary-offsets"}, 0x0E, 9, one),
            ("footer: summary start", {"summary-offsets"}, 0x02, 0, one),
            ("footer: summary offset start", {"summary-offsets"}, 0x02, 8, one),
        ]
        for name, expected, opcode, offset, value in patches:
            repack(original, repacked)
            patch(repacked, opcode, offset, value, nth=10 if callable(value) else 0)  # 0 to 9: chunks of one message
            got = failed_checks()
            print("ok  " if expected <= got <= expected | also else "BAD ", name, "->", sorted(got) or "pass")
            assert expected <= got <= expected | also, f"expected {sorted(expected)}"

        def after_offsets(records):  # the last chunk index comes after the first summary offset
            last = max(i for i, r in enumerate(records) if r[0] == 0x08)
            first = min(i for i, r in enumerate(records) if r[0] == 0x0E)
            return records[:last] + records[last + 1:first + 1] + [records[last]] + records[first + 1:]

        def all_after_offsets(records):  # the whole group of the chunk indexes does
            chunks = [r for r in records if r[0] == 0x08]
            rest = [r for r in records if r[0] != 0x08]
            first = min(i for i, r in enumerate(rest) if r[0] == 0x0E)
            return rest[:first + 1] + chunks + rest[first + 1:]

        def statistics(*counts):
            def edit(records):
                for r in records:
                    if r[0] == 0x0B:
                        size = struct.unpack_from("<I", r[1], 42)[0]
                        r[1] = (r[1][:42] + struct.pack("<I", size + 10 * len(counts)) + r[1][46:] +
                                b"".join(struct.pack("<HQ", *c) for c in counts))
                return records
            return edit

        for name, expected, edit in [
            ("the summary made again without a change", set(), lambda records: records),
            ("a chunk index after the first summary offset", {"summary-offsets", "indexed-read"}, after_offsets),
            ("all chunk indexes after the first summary offset", {"summary-offsets", "indexed-read"}, all_after_offsets),
            ("a summary offset twice", {"summary-offsets"}, lambda records: records + records[-1:]),
            ("a summary offset lost", {"summary-offsets"}, lambda records: records[:-1]),
            ("statistics: channel that does not exist", {"statistics"}, statistics((99, 0))),
            ("statistics: channel twice", {"statistics"}, statistics((1, 7))),
            ("chunk index lost", {"chunk-index", "indexed-read"}, lambda records: [
                r for i, r in enumerate(records) if r[0] != 0x08 or records[i - 1][0] == 0x08]),
            ("channel not in the summary", {"summary", "indexed-read"}, lambda records: [
                r for r in records if r[0] != 0x04 or r[1][:2] != b"\x01\0"]),
        ]:
            repack(original, repacked)
            rebuild(repacked, edit)
            got = failed_checks()
            print("ok  " if expected == got - {"doctor"} else "BAD ", name, "->", sorted(got) or "pass")
            assert expected == got - {"doctor"}, f"expected {sorted(expected)}"
        def record(opcode, content):
            return struct.pack("<BQ", opcode, len(content)) + content

        def channel_twice(content):  # a chunk index whose first message index offset is there twice
            size = struct.unpack_from("<I", content, 32)[0]
            return record(0x08, content[:32] + struct.pack("<I", size + 10) + content[36:46] + content[36:])

        def lz4_chunk(content):
            import lz4.frame
            size, n = struct.unpack_from("<Q", content, 16)[0], struct.unpack_from("<I", content, 28)[0]
            packed = lz4.frame.compress(zstandard.decompress(content[40 + n:], size))
            return record(0x06, content[:28] + struct.pack("<I", 3) + b"lz4" + struct.pack("<Q", len(packed)) + packed)

        names = {0x01: "header", 0x06: "chunk", 0x07: "message index", 0x08: "chunk index", 0x0A: "attachment index",
                 0x0B: "statistics", 0x0D: "metadata index", 0x0E: "summary offset", 0x0F: "data end"}
        late = {0x05: ("message", struct.pack("<HIQQ", 1, 0, 0, 0)), 0x07: ("message index", struct.pack("<HI", 1, 0)),
                0x09: ("attachment", bytes(36)), 0x0C: ("metadata", bytes(8)), 0x0F: ("second data end", bytes(4)),
                0x06: ("chunk", bytes(40))}
        splices = [
            *[(f"unknown bytes: {name}", "structure", op, lambda c, op=op: record(op, c + b"new"))
              for op, name in names.items()],
            *[(f"after the data end: {name}", "structure", 0x0F, lambda c, op=op, x=x: record(0x0F, c) + record(op, x))
              for op, (name, x) in late.items()],
            ("two headers", "structure", 0x01, lambda c: 2 * record(0x01, c)),
            ("chunk index: channel twice", "chunk-index", 0x08, channel_twice),
            ("message index of a channel without messages", "message-index", 0x07,
             lambda c: record(0x07, c) + record(0x07, struct.pack("<HI", 4, 0))),
            ("lz4 chunk", "layout-compression", 0x06, lz4_chunk),
        ]
        for name, expected, opcode, edit in splices:  # other checks can fail too, because the offsets change
            repack(original, repacked)
            splice(repacked, opcode, edit)
            got = failed_checks(MCAP_CLI="true")  # with wrong offsets `mcap doctor` can allocate gigabytes
            print("ok  " if expected in got else "BAD ", name, "->", sorted(got) or "pass")
            assert expected in got, f"expected {expected}"

        def pairs_swapped(content):  # {"k": "/a", "a": ""} -> {"a": "", "k": "/a"}
            k, a = b"\1\0\0\0k\2\0\0\0/a", b"\1\0\0\0a\0\0\0\0"
            assert content.endswith(k + a)
            return content[:-len(k + a)] + a + k

        repack(original, repacked)
        rebuild(repacked, lambda records: [[op, pairs_swapped(c) if op == 0x04 and c[:2] == b"\1\0" else c]
                                           for op, c in records])
        got = failed_checks()
        print("ok  " if got == {"readable"} else "BAD ", "second definition with other bytes ->", sorted(got) or "pass")
        assert got == {"readable"}

        def pair_twice(content):  # {"k": "/a", "a": ""} -> {"k": "/a", "a": "", "a": ""}
            size, pair = 11 + 9, b"\1\0\0\0a\0\0\0\0"
            assert content[-size - 4:-size] == struct.pack("<I", size)
            return content[:-size - 4] + struct.pack("<I", size + 9) + content[-size:] + pair

        repack(original, repacked)
        damaged = original + ".damaged"
        for name, code, change in [("pairs in another order", 0, pairs_swapped), ("a pair twice", 2, pair_twice)]:
            shutil.copy(original, damaged)
            rebuild(damaged, lambda records: [[op, change(c) if op == 0x04 and c[:2] == b"\1\0" else c]
                                              for op, c in records])
            r = subprocess.run([verify, damaged, repacked], capture_output=True, text=True)
            print("ok  " if r.returncode == code else "BAD ", "original, second definition:", name, "-> exit", r.returncode)
            assert r.returncode == code, r.stdout + r.stderr

        for name, expected, opcode, offset in [("CRC of the data section", "data-crc", 0x0F, 0),
                                               ("CRC of the summary", "summary-crc", 0x02, 16)]:
            repack(original, repacked)
            patch(repacked, opcode, offset, b"\0\0\0\0", fix_crcs=False)
            got = failed_checks()
            print("ok  " if expected in got else "BAD ", name, "->", sorted(got) or "pass")
            assert expected in got


if __name__ == "__main__":
    if sys.argv[1:2] == ["--repack"]:
        p = argparse.ArgumentParser()
        p.add_argument("--repack", nargs=2)
        p.add_argument("--batch-bytes", type=int, default=100000)
        p.add_argument("--large-threshold", type=int, default=100000)
        p.add_argument("--zstd-level", type=int, default=1)
        p.add_argument("--window-secs", type=float, default=0)
        args = p.parse_args()
        counts = repack(*args.repack, args.batch_bytes, args.large_threshold, args.zstd_level, args.window_secs)
        sizes = [os.path.getsize(p) for p in args.repack]
        print(json.dumps({**counts, "input_bytes": sizes[0], "output_bytes": sizes[1]}))
    else:
        self_test(sys.argv[1])

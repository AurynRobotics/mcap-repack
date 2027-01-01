#!/usr/bin/env python3
"""check_layout.py <mcap-repack> <folder for temporary files>: tests the layout rules of SPEC.md.

model() computes the chunks that rules 1 to 5 ask for. The output must have exactly these. The rules for compression,
runs and the zstd level have tests of their own.
"""
import collections, os, random, struct, subprocess, sys, tempfile

from make_files import CHUNK, MAGIC, MESSAGE, MESSAGE_INDEX, STATISTICS, build, channel, message

Chunk = collections.namedtuple("Chunk", "channel sequences payload size compression stored start end length")


def records(data):
    pos = 0
    while pos < len(data):
        size = struct.unpack_from("<Q", data, pos + 1)[0]
        yield data[pos], data[pos + 9:pos + 9 + size]
        pos += 9 + size


def convert(source, *options):
    """Returns the chunks of the output in file order, and the first and last log time of its statistics."""
    import zstandard
    with open(work + "/in.mcap", "wb") as f:
        f.write(source)
    subprocess.run([repack, work + "/in.mcap", work + "/out.mcap", *map(str, options)], check=True,
                   stdout=subprocess.DEVNULL)
    chunks, times = [], None
    for op, content in records(open(work + "/out.mcap", "rb").read()[len(MAGIC):-len(MAGIC)]):
        if op == CHUNK:
            start, end, size, _, n = struct.unpack_from("<QQQII", content)
            compression, raw = content[32:32 + n].decode(), content[40 + n:]
            inner = zstandard.decompress(raw, size) if compression else raw
            messages = [(*struct.unpack_from("<HI", m), len(m) - 22) for o, m in records(inner) if o == MESSAGE]
            assert len({m[0] for m in messages}) == 1
            chunks.append(Chunk(messages[0][0], [m[1] for m in messages], sum(m[2] for m in messages), size,
                                compression, len(raw), start, end, 9 + len(content)))
        elif op == MESSAGE_INDEX:  # the size of a run includes the message indexes
            chunks[-1] = chunks[-1]._replace(length=chunks[-1].length + 9 + len(content))
        elif op == STATISTICS:
            times = struct.unpack_from("<QQ", content, 26)
    return chunks, times


def model(messages, batch_bytes=100_000, large=100_000, window=0):
    """messages: (channel, log time, payload size). Returns [(channel, sequences, first time, last time)]."""
    out, batches, newest = [], {}, 0  # batches: channel -> [window, payload bytes, numbers of the messages]

    def close(channel_id):
        numbers = batches.pop(channel_id)[2]
        times = [messages[i][1] for i in numbers]
        out.append((channel_id, numbers, min(times), max(times)))

    for i, (channel_id, time, size) in enumerate(messages):
        index = (time - messages[0][1]) // window if window else 0
        if index > newest:
            newest = index
            for c in list(batches):
                close(c)
        if channel_id in batches and (size >= large or batches[channel_id][0] != index):
            close(channel_id)
        batch = batches.setdefault(channel_id, [index, 0, []])
        batch[1] += size
        batch[2].append(i)
        if size >= large or batch[1] >= batch_bytes or len(batch[2]) >= 8192:
            close(channel_id)
    for c in list(batches):
        close(c)
    return out


def source(messages, data=bytes):
    channels = [channel(c, 0, f"/{c}") for c in sorted({m[0] for m in messages})]
    return build(*channels, *[message(c, i, data(size), time) for i, (c, time, size) in enumerate(messages)])


def test_batches():
    rng = random.Random(1)
    # Log times that jump back by up to 0.4 s, and payloads at both sides of the thresholds.
    messages = [(rng.randint(1, 4), 10**9 + i * 10**7 - rng.randint(0, 4 * 10**8), rng.choice([0, 10, 99, 100, 300]))
                for i in range(2000)]
    for args in [{}, dict(batch_bytes=1000), dict(batch_bytes=1001), dict(batch_bytes=1000, large=100),
                 dict(large=300), dict(large=301), dict(window=10**9), dict(window=250_000_000, batch_bytes=700)]:
        names = dict(batch_bytes=("--batch-bytes", 1), large=("--large-threshold", 1), window=("--window-secs", 1e-9))
        options = [x for k, v in args.items() for x in (names[k][0], v * names[k][1])]
        chunks, times = convert(source(messages), "--run-bytes", 0, *options)
        assert [(c.channel, c.sequences, c.start, c.end) for c in chunks] == model(messages, **args), args
        assert times == (min(m[1] for m in messages), max(m[1] for m in messages)), args
    messages = [(1, i, 100) for i in range(2500)]  # the default of --batch-bytes
    assert [len(c.sequences) for c in convert(source(messages))[0]] == [1000, 1000, 500]
    messages = [(1, i, size) for i, size in enumerate([99_999, 100_000, 99_999])]  # the default of --large-threshold
    assert [len(c.sequences) for c in convert(source(messages))[0]] == [1, 1, 1]
    messages = [(1, i, 0) for i in range(20_000)]  # the limit of 8192 messages
    assert [len(c.sequences) for c in convert(source(messages))[0]] == [8192, 8192, 3616]


def test_run_order():
    # Mean sizes: 1: 300, 2: 20, 3: 100, 4: 20. So the order is 2, 4, 3, 1.
    sizes = {1: 300, 2: 20, 3: 100, 4: 20}
    messages = [(c, i, sizes[c]) for i in range(100) for c in (1, 4, 3, 2)]
    chunks, _ = convert(source(messages), "--batch-bytes", 1000)
    order = [c.channel for c in chunks]
    assert order == sorted(order, key=[2, 4, 3, 1].index) and len(order) > 8, order
    for c in sizes:  # the messages of one channel keep their order
        sequences = [s for chunk in chunks if chunk.channel == c for s in chunk.sequences]
        assert sequences == sorted(sequences)


def test_run_order_large():
    # The mean of rule 8 includes the large messages. Channel 1: one of 100,000 bytes and 100 of 20: more than 100.
    messages = [(1, 0, 100_000)] + [(c, i, {1: 20, 2: 100}[c]) for i in range(100) for c in (1, 2)]
    order = [c.channel for c in convert(source(messages), "--batch-bytes", 1000)[0]]
    assert order == [1] + [2] * 10 + [1] * 2, order


def test_run_size():
    messages = [(1 + i % 2, i, [400, 500][i % 2]) for i in range(1000)]
    for run_bytes in (20_000, 50_000):
        chunks, _ = convert(source(messages, random.Random(1).randbytes), "--batch-bytes", 2000, "--run-bytes", run_bytes)
        runs = [[chunks[0]]]
        for previous, chunk in zip(chunks, chunks[1:]):
            if (previous.channel, chunk.channel) == (2, 1):  # each run has chunks of both, channel 1 first
                runs.append([])
            runs[-1].append(chunk)
        lengths = [sum(c.length for c in run) for run in runs]
        limit = run_bytes + max(c.length for c in chunks)
        assert len(runs) > 3 and min(lengths[:-1]) >= run_bytes and max(lengths) < limit, lengths


def test_zstd_level():
    rng = random.Random(1)
    words = [rng.randbytes(8) for _ in range(300)]
    text = b"".join(rng.choice(words) for _ in range(10_000))
    data = build(channel(1, 0), message(data=text))
    sizes = {level: convert(data, "--zstd-level", level)[0][0].stored for level in (-7, 1, 19)}
    assert sizes[-7] > sizes[1] > sizes[19], sizes
    assert convert(data)[0][0].stored == sizes[1], "the default is not 1"


def test_compression_rules():
    fixed = len(channel(1, 0)) + len(message(data=b""))
    for size, expected in (1023, ""), (1024, "zstd"):
        chunk, = convert(build(channel(1, 0), message(data=bytes(size - fixed))))[0]
        assert (chunk.size, chunk.compression) == (size, expected), chunk
    noise = random.Random(1).randbytes(90_000)  # it cannot be compressed; the zeros before it need almost no bytes
    for zeros, expected in (1_500, ""), (2_100, "zstd"):
        chunk, = convert(build(channel(1, 0), message(data=bytes(zeros) + noise)))[0]
        assert chunk.compression == expected, (zeros, chunk.size, chunk.stored)


if __name__ == "__main__":
    repack = os.path.abspath(sys.argv[1])
    failed = 0
    with tempfile.TemporaryDirectory(dir=sys.argv[2]) as work:
        for name, test in [(n, t) for n, t in globals().items() if n.startswith("test_")]:
            try:
                test()
                print(f"ok    layout: {name}")
            except AssertionError as error:
                print(f"FAIL  layout: {name}: {str(error)[:300]}")
                failed += 1
    sys.exit(failed != 0)

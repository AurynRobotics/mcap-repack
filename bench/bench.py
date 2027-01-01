#!/usr/bin/env python3
"""Benchmark of the mcap-repack converter: conversion, verification, and reading before and after. See README.md."""
import argparse, contextlib, ctypes, hashlib, json, math, mmap, os, re, shlex, shutil, signal,\
    statistics, struct, subprocess, sys, tempfile, time
from pathlib import Path

import zstandard

HERE = Path(__file__).resolve().parent
WINDOW = ("0.5", "10")      # read window: start as a fraction of the duration, length in seconds
SLOW_SECS = 60              # the repeats of one measurement stop when together they took this long
SMALL_MEAN = 1000           # the "small topic" has a mean message size under this many bytes
MODES = {                   # mode in the report -> arguments of the reader. {small}, {large}: one topic. {all small}: the
                            # topics with a mean message size under --large-threshold
    "full": ["full"],
    "full-fileorder": ["full-fileorder"],
    "topic-small": ["topic", "{small}"],
    "topic-large": ["topic", "{large}"],
    "small-topics": ["small-topics", "{all small}"],
    "small-topics-fileorder": ["small-topics-fileorder", "{all small}"],
    "window": ["window", *WINDOW],
    "parallel-full": ["parallel-full"],
    "parallel-topic-small": ["parallel-topic", "{small}"],
    "parallel-topic-large": ["parallel-topic", "{large}"],
}
CAT_MODES = ("full", "topic-small")
libc = ctypes.CDLL(None, use_errno=True)
libc.mmap.restype = ctypes.c_void_p
libc.mmap.argtypes = [ctypes.c_void_p, ctypes.c_size_t, ctypes.c_int, ctypes.c_int, ctypes.c_int, ctypes.c_long]
libc.munmap.argtypes = [ctypes.c_void_p, ctypes.c_size_t]
libc.mincore.argtypes = [ctypes.c_void_p, ctypes.c_size_t, ctypes.c_char_p]


def log(*a):
    print(time.strftime("%H:%M:%S"), *a, flush=True)


def resident_fraction(path):
    """The part of the file that is in the page cache, from mincore(2)."""
    size = os.path.getsize(path)
    fd = os.open(path, os.O_RDONLY)
    try:
        addr = libc.mmap(None, size, mmap.PROT_READ, mmap.MAP_SHARED, fd, 0)
        if addr in (None, ctypes.c_void_p(-1).value):
            raise OSError(ctypes.get_errno(), "mmap")
        pages = (size + mmap.PAGESIZE - 1) // mmap.PAGESIZE
        vec = ctypes.create_string_buffer(pages)
        rc = libc.mincore(addr, size, vec)
        libc.munmap(addr, size)
        if rc:
            raise OSError(ctypes.get_errno(), "mincore")
        return sum(b & 1 for b in vec.raw[:pages]) / pages
    finally:
        os.close(fd)


def evict(path):
    fd = os.open(path, os.O_RDONLY)
    try:
        os.fsync(fd)
        os.posix_fadvise(fd, 0, 0, os.POSIX_FADV_DONTNEED)
    finally:
        os.close(fd)


def load_in_cache(path):
    with open(path, "rb", buffering=0) as f:
        while f.read(1 << 24):
            pass


PARTS = ("chunk data", "chunk headers", "message index", "chunk index", "schemas, channels", "rest")


def anatomy(path):
    """Bytes of the file by record type, and the median number of channels in a chunk (from the message indexes).

    "chunk data" is the compressed data, "chunk headers" the rest of the chunk records. The bytes of a record include
    its opcode and length (9 bytes). Schemas and channels inside a chunk count as chunk data."""
    size = dict.fromkeys(PARTS, 0)
    size["rest"] = 16  # the magic at the start and at the end
    part = {3: "schemas, channels", 4: "schemas, channels", 7: "message index", 8: "chunk index"}
    channels = []  # for each chunk
    codecs = {}    # compression -> uncompressed bytes
    with open(path, "rb") as f, mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ) as m:
        pos, end = 8, len(m) - 8
        while pos < end:
            opcode, length = struct.unpack_from("<BQ", m, pos)
            if opcode == 6:
                raw, _, codec = struct.unpack_from("<QII", m, pos + 9 + 16)
                data, = struct.unpack_from("<Q", m, pos + 9 + 32 + codec)
                name = m[pos + 41:pos + 41 + codec].decode() or "none"
                codecs[name] = codecs.get(name, 0) + raw
                size["chunk data"] += data
                size["chunk headers"] += 9 + length - data
                channels.append(0)
            else:
                size[part.get(opcode, "rest")] += 9 + length
                if opcode == 7 and channels and struct.unpack_from("<I", m, pos + 11)[0]:
                    channels[-1] += 1
            pos += 9 + length
    assert sum(size.values()) == os.path.getsize(path), f"{path}: the records do not add up to the file size"
    return dict(bytes=size, codecs=codecs, chunks=len(channels), median_channels_per_chunk=statistics.median(channels or [0]),
                max_channels_per_chunk=max(channels, default=0))


def zstd_level(path):
    """The zstd level of an original: one chunk is compressed again at each level, and the nearest size wins.

    The chunk is the first one with more than 100 kB of data, else the largest. Returns the level, the relative
    difference of the sizes and the size of the chunk; None if the file has no zstd chunk."""
    best = None
    with open(path, "rb") as f, mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ) as m:
        pos = 8
        while pos < len(m) - 8:
            opcode, length = struct.unpack_from("<BQ", m, pos)
            if opcode == 6:
                raw, _, codec = struct.unpack_from("<QII", m, pos + 9 + 16)
                if m[pos + 41:pos + 41 + codec] == b"zstd" and (best is None or raw > best[0]):
                    data, = struct.unpack_from("<Q", m, pos + 41 + codec)
                    best = raw, pos + 49 + codec, data
                    if raw > 100_000:
                        break
            pos += 9 + length
        if best is None:
            return None
        raw, start, stored = best
        chunk = zstandard.ZstdDecompressor().decompress(m[start:start + stored], max_output_size=raw)
    distance = lambda level: abs(len(zstandard.ZstdCompressor(level=level).compress(chunk)) - stored) / stored
    match = {level: distance(level) for level in (*range(1, 13), 19, *range(-1, -8, -1))}
    level = min(match, key=match.get)
    return dict(level=level, distance=match[level], chunk_bytes=raw)


def run(cmd, timeout, stdout=subprocess.PIPE, env=None):
    """Returns (ok, stdout, error text, wall seconds). Kills the whole process group on a timeout or Ctrl-C."""
    begin = time.perf_counter()
    p = subprocess.Popen(cmd, stdout=stdout, stderr=subprocess.PIPE, text=True, start_new_session=True,
                         env=env)
    try:
        out, err = p.communicate(timeout=timeout)
    except BaseException as e:
        with contextlib.suppress(ProcessLookupError):  # it can end by itself at the same moment
            os.killpg(p.pid, signal.SIGKILL)
        p.communicate()
        if isinstance(e, subprocess.TimeoutExpired):
            return False, "", f"timeout after {timeout} s", float(timeout)
        raise
    wall = time.perf_counter() - begin
    return p.returncode == 0, out or "", "" if p.returncode == 0 else f"exit {p.returncode}: {err[-500:]}", wall


def sha(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()[:12]


class Results:
    """results.jsonl. A key that has a good record is not measured again; a failed one is."""

    def __init__(self, path):
        self.path, self.records = path, {}
        if path.exists():
            for line in path.read_text().splitlines():
                try:
                    r = json.loads(line)
                except ValueError:
                    continue  # the last line of an interrupted run
                self.records[self.key(r)] = r
            if not path.read_bytes().endswith(b"\n"):
                with open(path, "a") as f:
                    f.write("\n")

    @staticmethod
    def key(r):
        return tuple(r.get(k) for k in ("label", "layout", "kind", "reader", "mode", "cache"))

    def get(self, **k):
        return self.records.get(self.key(k))

    def done(self, converter=None, **k):
        r = self.get(**k)
        return bool(r and r["ok"] and r.get("converter") == converter)

    def add(self, **r):
        self.records[self.key(r)] = r
        with open(self.path, "a") as f:
            f.write(json.dumps(r) + "\n")
        shown = r.get("wall_s")
        log(r["label"], r["layout"], r["kind"], r.get("reader", ""), r.get("mode", ""), r.get("cache", ""),
            f"{shown:.3f} s" if shown is not None else "", "" if r["ok"] else "FAILED " + r.get("error", "")[:200])


def read_manifest(path):
    files = []
    for line in Path(path).read_text().splitlines():
        line = line.strip()
        if line and not line.startswith("#"):
            # "<label> = <path>", or only a path
            label, sep, name = line.partition(" = ")
            files.append((label.strip(), name.strip()) if sep else (f"file-{len(files) + 1}", line))
    if len({label for label, _ in files}) != len(files):
        sys.exit("manifest: two files have the same label")
    if any("/" in label for label, _ in files):  # a label is part of a file name in the work folder
        sys.exit("manifest: a label has a '/'")
    return files


def read_variants(path):
    """One variant per line: "<label> <converter arguments...>". Returns {label: [arguments]}.
    {orig} in an argument is the zstd level of the original file."""
    variants = {}
    for line in Path(path).read_text().splitlines():
        words = shlex.split(line, comments=True)
        if words:
            if words[0] in variants or "/" in words[0] or any(w.startswith("--large-threshold") for w in words):
                sys.exit(f"{path}: a repeated label, a '/' in a label, or --large-threshold (an option of bench.py): {line}")
            variants[words[0]] = words[1:]
    return variants


class Bench:
    def __init__(self, args):
        self.a = args
        self.out = Path(args.out)
        self.work = Path(args.work or self.out / "work")
        self.work.mkdir(parents=True, exist_ok=True)
        build = Path(args.build)
        self.readers = {r: str(build / f"reader_{r}") for r in ("upstream", "fork")}
        self.verify = str(build / "verify")
        self.cli = shutil.which(os.path.expanduser(args.mcap_cli)) or args.mcap_cli
        os.environ["MCAP_CLI"] = self.cli  # for verify
        self.converters = {"cpp": os.path.abspath(args.cpp)} if args.cpp else {}
        for p in (*self.readers.values(), self.verify, self.cli, *self.converters.values()):
            if not os.access(p, os.X_OK):
                sys.exit(f"not an executable file: {p}")
        self.sha = {n: sha(p) for n, p in self.converters.items()}
        self.variants = read_variants(args.variants)
        self.results = Results(self.out / "results.jsonl")
        # One output folder holds one configuration, else a restart would mix figures that cannot be compared.
        config = {"runs": args.runs, "large_threshold": args.large_threshold, "window": WINDOW, "slow_s": SLOW_SECS,
                  "readers": {r: sha(p) for r, p in self.readers.items()}}
        config = json.loads(json.dumps(config))
        file = self.out / "config.json"
        if file.exists() and json.loads(file.read_text()) != config:
            sys.exit(f"{file} has other parameters or other readers: use a new output folder")
        file.write_text(json.dumps(config, indent=1) + "\n")

    def layouts(self):
        yield "original", None, None
        for name in self.converters:
            for variant in self.variants:
                yield f"{name}-{variant}", name, variant

    def measurements(self, topics):
        for reader in (*self.readers, "mcap_cat"):
            for mode in CAT_MODES if reader == "mcap_cat" else MODES:
                if mode.startswith("parallel") and reader != "fork":
                    continue
                if any(a[0] == "{" and not topics[a[1:-1]] for a in MODES[mode]):
                    continue  # the file has no such topic
                for cache in ("warm",) if reader == "mcap_cat" else ("warm", "cold"):
                    yield reader, mode, cache

    def info(self, label, path):
        r = self.results.get(label=label, layout="original", kind="info")
        size = os.path.getsize(path)
        if r and r["ok"]:
            if r["input_bytes"] != size:
                sys.exit(f"{label}: the file is not the one in results.jsonl (its size changed)")
            return r
        ok, out, err, _ = run([self.readers["upstream"], path, "stats", str(self.a.large_threshold)], self.a.timeout)
        r = dict(label=label, layout="original", kind="info", ok=ok, input_bytes=size)
        if not ok:
            self.results.add(**r, error=err)
            return None
        s = json.loads(out)
        mean = lambda t: t["bytes"] / t["messages"]
        small = max((t for t in s["topics"] if mean(t) < SMALL_MEAN), key=lambda t: t["messages"], default=None)
        large = max((t for t in s["topics"] if mean(t) >= self.a.large_threshold), key=lambda t: t["bytes"],
                    default=None)
        r.update({k: s[k] for k in ("messages", "payload_bytes", "channels")}, small=small, large=large,
                 large_messages=sum(t["large"] for t in s["topics"]), topics_with_messages=len(s["topics"]),
                 small_topics=[t["topic"] for t in s["topics"] if mean(t) < self.a.large_threshold],
                 small_topics_bytes=sum(t["bytes"] for t in s["topics"] if mean(t) < self.a.large_threshold),
                 **anatomy(path),
                 zstd=zstd_level(path))
        self.results.add(**r)
        return r

    def convert(self, base, name, args, source, target):
        """Runs the converter. True if the repacked file is there."""
        load_in_cache(source)
        report = Path(target).with_name("time.txt")
        cmd = ["/usr/bin/time", "-v", "-o", str(report), self.converters[name], source, target,
               "--large-threshold", str(self.a.large_threshold), *args]
        ok, out, err, wall = run(cmd, self.a.timeout, env={**os.environ, "LC_ALL": "C"})  # the text of time is parsed
        if not ok:
            Path(target).unlink(missing_ok=True)
        if self.results.done(kind="convert", **base):
            return ok  # a restart: the file is made again, but its figures are known
        r = dict(kind="convert", ok=ok, converter_args=cmd[7:], wall_s=wall)
        if ok:
            text = report.read_text()
            field = lambda key: float(re.search(re.escape(key) + r": ([\d.]+)", text)[1])
            r.update(cpu_s=field("User time (seconds)") + field("System time (seconds)"),
                     peak_rss_kb=int(field("Maximum resident set size (kbytes)")), output_bytes=os.path.getsize(target),
                     **anatomy(target))
            try:
                r["converter_json"] = json.loads(out.strip().splitlines()[-1])
                if r["converter_json"]["chunks"] != r["chunks"]:
                    r["error"] = "the JSON line of the converter has a wrong number of chunks"
            except (ValueError, IndexError, KeyError, TypeError):
                r["error"] = "no valid JSON line on stdout"
        else:
            r["error"] = err
        self.results.add(**base, **r)
        return ok

    def measure(self, base, path, reader, mode, cache, topics):
        if reader == "mcap_cat":
            cmd = [self.cli, "cat", path] + (["--topics", *topics["small"]] if mode == "topic-small" else [])
        else:
            cmd = [self.readers[reader], path] + [
                x for a in MODES[mode] for x in (topics[a[1:-1]] if a[0] == "{" else [a])]

        def once():
            stdout = subprocess.DEVNULL if reader == "mcap_cat" else subprocess.PIPE
            ok, out, err, wall = run(cmd, self.a.timeout, stdout)
            if not ok:
                raise RuntimeError(err)
            return dict(wall_s=wall) if reader == "mcap_cat" else json.loads(out)

        r = dict(kind="read", reader=reader, mode=mode, cache=cache)
        try:
            if cache == "warm":
                load_in_cache(path)
                once()
            runs, resident = [], []
            while len(runs) < self.a.runs and sum(x["wall_s"] for x in runs) < SLOW_SECS:
                if cache == "cold":
                    evict(path)
                    resident.append(resident_fraction(path))
                runs.append(once())
            best = min(runs, key=lambda x: x["wall_s"])
            r.update(ok=True, wall_s=best["wall_s"], all_wall_s=[x["wall_s"] for x in runs])
            if reader != "mcap_cat":
                r.update({k: best[k] for k in ("messages", "payload_bytes")},
                         peak_rss_kb=max(x["peak_rss_kb"] for x in runs))
            if resident:
                r["resident_after_evict"] = max(resident)
                if max(resident) > 0.01:
                    r.update(ok=False, error=f"{max(resident):.0%} of the file stayed in the page cache")
        except RuntimeError as e:
            r.update(ok=False, error=str(e))
        self.results.add(**base, **r)

    def file(self, label, path):
        info = self.info(label, path)
        if not info:
            return
        topics = {k: [info[k]["topic"]] if info[k] else [] for k in ("small", "large")}
        topics["all small"] = info["small_topics"]
        todo = {}
        for layout, name, variant in self.layouts():
            # The arguments are a part of the identity: a changed line in variants.txt is measured again.
            level = str(info["zstd"]["level"] if info["zstd"] else 1)
            args = [a.replace("{orig}", level) for a in self.variants.get(variant, [])]
            converter = " ".join([self.sha[name], *args]) if name else None
            base = dict(label=label, layout=layout, converter=converter)
            reads = [m for m in self.measurements(topics)
                     if not self.results.done(kind="read", reader=m[0], mode=m[1], cache=m[2], **base)]
            checks = [k for k in ("convert", "verify") if name and not self.results.done(kind=k, **base)]
            # A verify that found a fault is a result, not a failed measurement.
            v = self.results.get(label=label, layout=layout, kind="verify")
            if "verify" in checks and v and v.get("exit") == 1 and v["converter"] == base["converter"]:
                checks.remove("verify")
            if reads or checks:
                todo[layout] = (name, args, base, reads, checks)
        if not todo:
            return
        if shutil.disk_usage(self.work).free < 3 * info["input_bytes"] + (2 << 30):
            sys.exit(f"{label}: not enough free space in {self.work}")
        # The original is read from a copy in the work folder: the same disk as the repacked files.
        # A fresh folder: the work folder can hold files of the user, also the recording itself.
        folder = Path(tempfile.mkdtemp(prefix="bench-", dir=self.work))
        source = str(folder / "original.mcap")
        try:
            shutil.copyfile(path, source)
            for layout, (name, args, base, reads, checks) in todo.items():
                target = str(folder / f"{label}.{layout}.mcap") if name else source
                if name and not self.convert(base, name, args, source, target):
                    continue
                if "verify" in checks:
                    ok, out, err, wall = run([self.verify, source, target, "--large-threshold",
                                              str(self.a.large_threshold)], self.a.timeout)
                    m = re.match(r"exit (\d+)", err)
                    self.results.add(**base, kind="verify", ok=ok, wall_s=wall, exit=0 if ok else m and int(m[1]),
                                     failed=re.findall(r"^FAIL ([\w-]+)", out, re.M), output=out, error=err)
                for reader, mode, cache in reads:
                    self.measure(base, target, reader, mode, cache, topics)
                if name and not self.a.keep:
                    os.remove(target)
        finally:
            if self.a.keep:
                for p in (source, folder / "time.txt"):
                    Path(p).unlink(missing_ok=True)
            else:
                shutil.rmtree(folder)


def geomean(v):
    return math.exp(sum(map(math.log, v)) / len(v))


def table(head, rows):
    if not rows:
        return "None.\n"
    line = lambda cells: "| " + " | ".join(map(str, cells)) + " |"
    return "\n".join([line(head), line(["---"] + ["---:"] * (len(head) - 1)), *map(line, rows)]) + "\n"


def codec_text(info):
    if not info["zstd"]:
        return f" Compression: {', '.join(info['codecs'])}; **original not zstd: sizes not comparable**, level 1 is used."
    z = info["zstd"]
    share = info["codecs"]["zstd"] / sum(info["codecs"].values())
    return (f" {share:.0%} of its data is in zstd chunks; level {z['level']} (the size matches within "
            f"{z['distance']:.2%} on a chunk of {z['chunk_bytes'] / 1000:.0f} kB).")


def write_report(results, path):
    """Everything comes from results.jsonl. No path and no topic name goes into the report."""
    recs = list(results.records.values())
    labels = list(dict.fromkeys(r["label"] for r in recs))
    layouts = list(dict.fromkeys(r["layout"] for r in recs))
    reads = {(r["label"], r["layout"], r["reader"], r["mode"], r["cache"]): r for r in recs if r["kind"] == "read"}
    pairs = [(r, m) for r in ("upstream", "fork", "mcap_cat") for m in MODES if any(k[2:4] == (r, m) for k in reads)]
    get = lambda label, layout, kind: results.get(label=label, layout=layout, kind=kind) or {}
    mb = lambda b: f"{b / 1e6:.2f}"
    problems, body = [], []

    for label in labels:
        info = get(label, "original", "info")
        if not info.get("ok"):
            problems.append(f"{label}: the original cannot be read")
            continue
        body.append(f"## {label}\n\n{info['messages']} messages in {info['channels']} channels, "
                    f"{info['large_messages']} large messages. The original has {info['chunks']} chunks with a median of "
                    f"{info['median_channels_per_chunk']:g} channels in a chunk (maximum {info['max_channels_per_chunk']})."
                    + codec_text(info)
                    + (" It already has one channel per chunk." if info["max_channels_per_chunk"] == 1 else ""))
        body.append(f"The mode small-topics reads {len(info['small_topics'])} of the {info['topics_with_messages']} topics "
                    f"with messages: {mb(info['small_topics_bytes'])} of {mb(info['payload_bytes'])} MB of payloads.")
        for k in ("small", "large"):
            t = info[k]
            body.append(f"The {k} topic: {t['messages']} messages, mean {t['bytes'] / t['messages']:.0f} bytes."
                        if t else f"No {k} topic.")
        rows = [["original", mb(info["input_bytes"]), "1.00", info["chunks"], "", "", "", ""]]
        parts = [["original", *(mb(info["bytes"][k]) for k in PARTS)]]
        for layout in layouts[1:] if layouts[0] == "original" else layouts:
            c, v = get(label, layout, "convert"), get(label, layout, "verify")
            if not c:
                continue
            if not c["ok"]:
                problems.append(f"{label} {layout}: the converter failed")
                continue
            if c.get("error"):
                problems.append(f"{label} {layout}: {c['error']}")
            if v and not v["ok"]:
                problems.append(f"{label} {layout}: verify failed: {', '.join(v['failed']) or 'it did not finish'}")
            rows.append([layout, mb(c["output_bytes"]), f"{c['output_bytes'] / info['input_bytes']:.2f}",
                         c["chunks"], f"{c['wall_s']:.2f}", f"{c['cpu_s']:.2f}",
                         f"{c['peak_rss_kb'] / 1024:.0f}", {True: "pass", False: "FAIL"}.get(v.get("ok"), "")])
            parts.append([layout, *(mb(c["bytes"][k]) for k in PARTS)])
        body.append("\n" + table(["Layout", "Size (MB)", "Ratio", "Chunks", "Convert (s)", "CPU (s)", "Peak (MiB)",
                                  "Verify"], rows))
        body.append("Size by record type (MB):\n\n" + table(["Layout", *(k.capitalize() for k in PARTS)], parts))
        rows = []
        for reader, mode in pairs:
            for cache in ("warm", "cold"):
                row = [reads.get((label, l, reader, mode, cache)) for l in layouts]
                if not any(row):
                    continue
                rows.append([f"{reader} {mode} {cache}"] +
                            [("FAIL" if not r["ok"] else f"{r['wall_s'] * 1000:.1f}") if r else "" for r in row])
                first = row[0]
                for l, r in zip(layouts, row):
                    if r and not r["ok"]:
                        problems.append(f"{label} {l}: {reader} {mode} {cache} failed (see results.jsonl)")
                    elif r and first and first["ok"] and any(r.get(k) != first.get(k)
                                                             for k in ("messages", "payload_bytes")):
                        problems.append(f"{label} {l}: {reader} {mode} {cache} did not read the same messages as "
                                        "from the original")
        body.append("Read time in ms, the minimum of the runs:\n\n" + table(["Reader and mode", *layouts], rows))

    summary = []
    new = [l for l in layouts if l != "original"]
    for reader, mode in pairs:
        for cache in ("warm", "cold"):
            row, counts = [], []
            for l in new:
                ratios = []
                for label in labels:
                    a, b = (reads.get((label, x, reader, mode, cache)) for x in ("original", l))
                    if a and b and a["ok"] and b["ok"]:
                        ratios.append(b["wall_s"] / a["wall_s"])
                row.append(f"{geomean(ratios):.2f}" if ratios else "")
                counts.append(len(ratios))
            if any(row):
                summary.append([f"{reader} {mode} {cache}", *row, "/".join(map(str, dict.fromkeys(counts)))])
    sizes, counts = [], []
    for l in new:
        v = [c["output_bytes"] / get(x, "original", "info")["input_bytes"]
             for x in labels if (c := get(x, l, "convert")).get("ok") and get(x, "original", "info")["zstd"]]
        sizes.append(f"{geomean(v):.2f}" if v else "")
        counts.append(len(v))
    text = ["# mcap-repack: benchmark\n",
            "Time and size of the repacked file divided by those of the original: under 1 is better than the "
            "original. Geometric mean over the files.\n",
            table(["Reader and mode", *new, "Files"],
                  [["file size (only originals with zstd)", *sizes, "/".join(map(str, dict.fromkeys(counts)))], *summary] if new else []),
            "## Problems\n", "\n".join(f"- {p}" for p in problems) or "None.", "", *body]
    path.write_text("\n".join(text) + "\n")


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--manifest", required=True)
    p.add_argument("--out", required=True, help="folder of results.jsonl and report.md")
    p.add_argument("--work", help="folder of the temporary MCAP files (default: <out>/work)")
    p.add_argument("--cpp", help="the C++ converter")
    p.add_argument("--variants", default=HERE / "variants.txt", help="lines of: <label> <converter arguments...>")
    p.add_argument("--large-threshold", type=int, default=100000)
    p.add_argument("--runs", type=int, default=3)
    p.add_argument("--timeout", type=int, default=900, help="seconds for each command")
    p.add_argument("--build", default=HERE / "build", help="folder of the readers and of verify")
    p.add_argument("--mcap-cli", default="mcap", help="the official mcap CLI: a name on PATH or a path")
    p.add_argument("--keep", action="store_true", help="keep the repacked files, in <work>/bench-*")
    args = p.parse_args()
    if args.runs < 1:
        p.error("--runs must be 1 or more")
    bench = Bench(args)
    files = read_manifest(args.manifest)
    if missing := [f"{label}: {path}" for label, path in files if not os.path.isfile(path)]:
        sys.exit("files of the manifest that do not exist:\n" + "\n".join(missing))
    try:
        for label, path in files:
            bench.file(label, path)
            write_report(bench.results, bench.out / "report.md")
    finally:
        write_report(bench.results, bench.out / "report.md")
    log("report:", bench.out / "report.md")


if __name__ == "__main__":
    main()

#!/usr/bin/env python3
"""Test that bench.py does not change or delete a file of the user in the work folder: python3 test_bench.py"""
import tempfile
from argparse import Namespace
from pathlib import Path

from bench import Bench


def check(own_recording, keep):
    """The work folder has an original.mcap: the recording itself (own_recording), or another file."""
    with tempfile.TemporaryDirectory() as tmp:
        work = Path(tmp, "work")
        work.mkdir()
        mine = work / "original.mcap"
        mine.write_bytes(b"mine")
        recording = mine if own_recording else Path(tmp, "recording.mcap")
        recording.write_bytes(b"mine" if own_recording else b"recording")
        seen = []

        b = object.__new__(Bench)  # without the programs that __init__ needs
        b.a, b.work = Namespace(keep=keep), work
        b.converters, b.sha, b.variants = {"cpp": ""}, {"cpp": ""}, {"v": []}
        b.results = Namespace(done=lambda kind, **k: kind == "verify", get=lambda **k: None)
        b.info = lambda label, path: dict(small=None, large=None, small_topics=[], zstd=None, input_bytes=9)
        b.measurements = lambda topics: [("reader", "full", "warm")]
        b.convert = lambda base, name, args, source, target: Path(target).write_bytes(Path(source).read_bytes())
        b.measure = lambda base, path, *a: seen.append(Path(path).read_bytes())
        try:
            b.file("label", str(recording))
        except OSError as e:
            print("bench.py stopped:", e)
        assert mine.exists(), "original.mcap of the user is deleted"
        assert mine.read_bytes() == b"mine", "original.mcap of the user is changed"
        assert seen == [recording.read_bytes()] * 2, seen
        left = [p.name for p in work.rglob("*.mcap") if p != mine]
        assert left == (["label.cpp-v.mcap"] if keep else []), left
        assert keep or list(work.iterdir()) == [mine], "a temporary folder is left"


for own_recording in (True, False):
    for keep in (False, True):
        check(own_recording, keep)
print("ok")

#!/usr/bin/env python3
"""Verify the software fixture's normal and evicted command checkpoint logs."""
import argparse
import re
import runpy
import struct
import tempfile
from pathlib import Path

root = Path(__file__).resolve().parent
resolver = runpy.run_path(str(root / "resolve-queue-checkpoints.py"))


def check(path, evicted):
    log = path.read_text(errors="replace")
    assert "Queue checkpoint checks passed." in log
    assert not re.search("VUID-|SYNC-HAZARD|Validation Error|Unhandled exception", log)
    rows = list(resolver["resolve"](log.splitlines()))
    assert len(rows) == 6 and all(row["window_complete"] for row in rows)
    assert [row["report"] for row in rows] == [1, 2, 3, 3, 4, 4]
    assert all(row["status"] == "CPU history only" for row in rows if row["reason"] == "timeout")
    assert rows[4]["queue"] == "async_direct" and rows[4]["status"] == "unresolved"
    assert rows[1]["status"] == "one retained match" and rows[1]["boundary"] == "begin"
    assert rows[5]["status"] == "ambiguous replay" and rows[5]["boundary"] == "end"
    for row, index in ((rows[1], 2), (rows[5], 4)):
        op = row["operation"]
        assert row["earliest"]["operations"] == 4
        assert row["earliest"]["host_list"] == row["last_attempt"]["host_list"]
        assert row["earliest"]["begin"] == op["recording"] != row["last_attempt"]["begin"]
        assert row["last_attempt"]["operations"] == (131072 if evicted else 0)
        assert op["ordinal"] == index
        if evicted:
            assert op["detail"] == "evicted" and "command" not in op and "shader" not in op
        elif index == 2:
            assert op["command"] == "vkCmdDispatch" and op["arguments"] == [4, 2, 1]
        else:
            assert op["command"] == "vkCmdDispatchIndirect" and op["arguments"] == [24, 1, 0]
    return rows


def check_lookup(rows):
    source = (root / "queue-checkpoints.c").read_text()
    body = source.split("static const uint32_t cs[] =", 1)[1].split("};", 1)[0].split("{", 1)[1]
    code = b"".join(struct.pack("<I", int(word, 0)) for word in body.split(",") if word.strip())
    with tempfile.TemporaryDirectory() as temp:
        cache = Path(temp)
        (cache / "first.spv").write_bytes(code)
        (cache / "second.spv").write_bytes(code)
        (cache / "other.spv").write_bytes(bytes(len(code)))
        resolver["match_shaders"](rows, cache)
    for row in (rows[1], rows[5]):
        shader = row["operation"]["shader"]
        assert shader["size"] == len(code)
        assert [m["name"] for m in shader["matches"]] == ["first.spv", "second.spv"]


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("work", type=Path)
    parser.add_argument("evict", type=Path)
    args = parser.parse_args()
    check_lookup(check(args.work, False))
    check(args.evict, True)
    print("Command checkpoint attribution passed.")

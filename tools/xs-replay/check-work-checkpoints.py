#!/usr/bin/env python3
"""Verify the software fixture's normal and evicted command checkpoint logs."""
import argparse
import json
import re
import runpy
import struct
import tempfile
from pathlib import Path
from unittest.mock import patch

root = Path(__file__).resolve().parent
resolver = runpy.run_path(str(root / "resolve-queue-checkpoints.py"))


def check_recorders():
    fields = dict(recording="0x1000000", ordinal="3", op="vkCmdDispatch",
                  bytes="0", ps_bytes="0", a="4", b="1", c="1")
    old = resolver["operation"](fields)
    assert "recorder" not in old and "shader" not in old
    for name in ("d3d12_command_list_clear_uav", "vkd3d_dispatch_buffer_upload_format"):
        assert resolver["operation"](dict(fields, recorder=name)) == dict(old, recorder=name)
    evicted = resolver["operation"](dict(fields, detail="evicted", recorder="unknown"))
    assert "recorder" not in evicted and "command" not in evicted


def check_group(path, short=False, evicted=False):
    log = path.read_text(errors="replace")
    assert "Queue checkpoint checks passed." in log
    assert not re.search("VUID-|SYNC-HAZARD|Validation Error|Unhandled exception", log)
    rows = list(resolver["resolve"](log.splitlines()))
    assert len(rows) == 6 and all(row["checkpoint_stride"] == 16 for row in rows)
    assert rows[1]["status"] == "one retained match" and rows[5]["status"] == "ambiguous replay"
    assert "following_group" not in rows[4] and rows[4]["status"] == "unresolved"
    if short:
        assert "operation" not in rows[1] and rows[1]["boundary"] == "begin"
        assert rows[1]["following_group"] == dict(first=1, last=4, retained=4, complete=True)
        assert rows[5]["boundary"] == "end" and "following_group" not in rows[5]
        assert [op["ordinal"] for op in rows[1]["nearby"]] == [1, 2, 3, 4]
        return
    for row, start, end in ((rows[1], 17, 32), (rows[5], 33, 37)):
        assert row["earliest"]["operations"] == 37 and row["boundary"] == "end"
        assert row["operation"]["ordinal"] == start - 1
        assert row["following_group"] == dict(first=start, last=end, retained=0 if evicted else end - start + 1,
                                              complete=not evicted)
        if evicted:
            assert row["operation"]["detail"] == "evicted" and "nearby" not in row
        else:
            assert [op["ordinal"] for op in row["nearby"] if op["ordinal"] >= start] == list(range(start, end + 1))
            assert row["nearby"][-1]["arguments"] == [end, 2, 1]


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
            assert "nearby" not in row
        elif index == 2:
            assert op["command"] == "vkCmdDispatch" and op["arguments"] == [4, 2, 1]
        else:
            assert op["command"] == "vkCmdDispatchIndirect" and op["arguments"] == [24, 1, 0]
        if not evicted:
            if "recorder=" in log:
                assert op["recorder"] == ("d3d12_command_list_Dispatch" if index == 2
                                          else "d3d12_command_list_ExecuteIndirect")
            assert [o["ordinal"] for o in row["nearby"]] == [n for n in range(1, 5) if n != index]
    return rows


def fixture_shader():
    source = (root / "queue-checkpoints.c").read_text()
    body = source.split("static const uint32_t cs[] =", 1)[1].split("};", 1)[0].split("{", 1)[1]
    return b"".join(struct.pack("<I", int(word, 0)) for word in body.split(",") if word.strip())


def check_lookup(rows):
    code = fixture_shader()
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
        assert all(op["shader"]["matches"] == shader["matches"] for op in row["nearby"])


def check_retirement_recheck():
    # Physical signal values are deliberately different from batch IDs.
    lines = ["QUEUE_REPORT report=1 device=dev reason=2 mode=list work=1 stride=32",
             "QUEUE_WINDOW queue=direct report=1 first=40 count=3",
             "QUEUE_PENDING queue=direct report=1 completed=9 first=40 last=42 sequence=10 index=0"]
    for pos, batch, index, seq in [(40, 23, "0/2", 10), (41, 23, "1/2", 10), (42, 24, "0/1", 11)]:
        lines.append(f"QUEUE_HISTORY queue=direct report=1 pos={pos} batch={batch} "
                     f"index={index} list=0x5 begin=0x1000000 ops=0 retire={seq}")
        lines.append(f"QUEUE_SPAN queue=direct report=1 pos={pos} recording=0x1000000 first=1 last=0 limit=0")
    prefix = "QUEUE_RECHECK queue=direct report=1 "
    good = prefix + "completed=10 result=0"

    def span(log):
        row, = resolver["resolve"](log)
        result = row["timeout_span"]
        assert result["completed"] == 9 and result["first_batch"] == 23 and result["complete"]
        return result

    check = span(lines + [good])["recheck"]
    assert check == dict(result=0, completed=10, first_remaining=dict(pos=42, batch=24, sequence=11))
    assert span(lines + [prefix + "completed=9 result=0"])["recheck"]["first_remaining"]["pos"] == 40
    assert span(lines + [prefix + "completed=12 result=0"])["recheck"]["first_remaining"] is None
    assert span(lines + [prefix + "completed=999 result=-4"])["recheck"] == dict(result=-4)
    for bad in [[], [good, good], [prefix + "completed=10 res"], [prefix + "completed=8 result=0"],
                [prefix + "result=0"], [prefix + "completed=18446744073709551615 result=0"]]:
        assert "recheck" not in span(lines + bad)
    for bad in ("retire=10", "retire=12", ""):
        assert "recheck" not in span([line.replace("retire=11", bad) for line in lines] + [good])


def check_retirement_log(path, second_queue="direct"):
    reporter = runpy.run_path(str(root / "xs-fault-report.py"))
    log = path.read_text(errors="replace")
    assert "Queue checkpoint checks passed." in log
    assert not re.search("VUID-|SYNC-HAZARD|Validation Error|Unhandled exception", log)
    rows = list(resolver["resolve"](log.splitlines()))
    observations = [r for r in rows if "timeout_span" in r]
    assert [r["queue"] for r in observations] == ["direct", second_queue]
    first, second = [r["timeout_span"] for r in observations]
    assert first["retained"] == 4 and first["complete"] and first["completed"] == 0
    assert first["recheck"] == dict(result=0, completed=1, first_remaining=None)
    assert second["retained"] == 8 and second["complete"] and second["completed"] == 0
    assert second["recheck"] == dict(result=-4)
    assert len({r["report"] for r in rows if r["reason"] == "loss"}) == 2
    # The first snapshot can be consumed before a later loss is reported.
    lines = log.splitlines()
    end = next(i for i, line in enumerate(lines) if "QUEUE_RECHECK " in line)
    result = reporter["collect"](lines[:end + 1])
    result["kernel"] = []
    assert any("later completion 1 covers" in s for s in reporter["gpu_summary"](result))


def check_top_marker():
    # One retained list. Use the same ordinal for a command begin and
    # end to check that only the former includes the following command.
    recording = 1 << 24

    def counts(top, stride, first, last, bottom=None):
        if bottom is None:
            bottom = (2 * (first - 1) + 1) if first > 1 else 0
            if first == 71:
                bottom = 1
        queue = dict(entries={0: dict(begin=recording, operations=70, batch=1, index=0)},
                     markers=[dict(stage="0x1", marker=hex(recording | top)),
                              dict(stage="0x2000", marker=hex(recording | bottom))],
                     spans={0: dict(first=first, last=last, limit=last + 1 - first, recording=recording)},
                     work={0: [dict(recording=recording, ordinal=i) for i in range(first, last + 1)]})
        span = resolver["pending_span"](queue, 0, stride)
        assert span["complete"] and span["retained"] == last + 1 - first
        return span.get("between_markers"), span.get("after_top")

    assert counts(0, 32, 1, 32) == (0, 32)
    assert counts(65, 32, 1, 64) == (32, 32)
    assert counts(129, 32, 65, 70) == (0, 6)
    assert counts(1, 32, 65, 70) == (6, 0)
    assert counts(1, 32, 71, 70) == (0, 0)
    assert counts(8, 1, 3, 4) == (1, 1)
    assert counts(9, 1, 3, 4) == (2, 0)
    assert counts(65, 32, 1, 63) == (None, None)
    assert counts(67, 32, 1, 65) == (None, None)
    assert counts(65, 32, 1, 64, bottom=65) == (None, None)
    assert counts(65, 32, 33, 64, bottom=64) == (None, None)
    assert counts(65, 32, 33, 64, bottom=65) == (0, 32)


def check_span(path, evicted):
    reporter = runpy.run_path(str(root / "xs-fault-report.py"))
    log = path.read_text(errors="replace")
    assert "Queue checkpoint checks passed." in log
    assert not re.search("VUID-|SYNC-HAZARD|Validation Error|Unhandled exception", log)
    with tempfile.TemporaryDirectory() as temp:
        cache = Path(temp)
        key = "a" * 32
        (cache / (key + ".spv")).write_bytes(fixture_shader())
        manifest = cache / "manifest.jsonl"
        row = dict(key=key, sha256="d" * 64, stage=1, a8=0, rs="1" * 16, rs_bytes=128)
        variant = dict(kind="compute_batch", record_dwords=12, cbv=True, xyz=False)
        batched = dict(row, stage=3, rs="2" * 16, variant=variant)
        manifest.write_text("".join(json.dumps(r) + "\n" for r in
                            (row, row, dict(row, key="c" * 32), batched, batched)) + '{"partial"')
        result = reporter["analyze"](path, shader_dir=cache, manifest=manifest)
        if not evicted:
            corpus = cache / "corpus"
            corpus.mkdir()
            local = corpus / ("probe-" + key + ".spv")
            local.write_bytes(fixture_shader())
            (corpus / "probe-bad.spv").write_bytes(fixture_shader())
            (corpus / "other.spv").write_bytes(fixture_shader())
            manifest_copy = corpus / manifest.name
            manifest_copy.write_text(json.dumps(batched) + "\n")
            # A different disk entry with the same key must not hide a session module.
            (cache / (key + ".spv")).write_bytes(b"stale")
            for directory in (cache, None):
                capture = reporter["analyze"](path, shader_dir=directory, manifest=manifest_copy)
                pending, = [r["pending_span"] for r in capture["queues"] if "pending_span" in r]
                matched, = pending["lists"][0]["commands"][0]["shader"]["matches"]
                assert matched["name"] == key + ".spv" and matched["captured"] == local.name
                assert capture["shader_corpus"]["by_cache_file"][matched["name"]][0]["variant"] == variant
            (cache / (key + ".spv")).write_bytes(fixture_shader())
            local.write_bytes(b"other")
            shadowed = reporter["analyze"](path, shader_dir=cache, manifest=manifest_copy)
            assert "shader_corpus" not in shadowed
            missing = reporter["analyze"](path, shader_dir=cache, manifest=cache / "missing")
            assert any("manifest unavailable" in s for s in missing["warnings"])
            assert "device_loss" in missing["signals"]
    rows = result["queues"]
    span, = [r["pending_span"] for r in rows if "pending_span" in r]
    timeouts = [r for r in rows if "timeout_span" in r]
    assert len(timeouts) == 2
    for r, count in zip(timeouts, (39, 76)):
        assert r["reason"] == "timeout" and r["status"] == "CPU history only" and "marker" not in r
        pending = r["timeout_span"]
        assert pending["completed"] == 0 and pending["first_sequence"] == pending["first_batch"] == 1
        assert pending["retained"] == count and pending["complete"]
    # A previous retirement can predate the retained history.
    older = log.replace(" sequence=1 index=0", " sequence=2 index=0")
    assert all(not r["timeout_span"]["complete"] for r in resolver["resolve"](older.splitlines()) if "timeout_span" in r)
    assert any(r["status"] == "ambiguous replay" and "pending_span" not in r for r in rows)
    assert span["complete"] == (not evicted)
    assert span["retained"] == (0 if evicted else 39)
    assert [s["recording"] >> 24 for s in span["lists"]] == [3, 2, 1]
    assert [(s["first"], s["last"]) for s in span["lists"]] == [(1, 1), (1, 1), (1, 37)]
    if evicted:
        assert "between_markers" not in span and "after_top" not in span
        assert all(not s["complete"] and not s["commands"] for s in span["lists"])
        # Earlier timeout still has inputs, but they must not be assigned to the later loss.
        assert result["shader_corpus"]["by_cache_file"]
        assert all("shader" not in op for r in rows if r["reason"] == "loss" for op in resolver["commands"](r))
        return
    assert span["between_markers"] == 34 and span["after_top"] == 5
    assert any("34 commands between the markers and 5 after" in s for s in reporter["gpu_summary"](result))
    ops = [op for s in span["lists"] for op in s["commands"]]
    assert [op["arguments"][0] for op in ops[:6]] == [39, 38, 3, 4, 8, 24]
    assert all(op["shader"]["matches"][0]["name"] == key + ".spv" for op in ops)
    linked = result["shader_corpus"]["by_cache_file"]
    assert list(linked) == [key + ".spv"]
    assert [r["rs"] for r in linked[key + ".spv"]] == ["1" * 16, "2" * 16]
    legacy, current = linked[key + ".spv"]
    assert "variant" not in legacy and current["variant"] == variant
    assert any("malformed shader manifest" in w for w in result["warnings"])
    # A missing middle operation, duplicate, or torn final command must
    # leave both stage positions readable and coverage marked incomplete.
    lines = log.splitlines()
    work = [i for i, line in enumerate(lines) if "QUEUE_WORK " in line and " report=2 " in line]
    i = work[len(work) // 2]
    for bad in (lines[:i] + lines[i+1:], lines[:i] + lines[i-1:],
                lines[:i] + [lines[i].split(" op=")[0]], lines[:work[-1]]):
        broken, = [r["pending_span"] for r in resolver["resolve"](bad) if "pending_span" in r]
        assert not broken["complete"]
        assert "between_markers" not in broken and "after_top" not in broken


def check_fault(path, fault_only, bindings=False):
    reporter = runpy.run_path(str(root / "xs-fault-report.py"))
    run = reporter["analyze"](path)
    assert "Queue checkpoint checks passed." in path.read_text(errors="replace")
    assert "device_loss" in run["signals"]

    def records(kind):
        return [r for r in run["diagnostics"] if r["kind"] == kind]

    assert len(records("FAULT_READY")) == 2
    assert all(r.get("bindings", "0") == str(int(bindings)) for r in records("FAULT_READY"))
    if bindings:
        assert [x["overlap"] for x in run["addresses"]] == ["live", "unbound", "live", "live"] * 2
        assert [x["access"] for x in run["addresses"]] == ["read", "write", "read", "faulting_instruction_pointer"] * 2
        assert run["addresses"][1]["bindings"][0]["object_type"] == "image"
        rows = records("VKFAULT_BINDINGS")
        assert [(r["index"], r["live_hits"], r["unbound_hits"]) for r in rows] == [
            ("0", "3", "0"), ("1", "0", "1"), ("2", "1", "0"), ("3", "2", "0")] * 2
        assert all(r["events"] == "131081" and r["live"] == "5" and r["unbinds"] == "65538"
                   and r["annotated"] == "2" and (r["index"] not in ("0", "3") or r["outside"] == "1")
                   and r["unmatched"] == r["dropped"] == "0" for r in rows)
        matches = records("VKFAULT_BINDING")
        placed = [r for r in matches if r["resource"] != "0"]
        assert [r["index"] for r in placed] == ["0", "3"] * 2
        assert all(r["state"] == "live" and r["offset"] == "65536" and r["allocation"] == "131072"
                   and r["type"] == "9" and int(r["span"]) >= 64 and int(r["heap"], 0) for r in placed)
        assert [(r["index"], r["state"], r["type"], r["handle"]) for r in matches if r not in placed] == [
            ("0", "live", "8", "0x1"), ("0", "live", "10", "0x4"),
            ("1", "unbound", "10", "0x4"), ("2", "live", "9", "0x5"),
            ("3", "live", "8", "0x1")] * 2
        for r in matches:
            if r["state"] == "live":
                assert r["unbind_ms"] == "0"
            else:
                assert int(r["unbind_ms"]) >= int(r["bind_ms"])
    else:
        assert not records("VKFAULT_BINDINGS") and not records("VKFAULT_BINDING")
        assert all(x["overlap"] == "unavailable" for x in run["addresses"])
    assert len(records("VKFAULT_COUNTS")) == len(records("VKFAULT_DETAIL")) == 2
    assert all(r["description"] == "Synthetic loss" for r in records("VKFAULT_DETAIL"))
    if fault_only:
        assert not run["queues"] and not records("VKFAULT_ADDRESS")
        assert all(r["addresses"] == "0" for r in records("VKFAULT_COUNTS"))
        return

    # Synthetic losses at both list boundaries, on either side of four
    # dispatches. A repeated submission is still ambiguous.
    rows = [r for r in run["queues"] if r.get("candidates")]
    assert [r["boundary"] for r in rows] == ["begin", "end"]
    assert [r["candidates"] for r in rows] == [1, 2]
    for row in rows:
        assert "operation" not in row
        assert [op["ordinal"] for op in row["nearby"]] == [1, 2, 3, 4]
        assert [op["arguments"][0] for op in row["nearby"]] == [3, 4, 8, 24]
    assert [r["result"] for r in records("VKFAULT_DETAIL")] == ["0", "5"]  # VK_INCOMPLETE
    assert [r["report"] for r in records("VKFAULT_COUNTS")] == ["2", "4"]
    assert len(records("VKFAULT_ADDRESS")) == 8
    assert [r["code"] for r in records("VKFAULT_VENDOR")] == ["0x2a", "0x2a"]
    assert [(r["index"], r["state"]) for r in records("VKFAULT_BUFFER")] == [
            ("0", "live"), ("1", "retired")] * 2
    for entry in records("VKFAULT_NATIVE"):
        if entry["index"] == "2":
            assert int(entry["high"], 0) == 2**64 - 1
            assert entry["live_hits"] == entry["retired_hits"] == "0"
        else:
            assert entry["index"] in ("0", "1")  # Exclude instruction pointers.
    assert len(records("VKFAULT_NATIVE")) == 6


def check_summary():
    reporter = runpy.run_path(str(root / "xs-fault-report.py"))
    block = ["memory: usage 300kB, limit 300kB, failcnt 3", "swap: usage 10kB, limit 10kB, failcnt 1",
             "Memory cgroup stats for /a/target.scope:", "kernel 128", "anon 64",
             "Memory cgroup stats for /a/other.scope:", "kernel 16"]
    stats = reporter["oom_snapshot"](block, "target.scope")
    assert stats["kernel"] == 128 and stats["memory"]["usage"] == 307200
    assert reporter["oom_snapshot"](block, "absent.scope") is None
    trace = ["XS_RUN pid=42 scope=test.scope"]
    for pid, tick, freed in [(42, 0, 0), (42, 120000, 32), (999, 130000, 1), (42, 140000, 64)]:
        trace.append(f"trace VK_MEMORY tick={tick} local={64-freed} visible_local=0 system=0 imported=0 "
                     f"allocated=64 freed={freed} objects={int(freed < 64)} pid={pid}")
    summary = reporter["collect"](trace)["vulkan_memory"]
    assert summary["samples"] == 3 and summary["last"]["live"] == 0
    assert summary["peak"]["live"] == 64 and summary["change_since_baseline"]["live"] == -32
    summary = reporter["memory_summary"]([dict(time=0, current=10), dict(time=1, current=90, RssAnon=42),
                                          dict(time=2, current=8)], "time", 1)
    assert summary["peak"]["RssAnon"] == 42 and summary["last_resident"]["current"] == 90
    assert summary["last"]["current"] == 8 and "RssAnon" not in summary["change_since_baseline"]
    pools = reporter["collect"](["trace MEM_POOL[1] blocks=8 (512 MiB cap, 500 MiB live)",
                                 "trace MEM_POOL[0] blocks=16 (1024 MiB cap, 1010 MiB live)"])["last_pool_growth"]
    assert pools["1"]["live_mib"] == 500 and pools["0"]["capacity_mib"] == 1024
    data = reporter["collect"](["XS_RUN pid=42", "PRESENT_HB f=51", "Failed to submit queue(s), vr -4.",
                                "PRESENT_HB f=52", "Failed to wait, vr -4.", "QUEUE_REPORT report=1"])
    assert data["run"]["pid"] == "42" and data["signals"]["device_loss"]["line"] == 3
    assert data["before_first_signal"]["PRESENT_HB"][-1]["text"].endswith("f=51")
    assert data["latest"]["PRESENT_HB"][-1]["text"].endswith("f=52")
    assert data["signal_lines"]["device_loss"] == 2 and data["warnings"]
    events = reporter["kernel_events"](["NVRM: Xid (PCI:0): 13, pid=42, MMU Fault",
                                        "NVRM: Xid (PCI:0): 31, pid=402, other",
                                        "NVRM: Xid (PCI:0): 109, no owner",
                                        "oom-kill:task_memcg=/example.scope,pid=42"], 42, "example.scope")
    assert [(e["kind"], e["match"]) for e in events] == [
            ("xid", "pid"), ("xid", "time only"), ("oom", "scope or pid")]
    data["kernel"] = events
    summary = reporter["gpu_summary"](data)
    assert summary[0] == "GPU device lost near frame 51 (Xid 13)."
    timeout = reporter["collect"](["FRAME_T f=73", "QUEUE_REPORT report=1 device=dev reason=2 mode=list"])
    timeout["kernel"] = events
    assert reporter["gpu_summary"](timeout)[0] == "GPU wait timed out near frame 73 (Xid 13)."
    assert not reporter["gpu_summary"](dict(signals={}))


def check_long_frames():
    reporter = runpy.run_path(str(root / "xs-fault-report.py"))
    collect = reporter["collect"]
    lines = ["FRAME_T f=7 frames=1 in3d=1 wall=8000.0ms",
             "FRAME_T f=10 frames=3 in3d=2 wall=500.0ms",
             "FRAME_T f=11 frames=1 in3d=2 wall=249.9ms",
             "FRAME_T f=12 frames=1 in3d=2 wall=3410.5ms qpc=1..34106@10000 "
             "uploads=3384.4(17) up_ww=3380.0(3) stage=107602.8(3083) stage_sample=32 ww_desc=3369.1(3)",
             "PRESENT_HB f=13 in3d=2", "DUMP_TARGETS f=13: 1 of 1 textures written",
             "FRAME_T f=13 frames=1 in3d=2 wall=250.0ms present=222.2(1)",
             "PRESENT_HB f=14 in3d=2", "wait_queue_fence timeout wr=258 cur=8 want=9",
             "FRAME_T f=14 frames=1 in3d=2 wall=5584.5ms fence_wait=5000.1(1) present=5513.7(1)"]
    result = collect(lines)
    assert not result["signals"] and not reporter["gpu_summary"](result)
    assert result["long_frames"]["count"] == 3
    fence, upload, dump = result["long_frames"]["longest"]
    assert fence["next_frame"] is None and fence["timings_ms"]["fence_wait"] == 5000.1
    assert upload["next_frame"] == 13 and not upload["dump_logged"]
    assert upload["timings_ms"] == {"uploads": 3384.4, "up_ww": 3380.0, "ww_desc": 3369.1}
    assert dump["dump_logged"] and dump["next_frame"] == 14
    delayed = ["DUMP_QUEUED f=13" if line.startswith("DUMP_TARGETS") else line for line in lines]
    delayed.append("DUMP_TARGETS f=13: 1 of 1 textures written")
    assert collect(delayed)["long_frames"] == result["long_frames"]
    timeout = "QUEUE_REPORT report=1 device=dev reason=2 mode=list"
    result = collect(lines + [timeout, "wait_queue_fence timeout wr=258 cur=9 want=10"])
    result["kernel"] = []
    assert reporter["gpu_summary"](result)[1] == "Queue fence wait timed out at 8 waiting for 9."
    assert "device_loss" not in result["signals"]
    result = collect([f"FRAME_T f={i} frames=1 in3d=2 wall={300+i}.0ms" for i in range(32)])
    assert result["long_frames"]["count"] == 32
    assert [r["frame"] for r in result["long_frames"]["longest"]] == list(range(31, 23, -1))


def check_fence_progress():
    reporter = runpy.run_path(str(root / "xs-fault-report.py"))
    collect = reporter["collect"]
    wait = "10.000:01d4:warn:d3d12_xs:wait_queue_fence timeout wr=258 cur=8 want=9"
    stop = "350.830:0498:fixme:console:default_ctrl_handler Terminating process 20 on event 0"
    lines = ["PRESENT_HB f=82", wait, "10.000:01d4:warn:d3d12_xs:FRAME_T f=82 frames=1 in3d=2 wall=5000.1ms",
             "QUEUE_REPORT report=1 device=dev reason=2 mode=list"]
    result = collect(lines + [stop, "0498:err:seh:NtRaiseException Unhandled exception code c0000409 flags 1"])
    result["kernel"] = []
    assert result["queue_fence_timeouts"][0]["followup"] == dict(kind="console_exit", line=5, elapsed_ms=340830)
    assert "340.830 s" in reporter["gpu_summary"](result)[2]
    assert "device_loss" not in result["signals"]
    for tag in ("PRESENT_HB", "FRAME_T"):
        resumed = f"10.025:01d4:warn:d3d12_xs:{tag} f=83"
        result = collect(lines + ["FRAME_T f=81", resumed, stop])
        assert result["queue_fence_timeouts"][0]["followup"] == dict(kind=tag, frame=83, line=6, elapsed_ms=25)
        summary = reporter["gpu_summary"](dict(result, kernel=[]))
        assert f"{tag} for frame 83 0.025 s later" in summary[2]
        assert not any("console" in s for s in summary)
    prefixed = [lines[0], wait.replace("01d4:", "0020:01d4:"), stop.replace("process 20", "process 30"),
                "20.000:0030:01d4:warn:d3d12_xs:PRESENT_HB f=83", stop]
    row, = collect(prefixed)["queue_fence_timeouts"]
    assert row["wine_pid"] == 0x20 and row["followup"] == dict(kind="console_exit", line=5, elapsed_ms=340830)
    assert collect(lines)["queue_fence_timeouts"][0]["followup"] is None
    assert collect([wait, stop])["queue_fence_timeouts"][0]["followup"] is None
    for end in (stop.split(":", 1)[1], stop.replace("350.830", "9.999")):
        assert collect(lines + [end])["queue_fence_timeouts"][0]["followup"] == dict(kind="console_exit", line=5)
    repeated = collect(["PRESENT_HB f=81", *([wait] * 19), "FRAME_T f=82", wait, stop])
    rows = repeated["queue_fence_timeouts"]
    assert len(rows) == 16 and all(r["followup"]["frame"] == 82 for r in rows[:-1])
    assert rows[-1]["followup"]["kind"] == "console_exit"


def check_console_exit():
    collect = runpy.run_path(str(root / "xs-fault-report.py"))["collect"]
    stop = "0498:fixme:console:default_ctrl_handler Terminating process 20 on event 0"
    fault = "0498:err:seh:NtRaiseException Unhandled exception code c0000409 flags 1"
    lines = ["PRESENT_HB f=82", "QUEUE_REPORT report=1 reason=2 mode=list",
             "100.500:" + stop, "101.100:" + fault]
    report = collect(lines)
    assert report["signal_lines"] == {"timeout": 1, "exception": 1}
    assert report["signals"]["timeout"]["last_frame"] == 82
    assert report["signals"]["exception"]["preceding_console_exit"] == dict(
        line=3, thread="0498", wine_pid="20", event=0, last_frame=82)
    assert not collect([stop])["signals"]
    for events in ([fault, stop, fault], [stop, fault.replace("0498", "049c")],
                   ["0020:" + stop, "0030:" + fault], [stop[:-1], fault],
                   [stop, "wine: page fault"]):
        assert "preceding_console_exit" not in collect(events)["signals"]["exception"]
    prefixed = collect(["0020:" + stop[:-1] + "1", "0020:" + fault])
    assert prefixed["signals"]["exception"]["preceding_console_exit"]["event"] == 1


def check_critical_waits():
    collect = runpy.run_path(str(root / "xs-fault-report.py"))["collect"]
    wait = ('0024:err:sync:RtlpWaitForCriticalSection section 00000000001A90B0 "?" '
            'wait timed out in thread 0024, blocked by 0abc, retrying (60 sec)')
    report = collect(["PRESENT_HB f=82", "120.331:" + wait, "FRAME_T f=82 frames=1", "180.331:" + wait,
                      "PRESENT_HB f=83", "FRAME_T f=84 frames=1", wait.replace("0abc", "0120")])
    assert report["signal_lines"] == {"critical_section_timeout": 3}
    assert report["before_first_signal"]["PRESENT_HB"][-1]["text"] == "PRESENT_HB f=82"
    first, second, last = report["critical_section_waits"]
    assert first["line"] == 2 and first["waiter"] == "0024" and first["owner"] == "0abc"
    assert first["section"] == "00000000001A90B0" and first["retry_seconds"] == 60
    assert first["log_seconds"] == 120.331 and second["log_seconds"] == 180.331
    assert first["previous_frame"] == second["previous_frame"] == 82
    assert first["next_frame"] == second["next_frame"] == 83
    assert last["owner"] == "0120" and last["previous_frame"] == 84 and last["next_frame"] is None
    assert last["log_seconds"] is None
    report = collect([wait] * 40 + ["PRESENT_HB f=1", "Failed to submit queue(s), vr -4."])
    assert report["signal_lines"] == {"critical_section_timeout": 40, "device_loss": 1}
    assert len(report["critical_section_waits"]) == 32
    assert all(w["previous_frame"] is None and w["next_frame"] == 1 for w in report["critical_section_waits"])
    assert not collect([wait.split(", blocked")[0], "WAIT #64", "PSO_SLOW total=150"])["signals"]
    assert collect(["DXGI_ERROR_DEVICE_HUNG", "VkResult = -4", "vulkan device LOST",
                    "Wine: Page fault", "unhandled exception", "Assertion test failed"])["signal_lines"] == {
                        "device_loss": 3, "exception": 3}


def check_batch_order():
    lines = ["QUEUE_REPORT report=1 device=123 reason=-4 mode=list",
             "QUEUE_WINDOW queue=direct report=1 first=8 count=13",
             "CHECKPOINT queue=direct report=1 stage=0x1 marker=0x20 mode=list"]
    # Reuse the same host pointer, vary absolute IDs and gaps, and retain
    # only the last recording of the oldest batch.
    for pos, begin in enumerate([8, 24, 10, 16, 26, 28, 30, 60, 32, 54, 72, 66, 66], 8):
        batch, slot = divmod(pos, 3)
        lines.append(f"QUEUE_HISTORY queue=direct report=1 pos={pos} batch={batch} "
                     f"index={slot}/3 list=abcd begin={begin:#x}")
    result, = resolver["resolve"](lines, batch_order=True)
    assert result["batch_order"] == dict(ranks=[2, 0, 1], matching_count=2, previous=3, following=None)
    assert result["earliest"]["index"] == "1"
    original, = resolver["resolve"](lines)
    assert "batch_order" not in original and original == {k: v for k, v in result.items() if k != "batch_order"}
    early, = resolver["resolve"]([s.replace("marker=0x20", "marker=0xa") for s in lines], batch_order=True)
    assert early["batch_order"] == dict(ranks=[2, 0, 1], matching_count=2, previous=None, following=5)

    for bad in (lines[:-1], lines + [lines[-1]],
                [s.replace("index=1/3", "index=1/4") for s in lines],
                [s.replace("index=2/3", "index=1/3") for s in lines],
                [s.replace("marker=0x20", "marker=0x8") for s in lines],
                [s.replace("marker=0x20", "marker=0x48") for s in lines],
                [s.replace("marker=0x20", "marker=0x42") for s in lines]):
        row, = resolver["resolve"](bad, batch_order=True)
        assert "batch_order" not in row


def check_live_report():
    reporter = runpy.run_path(str(root / "xs-fault-report.py"))
    row = dict(time=10, pid=123, scope="test.scope", pgmajfault=17)
    with tempfile.TemporaryDirectory() as name, patch("subprocess.run") as journal:
        journal.return_value.returncode = 0
        journal.return_value.stderr = ""
        journal.return_value.stdout = ("NVRM: Xid (PCI:0): 109, pid=123, name=title\n"
                                       "NVRM: Xid (PCI:0): 31, pid=1234\n"
                                       "NVRM: Xid (PCI:0): 13, no owner\n")
        log = Path(name) / "title.log"
        data = (b"x" * 300000 + b"\nPRESENT_HB f=7580 in3d=2\n"
                b"wait_queue_fence timeout wr=258 cur=7633 want=7634\n"
                b"FRAME_T f=7580 frames=1 in3d=2 wall=5584.5ms\n"
                b"QUEUE_REPORT report=1 device=dev reason=2 mode=list\n")
        log.write_bytes(data + b"PRESENT_HB f=758")
        with log.open("rb") as stream:
            event = reporter["first_gpu_wait"](stream)
        def read():
            return reporter["live_gpu_report"](log, event, [row], 1, 21)
        report = read()
        assert report["next_logged_frame"] is None and report["partial_line"] and not report["capped"]
        assert report["log_begin"] == 300001 and report["log_end"] == len(data)
        assert report["memory"] == [row] and report["event"] == event
        assert [x["code"] for x in report["kernel"]] == [109]
        assert report["gpu_summary"][0] == "GPU wait timed out near frame 7580 (Xid 109)."
        assert "7633 waiting for 7634" in report["gpu_summary"][1]
        journal.side_effect = PermissionError("test")
        log.write_bytes(data + b"PRESENT_HB f=7581 in3d=2\n" + b"x" * (8 * 1024 * 1024))
        report = read()
        assert report["next_logged_frame"] == 7581 and report["capped"] and report["partial_line"]
        assert not report["kernel"] and any("journal" in warning for warning in report["warnings"])
        assert report["gpu_summary"][0] == "GPU wait timed out near frame 7580."


def check_live_stall():
    reporter = runpy.run_path(str(root / "xs-fault-report.py"))
    first = reporter["first_gpu_wait"]
    with tempfile.TemporaryDirectory() as name:
        base = Path(name)
        log = base / "title.log"
        proc, cg = base / "proc", base / "scope"
        task = proc / "task" / "123"
        task.mkdir(parents=True)
        cg.mkdir()
        (proc / "cgroup").write_text("0::/a/test.scope\n")
        (cg / "memory.pressure").write_text("full avg10=0.00 total=911\n")
        counters = reporter["scope_pressure"]
        intervals = reporter["pressure_intervals"]
        history = [(1., counters(cg))]
        assert not intervals(history)
        (cg / "cpu.pressure").write_text("some avg10=0.26 total=442\nfull avg10=0.00 total=8\n")
        history.append((3.1, counters(cg)))
        (cg / "cpu.pressure").write_text("some avg10=0.32 total=650\nfull avg10=0.00 total=1\n")
        (cg / "memory.pressure").unlink()
        history.append((5.2, counters(cg)))
        (cg / "memory.pressure").write_text("full avg10=0.00 total=911\n")
        (cg / "cpu.pressure").unlink()
        history.append((7.3, counters(cg)))
        assert intervals(history) == [dict(start=1., end=3.1, delta_us={"memory.full": 0}),
                                      dict(start=3.1, end=5.2, delta_us={"cpu.some": 208})]
        assert not intervals([(2., counters(cg)), (2., counters(cg))])
        (task / "stat").write_text("123 (tid ) name) S " + "0 " * 18 + "7356\n")
        (task / "wchan").write_text("futex_do_wait")
        (task / "schedstat").write_text("820 91 2\n")
        (task.parent / "124").mkdir()  # exited while enumerating
        log.write_bytes(b"FRAME_T f=7 frames=1 in3d=2 wall=3584.9ms\nPRESENT_HB f=8 in3d=2\n")
        with log.open("rb") as stream, log.open("ab", buffering=0) as writer:
            assert first(stream) is None
            offset = stream.tell()
            writer.write(b"wait_queue_fence timeout wr=258 cur=8 want=9")
            assert first(stream) is None  # the fence value is still incomplete
            writer.write(b"1\nQUEUE_REPORT report=1 device=dev reason=-4 mode=list\n")
            event = first(stream)
            assert event == dict(kind="fence_wait", log_offset=offset, completed=8, requested=91, result=258,
                                 last_frame=8, last_frame_log="PRESENT_HB")
        for reason, kind in [(2, "timeout"), (-4, "device_loss")]:
            log.write_bytes(b"x" * (256 * 1024 - 7) + b" QUEUE_REPORT report=2 device=dev reason="
                            + str(reason).encode() + b" mode=list\n")
            with log.open("rb") as stream:
                assert first(stream) == dict(kind=kind, report=2, log_offset=256 * 1024 - 6)
        row = dict(time=10, pid=123, scope="test.scope")
        reporter["save_stall"](log, proc, cg, "/a/test.scope", row, event)
        lines = log.with_suffix(".stall.jsonl").read_text().splitlines()
        assert len(lines) == 2
        for line in lines:
            sample = json.loads(line)
            assert sample["event"] == event and sample["pid"] == 123 and sample["scope"] == row["scope"]
            assert sample["memory_sample_time"] == 10 and sample["pressure_us"] == {"memory.full": 911}
            assert sample["threads"] == {"123": dict(state="S", start_ticks=7356, wchan="futex_do_wait",
                                                      cpu_ns=820, runqueue_ns=91)}
        (proc / "cgroup").write_text("0::/a/other.scope\n")
        reporter["save_stall"](base / "other.log", proc, cg, "/a/test.scope", row, event)
        assert not (base / "other.stall.jsonl").exists()


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("work", type=Path)
    parser.add_argument("evict", type=Path)
    parser.add_argument("--retire", type=Path)
    parser.add_argument("--async-retire", type=Path)
    parser.add_argument("--fault", type=Path)
    parser.add_argument("--fault-only", type=Path)
    parser.add_argument("--bindings", type=Path)
    parser.add_argument("--bindings-unsupported", type=Path)
    parser.add_argument("--group", nargs=3, metavar=("NORMAL", "SHORT", "EVICTED"), type=Path)
    parser.add_argument("--span", nargs=2, metavar=("NORMAL", "EVICTED"), type=Path)
    args = parser.parse_args()
    check_recorders()
    check_lookup(check(args.work, False))
    check(args.evict, True)
    check_batch_order()
    check_top_marker()
    check_retirement_recheck()
    if args.retire:
        check_retirement_log(args.retire)
    if args.async_retire:
        check_retirement_log(args.async_retire, "async_direct")
    check_summary()
    check_long_frames()
    check_fence_progress()
    check_live_stall()
    check_live_report()
    check_critical_waits()
    check_console_exit()
    if args.fault:
        check_fault(args.fault, False)
    if args.fault_only:
        check_fault(args.fault_only, True)
    if args.bindings:
        check_fault(args.bindings, False, bindings=True)
    if args.bindings_unsupported:
        check_fault(args.bindings_unsupported, False)
    if args.group:
        check_group(args.group[0])
        check_group(args.group[1], short=True)
        check_group(args.group[2], evicted=True)
    if args.span:
        check_span(args.span[0], False)
        check_span(args.span[1], True)
    print("Command checkpoint attribution passed.")

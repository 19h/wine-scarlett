#!/usr/bin/env python3
"""Summarize one Wine title process after exit, without a live GPU or a full capture."""
import argparse
import collections
import json
from pathlib import Path
import re
import runpy
import subprocess
import time

resolver = runpy.run_path(str(Path(__file__).with_name("resolve-queue-checkpoints.py")))
FAULT = re.compile(r"\b(FAULT_READY|VKFAULT_(?:COUNTS|DETAIL|ADDRESS|VENDOR|NATIVE|BUFFER)) (.*)")
LOSS = re.compile(r"\b(?:vr|VkResult)\s*[=:]?\s*-4\b|VK_ERROR_DEVICE_LOST|DXGI_ERROR_DEVICE_(?:REMOVED|HUNG|RESET)"
                  r"|Vulkan device lost|QUEUE_REPORT .*reason=-4\b", re.I)
EXCEPTION = re.compile(r"unhandled (?:page fault|exception)|exception [0-9a-f]{8} in system thread|"
                       r"assertion .*failed|wine: page fault", re.I)
XID = re.compile(r"NVRM: Xid .*?\):\s*(\d+)\b")
PID = re.compile(r"\bpid[=: ]+(\d+)\b")
FIELDS = re.compile(r"\b(\w+)=([^\s]+)")
PROGRESS = ("PRESENT_HB ", "FRAME_T ", "DLSSG_STAT ")


def collect(stream):
    run, binaries, counters, diagnostics = {}, {}, collections.Counter(), []
    markers, raw, warnings = [], [], []
    progress = {name.strip(): collections.deque(maxlen=4) for name in PROGRESS}
    errors = collections.deque(maxlen=8)
    first, before = {}, {}
    for number, line in enumerate(stream, 1):
        # Only retain the last few heartbeats and the first failure of each
        # kind. Hundreds of downstream wait errors can follow one bad submit.
        if line.startswith("XS_RUN "):
            run.update(dict(FIELDS.findall(line)))
        elif line.startswith("XS_BINARY "):
            data = dict(FIELDS.findall(line))
            if "module" in data and "sha256" in data:
                binaries[data["module"]] = data["sha256"]
        elif "QUEUE_" in line or "CHECKPOINT" in line:
            if resolver["EVENT"].search(line):
                markers.append(line)
                if "QUEUE_HISTORY " not in line and len(raw) < 128:
                    raw.append(line.strip()[:640])
        elif "FAULT_" in line:
            match = FAULT.search(line)
            if match:
                name, payload = match.groups()
                fields, sep, desc = payload.partition(" description=")
                entry = dict(FIELDS.findall(fields))
                if sep:
                    entry["description"] = desc.strip()[:256]
                diagnostics.append(dict(kind=name, line=number, **entry))
        for name in PROGRESS:
            if name in line:
                progress[name.strip()].append(dict(line=number, text=line.rstrip()[:2048]))
                break
        if not first and (":err:" in line or "VUID-" in line) and "FAULT_READY " not in line:
            errors.append(dict(line=number, text=line.strip()[:512]))
        if LOSS.search(line):
            kind = "device_loss"
        elif EXCEPTION.search(line):
            kind = "exception"
        elif "STALL_WATCHDOG:" in line or ("QUEUE_REPORT " in line and "reason=2 " in line):
            kind = "timeout"
        elif "VK_ERROR_OUT_OF_DEVICE_MEMORY" in line or "VK_ERROR_OUT_OF_HOST_MEMORY" in line:
            kind = "allocation_failure"
        else:
            continue
        if not first:
            before = {k: list(v) for k, v in progress.items()}
        counters[kind] += 1
        first.setdefault(kind, dict(line=number, text=line.strip()[:512]))

    try:
        queues = list(resolver["resolve"](markers, batch_order=True))
    except (ValueError, KeyError, IndexError) as error:
        queues = []
        warnings.append(f"Could not decode the checkpoint stream ({error}). See raw_markers and the log.")
    for row in queues:
        if "stage" in row:
            stage = row["stage"]
            row["pipeline_stage"] = {"0x1": "top of pipe", "0x2000": "bottom of pipe"}.get(stage, stage)
    if run.get("queue") in ("1", "2"):
        capabilities = [r for r in diagnostics if r["kind"] == "FAULT_READY"]
        if not capabilities:
            warnings.append("No device capability record. Check the loaded wined3d build and logging settings.")
        elif not any(r.get("checkpoint") == "1" for r in capabilities):
            warnings.append("The driver did not enable NV queue markers.")
        elif run["queue"] == "2" and not any(r.get("work") == "1" for r in capabilities):
            warnings.append("Per-command markers unavailable. Check the queue checkpoint mode.")
    if "device_loss" in first and not any(q.get("marker") and int(q["marker"], 0) for q in queues):
        warnings.append("No nonzero GPU marker. The last present and failed submit do not identify a faulting command.")
    if any(not q.get("window_complete") for q in queues):
        warnings.append("Queue history is incomplete. Some recording attempts may be missing.")
    return dict(run=run, binaries=binaries, signals=first, signal_lines=counters, preceding_errors=list(errors),
                before_first_signal=before, latest={k: list(v) for k, v in progress.items()},
                diagnostics=diagnostics, queues=queues, raw_markers=raw, warnings=warnings)


def kernel_events(lines, pid, scope):
    """Do not assign a different process's Xid or OOM to this run."""
    events = []
    for line in lines:
        xid = XID.search(line)
        owner = PID.search(line)
        if owner and pid and int(owner[1]) != pid:
            continue
        if xid:
            match = "pid" if pid and owner else "time only"
            events.append(dict(kind="xid", code=int(xid[1]), match=match, text=line.strip()[:512]))
        elif ("oom-kill:" in line or "Killed process " in line or "blocked for more than" in line) and (
                (scope and scope in line) or (pid and (owner or re.search(rf"\bprocess {pid}\b|:{pid}\b", line)))):
            kind = "hung_task" if "blocked for more than" in line else "oom"
            events.append(dict(kind=kind, match="scope or pid", text=line.strip()[:512]))
    return events


def journal(start, end):
    return subprocess.run(["journalctl", "--no-pager", "-k", "-b", "-o", "short-iso-precise",
                           "--since", f"@{start}", "--until", f"@{end}",
                           "-g", "NVRM: Xid|oom-kill:|Killed process |blocked for more than"],
                          capture_output=True, text=True, errors="replace", timeout=10)


def analyze(log, exit_code=None, shader_dir=None, use_journal=False, start=None, end=None, pid=None):
    with log.open(errors="replace") as stream:
        result = collect(stream)
    run = result["run"]
    result.update(log=str(log.resolve()), exit_code=exit_code, kernel=[])
    if use_journal:
        try:
            start = int(start or run.get("start", 0))
            end = int(end or time.time() + 1)
            if not 0 < start <= end:
                raise ValueError("Missing or invalid run interval")
            pid = int(pid or run.get("pid", 0))
            result.update(journal_start=start, journal_end=end, pid=pid or None)
            proc = journal(start, end)
            # journalctl -g exits 1 with no matching records.
            if proc.returncode not in (0, 1) or proc.stderr.strip():
                result["warnings"].append(f"Check kernel journal access (exit {proc.returncode}).")
            result["kernel"] = kernel_events(proc.stdout.splitlines(), pid, run.get("scope"))
        except (OSError, ValueError, subprocess.TimeoutExpired) as error:
            result["warnings"].append(f"Could not read the kernel journal ({error}).")
    if shader_dir and result["queues"]:
        try:
            if not shader_dir.is_dir():
                raise FileNotFoundError(shader_dir)
            resolver["match_shaders"](result["queues"], shader_dir)
        except OSError as error:
            result["warnings"].append(f"Cache lookup incomplete ({error}).")
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("log", type=Path)
    parser.add_argument("--output", type=Path, help="Write a new JSON file instead of stdout.")
    parser.add_argument("--shader-dir", type=Path)
    parser.add_argument("--exit-code", type=int)
    parser.add_argument("--journal", action="store_true", help="Read matching kernel events from this boot.")
    parser.add_argument("--start", type=int, help="Unix seconds. Defaults to XS_RUN start in the log.")
    parser.add_argument("--end", type=int, help="Unix seconds. Defaults to now.")
    parser.add_argument("--pid", type=int, help="Title process. Defaults to XS_RUN pid in the log.")
    args = parser.parse_args()
    result = analyze(args.log, args.exit_code, args.shader_dir, args.journal, args.start, args.end, args.pid)
    text = json.dumps(result, indent=2)
    if args.output:
        with args.output.open("x") as stream:
            stream.write(text + "\n")
        print(f"Diagnostics saved in {args.output}")
    else:
        print(text)


if __name__ == "__main__":
    main()

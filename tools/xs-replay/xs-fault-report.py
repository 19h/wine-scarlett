#!/usr/bin/env python3
"""Summarize one Wine title process after exit, without a live GPU or a full capture."""
import argparse
import collections
import json
from pathlib import Path
import re
import runpy
import struct
import subprocess
import time

resolver = runpy.run_path(str(Path(__file__).with_name("resolve-queue-checkpoints.py")))
FAULT = re.compile(r"\b(FAULT_READY|VKFAULT_(?:COUNTS|DETAIL|ADDRESS|VENDOR|NATIVE|BUFFER|BINDINGS?)) (.*)")
LOSS = re.compile(r"\b(?:vr|VkResult)\s*[=:]?\s*-4\b|VK_ERROR_DEVICE_LOST|DXGI_ERROR_DEVICE_(?:REMOVED|HUNG|RESET)"
                  r"|Vulkan device lost|QUEUE_REPORT .*reason=-4\b", re.I)
EXCEPTION = re.compile(r"unhandled (?:page fault|exception)|exception [0-9a-f]{8} in system thread|"
                       r"assertion .*failed|wine: page fault", re.I)
CRITICAL_WAIT = re.compile(r"\bRtlpWaitForCriticalSection section ((?:0x)?[0-9a-fA-F]+) .*?"
                           r" wait timed out in thread ([0-9a-fA-F]+), blocked by ([0-9a-fA-F]+),"
                           r" retrying \((\d+) sec\)")
FRAME = re.compile(r"\b(?:PRESENT_HB|FRAME_T) f=(\d+)\b")
SINGLE_FRAME = re.compile(r"\bFRAME_T f=(\d+) frames=1 in3d=2 wall=(\d+(?:\.\d+)?)ms\b")
FRAME_TIMING = re.compile(r"\b(uploads|fence_wait|transient_wait|present|sync_wait|pso_wait|up_fullscan|"
                          r"up_ww|up_tex|pr_pump|pr_swap|ww_query|ww_buffer|ww_desc)=(\d+(?:\.\d+)?)\(\d+\)")
QUEUE_FENCE = re.compile(r"\bwait_queue_fence timeout wr=(\d+) cur=(\d+) want=(\d+)\b")
WINE_THREAD = r"^(?:\d+\.\d+:)?(?P<thread>(?:[0-9a-fA-F]+:)?[0-9a-fA-F]+):"
CONSOLE_EXIT = re.compile(WINE_THREAD + r"fixme:console:default_ctrl_handler Terminating process "
                          r"(?P<process>[0-9a-fA-F]+) on event (?P<event>[0-9a-fA-F]+)\s*$")
SEH_EXCEPTION = re.compile(WINE_THREAD + r"err:seh:NtRaiseException Unhandled exception\b")
LONG_FRAME_MS = 250
XID = re.compile(r"NVRM: Xid .*?\):\s*(\d+)\b")
PID = re.compile(r"\bpid[=: ]+(\d+)\b")
FIELDS = re.compile(r"\b(\w+)=([^\s]+)")
PROGRESS = ("PRESENT_HB ", "FRAME_T ", "DLSSG_STAT ", "UPLOAD_SLAB ", "UPLOAD_LARGE ", "RAW_SWEEP #",
            "RETIRE_WINDOW ", "DESC_DIAG ")


def first_gpu_wait(stream):
    """Scan only new output, preserving markers split across writes. Stop at the first event."""
    # Regular files only. Bound work even if a diagnostic worker floods the log.
    for _ in range(32):
        start = stream.tell()
        data = stream.read(256 * 1024)
        if not data:
            break
        if b"wait_queue_fence timeout" in data or b"QUEUE_REPORT " in data:
            hit = re.search(rb"\bwait_queue_fence timeout wr=(\d+) cur=(\d+) want=(\d+)(?=\s)"
                            rb"|\bQUEUE_REPORT report=(\d+) device=\S+ reason=(2|-4)(?=\s)", data)
            if hit:
                offset = start + hit.start()
                if hit[1]:
                    event = dict(kind="fence_wait", result=int(hit[1]), completed=int(hit[2]), requested=int(hit[3]))
                else:
                    event = dict(kind="timeout" if hit[5] == b"2" else "device_loss", report=int(hit[4]))
                # A heartbeat precedes the wait. Even FRAME_T can follow a timeout.
                # Neither establishes screen visibility or GPU retirement.
                begin = max(offset - 256 * 1024, 0)
                stream.seek(begin)
                prefix = stream.read(offset - begin)
                last = list(re.finditer(rb"\b(PRESENT_HB|FRAME_T) f=(\d+)\b", prefix))
                if last:
                    event.update(last_frame_log=last[-1][1].decode(), last_frame=int(last[-1][2]))
                return dict(log_offset=offset, **event)
        tail = min(512, len(data) - data.rfind(b"\n") - 1)
        if tail:
            stream.seek(-tail, 1)
        if len(data) < 256 * 1024:
            break


def scope_pressure(cg):
    totals = {}
    for resource in ("cpu", "memory", "io"):
        try:
            text = (cg / (resource + ".pressure")).read_text()
            for kind, total in re.findall(r"^(some|full) .*?total=(\d+)", text, re.M):
                totals[resource + "." + kind] = int(total)
        except OSError:
            pass
    return totals


def pressure_intervals(history):
    """Keep adjacent polls only. Missing or reset counters cannot measure an interval."""
    intervals = []
    for (start, before), (end, after) in zip(history, list(history)[1:]):
        delta = {key: value - before[key] for key, value in after.items()
                 if key in before and value >= before[key]}
        if end > start and delta:
            intervals.append(dict(start=start, end=end, delta_us=delta))
    return intervals


def stall_sample(proc, cg):
    sample = dict(time=time.monotonic(), threads={}, pressure_us=scope_pressure(cg))
    for task in (proc / "task").iterdir():
        try:
            # comm can contain spaces and closing parentheses. Match TID and
            # start time across observations, since a thread can disappear.
            state = (task / "stat").read_bytes().rsplit(b") ", 1)[-1].split()
            row = dict(state=state[0].decode("ascii"), start_ticks=int(state[19]))
        except (OSError, ValueError, IndexError):
            continue
        sample["threads"][task.name] = row
        try:
            row["wchan"] = (task / "wchan").read_text().strip()
        except OSError:
            pass
        try:
            run, wait, _ = (task / "schedstat").read_text().split()
            row.update(cpu_ns=int(run), runqueue_ns=int(wait))
        except (OSError, ValueError):
            pass
    sample["end"] = time.monotonic()
    return sample


def save_stall(log, proc, cg, group, row, event):
    """Two live observations. Keep the first if the title exits before the second."""
    path = log.with_suffix(".stall.jsonl")
    try:
        if (proc / "cgroup").read_text().strip() != "0::" + group:
            return
        with path.open("x") as out:
            for index in range(2):
                if index and (proc / "cgroup").read_text().strip() != "0::" + group:
                    break
                sample = stall_sample(proc, cg)
                sample.update(pid=row["pid"], scope=row["scope"], event=event, memory_sample_time=row["time"])
                print(json.dumps(sample, separators=(",", ":")), file=out, flush=True)
                if not index:
                    if event["kind"] == "fence_wait":
                        message = "Queue fence wait timed out" if event["result"] == 258 else "Queue fence wait failed"
                        message += f" at {event['completed']} waiting for {event['requested']}"
                    else:
                        message = "GPU wait timed out" if event["kind"] == "timeout" else "GPU device lost"
                    if "last_frame" in event:
                        message += f" near frame {event['last_frame']}"
                    print(f"{message}. Live thread samples at {path}", flush=True)
                    time.sleep(.25)
    except (FileNotFoundError, ProcessLookupError):
        return
    except OSError as error:
        print(f"Live thread samples unavailable ({error}).", flush=True)


def live_gpu_report(log, event, recent, start, end):
    """Report one explicit wait while the title is alive. Never scan the whole log or shader cache here."""
    offset = event["log_offset"]
    with log.open("rb") as stream:
        # Keep the preceding heartbeat, and skip a split first or last line.
        begin = max(offset - 256 * 1024, 0)
        stream.seek(begin)
        data = stream.read(8 * 1024 * 1024)
        limit = stream.tell()
        capped = bool(stream.read(1))
    first = data.find(b"\n") + 1 if begin else 0
    last = data.rfind(b"\n") + 1
    if not begin + first <= offset < begin + last:
        raise ValueError("Incomplete wait record")
    result = collect(data[first:last].decode(errors="replace").splitlines())
    pid, scope = recent[-1]["pid"], recent[-1]["scope"]
    result["kernel"] = []
    try:
        proc = journal(start, end)
        if proc.returncode not in (0, 1) or proc.stderr.strip():
            result["warnings"].append("Check kernel journal access.")
        # There may be other GPU users. Only show Xids explicitly owned by this title.
        result["kernel"] = [e for e in kernel_events(proc.stdout.splitlines(), pid, scope)
                            if e["kind"] == "xid" and e["match"] == "pid"]
    except (OSError, ValueError, subprocess.TimeoutExpired) as error:
        result["warnings"].append(f"Could not read the kernel journal ({error}).")
    # FRAME_T for the *same* frame is logged even on a failed present wait.
    later = None
    if "last_frame" in event:
        for match in re.finditer(rb"\b(?:PRESENT_HB|FRAME_T) f=(\d+)\b", data[offset - begin:last]):
            if int(match[1]) > event["last_frame"]:
                later = int(match[1])
                break
    return dict(pid=pid, scope=scope, event=event, memory=list(recent), next_logged_frame=later,
                log_begin=begin + first, log_end=begin + last, capped=capped, partial_line=begin + last != limit,
                journal_start=start, journal_end=end, kernel=result["kernel"], warnings=result["warnings"],
                gpu_summary=gpu_summary(result, live=True))


def save_live_report(log, event, recent, attached):
    path = log.with_suffix(".live.json")
    now = int(time.time())
    try:
        report = live_gpu_report(log, event, recent, max(attached, now - 60), now + 1)
        with path.open("x") as out:
            json.dump(report, out, indent=2)
            out.write("\n")
        for line in report["gpu_summary"]:
            print(line)
        if not report["gpu_summary"]:
            for xid in report["kernel"]:
                print(f"NVIDIA Xid {xid['code']} for PID {report['pid']}.")
        if report["next_logged_frame"] is not None:
            print(f"Wine later logged frame {report['next_logged_frame']}.")
        print(f"Live GPU report at {path}", flush=True)
    except (OSError, ValueError, KeyError, TypeError, IndexError) as error:
        print(f"Live GPU report unavailable ({error}).", flush=True)


def monitor(log, scope):
    """Run outside the limited scope. Follow only the launcher PID in that scope."""
    for _ in range(100):
        with log.open("rb") as stream:
            match = re.search(rb"^XS_RUN pid=(\d+)$", stream.read(16384), re.M)
        if match:
            break
        time.sleep(.1)
    else:
        return
    pid = int(match[1])
    proc = Path("/proc") / str(pid)
    try:
        group = (proc / "cgroup").read_text().strip().removeprefix("0::")
        if not group.startswith("/") or Path(group).name != scope:
            return
        cg = Path("/sys/fs/cgroup") / group.lstrip("/")
        with log.with_suffix(".memory.jsonl").open("x") as out, log.open("rb") as events:
            attached = int(time.time())
            recent = collections.deque(maxlen=10)
            # A fence can have waited five seconds before the first log message.
            # Keep three poll intervals in memory until we detect the wait.
            pressure = collections.deque(maxlen=4)
            event = report_at = None
            while (proc / "cgroup").read_text().strip() == "0::" + group:
                row = dict(time=time.monotonic(), pid=pid, scope=scope)
                for key in ("current", "swap.current", "peak", "max", "swap.max"):
                    value = (cg / ("memory." + key)).read_text().strip()
                    if value.isdigit():
                        row[key] = int(value)
                stats = dict(line.split() for line in (cg / "memory.stat").read_text().splitlines())
                for key in ("anon", "file", "shmem", "kernel", "kernel_stack", "slab", "pagetables",
                            "vmalloc", "sock", "pgmajfault", "pgscan"):
                    if key in stats:
                        row[key] = int(stats[key])
                for key, value in re.findall(r"^(VmPin|VmLck|RssAnon|RssFile|RssShmem):\s+(\d+) kB",
                                             (proc / "status").read_text(), re.M):
                    row[key] = int(value) * 1024
                row["log_bytes"] = log.stat().st_size
                print(json.dumps(row), file=out, flush=True)
                recent.append(row)
                if event is None:
                    pressure.append((time.monotonic(), scope_pressure(cg)))
                    if (event := first_gpu_wait(events)):
                        event["pressure_intervals"] = pressure_intervals(pressure)
                        save_stall(log, proc, cg, group, row, event)
                        # Allow two more polls for delayed kernel Xids and queue history.
                        report_at = row["time"] + 4
                elif report_at is not None and row["time"] >= report_at:
                    report_at = None
                    save_live_report(log, event, recent, attached)
                time.sleep(2)
    except (FileNotFoundError, ProcessLookupError):
        return  # The title or its transient scope exited between reads.


def memory_summary(samples, clock, scale):
    if not samples:
        return None
    start, last = samples[0], samples[-1]
    anchor = next((s for s in samples if (s[clock] - start[clock]) * scale >= 120), start)
    # A dying process loses its RSS fields while its cgroup still exists.
    # Keep the peak and last resident sample independent of the exit row.
    keys = sorted(set().union(*(s.keys() for s in samples)) - {clock, "scope", "pid"})
    resident = next((s for s in reversed(samples) if "RssAnon" in s), None)
    return dict(samples=len(samples), seconds=round((last[clock] - start[clock]) * scale, 2),
                first=start, last=last, baseline=anchor,
                change_since_baseline={k: last[k] - anchor[k] for k in keys if k in last and k in anchor},
                peak={k: max(s[k] for s in samples if k in s) for k in keys},
                **({"last_resident": resident} if resident else {}))


def read_memory(log, run):
    path = log.with_suffix(".memory.jsonl")
    samples = []
    if path.is_file():
        with path.open() as stream:
            for line in stream:
                if not line.endswith("\n"):
                    break
                row = json.loads(line)
                if str(row["pid"]) == run.get("pid") and row["scope"] == run.get("scope"):
                    samples.append(row)
    return memory_summary(samples, "time", 1)


def address_summary(records):
    """Keep the driver's binding evidence separate from the optional native VA registry."""
    kinds = {"1": "read", "2": "write", "3": "execute", "4": "unknown_instruction_pointer",
             "5": "invalid_instruction_pointer", "6": "faulting_instruction_pointer"}
    objects = {"8": "memory", "9": "buffer", "10": "image"}
    rows = {}
    for r in records:
        if "report" not in r or "index" not in r:
            continue
        key = r["report"], r["index"]
        row = rows.setdefault(key, dict(report=key[0], index=key[1], bindings=[], coverage=None))
        if r["kind"] == "VKFAULT_ADDRESS":
            row.update(address=r.get("address"), precision=r.get("precision"),
                       access=kinds.get(r.get("type"), "unknown"))
        elif r["kind"] == "VKFAULT_NATIVE":
            row["native_registry"] = r
        elif r["kind"] == "VKFAULT_BINDINGS":
            row["coverage"] = r
        elif r["kind"] == "VKFAULT_BINDING":
            row["bindings"].append(dict(r, object_type=objects.get(r.get("type"), "other")))
    for row in rows.values():
        counts = row["coverage"] or {}
        states = [s for s in ("live", "unbound") if counts.get(s + "_hits", "0") != "0"]
        if not {"events", "live_hits", "unbound_hits"} <= counts.keys():
            row["overlap"] = "unavailable"
        elif counts["events"] == "0":
            row["overlap"] = "no_events"
        else:
            row["overlap"] = "_and_".join(states) or "no_recorded_overlap"
    return list(rows.values())


def frame_number(line):
    match = FRAME.search(line)
    return int(match[1]) if match else None


def log_seconds(line):
    match = re.match(r"^(\d+\.\d+):", line)
    return float(match[1]) if match else None


def wine_process(line):
    match = re.match(WINE_THREAD, line)
    if match and ":" in match["thread"]:
        return int(match["thread"].split(":", 1)[0], 16)


def fence_progress(waits, line, number, kind, process):
    """Keep the first higher CPU frame or console exit after each outstanding wait."""
    frame = frame_number(line) if kind != "console_exit" else None
    end = log_seconds(line)
    pending = False
    for wait in waits:
        if wait["followup"] is not None or wait["last_frame"] is None:
            continue
        if process is not None and wait["wine_pid"] is not None and process != wait["wine_pid"]:
            pending = True
            continue
        if kind != "console_exit" and (frame is None or frame <= wait["last_frame"]):
            pending = True
            continue
        event = dict(kind=kind, line=number)
        if frame is not None:
            event["frame"] = frame
        start = wait["log_seconds"]
        if start is not None and end is not None and end >= start:
            event["elapsed_ms"] = round((end - start) * 1000)
        wait["followup"] = event
    return pending


def collect(stream):
    vulkan = []
    run, binaries, counters, diagnostics = {}, {}, collections.Counter(), []
    markers, raw, warnings = [], [], []
    progress = {name.strip(): collections.deque(maxlen=4) for name in PROGRESS}
    pools = {}
    errors = collections.deque(maxlen=8)
    first, before = {}, {}
    waits = collections.deque(maxlen=32)
    fence_waits = collections.deque(maxlen=16)
    pending_fence = False
    console_exit = None
    dumps = collections.deque(maxlen=8)
    stalls = []
    stall_count = 0
    last_frame_line = ""
    for number, line in enumerate(stream, 1):
        # Only retain the last few heartbeats and the first failure of each
        # kind. Hundreds of downstream wait errors can follow one bad submit.
        if " VK_MEMORY tick=" in line:
            data = dict(FIELDS.findall(line.split(" VK_MEMORY ", 1)[1]))
            keys = ("tick", "local", "visible_local", "system", "imported", "allocated", "freed", "objects")
            if data.get("pid") == run.get("pid", data.get("pid")) and all(data.get(k, "").isdigit() for k in keys):
                sample = {k: int(data[k]) for k in keys}
                sample["live"] = sample["allocated"] - sample["freed"]
                vulkan.append(sample)
        elif line.startswith("XS_RUN "):
            run.update(dict(FIELDS.findall(line)))
        elif " MEM_POOL[" in line:
            match = re.search(r"MEM_POOL\[(\d+)\] blocks=(\d+) \((\d+) MiB cap, (\d+) MiB live\)", line)
            if match:
                pools[match[1]] = dict(line=number, blocks=int(match[2]), capacity_mib=int(match[3]),
                                       live_mib=int(match[4]))
        elif line.startswith("XS_BINARY "):
            data = dict(FIELDS.findall(line))
            if "module" in data and "sha256" in data:
                binaries[data["module"]] = data["sha256"]
        elif "QUEUE_" in line or "CHECKPOINT" in line:
            if resolver["EVENT"].search(line):
                markers.append(line)
                if "QUEUE_HISTORY " not in line and "QUEUE_WORK " not in line and len(raw) < 128:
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
        # A present heartbeat can precede a timed-out fence on the same
        # frame. Neither the heartbeat nor the timing log proves display.
        if "default_ctrl_handler" in line and (match := CONSOLE_EXIT.match(line)):
            # kernelbase logs this immediately before RtlExitUserProcess.
            # Keep the Wine thread prefix, including the process ID if present.
            console_exit = dict(line=number, thread=match["thread"].lower(),
                                wine_pid=match["process"].lower(), event=int(match["event"], 16),
                                last_frame=frame_number(last_frame_line))
            if pending_fence:
                pending_fence = fence_progress(fence_waits, line, number, "console_exit", int(match["process"], 16))
        if "wait_queue_fence timeout " in line and (match := QUEUE_FENCE.search(line)):
            fence_waits.append(dict(line=number, last_frame=frame_number(last_frame_line),
                                    log_seconds=log_seconds(line), wine_pid=wine_process(line), followup=None,
                                    wait_result=int(match[1]), completed=int(match[2]), requested=int(match[3])))
            pending_fence = True
        elif "DUMP_" in line and (match := re.search(r"\bDUMP_(?:TARGETS|QUEUED) f=(\d+)\b", line)):
            dumps.append(int(match[1]))
        for name in PROGRESS:
            if name in line:
                progress[name.strip()].append(dict(line=number, text=line.rstrip()[:2048]))
                if name in ("PRESENT_HB ", "FRAME_T "):
                    last_frame_line = line
                    if pending_fence:
                        pending_fence = fence_progress(fence_waits, line, number, name.strip(), wine_process(line))
                    if name == "FRAME_T " and (match := SINGLE_FRAME.search(line)):
                        frame, wall = int(match[1]), float(match[2])
                        if stalls and stalls[-1]["next_frame"] is None:
                            for row in stalls:
                                if row["next_frame"] is None and frame > row["frame"]:
                                    row["next_frame"] = frame
                        if wall >= LONG_FRAME_MS:
                            stall_count += 1
                            # Do not sum overlapping timers or treat extrapolated
                            # draw/stage samples as elapsed time.
                            stalls.append(dict(frame=frame, line=number, wall_ms=wall, next_frame=None,
                                               dump_logged=frame in dumps,
                                               timings_ms={k: float(v) for k, v in FRAME_TIMING.findall(line)}))
                            if len(stalls) > 8:
                                stalls.remove(min(stalls, key=lambda row: row["wall_ms"]))
                    if waits and waits[-1]["next_frame"] is None:
                        frame = frame_number(line)
                        if frame is not None:
                            for wait in reversed(waits):
                                if wait["next_frame"] is not None:
                                    break
                                if wait["previous_frame"] is None or frame > wait["previous_frame"]:
                                    wait["next_frame"] = frame
                break
        if not first and (":err:" in line or "VUID-" in line) and "FAULT_READY " not in line:
            errors.append(dict(line=number, text=line.strip()[:512]))
        # Repeated frame and command records dominate long sessions. Avoid
        # two case-insensitive regex scans when no alternative can match.
        lower = line.lower()
        if ("-4" in line or "lost" in lower or "dxgi_error_device_" in lower or not line.isascii()) and LOSS.search(line):
            kind = "device_loss"
        elif ("exception" in lower or "fault" in lower or "assertion" in lower or not line.isascii()) and EXCEPTION.search(line):
            kind = "exception"
        elif "RtlpWaitForCriticalSection" in line and (match := CRITICAL_WAIT.search(line)):
            # An owner is a Wine thread ID observed at timeout. A later
            # present shows frame progress only, not release of this lock.
            waits.append(dict(line=number, section=match[1], waiter=match[2], owner=match[3],
                              retry_seconds=int(match[4]), log_seconds=log_seconds(line),
                              previous_frame=frame_number(last_frame_line), next_frame=None))
            kind = "critical_section_timeout"
        elif "STALL_WATCHDOG:" in line or ("QUEUE_REPORT " in line and "reason=2 " in line):
            kind = "timeout"
        elif "VK_ERROR_OUT_OF_DEVICE_MEMORY" in line or "VK_ERROR_OUT_OF_HOST_MEMORY" in line:
            kind = "allocation_failure"
        else:
            continue
        if not first:
            before = {k: list(v) for k, v in progress.items()}
        counters[kind] += 1
        if kind not in first:
            first[kind] = dict(line=number, text=line.strip()[:512])
            if kind in ("device_loss", "timeout"):
                first[kind]["last_frame"] = frame_number(last_frame_line)
            elif kind == "exception" and console_exit and (match := SEH_EXCEPTION.match(line)):
                if match["thread"].lower() == console_exit["thread"]:
                    first[kind]["preceding_console_exit"] = console_exit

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
                vulkan_memory=memory_summary(vulkan, "tick", .001), last_pool_growth=pools,
                critical_section_waits=list(waits),
                queue_fence_timeouts=list(fence_waits),
                long_frames=dict(threshold_ms=LONG_FRAME_MS, count=stall_count,
                                 longest=sorted(stalls, key=lambda row: -row["wall_ms"])),
                before_first_signal=before, latest={k: list(v) for k, v in progress.items()},
                diagnostics=diagnostics, addresses=address_summary(diagnostics),
                queues=queues, raw_markers=raw, warnings=warnings)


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


def oom_snapshot(lines, scope):
    """Keep only the kernel accounting block for this exact cgroup."""
    for i, line in enumerate(lines):
        if not line.startswith("Memory cgroup stats for /") or not line.endswith("/" + scope + ":"):
            continue
        stats = {}
        for item in lines[max(0, i - 2):i]:
            match = re.fullmatch(r"(memory|swap): usage (\d+)kB, limit (\d+)kB, failcnt (\d+)", item)
            if match:
                stats[match[1]] = dict(usage=int(match[2]) * 1024, limit=int(match[3]) * 1024,
                                       failcnt=int(match[4]))
        for item in lines[i+1:]:
            match = re.fullmatch(r"([a-z0-9_]+) (\d+)", item)
            if not match:
                break
            stats[match[1]] = int(match[2])
        return stats


def journal(start, end):
    return subprocess.run(["journalctl", "--no-pager", "-k", "-b", "-o", "short-iso-precise",
                           "--since", f"@{start}", "--until", f"@{end}",
                           "-g", "NVRM: Xid|oom-kill:|Killed process |blocked for more than"],
                          capture_output=True, text=True, errors="replace", timeout=10)


def dump_exception(stream):
    """Read MINIDUMP_EXCEPTION_STREAM and bounded evidence from the saved context."""
    def read(offset, size):
        stream.seek(offset)
        data = stream.read(size)
        if len(data) != size:
            raise ValueError("Truncated minidump")
        return data

    def unpack(offset, fmt):
        return struct.unpack(fmt, read(offset, struct.calcsize(fmt)))

    signature, version, count, directory, _, timestamp, _ = unpack(0, "<4sIIIIIQ")
    if signature != b"MDMP" or version & 0xffff != 0xa793 or count > 256:
        raise ValueError("Invalid minidump header")
    streams = {}
    for kind, size, offset in struct.iter_unpack("<III", read(directory, 12 * count)):
        if kind in (3, 4, 6, 7, 0xfff0):
            if kind in streams:
                raise ValueError(f"Duplicate minidump stream {kind}")
            streams[kind] = offset, size

    def entries(kind, stride):
        if kind not in streams:
            return
        offset, size = streams[kind]
        n, = unpack(offset, "<I")
        if n > 16384 or 4 + stride * n > size:
            raise ValueError(f"Invalid record count in minidump stream {kind}")
        for i in range(n):
            yield offset + 4 + i * stride

    if 6 not in streams or streams[6][1] < 168:
        raise ValueError("Missing or short minidump exception stream")
    offset = streams[6][0]
    tid, code, pc, n = unpack(offset, "<I4xI12xQI")
    if n > 15:
        raise ValueError("Invalid exception parameter count")

    # The second list is Wine's native module stream (dbghelp/minidump.c).
    modules = []
    for kind in (4, 0xfff0):
        for entry in entries(kind, 108):
            base, size, name = unpack(entry, "<QI8xI")
            modules.append((base, base + size, name, kind))

    def resolve(address):
        for lo, hi, name, kind in modules:
            if lo <= address < hi:
                length, = unpack(name, "<I")
                if length > 65536 or length % 2:
                    raise ValueError("Invalid minidump module name")
                path = read(name + 4, length).decode("utf-16le", errors="replace")
                return dict(module=path.replace("\\", "/").rsplit("/", 1)[-1],
                            rva=hex(address - lo), native=kind == 0xfff0)
        return None

    result = dict(timestamp=timestamp, thread=hex(tid), code=f"0x{code:08x}",
                  pc=hex(pc), location=resolve(pc))
    if code in (0xc0000005, 0xc0000006) and n >= 2:
        access, address = unpack(offset + 40, "<QQ")
        result.update(access={0: "read", 1: "write", 8: "execute"}.get(access, "unknown"),
                      fault_address=hex(address))

    # A reporting thread can enter the dump handler much later. Use the
    # exception's AMD64 CONTEXT_CONTROL.Rsp, never the handler's current RSP.
    length, context = unpack(offset + 160, "<II")
    if (7 not in streams or streams[7][1] < 2 or unpack(streams[7][0], "<H")[0] != 9
            or length < 256 or unpack(context + 48, "<I")[0] & 0x100001 != 0x100001):
        return result
    sp, = unpack(context + 152, "<Q")
    for entry in entries(3, 48):
        thread, start, size, data = unpack(entry, "<I20xQII")
        if thread != tid or not data or not start <= sp < start + size:
            continue
        # These are pointers into images, not unwound calls. Never export
        # unrelated stack data, paths or instructions.
        candidates = []
        stack = read(data + sp - start, min(start + size - sp, 4096) & ~7)
        for i, (word,) in enumerate(struct.iter_unpack("<Q", stack)):
            location = resolve(word)
            if location:
                candidates.append(dict(stack_offset=hex(8 * i), **location))
                if len(candidates) == 16:
                    break
        result["stack_candidates"] = candidates
        break
    return result


def link_corpus(result, manifest):
    """Map all matching cache aliases back to guest inputs from this session only."""
    names = {m["name"] for q in result["queues"] for op in resolver["commands"](q)
             for stage in ("shader", "ps") for m in op.get(stage, {}).get("matches", [])}
    if not names:
        return
    inputs = {}
    result["shader_corpus"] = dict(manifest=str(manifest), by_cache_file=inputs)
    bad = 0
    with manifest.open(errors="replace") as stream:
        for line in stream:
            try:
                row = json.loads(line)
                name = row["key"] + ".spv"
                if name in names:
                    entry = {key: row[key] for key in ("sha256", "stage", "a8", "rs", "rs_bytes")}
                    if "variant" in row:
                        entry["variant"] = row["variant"]
                    if entry not in inputs.setdefault(name, []):
                        inputs[name].append(entry)
            except (KeyError, TypeError, ValueError):
                bad += 1
    if bad:
        result["warnings"].append(f"Skipped {bad} malformed shader manifest records.")


def gpu_summary(result, live=False):
    """Keep GPU markers and the CPU's last observation of progress distinct."""
    loss = "device_loss" in result["signals"]
    if not loss and "timeout" not in result["signals"]:
        return []
    head = "GPU device lost" if loss else "GPU wait timed out"
    signal = result["signals"]["device_loss" if loss else "timeout"]
    if (frame := signal.get("last_frame")) is not None:
        head += f" near frame {frame}"
    for event in result["kernel"]:
        if event["kind"] == "xid" and event["match"] == "pid":
            head += f" (Xid {event['code']})"
    lines = [head + "."]
    for wait in reversed(result.get("queue_fence_timeouts", ())):
        if frame is not None and wait["last_frame"] == frame and wait["line"] <= signal["line"]:
            lines.append(f"Queue fence wait timed out at {wait['completed']} waiting for {wait['requested']}.")
            if event := wait.get("followup"):
                delay = f" {event['elapsed_ms'] / 1000:.3f} s later" if "elapsed_ms" in event else ""
                if event["kind"] == "console_exit":
                    lines.append(f"No higher frame was logged before the console exit{delay}.")
                elif not live:  # The live monitor already prints next_logged_frame.
                    lines.append(f"Wine logged {event['kind']} for frame {event['frame']}{delay}. "
                                 "This shows CPU progress only.")
            break
    groups = collections.defaultdict(list)
    for row in result["queues"]:
        if row["reason"] == "loss" and int(row.get("marker", "0"), 0):
            groups[row["report"], row["queue"]].append(row)
    if not loss:
        lines.append("No confirmed Vulkan device loss. CPU history can include work that already finished.")
        for row in result["queues"]:
            if span := row.get("timeout_span"):
                status = "complete" if span["complete"] else "incomplete"
                lines.append(f"{row['queue']} cached completion {span['completed']}, "
                             f"history from batch {span['first_batch']}, {span['retained']} commands ({status}).")
                if check := span.get("recheck"):
                    if check["result"]:
                        lines.append(f"{row['queue']} retirement query failed with Vulkan result {check['result']}.")
                    elif first := check["first_remaining"]:
                        lines.append(f"{row['queue']} later completion {check['completed']}, "
                                     f"first remaining batch {first['batch']} at sequence {first['sequence']}.")
                    else:
                        lines.append(f"{row['queue']} later completion {check['completed']} "
                                     "covers the entire recorded window.")
    elif not groups:
        lines.append("No GPU progress markers were recovered.")
    for (_, name), rows in groups.items():
        if (len(rows) == 2 and rows[0]["marker"] == rows[1]["marker"]
                and all(r.get("boundary") == "end" and "operation" not in r for r in rows)):
            continue
        stages = []
        for row in sorted(rows, key=lambda r: r["stage"] != "0x2000"):
            stage = row["pipeline_stage"].removesuffix(" of pipe")
            if row["status"] != "one retained match" or not row["window_complete"]:
                stages.append(f"{stage} {row['status']}" if row["window_complete"] else f"{stage} incomplete history")
                continue
            entry = row["earliest"]
            detail = f"{stage} batch {entry['batch']} list {entry['index']}"
            if op := row.get("operation"):
                detail += f" #{op['ordinal']} {op.get('command', op.get('detail'))}"
            detail += " " + row["boundary"]
            if group := row.get("following_group"):
                detail += f" (next {group['first']}-{group['last']}, {group['retained']} retained)"
            stages.append(detail)
        lines.append(f"{name} GPU markers, " + ", ".join(stages) + ".")
        for row in rows:
            if span := row.get("pending_span"):
                status = "complete" if span["complete"] else "incomplete"
                if "after_top" in span:
                    lines.append(f"{name} retained {span['between_markers']} commands between the markers "
                                 f"and {span['after_top']} after the top marker. GPU execution is unconfirmed.")
                else:
                    lines.append(f"{name} retained {span['retained']} commands in the checkpoint window ({status}).")
            elif "earliest" in row and "operations" not in row["earliest"]:
                lines.append("This run recorded list boundaries only.")
                break
    if corpus := result.get("shader_corpus"):
        lines.append(f"Linked {len(corpus['by_cache_file'])} shader cache files to this session's guest inputs.")
    return lines


def analyze(log, exit_code=None, shader_dir=None, use_journal=False, start=None, end=None, pid=None,
            minidump=None, manifest=None):
    with log.open(errors="replace") as stream:
        result = collect(stream)
    run = result["run"]
    try:
        result["scope_memory"] = read_memory(log, run)
    except (OSError, ValueError, KeyError, TypeError) as error:
        result["warnings"].append(f"Memory samples unavailable ({error}).")
    result.update(log=str(log.resolve()), exit_code=exit_code, kernel=[])
    if minidump is not None:
        try:
            with minidump.open("rb") as stream:
                result["minidump"] = dump_exception(stream)
        except (OSError, ValueError) as error:
            result["warnings"].append(f"Minidump unavailable ({error}).")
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
            if run.get("scope") and any(e["kind"] == "oom" for e in result["kernel"]):
                block = subprocess.run(["journalctl", "--no-pager", "-k", "-b", "-o", "cat",
                                        "--since", f"@{start}", "--until", f"@{end}",
                                        "-g", "^(memory: usage|swap: usage|Memory cgroup stats for |[a-z0-9_]+ [0-9]+$)"],
                                       capture_output=True, text=True, errors="replace", timeout=10)
                result["oom_snapshot"] = oom_snapshot(block.stdout.splitlines(), run["scope"])
        except (OSError, ValueError, subprocess.TimeoutExpired) as error:
            result["warnings"].append(f"Could not read the kernel journal ({error}).")
    if (shader_dir or manifest) and result["queues"]:
        if shader_dir and not shader_dir.is_dir():
            result["warnings"].append(f"Cache lookup incomplete ({shader_dir}).")
            shader_dir = None
        try:
            resolver["match_shaders"](result["queues"], shader_dir, manifest.parent if manifest else None)
        except OSError as error:
            result["warnings"].append(f"Cache lookup incomplete ({error}).")
        if manifest:
            try:
                link_corpus(result, manifest)
            except OSError as error:
                result["warnings"].append(f"Shader manifest unavailable ({error}).")
    result["gpu_summary"] = gpu_summary(result)
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("log", type=Path)
    parser.add_argument("--monitor", metavar="SCOPE", help="Sample the named cgroup during play, then exit.")
    parser.add_argument("--output", type=Path, help="Write a new JSON file instead of stdout.")
    parser.add_argument("--shader-dir", type=Path)
    parser.add_argument("--manifest", type=Path, help="Link cache matches to this run's corpus/manifest.jsonl.")
    parser.add_argument("--minidump", type=Path, help="Read the matching title exception dump.")
    parser.add_argument("--exit-code", type=int)
    parser.add_argument("--journal", action="store_true", help="Read matching kernel events from this boot.")
    parser.add_argument("--start", type=int, help="Unix seconds. Defaults to XS_RUN start in the log.")
    parser.add_argument("--end", type=int, help="Unix seconds. Defaults to now.")
    parser.add_argument("--pid", type=int, help="Title process. Defaults to XS_RUN pid in the log.")
    args = parser.parse_args()
    if args.monitor:
        monitor(args.log, args.monitor)
        return
    result = analyze(args.log, args.exit_code, args.shader_dir, args.journal, args.start, args.end, args.pid,
                     args.minidump, args.manifest)
    text = json.dumps(result, indent=2)
    if args.output:
        with args.output.open("x") as stream:
            stream.write(text + "\n")
        for line in result["gpu_summary"]:
            print(line)
        print(f"Diagnostics saved in {args.output}")
    else:
        print(text)


if __name__ == "__main__":
    main()

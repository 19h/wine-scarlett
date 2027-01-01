#!/usr/bin/env python3
"""Join NV recording and command boundaries with physical queue attempts from one process."""
import argparse
import collections
import ctypes
import hashlib
import json
import os
from pathlib import Path
import re

EVENT = re.compile(r"\b(QUEUE_REPORT|QUEUE_WINDOW|QUEUE_HISTORY|QUEUE_PENDING|QUEUE_RECHECK|QUEUE_SPAN|QUEUE_WORK|CHECKPOINT_NEAR|CHECKPOINT) (.*)")
FIELD = re.compile(r"(\w+)=([\w-]+)")


def read_reports(lines, batch_order=False):
    reports = {}
    queues = collections.defaultdict(lambda: {"entries": {}, "markers": []})
    for line in lines:
        match = EVENT.search(line)
        if not match:
            continue
        kind, payload = match.groups()
        data = dict(FIELD.findall(payload))
        if "report" not in data:
            continue
        report = int(data["report"])
        if kind == "QUEUE_REPORT":
            if report in reports:
                raise ValueError("Repeated report ID. Supply a log from one process.")
            reports[report] = data
            continue
        queue = queues[report, data["queue"]]
        if kind == "QUEUE_WINDOW":
            queue["first"], queue["count"] = int(data["first"]), int(data["count"])
        elif kind == "QUEUE_RECHECK":
            # A second line for the same report makes the observation ambiguous.
            queue["recheck"] = data if "recheck" not in queue else None
        elif kind == "QUEUE_PENDING":
            try:
                queue["pending"] = {k: int(data[k]) for k in ("completed", "first", "last", "sequence", "index")}
            except (ValueError, KeyError):
                queue["bad_span"] = True
        elif kind in ("QUEUE_SPAN", "QUEUE_WORK"):
            # A log can stop in the middle of the extra command dump. Keep
            # the original stage markers usable even with a torn last line.
            try:
                pos = int(data["pos"])
                if kind == "QUEUE_SPAN":
                    spans = queue.setdefault("spans", {})
                    if pos in spans:
                        queue["bad_span"] = True
                    spans[pos] = dict(recording=int(data["recording"], 0), first=int(data["first"]),
                                      last=int(data["last"]), limit=int(data["limit"]))
                else:
                    queue.setdefault("work", {}).setdefault(pos, []).append(operation(data))
            except (ValueError, KeyError):
                queue["bad_span"] = True
        elif kind == "CHECKPOINT_NEAR":
            key = data["stage"], int(data["marker"], 0)
            queue.setdefault("near", {}).setdefault(key, []).append(operation(data))
        elif kind == "CHECKPOINT":
            queue["markers"].append(data)
        else:
            pos = int(data["pos"])
            if "retire" in data and data["retire"].isdigit():
                queue.setdefault("retire", {})[pos] = int(data["retire"])
            if batch_order or "retire" in data:
                # FIELD only retains the numerator of index=i/count.
                pair = re.search(r"\bindex=(\d+)/(\d+)(?:\s|$)", payload)
                if pos in queue["entries"] or not pair:
                    queue["bad_order"] = True
                else:
                    queue.setdefault("counts", {})[pos] = int(pair[2])
            queue["entries"][pos] = dict(pos=pos, batch=int(data["batch"]), index=data["index"],
                                         host_list=data["list"], begin=int(data["begin"], 0))
            if "ops" in data and reports.get(report, {}).get("work") == "1":
                queue["entries"][pos]["operations"] = int(data["ops"])
    return reports, queues


def recording_orders(queue):
    """Rank the begin IDs within each intact batch, independently of other queues and runs."""
    if queue.get("bad_order"):
        return {}
    batches = collections.defaultdict(list)
    for pos, entry in sorted(queue["entries"].items()):
        batches[entry["batch"]].append((pos, int(entry["index"]), entry["begin"]))

    orders = {}
    for batch, rows in batches.items():
        ids = [row[2] for row in rows]
        if any(not value or value & 1 for value in ids) or len(set(ids)) != len(ids):
            continue
        if any(i != index or pos != rows[0][0] + i or queue["counts"][pos] != len(rows)
               for i, (pos, index, _) in enumerate(rows)):
            continue
        ranks = {value: i for i, value in enumerate(sorted(ids))}
        orders[batch] = [ranks[value] for value in ids]
    return orders


def operation(data):
    work = dict(recording=int(data["recording"], 0), ordinal=int(data["ordinal"]))
    if "detail" in data:
        work["detail"] = data["detail"]
    else:
        work.update(command=data["op"], arguments=[int(data[k]) for k in ("a", "b", "c")])
        if "recorder" in data:
            work["recorder"] = data["recorder"]
        for key, size in (("shader", "bytes"), ("ps", "ps_bytes")):
            if int(data[size]):
                work[key] = dict(fnv64=data[key], size=int(data[size]))
    return work


def marker_bounds(marker, entry, stride):
    """Return the number of preceding commands and the dump's upper limit in this list."""
    if marker & ~0xffffff != entry["begin"] or not 1 <= stride <= 32:
        return None
    count = entry["operations"]
    ordinal = (marker & 0xffffff) >> 1
    end = marker & 1
    if ordinal == 0x7fffff or ordinal > count:
        return None
    if not ordinal and end:
        return count, count
    if stride > 1:
        if ordinal and (not end or ordinal % stride):
            return None
        return ordinal, min(ordinal + stride, count)
    return (ordinal - 1 if ordinal and not end else ordinal), ordinal


def pending_span(queue, first, stride):
    """Keep the stage interval in submission order, even across Reset and interleaved recorders."""
    entries = queue["entries"]
    tops = [int(m["marker"], 0) for m in queue["markers"] if int(m["stage"], 0) == 1]
    if len(tops) != 1 or not (recording := tops[0] & ~0xffffff):
        return None
    ends = [pos for pos, entry in entries.items() if entry["begin"] == recording]
    if len(ends) != 1 or ends[0] < first:
        return None
    span = command_span(queue, first, ends[0])
    if not span["complete"]:
        return span

    # The backend includes the next unmarked group, or the command
    # following a per-command begin marker. Keep it in the report but
    # distinguish it from commands bracketed by both stage markers.
    bottoms = [int(m["marker"], 0) for m in queue["markers"] if int(m["stage"], 0) == 0x2000]
    if len(bottoms) != 1:
        return span
    bottom = marker_bounds(bottoms[0], entries[first], stride)
    top = marker_bounds(tops[0], entries[ends[0]], stride)
    head, tail = span["lists"][0], span["lists"][-1]
    if bottom and top and head["first"] == bottom[0] + 1 and tail["last"] == top[1] and tail["first"] <= top[0] + 1:
        following = top[1] - top[0]
        span["between_markers"] = span["retained"] - following
        span["after_top"] = following
    return span


def command_span(queue, first, last):
    entries = queue["entries"]
    spans, work = queue.get("spans", {}), queue.get("work", {})
    complete = (not queue.get("bad_span") and set(spans) == set(range(first, last + 1))
                and work.keys() <= spans.keys())
    lists = []
    for pos in sorted(spans):
        bounds = spans[pos]
        entry = entries.get(pos, {})
        lo, hi, limit = bounds["first"], bounds["last"], bounds["limit"]
        if (not first <= pos <= last or bounds["recording"] != entry.get("begin")
                or not 1 <= lo <= hi + 1 <= entry.get("operations", -1) + 1
                or not 0 <= limit <= hi + 1 - lo):
            complete = False
            continue
        commands = sorted(work.get(pos, []), key=lambda op: op["ordinal"])
        if (len(commands) > limit or len({op["ordinal"] for op in commands}) != len(commands)
                or any(op["recording"] != bounds["recording"] or not lo <= op["ordinal"] < lo + limit
                       for op in commands)):
            complete = False
            continue
        intact = len(commands) == hi + 1 - lo
        complete &= intact
        lists.append(dict(pos=pos, batch=entry["batch"], index=entry["index"], **bounds,
                          commands=commands, complete=intact))
    return dict(first_pos=first, last_pos=last, lists=lists, complete=complete,
                retained=sum(len(item["commands"]) for item in lists))


def retirement_recheck(queue, pending):
    """Locate a later fence observation in the original window without discarding the CPU evidence."""
    data = queue.get("recheck")
    if not data or not re.fullmatch(r"0|-[1-9][0-9]*", data.get("result", "")):
        return None
    if data["result"] != "0":
        return dict(result=int(data["result"]))
    if queue.get("bad_order") or not data.get("completed", "").isdigit():
        return None
    done = int(data["completed"])
    if not pending["completed"] <= done < (1 << 64) - 1 or pending["index"]:
        return None

    # A failed submit can reuse its signal value. Check each whole batch
    # against the recorded sequence, never infer retirements from batch IDs.
    pos, last = pending["first"], pending["last"]
    sequence = pending["sequence"]
    entries, counts = queue["entries"], queue.get("counts", {})
    retire = queue.get("retire", {})
    first = None
    while pos <= last:
        count = counts.get(pos, 0)
        batch = entries[pos]["batch"]
        if not 0 < count <= last + 1 - pos:
            return None
        for i in range(count):
            entry = entries[pos + i]
            if (int(entry["index"]) != i or counts.get(pos + i) != count
                    or entry["batch"] != batch or retire.get(pos + i) != sequence):
                return None
        if sequence > done and first is None:
            first = dict(pos=pos, batch=batch, sequence=sequence)
        sequence += 1
        pos += count
    return dict(result=0, completed=done, first_remaining=first)


def resolve(lines, batch_order=False):
    reports, queues = read_reports(lines, batch_order)
    for number, report in sorted(reports.items()):
        if report["mode"] != "list":
            continue
        reason = "loss" if report["reason"] == "-4" else "timeout"
        base = dict(report=number, device=report["device"], reason=reason)
        stride = int(report.get("stride", 1))
        if stride > 1:
            base["checkpoint_stride"] = stride
        names = sorted(name for serial, name in queues if serial == number)
        if not names:
            yield dict(base, status="missing history")
        for name in names:
            queue = queues[number, name]
            entries = queue["entries"]
            first, count = queue.get("first"), queue.get("count")
            complete = first is not None and len(entries) == count and all(
                    first <= pos < first + count for pos in entries)
            context = dict(base, queue=name, window_complete=complete, evicted=first,
                           retained=len(entries), last_attempt=entries.get(max(entries, default=-1)))
            orders = recording_orders(queue) if batch_order and complete else {}
            if not queue["markers"]:
                pending = queue.get("pending")
                if reason == "timeout" and pending and complete:
                    start, end = pending["first"], pending["last"]
                    if (start in entries and start <= end == first + count - 1
                            and pending["sequence"] > pending["completed"]
                            and pending["index"] == int(entries[start]["index"])):
                        span = command_span(queue, start, end)
                        span.update(completed=pending["completed"], first_sequence=pending["sequence"],
                                    first_batch=entries[start]["batch"])
                        if pending["sequence"] != pending["completed"] + 1 or pending["index"]:
                            span["complete"] = False
                        if recheck := retirement_recheck(queue, pending):
                            span["recheck"] = recheck
                        context["timeout_span"] = span
                yield dict(context, status="CPU history only" if reason == "timeout" else "no marker")
            for data in queue["markers"]:
                marker = int(data["marker"], 0)
                recording = int(data["recording"], 0) if "recording" in data else marker & ~1
                matches = sorted(pos for pos, entry in entries.items()
                                 if marker and recording and entry["begin"] == recording)
                result = dict(context, stage=data["stage"], marker=hex(marker), candidates=len(matches))
                if "recording" in data:
                    ordinal = int(data["ordinal"])
                    if not recording or recording & 0xffffff or (marker & ~1) != recording + 2 * ordinal:
                        raise ValueError("Invalid command checkpoint encoding.")
                    result["operation"] = operation(data)
                    if not 1 <= ordinal <= 0x7fffff or any(ordinal > entries[pos].get("operations", 0) for pos in matches):
                        yield dict(result, status="inconsistent operation count")
                        continue
                    result["boundary"] = "end" if marker & 1 else "begin"
                near = queue.get("near", {}).get((data["stage"], marker), [])
                if near:
                    if any(op["recording"] != recording or not 1 <= op["ordinal"] < 0x7fffff
                           or any(op["ordinal"] > entries[pos].get("operations", 0) for pos in matches)
                           for op in near):
                        raise ValueError("Invalid neighbouring command.")
                    result["nearby"] = sorted(near, key=lambda op: op["ordinal"])
                if not matches:
                    yield dict(result, status="unresolved")
                    continue
                result.update(boundary="end" if marker & 1 else "begin",
                              earliest=entries[matches[0]], latest=entries[matches[-1]])
                if stride > 1 and ("operation" in result or not marker & 1):
                    # The stage last crossed this marker. Report the full next
                    # group, including any holes in the bounded CPU history.
                    start = result.get("operation", {}).get("ordinal", 0) + 1
                    limit = result["earliest"].get("operations")
                    if limit is not None and start <= limit:
                        last = min(start + stride - 1, limit)
                        covered = {op["ordinal"] for op in near if start <= op["ordinal"] <= last}
                        result["following_group"] = dict(first=start, last=last, retained=len(covered),
                                                         complete=len(covered) == last - start + 1)
                if len(matches) > 1:
                    yield dict(result, status="ambiguous replay")
                else:
                    pos = matches[0]
                    batch = entries[pos]["batch"]
                    if (reason == "loss" and complete and int(data["stage"], 0) == 0x2000
                            and ("spans" in queue or "bad_span" in queue)):
                        if span := pending_span(queue, pos, stride):
                            result["pending_span"] = span
                    if batch_order and batch in orders:
                        same = [b for b, ranks in orders.items() if ranks == orders[batch]]
                        i = same.index(batch)
                        result["batch_order"] = dict(ranks=orders[batch], matching_count=len(same),
                                                     previous=same[i - 1] if i else None,
                                                     following=same[i + 1] if i + 1 < len(same) else None)
                    yield dict(result, status="one retained match", previous=entries.get(pos - 1),
                               following=entries.get(pos + 1))


def commands(row):
    if "operation" in row:
        yield row["operation"]
    yield from row.get("nearby", [])
    for key in ("pending_span", "timeout_span"):
        for item in row.get(key, {}).get("lists", []):
            yield from item["commands"]


def shader_hash(code):
    value = 14695981039346656037
    for byte in code:
        value = ((value ^ byte) * 1099511628211) & 0xffffffffffffffff
    return value


def shader_hasher():
    # A timeout can reference thousands of distinct sizes across a cold
    # cache. The helper is an optional host build, independent of Wine.
    path = os.environ.get("XS_CHECKPOINT_HASH_LIB")
    if path and os.path.isabs(path):
        try:
            fn = ctypes.CDLL(path).xs_checkpoint_hash
            fn.argtypes = [ctypes.c_char_p, ctypes.c_size_t]
            fn.restype = ctypes.c_uint64
            probe = bytes(range(256))
            if fn(probe, len(probe)) == shader_hash(probe):
                return lambda code: fn(code, len(code))
        except (OSError, AttributeError):
            pass
    return shader_hash


def match_shaders(results, directory, corpus=None):
    """Keep all matching cache names, including aliases. A stage need not be cached."""
    wanted = collections.defaultdict(dict)
    for row in results:
        for op in commands(row):
            for key in ("shader", "ps"):
                if stage := op.get(key):
                    stage["matches"] = wanted[stage["size"]].setdefault(stage["fnv64"], [])
    if not wanted:
        return
    hash_code = shader_hasher()
    # Mirror capture-index.py. A module saved with this session supersedes
    # the ordinary disk entry for the same key, even if its bytes differ.
    captures = {}
    if corpus:
        for path in corpus.glob("probe-*.spv"):
            if re.fullmatch(r"probe-[0-9a-f]{32}\.spv", path.name) and path.is_file():
                captures[path.name[6:]] = path
    paths = {p.name: p for p in directory.glob("*.spv") if p.parent != corpus
             or not p.name.startswith("probe-")} if directory else {}
    paths.update(captures)
    for name, path in sorted(paths.items()):
        if path.stat().st_size not in wanted:
            continue
        code = path.read_bytes()
        value = hash_code(code)
        matches = wanted.get(len(code), {}).get(f"{value:016x}")
        if matches is not None:
            match = dict(name=name, sha256=hashlib.sha256(code).hexdigest())
            if name in captures:
                match["captured"] = path.name
            matches.append(match)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("log")
    parser.add_argument("--batch-order", action="store_true",
                        help="Show relative recording IDs and matching batches in this queue window.")
    parser.add_argument("--shader-dir", type=Path, help="Look up stage fingerprints in this run's SPIR-V cache.")
    args = parser.parse_args()
    with open(args.log, errors="replace") as stream:
        results = list(resolve(stream, args.batch_order))
    if not results:
        parser.error("No list reports. Use VKD3D_QUEUE_CHECKPOINTS=1 or 2 without XS_CHECKPOINTS.")
    if args.shader_dir:
        if not args.shader_dir.is_dir():
            parser.error("Shader directory does not exist.")
        match_shaders(results, args.shader_dir)
    for result in results:
        print(json.dumps(result))

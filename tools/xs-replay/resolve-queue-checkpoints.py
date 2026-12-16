#!/usr/bin/env python3
"""Join NV recording and command boundaries with physical queue attempts from one process."""
import argparse
import collections
import hashlib
import json
from pathlib import Path
import re

EVENT = re.compile(r"\b(QUEUE_REPORT|QUEUE_WINDOW|QUEUE_HISTORY|CHECKPOINT_NEAR|CHECKPOINT) (.*)")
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
        elif kind == "CHECKPOINT_NEAR":
            key = data["stage"], int(data["marker"], 0)
            queue.setdefault("near", {}).setdefault(key, []).append(operation(data))
        elif kind == "CHECKPOINT":
            queue["markers"].append(data)
        else:
            pos = int(data["pos"])
            if batch_order:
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
        for key, size in (("shader", "bytes"), ("ps", "ps_bytes")):
            if int(data[size]):
                work[key] = dict(fnv64=data[key], size=int(data[size]))
    return work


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
                    if batch_order and batch in orders:
                        same = [b for b, ranks in orders.items() if ranks == orders[batch]]
                        i = same.index(batch)
                        result["batch_order"] = dict(ranks=orders[batch], matching_count=len(same),
                                                     previous=same[i - 1] if i else None,
                                                     following=same[i + 1] if i + 1 < len(same) else None)
                    yield dict(result, status="one retained match", previous=entries.get(pos - 1),
                               following=entries.get(pos + 1))


def match_shaders(results, directory):
    """Keep all matching cache names, including aliases. A stage need not be cached."""
    wanted = collections.defaultdict(list)
    for row in results:
        for op in [row.get("operation", {})] + row.get("nearby", []):
            for key in ("shader", "ps"):
                if stage := op.get(key):
                    stage["matches"] = []
                    wanted[stage["size"]].append(stage)
    if not wanted:
        return
    for path in sorted(directory.glob("*.spv")):
        if path.stat().st_size not in wanted:
            continue
        code = path.read_bytes()
        value = 14695981039346656037
        for byte in code:
            value = ((value ^ byte) * 1099511628211) & 0xffffffffffffffff
        for stage in wanted.get(len(code), []):
            if stage["fnv64"] == f"{value:016x}":
                stage["matches"].append(dict(name=path.name, sha256=hashlib.sha256(code).hexdigest()))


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

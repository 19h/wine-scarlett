#!/usr/bin/env python3
"""Index completed on-demand XS captures without opening the GPU."""
import argparse
import json
from pathlib import Path
import re
import shutil
import struct
import tempfile
import time

from PIL import Image


def preview(path):
    match = re.fullmatch(r"rt_(\d+)_\d+_P_(\d+)x(\d+)_f(\d+)_p(\d+)_s[\da-f]+\.raw", path.name)
    if not match:
        return None
    frame, width, height, fmt, pitch = map(int, match.groups())
    layout = {28: "RGBA", 29: "RGBA", 87: "BGRA", 91: "BGRA"}.get(fmt)
    if not layout or pitch < width * 4 or path.stat().st_size != pitch * height:
        return None
    image = Image.frombytes("RGBA", (width, height), path.read_bytes(), "raw", layout, pitch, 1)
    output = path.parent / f"frame-{frame}.png"
    image.convert("RGB").save(output, compress_level=1)
    return output.name


def cache_module(root, cache, key):
    if not re.fullmatch("[0-9a-f]{32}", key):
        raise ValueError("Invalid shader cache key")
    probe = root / "corpus" / f"probe-{key}.spv"
    if probe.is_file():
        return "corpus/" + probe.name
    target = root / "spv" / (key + ".spv")
    if not target.is_file():
        source = cache / target.name
        temp = None
        try:
            with source.open("rb") as src, tempfile.NamedTemporaryFile(
                    dir=target.parent, delete=False) as out:
                temp = Path(out.name)
                shutil.copyfileobj(src, out)
            temp.replace(target)
        except FileNotFoundError:
            return None  # A live cache entry can retire while being collected.
        finally:
            if temp is not None:
                temp.unlink(missing_ok=True)
    return f"spv/{target.name}"


def repair_modules(root, cache):
    """Recover missing SPIR-V links without re-reading a changed log or corpus."""
    (root / "spv").mkdir(exist_ok=True)
    for path in sorted(root.glob("frame-*.json")):
        report = json.loads(path.read_text())
        recovered = 0
        for row in report["shader_candidates"]:
            name = cache_module(root, cache, row["key"])
            if name and row.get("spv") != name:
                row["spv"] = name
                recovered += 1
        if recovered:
            with tempfile.NamedTemporaryFile(mode="w", dir=root, delete=False) as out:
                json.dump(report, out, indent=2)
            Path(out.name).replace(path)
        print(f"{path.name} recovered {recovered} shader links")


def shaders(root, tags, bindings, cache):
    corpus = root / "corpus"
    manifest = corpus / "manifest.jsonl"
    modules = root / "spv"
    modules.mkdir(exist_ok=True)
    if not manifest.exists():
        return []
    rows = []
    bound = {value for binding in bindings for stage, value in binding.items() if stage not in ("rs", "id")}
    with manifest.open() as stream:
        for line in stream:
            if not line.endswith("\n"):
                break
            row = json.loads(line)
            if not re.fullmatch("[0-9a-f]{64}", row["sha256"]) or not re.fullmatch("[0-9a-f]{32}", row["key"]):
                raise ValueError("Invalid shader manifest key")
            blob = corpus / "blobs" / (row["sha256"] + ".bin")
            if not blob.exists():
                continue
            with blob.open("rb") as source:
                tag = source.read(8)[4:8].hex()
            if tag not in tags and row["sha256"] not in bound:
                continue
            rows.append(dict(row, tag=tag, spv=cache_module(root, cache, row["key"])))
    return rows


def passes(root, lines, wait=False):
    events = {}
    pending = {}
    for line in lines:
        match = re.search(r"CAPTURE_(PASS|COPY|INCOMPLETE|UNBOUND) (.*)", line)
        if not match:
            continue
        fields = dict(re.findall(r"(\w+)=([^\s]+)", match[2]))
        if not fields.get("event", "").isdigit():
            continue
        event = int(fields["event"])
        if match[1] == "PASS":
            events[event] = dict(event=event, frame=int(fields["f"]), id=int(fields["id"]),
                                 op=fields["op"], shaders=fields["sh"].split("/"),
                                 arguments=list(map(int, fields["xyz"].split(","))),
                                 user_data=fields["ud"], copies=[], incomplete=[], unbound=[])
        elif event in events:
            if match[1] == "INCOMPLETE":
                events[event]["incomplete"].append(match[2])
            elif match[1] == "UNBOUND":
                events[event]["unbound"].append(dict(role=fields["role"], table=int(fields["table"]),
                                                     slot=int(fields["slot"]), kind=int(fields["kind"])))
            elif (re.fullmatch(r"[a-z]+", fields["role"]) and fields["table"].isdigit()
                  and fields["slot"].isdigit()):
                path = root / "pass-{}-{}-{}-{}.bin".format(
                    event, fields["role"], fields["table"], fields["slot"])
                pending[path] = event, fields
    # A pass may be published after the second present. Never block the
    # launcher or silently declare partial readbacks complete.
    deadline = time.monotonic() + (3 if wait else 0)
    while pending:
        for path, (event, fields) in list(pending.items()):
            try:
                size = int(fields["size"])
                with path.open("rb") as stream:
                    line = stream.readline(1024)
                    meta = json.loads(line)
                    if fields["role"] == "args" and 0 < size <= 32 and size % 4 == 0:
                        payload = stream.read(size)
                        if len(payload) != size:
                            raise ValueError()
                        meta["words"] = list(struct.unpack(f"<{size // 4}I", payload))
                if (meta["version"] != 1 or meta["event"] != event or meta["role"] != fields["role"]
                        or meta["table"] != int(fields["table"]) or meta["slot"] != int(fields["slot"])
                        or meta["size"] != size or not line.endswith(b"\n")
                        or path.stat().st_size != len(line) + meta["size"]):
                    raise ValueError()
            except FileNotFoundError:
                continue
            except (ValueError, KeyError, TypeError, OSError):
                events[event]["incomplete"].append("Invalid " + path.name)
            else:
                events[event]["copies"].append(dict(meta, file=path.name))
            del pending[path]
        if not pending or time.monotonic() >= deadline:
            break
        time.sleep(0.1)
    for path, (event, _) in pending.items():
        events[event]["incomplete"].append("Missing " + path.name)
    return list(events.values())


def save(root, first, lines, scenes, cache):
    stem = f"frame-{first}"
    (root / f"{stem}.log").write_text("".join(lines))
    tags = {tag for line in lines for pair in re.findall(r"sh=([0-9a-f]{8})/([0-9a-f]{8})", line)
            for tag in pair if tag != "00000000"}
    images = []
    for frame in (first, first + 1):
        for path in root.glob(f"rt_{frame:05d}_*_P_*.raw"):
            if name := preview(path):
                images.append(name)
    captures = list(root.glob(f"{stem}_*.rdc"))
    complete = any(f"REPLAY_CAPTURE f={first} end fence=1 ok=1" in line for line in lines)
    rdc = None
    if complete and len(captures) == 1 and captures[0].stat().st_size:
        rdc = captures[0].name
        scenes[stem] = dict(implementation="wine", rdc=[rdc], presents=1, xs_present=first)
        temp = root / "scene.tmp"
        temp.write_text(json.dumps(dict(version=1, captures=scenes), indent=2))
        temp.replace(root / "scene.json")
    ids = {int(match[1]) for line in lines if "CAPTURE_PSO" in line
           and (match := re.search(r" id=(\d+)", line))}
    inputs = root / "corpus" / "bindings.jsonl"
    bindings = []
    if inputs.exists():
        with inputs.open() as stream:
            for line in stream:
                if line.endswith("\n") and (row := json.loads(line))["id"] in ids:
                    bindings.append(row)
    rows = shaders(root, tags, bindings, cache)
    dropped = sorted(set(line.split("CAPTURE_DROP ", 1)[1].strip()
                         for line in lines if "CAPTURE_DROP " in line))
    snapshots = passes(root, lines, wait=not (root / "finished").exists())
    report = dict(frame=first, images=images, rdc=rdc, shader_candidates=rows, passes=snapshots,
                  bindings=bindings, skipped=dropped,
                  unmatched_tags=sorted(tags - {row["tag"] for row in rows}))
    temp = root / f"{stem}.json.tmp"
    temp.write_text(json.dumps(report, indent=2))
    temp.replace(root / f"{stem}.json")
    copied = sum(len(p["copies"]) for p in snapshots)
    missed = sum(len(p["incomplete"]) for p in snapshots)
    mode = (root / "mode").read_text().strip() if (root / "mode").is_file() else ""
    if snapshots:
        summary = f"{len(snapshots)} native passes, {copied} readbacks, {missed} incomplete"
    elif mode == "water":
        summary = "no selected water passes observed"
    elif mode == "replay":
        summary = rdc or "no confirmed RenderDoc capture"
    else:
        summary = rdc or "frames and shaders"
    print(f"F7 {root}/{stem}.json — {len(images)} previews, {len(rows)} shader candidates, "
          f"{summary}", flush=True)


def index(root, parent, cache=None):
    cache = cache or root.parent.parent / "sc"
    scenes = {}
    writing = {}
    first = None
    lines = []
    pending = ""
    with (root / "title.log").open(errors="replace") as stream:
        while True:
            line = stream.readline()
            if not line:
                if parent and (Path("/proc") / str(parent)).exists() and not (root / "finished").exists():
                    time.sleep(0.5)
                    continue
                break
            if not line.endswith("\n"):
                pending += line
                continue
            line = pending + line
            pending = ""
            # The worker writes each pair in order. A later request can
            # already be recording when the older files reach disk.
            if writing and "DUMP_" in line and (match := re.search(r"\bDUMP_(FILE|TARGETS) f=(\d+)\b", line)):
                frame = int(match[2])
                owner = frame if frame in writing else frame - 1
                if owner in writing:
                    writing[owner].append(line)
                    if frame == owner + 1 and match[1] == "TARGETS":
                        save(root, owner, writing.pop(owner), scenes, cache)
                    continue
            if "DUMP_TRIGGER at frame " in line and (match := re.search(r"DUMP_TRIGGER at frame (\d+)", line)):
                if first is not None:
                    save(root, first, lines, scenes, cache)
                first, lines = int(match[1]), []
            if first is None:
                continue
            if any(key in line for key in ("CAPTURE", "DUMP_", "FRAME_T ", "err:", "PSO_", "HELD_TOO_LONG")):
                lines.append(line)
            if line.rstrip().endswith(f"DUMP_QUEUED f={first + 1}"):
                writing[first] = lines
                first, lines = None, []
            elif f"DUMP_TARGETS f={first + 1}:" in line:
                save(root, first, lines, scenes, cache)
                first, lines = None, []
        for owner, group in writing.items():
            save(root, owner, group, scenes, cache)
        if first is not None:
            save(root, first, lines, scenes, cache)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("session", type=Path)
    parser.add_argument("--shader-dir", type=Path, help="Shader cache used by the captured process")
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--follow", type=int, metavar="LAUNCHER_PID")
    mode.add_argument("--repair-spv", action="store_true", help="Backfill a finished session's modules")
    args = parser.parse_args()
    if args.repair_spv:
        if not args.shader_dir or not args.shader_dir.is_dir() or not (args.session / "finished").is_file():
            parser.error("Repair requires --shader-dir and a finished session")
        repair_modules(args.session.resolve(), args.shader_dir)
    else:
        index(args.session.resolve(), args.follow, args.shader_dir)

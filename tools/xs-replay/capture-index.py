#!/usr/bin/env python3
"""Index completed on-demand XS captures without opening the GPU."""
import argparse
import json
from pathlib import Path
import re
import shutil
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


def shaders(root, tags, bindings):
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
            name = row["key"] + ".spv"
            cached = root.parent.parent / "sc" / name
            target = modules / name
            if cached.exists() and not target.exists():
                try:
                    shutil.copyfile(cached, target.with_suffix(".tmp"))
                    target.with_suffix(".tmp").replace(target)
                except FileNotFoundError:
                    pass  # The live cache can retire a module during collection.
            rows.append(dict(row, tag=tag, spv=f"spv/{name}" if target.exists() else None))
    return rows


def save(root, first, lines, scenes):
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
    rows = shaders(root, tags, bindings)
    dropped = sorted(set(line.split("CAPTURE_DROP ", 1)[1].strip()
                         for line in lines if "CAPTURE_DROP " in line))
    report = dict(frame=first, images=images, rdc=rdc, shader_candidates=rows,
                  bindings=bindings, skipped=dropped,
                  unmatched_tags=sorted(tags - {row["tag"] for row in rows}))
    (root / f"{stem}.json").write_text(json.dumps(report, indent=2))
    print(f"F7 {root}/{stem}.json — {len(images)} previews, {len(rows)} shader candidates, "
          f"{rdc or 'no confirmed GPU capture'}", flush=True)


def index(root, parent):
    scenes = {}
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
            if "DUMP_TRIGGER at frame " in line and (match := re.search(r"DUMP_TRIGGER at frame (\d+)", line)):
                if first is not None:
                    save(root, first, lines, scenes)
                first, lines = int(match[1]), []
            if first is None:
                continue
            if any(key in line for key in ("CAPTURE", "DUMP_", "FRAME_T ", "err:", "PSO_", "HELD_TOO_LONG")):
                lines.append(line)
            if f"DUMP_TARGETS f={first + 1}:" in line:
                save(root, first, lines, scenes)
                first, lines = None, []
        if first is not None:
            save(root, first, lines, scenes)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("session", type=Path)
    parser.add_argument("--follow", type=int, metavar="LAUNCHER_PID")
    args = parser.parse_args()
    index(args.session.resolve(), args.follow)

#!/usr/bin/env python3
"""Replay a saved Scarlett scene on the host Vulkan device."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys

from map_modules import copy_inputs


def sha256(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def from_scene(root, name):
    path = (root / name).resolve()
    if not path.is_relative_to(root):
        raise ValueError(f"Path leaves the scene directory: {name}")
    return path


def run(command, log, timeout, env=None):
    print(f"Running {Path(command[0]).name}, log at {log}", flush=True)
    with log.open("wb") as stream:
        subprocess.run(command, env=env, stdout=stream, stderr=subprocess.STDOUT,
                       timeout=timeout, check=True)


def windows(path):
    return "Z:" + str(path).replace("/", "\\")


def offline_environment():
    return {name: value for name, value in os.environ.items()
            if name not in {"DISPLAY", "VK_INSTANCE_LAYERS", "VK_LAYER_PATH"}
            and not name.startswith(("GFXRECON_", "XS_"))}


def image_pixels(path, timeout):
    # PPM includes the dimensions and decodes images from either screenshot writer.
    return subprocess.check_output(["magick", path, "-alpha", "off", "-depth", "8", "ppm:-"], timeout=timeout)


def translate(build, compiler, prefix, corpus, keys, out, timeout):
    if not (prefix / "system.reg").is_file():
        raise ValueError("An initialized offline Wine prefix is required")
    env = offline_environment()
    env.update(WINEPREFIX=str(prefix), WINEDEBUG="-all")
    target = out / "translation"
    inputs = out / "compiler-input"
    with (corpus / "manifest.jsonl").open() as manifest:
        rows = [json.loads(line) for line in manifest]
    copy_inputs(corpus, inputs, [row for row in rows if row["key"] in keys])
    run([build / "wine", compiler, windows(inputs), windows(target)],
        out / "translate.log", timeout, env)
    rows = (json.loads(line) for line in (target / "report.jsonl").read_text().splitlines())
    result = {row["key"]: row for row in rows if row["status"] == "ok" and row["rs_hash_ok"] != 0}
    if not result:
        raise ValueError("The offline translator produced no usable shader modules")
    return target / "spv", result


def replace_modules(scene, config, args, output):
    if not args.shaderc or not args.prefix:
        raise ValueError("--wine-build requires --shaderc and --prefix")
    modules = config.get("modules", {})
    requested = set(args.shader)
    unknown = requested - modules.keys()
    if unknown:
        raise ValueError("Unknown module handles: " + ", ".join(sorted(unknown)))
    selected = {handle: record for handle, record in modules.items() if not requested or handle in requested}
    if not selected:
        raise ValueError("The scene has no mapped Wine shaders")
    keys = {record["key"] for record in selected.values()}
    spirv, report = translate(args.wine_build.resolve(), args.shaderc.resolve(), args.prefix.resolve(),
                              from_scene(scene, config["corpus"]), keys, output, args.timeout)
    replacements = output / "replacements"
    replacements.mkdir()
    for handle, record in selected.items():
        key = record["key"]
        if not re.fullmatch(r"sh[0-9]+", handle) or not re.fullmatch(r"[0-9a-f]{32}", key):
            raise ValueError(f"Invalid shader mapping for {handle}")
        if key not in report:
            raise ValueError(f"Translation missing for {handle} ({key})")
        original = from_scene(scene, record["original"])
        candidate = spirv / (key + ".spv")
        if sha256(original) != record["sha256"]:
            raise ValueError(f"Original host module hash changed for {handle}")
        if sha256(candidate) == record["sha256"]:
            continue
        run(["spirv-val", "--target-env", "vulkan1.3", candidate], output / (handle + ".val.log"), args.timeout)
        run([sys.executable, Path(__file__).with_name("spirv_interface.py"), original, candidate],
            output / (handle + ".abi.log"), args.timeout)
        shutil.copyfile(candidate, replacements / handle)
    return replacements


def replay(args):
    scene = args.scene.resolve()
    manifest = json.loads((scene / "scene.json").read_text())
    if manifest["version"] != 1:
        raise ValueError("Unsupported scene manifest version")
    config = manifest["captures"][args.baseline]
    capture = from_scene(scene, config["trace"])
    if args.wine_build and args.baseline != "wine":
        raise ValueError("Wine modules can only replace modules from a Wine capture")
    live = [from_scene(scene, filename) for filename in config.get("live", [])]
    if "live" in config and len(live) != config["presents"]:
        raise ValueError("The live screenshot count differs from the capture's present count")
    output = args.output.resolve()
    output.mkdir(parents=True)
    command = [args.replayer, "--swapchain", "offscreen"]
    if config["presents"]:
        command.extend(("--screenshots", config["frames"], "--screenshot-format", "png", "--screenshot-dir", output))
    if args.wine_build:
        command.extend(("--replace-shaders", replace_modules(scene, config, args, output)))
    if "resources" in config:
        command.extend(("--dump-resources", from_scene(scene, config["resources"]),
                        "--dump-resources-dir", output))
    command.append(capture)
    run(command, output / "replay.log", args.timeout, offline_environment())
    images = sorted(output.glob("screenshot_frame_*.png"), key=lambda path: int(path.stem.rsplit("_", 1)[1]))
    if len(images) != config["presents"]:
        raise ValueError(f"Expected {config['presents']} presented frames, found {len(images)}")
    results = [{"file": image.name, "sha256": sha256(image)} for image in images]
    for result, image, original in zip(results, images, live):
        result["matches_live"] = image_pixels(image, args.timeout) == image_pixels(original, args.timeout)
    (output / "presents.json").write_text(json.dumps(results, indent=2) + "\n")
    if not args.wine_build and not all(row.get("matches_live", True) for row in results):
        raise ValueError(f"Baseline differs from live presentation. See {output / 'presents.json'}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("scene", type=Path, help="directory containing scene.json")
    parser.add_argument("--baseline", choices=("wine", "victory"), default="wine")
    parser.add_argument("--replayer", default="gfxrecon-replay")
    parser.add_argument("--output", type=Path, required=True, help="new output directory")
    parser.add_argument("--timeout", type=int, default=600, help="seconds per tool invocation")
    parser.add_argument("--wine-build", type=Path)
    parser.add_argument("--shaderc", type=Path)
    parser.add_argument("--prefix", type=Path, help="dedicated offline compiler prefix")
    parser.add_argument("--shader", action="append", default=[], help="restrict replacement to one or more sh IDs")
    args = parser.parse_args()
    if args.shader and not args.wine_build:
        parser.error("--shader requires --wine-build")
    try:
        replay(args)
    except (OSError, ValueError, KeyError, subprocess.SubprocessError) as exc:
        sys.exit(f"Replay failed: {exc}")


if __name__ == "__main__":
    main()

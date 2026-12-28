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
            if name not in {"DISPLAY", "VK_INSTANCE_LAYERS", "VK_LAYER_PATH", "VK_ADD_IMPLICIT_LAYER_PATH"}
            and not name.startswith(("GFXRECON_", "XS_"))}


def image_pixels(path, timeout):
    # PPM includes the dimensions and decodes images from either screenshot writer.
    return subprocess.check_output(["magick", path, "-alpha", "off", "-depth", "8", "ppm:-"], timeout=timeout)


def save_opaque_present(path, timeout):
    opaque = path.with_suffix(".rgb.png")
    subprocess.run(["magick", path, "-alpha", "off", "-define", "png:color-type=2", opaque],
                   check=True, timeout=timeout)
    opaque.replace(path)


def image_dimensions(path, timeout):
    size = subprocess.check_output(["magick", "identify", "-ping", "-format", "%w %h", path],
                                   timeout=timeout)
    width, height = (int(value) for value in size.split())
    if width <= 0 or height <= 0:
        raise ValueError(f"Invalid image dimensions: {path}")
    return width, height


def compare_presentations(image, other, timeout):
    if image_dimensions(image, timeout) != image_dimensions(other, timeout):
        return None
    result = subprocess.check_output([
        "magick", image, other, "-alpha", "off", "-compose", "difference", "-composite",
        "-precision", "12", "-format", "%[fx:mean*255] %[fx:maxima*255]\n", "-write", "info:",
        "-separate", "-evaluate-sequence", "max", "-threshold", "0",
        "-format", "%[fx:round(mean*w*h)]", "info:"
    ], timeout=timeout)
    mean, maximum, changed = result.split()
    return {"mean_rgb_difference": float(mean), "max_rgb_difference": round(float(maximum)),
            "changed_pixels": int(changed)}


def compare_thumbnail(image, thumbnail, timeout):
    width, height = image_dimensions(image, timeout)
    thumb_width, thumb_height = image_dimensions(thumbnail, timeout)
    if (thumb_width > width or thumb_height > height
            or abs(width * thumb_height - height * thumb_width) > max(width, height)):
        raise ValueError(f"Live thumbnail dimensions are incompatible with {image}: {thumbnail}")
    difference = subprocess.check_output([
        "magick", image, "-alpha", "off", "-colorspace", "sRGB",
        "-filter", "Box", "-resize", f"{thumb_width}x{thumb_height}!",
        "(", thumbnail, "-alpha", "off", "-colorspace", "sRGB", ")",
        "-compose", "difference", "-composite", "-format", "%[fx:mean*255]", "info:"
    ], timeout=timeout)
    return float(difference)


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


def validate_spirv_map(path, output, timeout):
    originals = set()
    for index, line in enumerate(path.read_text().splitlines(), 1):
        fields = line.split("\t")
        if len(fields) != 2 or not all(Path(field).is_absolute() for field in fields):
            raise ValueError(f"Shader map line {index} needs two absolute SPIR-V paths")
        digest = sha256(Path(fields[0]))
        if digest in originals:
            raise ValueError(f"Duplicate original SPIR-V on shader map line {index}")
        originals.add(digest)
        stem = f"replacement-{index}"
        run(["spirv-val", "--target-env", "vulkan1.3", fields[1]], output / (stem + ".val.log"), timeout)
        run([sys.executable, Path(__file__).with_name("spirv_interface.py"), *fields],
            output / (stem + ".abi.log"), timeout)
    if not originals:
        raise ValueError("The SPIR-V map is empty")


def replay_renderdoc(scene, config, args):
    if args.wine_build:
        raise ValueError("Use --spirv-replacement with the captured and rebuilt modules for RenderDoc")
    if (args.spirv_replacement or args.spirv_replacement_map) and config.get("implementation", args.baseline) != "wine":
        raise ValueError("Wine modules can only replace modules from a Wine capture")
    filenames = config["rdc"]
    if not isinstance(filenames, list) or len(filenames) not in (1, 2):
        raise ValueError("The RenderDoc scene needs one capture file or two consecutive capture files")
    if config["presents"] != len(filenames):
        raise ValueError("The RenderDoc capture count must match presents")
    captures = [from_scene(scene, filename) for filename in filenames]
    live = [from_scene(scene, filename) for filename in config.get("live", [])]
    if "live" in config and len(live) != len(captures):
        raise ValueError("The live screenshot count differs from the capture's present count")
    thumbnails = [from_scene(scene, filename) for filename in config.get("live_thumbnails", [])]
    if "live_thumbnails" in config and len(thumbnails) != len(captures):
        raise ValueError("The live thumbnail count differs from the capture's present count")
    thumbnail_limit = config.get("thumbnail_mean_rgb_limit", 5)
    if thumbnails and (type(thumbnail_limit) not in (int, float) or not 0 <= thumbnail_limit <= 255):
        raise ValueError("The thumbnail mean RGB limit must be between 0 and 255")
    sampler_repairs = config.get("legacy_inline_sampler_sets", [None] * len(captures))
    if not isinstance(sampler_repairs, list) or len(sampler_repairs) != len(captures):
        raise ValueError("The inline sampler repair list must have one entry per capture")
    for repair in sampler_repairs:
        if repair is None:
            continue
        if (not isinstance(repair, dict) or set(repair) != {"layout", "set"}
                or any(type(value) is not int or not 0 < value < 2**64 for value in repair.values())):
            raise ValueError("An inline sampler repair needs positive Vulkan layout and set resource IDs")
    output = args.output.resolve()
    output.mkdir(parents=True)
    env = offline_environment()
    env.pop("WAYLAND_DISPLAY", None)
    replacements = [path.resolve() for path in args.spirv_replacement or []]
    shader_map = args.spirv_replacement_map.resolve() if args.spirv_replacement_map else None
    if shader_map:
        validate_spirv_map(shader_map, output, args.timeout)
    if replacements:
        run(["spirv-val", "--target-env", "vulkan1.3", replacements[1]], output / "replacement.val.log",
            args.timeout)
        run([sys.executable, Path(__file__).with_name("spirv_interface.py"), *replacements],
            output / "replacement.abi.log", args.timeout)

    def present(capture, stem, repair, comparison=()):
        image = output / (stem + ".png")
        log = output / (stem + ".log")
        changed = None
        command = [args.replayer, capture, image]
        if comparison:
            changed = output / (stem + "-replacement.png")
            mode, *inputs = comparison
            command = [args.replayer, capture, mode, image, *inputs, changed]
        capture_env = env.copy()
        if repair:
            capture_env["RDOC_XS_REPLAY_INLINE_SAMPLERS"] = f"{repair['layout']}:{repair['set']}"
        run(command, log, args.timeout, capture_env)
        transcript = log.read_text(errors="replace")
        frames = re.findall(r"^Saved frame (\d+) presentation at event \d+$", transcript, re.MULTILINE)
        expected = 2 if changed else 1
        if len(frames) != expected or len(set(frames)) != 1:
            raise ValueError(f"Could not identify the original frame number in {log}")
        frame = int(frames[0])
        # Explicit StartFrameCapture / EndFrameCapture returns UINT32_MAX.
        # Only a single, indexed XS capture has a separate PresentX counter.
        if frame == 0xffffffff and len(captures) == 1 and "xs_present" in config:
            frame = config["xs_present"]
        if type(frame) is not int or frame <= 0 or frame == 0xffffffff:
            raise ValueError(f"Could not identify the original frame number in {log}")
        save_opaque_present(image, args.timeout)
        if changed:
            save_opaque_present(changed, args.timeout)
        matches = re.search(r"^Replaced (\d+) matching shader resources during capture load$",
                            transcript, re.MULTILINE)
        return frame, image, changed, int(matches[1]) if matches else None

    comparison = ()
    if shader_map:
        comparison = ("--compare-map", shader_map)
    elif replacements:
        comparison = ("--compare", *replacements)
    results = []
    for index, capture in enumerate(captures):
        stem = f"present-{index + 1}"
        repair = sampler_repairs[index]
        frame, image, changed, shader_count = present(capture, stem, repair, comparison)
        if results and frame != results[-1]["frame"] + 1:
            raise ValueError(f"The captures have original frame numbers {results[-1]['frame']} and {frame}")
        row = {"frame": frame, "file": image.name, "sha256": sha256(image), "repeats": []}
        if "xs_present" in config:
            row["xs_present"] = config["xs_present"]
        if repair:
            row["legacy_inline_sampler_set"] = repair
        if live:
            row["matches_live"] = image_pixels(image, args.timeout) == image_pixels(live[index], args.timeout)
        if thumbnails:
            difference = compare_thumbnail(image, thumbnails[index], args.timeout)
            row["live_thumbnail"] = {"mean_rgb_difference": difference, "limit": thumbnail_limit,
                                     "matches": difference <= thumbnail_limit}
        for repeat in range(2, args.repeat + 1):
            repeated_frame, repeated, _, _ = present(capture, f"{stem}-run-{repeat}", repair)
            digest = sha256(repeated)
            difference = ({"mean_rgb_difference": 0.0, "max_rgb_difference": 0, "changed_pixels": 0}
                          if digest == row["sha256"] else compare_presentations(image, repeated, args.timeout))
            matches = repeated_frame == frame and difference is not None and not difference["changed_pixels"]
            row["repeats"].append({"file": repeated.name, "sha256": digest, "matches_baseline": matches,
                                   "pixel_difference": difference})
        if changed:
            difference = compare_presentations(image, changed, args.timeout)
            changed_pixels = difference is None or bool(difference["changed_pixels"])
            row["replacement"] = {"file": changed.name, "sha256": sha256(changed),
                                  "changes_pixels": changed_pixels, "pixel_difference": difference}
            if shader_count is not None:
                row["replacement"]["matching_shader_resources"] = shader_count
        results.append(row)

    report = output / "presents.json"
    report.write_text(json.dumps(results, indent=2) + "\n")
    if any(not row.get("matches_live", True)
           or not row.get("live_thumbnail", {}).get("matches", True)
           or any(not repeat["matches_baseline"] for repeat in row["repeats"]) for row in results):
        raise ValueError(f"Baseline differs from another replay or the corresponding live image. See {report}")


def replay(args):
    scene = args.scene.resolve()
    manifest = json.loads((scene / "scene.json").read_text())
    if manifest["version"] != 1:
        raise ValueError("Unsupported scene manifest version")
    if args.baseline not in manifest["captures"]:
        raise ValueError(f"Unknown capture {args.baseline!r}. Available captures: "
                         + ", ".join(manifest["captures"]))
    config = manifest["captures"][args.baseline]
    if "rdc" in config:
        return replay_renderdoc(scene, config, args)
    if args.spirv_replacement or args.spirv_replacement_map or args.repeat != 1:
        raise ValueError("SPIR-V replacement and --repeat require a RenderDoc capture")
    capture = from_scene(scene, config["trace"])
    if args.wine_build and config.get("implementation", args.baseline) != "wine":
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
    parser.add_argument("--baseline", default="wine", help="capture name in scene.json")
    parser.add_argument("--replayer", default="gfxrecon-replay")
    parser.add_argument("--output", type=Path, required=True, help="new output directory")
    parser.add_argument("--timeout", type=int, default=600, help="seconds per tool invocation")
    parser.add_argument("--wine-build", type=Path)
    parser.add_argument("--shaderc", type=Path)
    parser.add_argument("--prefix", type=Path, help="dedicated offline compiler prefix")
    parser.add_argument("--shader", action="append", default=[], help="restrict replacement to one or more sh IDs")
    parser.add_argument("--repeat", type=int, default=1, help="number of baseline replays per RenderDoc frame")
    replacement = parser.add_mutually_exclusive_group()
    replacement.add_argument("--spirv-replacement", type=Path, nargs=2, metavar=("ORIGINAL", "REPLACEMENT"),
                             help="replace exact captured SPIR-V in a Wine RenderDoc capture")
    replacement.add_argument("--spirv-replacement-map", type=Path, metavar="PATH",
                             help="replace multiple exact SPIR-V modules from a tab-separated map")
    args = parser.parse_args()
    if args.shader and not args.wine_build:
        parser.error("--shader requires --wine-build")
    if args.repeat < 1:
        parser.error("--repeat must be positive")
    try:
        replay(args)
    except (OSError, ValueError, KeyError, subprocess.SubprocessError) as exc:
        sys.exit(f"Replay failed: {exc}")


if __name__ == "__main__":
    main()

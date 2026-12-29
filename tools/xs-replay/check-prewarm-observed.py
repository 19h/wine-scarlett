#!/usr/bin/env python3
"""Exercise phase selection and root identity without compiling shaders."""
import hashlib
import json
import os
from pathlib import Path
import runpy
import struct
import tempfile
from unittest.mock import patch

tool = runpy.run_path(str(Path(__file__).with_name("prewarm-observed.py")))
read_capture = tool["read_capture"]
mesh_batches = tool["mesh_batches"]


def blob(directory, data):
    digest = hashlib.sha256(data).hexdigest()
    (directory / (digest + ".bin")).write_bytes(data)
    return digest


with tempfile.TemporaryDirectory() as tmp:
    corpus = Path(tmp)
    for name in ("blobs", "state", "rs"):
        (corpus / name).mkdir()
    first, second = "1" * 16, "2" * 16
    for root in (first, second):
        (corpus / "rs" / (root + ".bin")).write_bytes(root.encode())
    mesh = dict(kind="mesh", ms=blob(corpus / "blobs", b"mesh-body"), ps="",
                state=blob(corpus / "state", b"state"), rs=first,
                has_root=True, replay=True, input_elems=0, world=2, frame=47)
    compute = dict(kind="cs", cs=blob(corpus / "blobs", b"compute-body"),
                   rs=second, has_root=True, replay=True, flags=0, node_mask=1)
    manifest = corpus / "used-pso.jsonl"
    rows = [dict(compute, world=0), dict(mesh, world=1), mesh, mesh,
            dict(mesh, rs=second), dict(mesh, rs=second, ps=blob(corpus / "blobs", b"ps-body"))]
    manifest.write_text("".join(json.dumps(row) + "\n" for row in rows))
    cs, jobs, skipped = read_capture(corpus, set(), True)
    assert not cs and not skipped and len(jobs) == 3
    assert len(read_capture(corpus, set())[0]) == 1
    batches = list(mesh_batches(jobs))
    assert batches == [["mesh-batch", *jobs[0][:3], "-"],
                       ["mesh-batch", *jobs[1][:3], "-", *jobs[2][1:]]]
    many = list(mesh_batches([jobs[0]] * 256))
    assert len(many) > 1 and sum((len(batch) - 2) // 3 for batch in many) == 256

    # No inherited capture writer or application cache during a driver-cache run.
    with patch.dict(os.environ, XS_CORPUS_DIR="old", XS_VK_PIPELINE_CACHE_PATH="old",
                    __GL_SHADER_DISK_CACHE_PATH="driver"), \
            patch("sys.argv", ["prewarm-observed.py", "--wine", __file__, "--warmer", __file__,
                               "--driver-cache", "--world-only", str(corpus)]), \
            patch("subprocess.run") as run:
        run.return_value.returncode = 0
        assert tool["main"]() == 0
        assert [call.args[0][2:] for call in run.call_args_list] == batches
        for call in run.call_args_list:
            env = call.kwargs["env"]
            assert env["XS_VK_PIPELINE_CACHE"] == "0" and env["__GL_SHADER_DISK_CACHE_PATH"] == "driver"
            assert "XS_VK_PIPELINE_CACHE_PATH" not in env and "XS_CORPUS_DIR" not in env

    # A packed record is little-endian fixed state followed by guest containers.
    # A missing pixel stage, two roots and a masked variant are distinct cases.
    def container(byte):
        return b"DXBC" + bytes([byte]) * 16 + struct.pack("<IIII4sI", 1, 44, 1, 36, b"TEST", 0)

    for i, root in enumerate((first, second)):
        (corpus / "rs" / (root + ".bin")).write_bytes(container(i))
    state = struct.pack("<125I", 1, *([0] * 124))
    valid = dict(mesh, preload=True, ms=blob(corpus / "blobs", container(2)),
                 state=blob(corpus / "state", state))
    with_pixel = dict(valid, rs=second, ps=blob(corpus / "blobs", container(3)))
    rows = [dict(compute, world=2), valid, valid, dict(valid, preload=False), with_pixel]
    manifest.write_text("".join(json.dumps(row) + "\n" for row in rows))
    output = corpus / "plan.bin"
    with patch("sys.argv", ["prewarm-observed.py", "--mesh-plan", str(output),
                            "--world-only", str(corpus)]), patch("subprocess.run") as run:
        assert tool["main"]() == 0
        run.assert_not_called()
    data = output.read_bytes()
    body = (struct.pack("<III", 44, 44, 0) + state + container(0) + container(2)
            + struct.pack("<III", 44, 44, 44) + state + container(1) + container(2) + container(3))
    assert data == struct.pack("<8sII32s", b"XSMESH01", 2, len(body), hashlib.sha256(body).digest()) + body
    _, jobs, skipped = read_capture(corpus, set(), True, True)
    assert skipped == 1 and len(jobs) == 2
    padded = bytearray(state)
    padded[121] = padded[466] = 123
    padding = corpus / "padded.bin"
    padding.write_bytes(padded)
    root, _, ms, ps = jobs[0]
    packed = corpus / "packed.bin"
    assert tool["write_mesh_plan"](packed, jobs + [(root, padding, ms, ps)]) == 2
    assert packed.read_bytes() == data
    # A second capture repeats one pipeline with different padding, reuses
    # a root filename for different bytes and adds a loading-only pipeline.
    other = corpus / "second"
    for subdir in ("blobs", "state", "rs"):
        (other / subdir).mkdir(parents=True)
    (other / "rs" / (first + ".bin")).write_bytes(container(0))
    (other / "rs" / (second + ".bin")).write_bytes(container(4))
    blob(other / "blobs", container(2))
    blob(other / "blobs", container(3))
    digest = blob(other / "state", padded)
    more = [dict(valid, state=digest), dict(with_pixel, state=digest),
            dict(valid, state=digest, rs=second, world=1)]
    (other / "used-pso.jsonl").write_text("".join(json.dumps(row) + "\n" for row in more))
    combined = corpus / "combined.bin"
    with patch("sys.argv", ["prewarm-observed.py", "--mesh-plan", str(combined),
                            "--world-only", str(corpus), str(other)]), patch("subprocess.run") as run:
        assert tool["main"]() == 0
        run.assert_not_called()
    merged = body + struct.pack("<III", 44, 44, 44) + state + container(4) + container(2) + container(3)
    assert combined.read_bytes() == struct.pack("<8sII32s", b"XSMESH01", 3, len(merged),
                                                hashlib.sha256(merged).digest()) + merged
    # A worker can report the same pipeline late in a slow run. Exclude only
    # the exact loading records even when filenames or state padding differ.
    early = [dict(more[0], world=0), dict(more[1], world=1), dict(more[2], world=2)]
    (other / "used-pso.jsonl").write_text("".join(json.dumps(row) + "\n" for row in early))
    filtered = corpus / "filtered.bin"
    with patch("sys.argv", ["prewarm-observed.py", "--mesh-plan", str(filtered), "--world-only",
                            "--exclude-loading", str(other), str(corpus), str(other)]):
        assert tool["main"]() == 0
    # The second root in the first capture uses different bytes. The second
    # capture also contains a distinct pipeline without a pixel stage.
    remaining = body[600:] + struct.pack("<III", 44, 44, 0) + state + container(4) + container(2)
    assert filtered.read_bytes() == struct.pack("<8sII32s", b"XSMESH01", 2, len(remaining),
                                                hashlib.sha256(remaining).digest()) + remaining
    assert len(read_capture(other, set(), mesh_plan=True, loading_only=True)[1]) == 2
    for opts in (["--mesh-plan", str(corpus / "unused.bin")], ["--world-only", "--driver-cache"]):
        with patch("sys.argv", ["prewarm-observed.py", *opts, "--exclude-loading", str(other), str(corpus)]), \
                patch("sys.stderr"), patch("subprocess.run") as run:
            assert tool["main"]() == 1
            run.assert_not_called()
    assert not (corpus / "unused.bin").exists()
    unique = []
    for i in range(257):
        distinct = corpus / f"state{i}.bin"
        distinct.write_bytes(state[:8] + struct.pack("<I", i) + state[12:])
        unique.append((root, distinct, ms, ps))
    for bad, kind in (([], ValueError), (unique, ValueError), (jobs, FileExistsError)):
        try:
            tool["write_mesh_plan"](output, bad)
        except kind:
            pass
        else:
            raise AssertionError("accepted an invalid count or overwrote an existing plan")
    assert output.read_bytes() == data
    manifest.write_text(json.dumps(mesh) + "\n")
    try:
        read_capture(corpus, set(), True, True)
    except ValueError as exc:
        assert "eligibility" in str(exc)
    else:
        raise AssertionError("accepted a legacy mesh without eligibility")
    manifest.write_text(json.dumps(compute) + "\n")
    assert len(read_capture(corpus, set())[0]) == 1
    for row in (compute, dict(compute, world=False), dict(compute, world=3)):
        manifest.write_text(json.dumps(row) + "\n")
        try:
            read_capture(corpus, set(), True)
        except ValueError as exc:
            assert "world" in str(exc)
        else:
            raise AssertionError("accepted missing or invalid world level")

print("Observed pipeline phase filtering, root separation, packing and driver cache passed.")

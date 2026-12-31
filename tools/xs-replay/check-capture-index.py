#!/usr/bin/env python3
"""Exercise the KBM capture index without Wine or a GPU."""
import json
from pathlib import Path
import runpy
import tempfile

from PIL import Image

tools = runpy.run_path(str(Path(__file__).with_name("capture-index.py")))
index = tools["index"]

with tempfile.TemporaryDirectory() as tmp:
    profile = Path(tmp)
    root = profile / "captures" / "session"
    corpus = root / "corpus"
    (corpus / "blobs").mkdir(parents=True)
    (profile / "sc").mkdir()
    # Two distinct stage inputs share a short tag. Preserve both candidates.
    records = []
    for i, tag in enumerate(["deadbeef", "deadbeef", "01234567", "12345678"]):
        digest, key = f"{i:064x}", f"{i:032x}"
        records.append(dict(sha256=digest, key=key))
        (corpus / "blobs" / (digest + ".bin")).write_bytes(b"DXBC" + bytes.fromhex(tag))
        if i == 0:
            (profile / "sc" / (key + ".spv")).write_bytes(b"cached")
    (corpus / "manifest.jsonl").write_text("".join(json.dumps(row) + "\n" for row in records) + '{"partial"')
    binding = dict(id=17, vs=records[0]["sha256"], gs=records[2]["sha256"])
    (corpus / "bindings.jsonl").write_text(json.dumps(binding) + "\n")
    for frame in (111, 112, 120, 121):
        path = root / f"rt_{frame:05d}_0001_P_1x2_f87_p8_s0.raw"
        path.write_bytes(bytes.fromhex("0000ff000000000000ff000000000000"))
    for frame in (111, 120):
        (root / f"frame-{frame}_capture.rdc").write_bytes(b"fixture")
    header = dict(version=1, event=6, role="args", table=0, slot=0, size=4)
    sample = root / "pass-6-args-0-0.bin"
    sample.write_bytes(json.dumps(header).encode() + b"\ntest")
    (root / "title.log").write_text("""DUMP_TRIGGER at frame 111
CAPTURE_PSO f=111 id=17 stage=vs sh=deadbeef/00000000
CAPTURE_PASS f=111 event=6 id=17 op=indirect sh=deadbeef/00000000 xyz=0,1,16 ud=ffeeddcc
CAPTURE_COPY event=6 role=args table=0 slot=0 size=4
CAPTURE_INCOMPLETE event=6 role=in table=1 slot=1 bytes=16
CAPTURE_UNBOUND event=6 role=in table=0 slot=7 kind=2
CAPTURE_DROP f=111 reason=unavailable sh=deadbeef/00000000
REPLAY_CAPTURE f=111 end fence=1 ok=1
DUMP_TARGETS f=112: 1 of 1
DUMP_TRIGGER at frame 120
REPLAY_CAPTURE f=120 end fence=0 ok=1
DUMP_TARGETS f=121: 1 of 1
""")
    index(root, None)
    shot = json.loads((root / "frame-111.json").read_text())
    assert len(shot["passes"]) == 1
    event = shot["passes"][0]
    assert event["copies"] == [dict(header, file=sample.name)] and len(event["incomplete"]) == 1
    assert event["arguments"] == [0, 1, 16] and event["user_data"] == "ffeeddcc"
    assert event["unbound"] == [dict(role="in", table=0, slot=7, kind=2)]
    lines = (root / "title.log").read_text().splitlines()
    sample.write_bytes(sample.read_bytes()[:-1])
    assert tools["passes"](root, lines)[0]["incomplete"][-1] == "Invalid " + sample.name
    sample.unlink()
    assert tools["passes"](root, lines)[0]["incomplete"][-1] == "Missing " + sample.name
    (root / "finished").touch()
    assert shot["bindings"] == [binding] and len(shot["skipped"]) == 1
    assert len(shot["shader_candidates"]) == 3 and not shot["unmatched_tags"]
    assert (root / shot["shader_candidates"][0]["spv"]).read_bytes() == b"cached"
    assert shot["shader_candidates"][1]["spv"] is None
    assert shot["images"] == ["frame-111.png", "frame-112.png"]
    with Image.open(root / shot["images"][0]) as image:
        assert image.getpixel((0, 0)) == (255, 0, 0) and image.getpixel((0, 1)) == (0, 255, 0)
    assert list(json.loads((root / "scene.json").read_text())["captures"]) == ["frame-111"]
    assert json.loads((root / "frame-120.json").read_text())["rdc"] is None
    active = profile / "rt-sc"
    active.mkdir()
    (active / (records[1]["key"] + ".spv")).write_bytes(b"rt")
    tools["repair_modules"](root, active)
    fixed = json.loads((root / "frame-111.json").read_text())
    assert (root / fixed["shader_candidates"][1]["spv"]).read_bytes() == b"rt"
    assert fixed["bindings"] == shot["bindings"]
    probe = corpus / ("probe-" + records[1]["key"] + ".spv")
    probe.write_bytes(b"instrumented")
    assert (root / tools["cache_module"](root, active, records[1]["key"])) == probe
    (root / shot["shader_candidates"][0]["spv"]).unlink()
    index(root, None, active)
    assert json.loads((root / "frame-111.json").read_text())["shader_candidates"][0]["spv"] is None
    try:
        tools["cache_module"](root, active, "../outside")
    except ValueError:
        pass
    else:
        raise AssertionError("invalid module key accepted")
print("Capture index checks passed.")

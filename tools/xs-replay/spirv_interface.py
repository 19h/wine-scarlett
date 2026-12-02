"""Compare the externally visible interfaces of two SPIR-V modules."""

from collections import defaultdict
from functools import cache
from pathlib import Path
import re
import subprocess
import sys


INTERFACE_STORAGE = {
    "Input", "Output", "Uniform", "UniformConstant", "StorageBuffer",
    "PushConstant", "AtomicCounter", "Image", "TaskPayloadWorkgroupEXT",
    "ShaderRecordBufferKHR", "RayPayloadKHR", "IncomingRayPayloadKHR",
    "HitAttributeKHR", "CallableDataKHR", "IncomingCallableDataKHR",
}


def signature(path):
    source = subprocess.check_output(["spirv-dis", "--raw-id", "--no-header", path], text=True)
    definitions = {}
    decorations = defaultdict(list)
    entries = []
    modes = defaultdict(list)
    variables = set()
    spec_constants = set()
    for line in source.splitlines():
        words = re.findall(r'"(?:\\.|[^"\\])*"|\S+', line.strip())
        if not words or words[0].startswith(";"):
            continue
        op, *args = words
        if len(words) >= 3 and words[1] == "=":
            result, _, op, *args = words
            definitions[result] = (op, args)
            if op == "OpVariable" and args[1] in INTERFACE_STORAGE:
                variables.add(result)
            continue
        if op in {"OpGroupDecorate", "OpGroupMemberDecorate", "OpDecorateString", "OpMemberDecorateString"}:
            raise ValueError(f"{path.name} uses unsupported interface decoration {op}")
        if op in {"OpDecorate", "OpDecorateId", "OpMemberDecorate"}:
            target, *decoration = args
            decorations[target].append((op, decoration))
            if decoration[0] == "SpecId":
                spec_constants.add(target)
        elif op == "OpEntryPoint":
            entries.append(args)
        elif op in {"OpExecutionMode", "OpExecutionModeId"}:
            modes[args[0]].append((op, args[1:]))

    def operands(args):
        return tuple(resolve(arg) if arg.startswith("%") else arg for arg in args)

    def unordered(items):
        return tuple(sorted(items, key=repr))

    @cache
    def resolve(result):
        op, args = definitions[result]
        # A global initializer can change without altering the interface.
        if op == "OpVariable":
            args = args[:2]
        return (op, operands(args),
                unordered((kind, operands(values)) for kind, values in decorations[result]))

    entry_points = []
    for stage, function, name, *interface in entries:
        entry_points.append((stage, name, unordered(resolve(item) for item in interface if item in variables),
                             unordered((op, operands(args)) for op, args in modes[function])))
    if not entry_points:
        raise ValueError(f"{path.name} has no shader entry point")

    # Older modules omit their descriptor bindings from OpEntryPoint.
    return {
        "entry points and execution modes": unordered(entry_points),
        "interface variables": unordered(resolve(var) for var in variables),
        "specialization constants": unordered(resolve(var) for var in spec_constants),
    }


def check(original, candidate):
    before = signature(original)
    after = signature(candidate)
    changed = [part for part in before if before[part] != after[part]]
    if changed:
        raise ValueError(f"SPIR-V interface changed in {candidate.name}: " + ", ".join(changed))


if __name__ == "__main__":
    if len(sys.argv) != 3:
        sys.exit("Usage: spirv_interface.py <original> <candidate>")
    try:
        check(*(Path(name) for name in sys.argv[1:]))
    except (OSError, KeyError, ValueError, RecursionError, subprocess.SubprocessError) as exc:
        sys.exit(str(exc))

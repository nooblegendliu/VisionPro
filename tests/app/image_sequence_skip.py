"""Verify selected entries against the original sequence when missing members are skipped."""
from copy import deepcopy
import json
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile


def exercise(cli, sample, folder):
    template = json.loads((sample / "solution.json").read_bytes())
    image = template["resources"][0]
    paths = [dict(image["location"]["path"], path=f"{name}.png") for name in "ABC"]
    image.update(kind="directory_sequence", location={
        "kind": "image_sequence", "selection": {"kind": "files", "files": paths},
        "sort": "explicit_order", "advance": "per_invocation", "repeat": "loop",
        "missing": "skip", "trigger": "manual", "initial_index": "0",
    })

    def bind(node, name, kind, value):
        field = deepcopy(node["bindings"][0])
        field["target"]["id"] = name
        field["sources"] = [{"kind": "constant", "value": {"type": kind, "value": value}}]
        node["bindings"].append(field)

    def bind_list(node, name, element, values):
        kind = {"kind": element}
        bind(node, name, {"kind": "list", "element": kind},
             [{"type": kind, "value": x} for x in values])

    for flow in template["workflows"]:
        for node in flow["nodes"]:
            if node["configuration"].get("type") == "visionpro.image.source":
                node["resources"] = [{"slot": "sequence", "resource": {
                    "id": image["id"], "kind": image["kind"], "revision": None}}]
                bind_list(node, "source_names", "string", [f"original-{x}.png" for x in "ABC"])

    failures = []
    for missing in ("", "A", "B", "C", "AB", "ABC"):
        for name in "ABC":
            path = folder / f"{name}.png"
            if name in missing:
                path.unlink(missing_ok=True)
            else:
                shutil.copyfile(sample / "parts.png", path)
        selections = [(0, None), (1, None), (2, None), (0, 0), (0, 1), (0, 2), (0, 3)]
        for policy, initial, selected in [("skip", *case) for case in selections] + [("fail", 0, None)]:
            draft = deepcopy(template)
            flow = draft["workflows"][0]
            source = flow["nodes"][0]
            draft["resources"][0]["location"]["initial_index"] = str(initial)
            draft["resources"][0]["location"]["missing"] = policy
            available = [x for x in "ABC" if x not in missing]
            if selected is not None:
                bind(source, "selected_only", {"kind": "bool"}, True)
                bind_list(source, "selected_indices", "int64", [str(selected)])
                available = [x for x in available if "ABC".index(x) == selected]
            expected = next((x for x in available if "ABC".index(x) >= initial),
                            available[0] if available else None)
            manifest = folder / "solution.json"
            manifest.write_text(json.dumps(draft), encoding="utf-8")
            result = subprocess.run([cli, "run", "--solution", manifest, "--workflow", flow["id"]],
                                    cwd=folder, timeout=15, capture_output=True)
            if result.returncode:
                actual = json.loads(result.stderr)["diagnostics"][0]["code"]
            else:
                record = next(n for n in json.loads(result.stdout)["nodes"] if n["id"] == source["id"])
                values = {f["id"]: f["value"] for f in record["outputs"] if f["status"] == "Produced"}
                actual = (Path(values["file_path"]).name, values["file_name"])
            wanted = ((f"{expected}.png", f"original-{expected}.png") if expected else
                      "IndexOutOfRange" if selected == 3 else "InputUnavailable")
            if missing and policy == "fail":
                wanted = "ResourceNotFound"
            if actual != wanted:
                failures.append((policy, missing, initial, selected, wanted, actual))
    if failures:
        raise AssertionError(f"{len(failures)} sequence failures (policy, missing, start, selection, expected, actual): {failures}")
    print("48 explicit sequence cases passed")


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as temp:
        exercise(Path(sys.argv[1]).resolve(), Path(sys.argv[2]).resolve(), Path(temp))

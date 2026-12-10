"""Exercise Blob v1 through saved solutions, the normal CLI and downstream typed bindings."""

import copy
import hashlib
import json
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

from image_output_cli_tests import binding, constant, subscribe


def real(name, value):
    return binding("parameter", name, {"kind": "constant", "value": {"type": {"kind": "float64"}, "value": value}})


def set_fields(node, *fields):
    names = [b["target"] for b in fields]
    node["bindings"] = [b for b in node["bindings"] if b["target"] not in names] + list(fields)


def outputs(report, node):
    record = next(r for r in report["nodes"] if r["id"] == node["id"])
    return {f["id"]: f["value"] for f in record["outputs"] if f["status"] == "Produced"}


def exercise(cli, sample, folder):
    root = folder / "sample"
    shutil.copytree(sample, root, ignore=shutil.ignore_patterns("results"))
    manifest = root / "solution.json"
    model = json.loads(manifest.read_bytes())
    fingerprint = hashlib.sha256((root / "parts.png").read_bytes()).digest()

    def run(flow, success=True):
        manifest.write_text(json.dumps(model, ensure_ascii=False), encoding="utf-8")
        cmd = [cli, "run", "--solution", manifest, "--workflow", flow["id"]]
        result = subprocess.run(cmd, capture_output=True, timeout=30)
        assert (result.returncode == 0) == success, (result.stdout[-1500:], result.stderr[-1500:])
        return json.loads(result.stdout or result.stderr)

    for index, flow in enumerate(model["workflows"]):
        node, archive = flow["nodes"][-2:]
        result = run(flow)
        fields = outputs(result, node)
        limit = 2 if index == 2 else 3
        assert int(fields["candidate_count"]) == 4 and int(fields["eligible_count"]) == 3
        assert int(fields["count"]) == limit and fields["truncated"] == (limit == 2)
        assert fields["passed"] is True and fields["judgement_text"] == "OK"
        assert fields["areas"] == [30, 20, 12][:limit] and fields["total_area"] == sum(fields["areas"])
        assert fields["largest_area"] == 30 and fields["automatic_threshold"] is None
        assert [(p["x"], p["y"]) for p in fields["centroids"]] == [(27.5, 17), (14, 4.5), (3.5, 4)][:limit]
        assert [int(i["ordinal"]) for i in fields["items"]] == list(range(limit))
        assert all(i["area"] == a and i["centroid"] == p and i["item_status"] == status and
                   i["item_judgement"]["member"] == "NotEvaluated" and i["contours"]["rings"][0]["closed"]
                   for i, a, p, status in zip(fields["items"], fields["areas"], fields["centroids"], fields["item_statuses"]))
        receipt = outputs(result, archive)
        assert (Path(receipt["rendered_path"]) / receipt["rendered_name"]).is_file()
    assert hashlib.sha256((root / "parts.png").read_bytes()).digest() == fingerprint

    saved = subprocess.run([cli, "save", "--solution", manifest], capture_output=True, timeout=30)
    assert saved.returncode == 0, saved.stderr
    model = json.loads(manifest.read_bytes())
    flow = model["workflows"][0]
    node, archive = flow["nodes"][-2:]
    assert outputs(run(flow), node)["areas"] == [30, 20, 12]
    # The subsequent cases also exercise NotEvaluated, with no conditional storage.
    set_fields(archive, constant("save_enabled", False))
    baseline = copy.deepcopy(node["bindings"])
    set_fields(node, constant("judge_area_enabled", True), real("judge_area_min", 15),
               constant("output_histogram", True), constant("output_mask", True))
    fields = outputs(run(flow), node)
    assert fields["passed"] is False and fields["item_statuses"] == ["1", "1", "0"] and fields["count"] == "3"
    assert all(item["gray_mean"] == 20 and item["gray_stddev"] == 0 for item in fields["items"])
    assert sum(map(int, fields["histogram"])) == 1200 and fields["histogram"][20] == "63"
    assert sum(bytes.fromhex(fields["binary_data"]["hex"])) == 63 * 255
    assert sum(bytes.fromhex(fields["blob_data"]["hex"])) == 62 * 255
    assert bytes.fromhex(fields["mask_data"]["hex"]) == bytes([255]) * 1200

    node["bindings"] = copy.deepcopy(baseline)
    set_fields(node, real("area_min", 90), constant("judge_count_enabled", False))
    fields = outputs(run(flow), node)
    assert (fields["count"], fields["items"], fields["total_area"], fields["largest_area"]) == ("0", [], 0, None)
    assert fields["judgement_text"] == "NotEvaluated" and fields["passed"] is None
    set_fields(node, constant("judge_area_enabled", True))
    assert outputs(run(flow), node)["passed"] is False

    node["bindings"] = copy.deepcopy(baseline)
    wrong_bound = real("long_axis_min", 3.0)
    wrong_bound["sources"] = subscribe(flow["id"], archive["id"], "unknown_output", "image")["sources"]
    set_fields(node, wrong_bound)
    assert outputs(run(flow), node)["count"] == "3"  # dormant invalid subscription survives a round trip
    set_fields(node, constant("long_axis_filter_enabled", True))
    assert "unknown_output" in json.dumps(run(flow, False))
    node["bindings"] = copy.deepcopy(baseline)
    set_fields(node, real("area_min", 101))
    assert "area_max" in json.dumps(run(flow, False))
    node["bindings"] = copy.deepcopy(baseline)

    set_fields(node, constant("output_binary", False), constant("output_blob_image", False))
    fields = outputs(run(flow), node)
    assert not any(k.startswith(("binary_", "blob_", "mask_")) for k in fields)
    set_fields(archive, subscribe(flow["id"], node["id"], "binary_image", "image"))
    assert "binary_image" in json.dumps(run(flow, False))

    # A downstream Blob node judges each centroid against the first result's X coordinate.
    probe = archive
    probe.update(configuration=copy.deepcopy(node["configuration"]), resources=[], bindings=copy.deepcopy(baseline))
    selection = subscribe(flow["id"], node["id"], "items", "judge_centroid_x_min")
    selection["target"]["kind"] = "parameter"
    selection["sources"][0]["value"]["selector"] = [{"kind": "element", "index": "0"},
        {"kind": "field", "field": "centroid"}, {"kind": "field", "field": "x"}]
    set_fields(probe, constant("judge_centroid_x_enabled", True), selection, real("judge_centroid_x_max", 27.5))
    assert outputs(run(flow), probe)["item_statuses"] == ["1", "0", "0"]

    # The same Float64 selector cannot supply an Int64 parameter using an exact conversion.
    selection["target"]["id"] = "max_results"
    rejected = run(flow, False)
    assert any(d["code"] == "UnsupportedConversion" and d["location"].get("parameter") == "max_results"
               for d in rejected["diagnostics"]), rejected


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as folder:
        exercise(Path(sys.argv[1]).resolve(), Path(sys.argv[2]), Path(folder))

"""Check the persisted condition node through the production CLI and image archive."""

import copy
import json
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

from blob_analysis_tests import outputs, real, set_fields
from image_output_cli_tests import subscribe


def value(node, target):
    return next(b for b in node["bindings"] if b["target"]["id"] == target)["sources"][0]["value"]


def field(record, name):
    return next(f["value"] for f in record["value"] if f["id"] == name)


def exercise(cli, manifest):
    model = json.loads(manifest.read_bytes())
    flow = model["workflows"][0]
    source, blob, node, archive = flow["nodes"]

    def run(error=None):
        manifest.write_text(json.dumps(model, ensure_ascii=False), encoding="utf-8")
        result = subprocess.run([cli, "run", "--solution", manifest, "--workflow", flow["id"]],
                                capture_output=True, timeout=30)
        report = json.loads(result.stdout or result.stderr)
        assert (result.returncode == 0) == (error is None), report
        if error:
            diagnostics = list(report.get("diagnostics", []))
            for record in report.get("nodes", []):
                diagnostics.extend(record.get("diagnostics", []))
                if record["id"] == node["id"]:
                    assert record.get("module_status") is None and not outputs(report, node), record
            assert error in [d["code"] for d in diagnostics], diagnostics
            assert not any(r["id"] == node["id"] and r["judgement"] in ("OK", "NG")
                           for r in report.get("nodes", [])), report
        return report

    def check(verdict, individuals):
        report = run()
        record = next(r for r in report["nodes"] if r["id"] == node["id"])
        assert record["status"] == "Succeeded" and record["judgement"] == verdict
        assert record["selected_outputs"] == []
        data = outputs(report, node)
        assert int(data["module_status"]) == record["module_status"] == int(verdict == "OK")
        assert data["elapsed_ms"] >= 0
        assert (data["result_text"], int(data["result_int"])) == (verdict, int(verdict == "OK"))
        assert data["condition_results"] == individuals
        assert list(map(int, data["condition_statuses"])) == [int(v == "OK") for v in individuals]
        details = data["details"]
        assert [d["result"] for d in details] == individuals
        assert [d["condition_id"] for d in details] == ["condition_count", "condition_area"]
        assert [int(d["index"]) for d in details] == [0, 1]
        assert int(details[0]["integer_values"]["actual"]) == 3 and details[0]["real_values"] is None
        assert details[1]["integer_values"] is None
        receipt = outputs(report, archive)
        file = Path(receipt["rendered_path"]) / receipt["rendered_name"]
        expected_dir = manifest.parent / "results" / verdict
        assert file.is_file(), f"Archive receipt points to a missing image: {file}"
        assert file.parent.samefile(expected_dir), f"Expected {expected_dir}, saved in {file.parent}"
        return details[1]["real_values"], file.read_bytes()

    measurements, ok_image = check("OK", ["OK", "OK"])
    assert measurements == {"minimum": 60, "actual": 62, "maximum": 65}

    # Reviewed width / score examples, including both ends of a closed interval.
    preserved = copy.deepcopy(node["bindings"])
    rows = value(node, "conditions")["value"]
    rows[0] = copy.deepcopy(rows[1])
    field(rows[0], "condition_id")["value"] = "condition_count"
    for row, label, low, high in zip(rows, ["float0", "float1"], [500., .5], [1000., 1.]):
        field(row, "name")["value"] = label
        bounds = field(row, "real_range")["value"]
        field(bounds, "minimum")["value"] = low
        field(bounds, "maximum")["value"] = high
    for width, score, expected in [(761.3785, .6284631, [1, 1]), (761.3785, .42, [1, 0]),
                                   (1001., .49, [0, 0]), (500., 1., [1, 1])]:
        for port, number in [("condition_count", width), ("condition_area", score)]:
            binding = next(b for b in node["bindings"] if b["target"]["id"] == port)
            binding["sources"] = real(port, number)["sources"]
        for mode, passed in [("All", all(expected)), ("Any", any(expected))]:
            value(node, "judge_mode")["value"] = mode
            data = outputs(run(), node)
            assert [x["real_values"]["actual"] for x in data["details"]] == [width, score]
            assert list(map(int, data["condition_statuses"])) == expected
            assert int(data["module_status"]) == int(data["result_int"]) == int(passed)
            assert data["result_text"] == ("OK" if passed else "NG")
    node["bindings"] = preserved

    # The inactive manual lower limit is retained even if it would invert the range.
    lower = copy.deepcopy(next(b for b in node["bindings"] if b["target"]["id"] == "condition_area"))
    lower["target"]["id"] = "condition_area.minimum"
    set_fields(node, lower)
    field(field(value(node, "conditions")["value"][1], "real_range")["value"], "minimum")["value"] = 100

    # Reopen the CLI's canonical save and use the same stable bindings.
    placement = next(p for p in model["layouts"][0]["nodes"] if p["node"] == node["id"])
    text = {"item": "text", "caption": "检验 ", "append_judgement": True, "font_size": 24, "text_x": 3, "text_y": 8,
            "layer": {"visible": False, "color": "", "ok_color": "#115533", "ng_color": "#CC5522",
                      "opacity": 83, "thickness": 1}}
    style = {"version": 2, "graphics": [], "texts": [text], "upstream": []}
    placement["display"] = style
    manifest.write_text(json.dumps(model, ensure_ascii=False), encoding="utf-8")
    subprocess.run([cli, "save", "--solution", manifest], capture_output=True, check=True, timeout=30)
    model = json.loads(manifest.read_bytes())
    flow = model["workflows"][0]
    source, blob, node, archive = flow["nodes"]
    placement = next(p for p in model["layouts"][0]["nodes"] if p["node"] == node["id"])
    assert placement["display"] == style
    rows = value(node, "conditions")["value"]
    bounds = field(rows[1], "real_range")["value"]
    assert field(bounds, "minimum")["value"] == 100
    measurements, _ = check("OK", ["OK", "OK"])
    assert measurements == {"minimum": 62, "actual": 62, "maximum": 65}
    set_fields(node, subscribe(flow["id"], blob["id"], "largest_area", "condition_area.maximum"))
    run("ConstraintViolation")  # Effective range [62, 30] must fail the invocation.
    node["bindings"] = [b for b in node["bindings"] if not b["target"]["id"].startswith("condition_area.")]
    field(bounds, "minimum")["value"] = 63
    measurements, ng_image = check("NG", ["OK", "NG"])
    assert measurements["minimum"] == 63 and measurements["actual"] == 62
    assert ok_image != ng_image

    # The same detector and archive run through all three production entry points.
    flow["run_policy"] = {"interval_ms": 50, "stop_on_ng": True, "timeout_ms": 0}
    original_version = model["format_version"]
    model["format_version"] = 2
    model["graph"] = {"entries": [flow["id"]], "links": [], "bindings": []}
    files = {p: p.stat().st_mtime_ns for p in (manifest.parent / "results").rglob("*") if p.is_file()}
    stopped = run()
    assert stopped["status"] == "Succeeded" and stopped["diagnostics"] == [], stopped
    assert stopped["call_order"] == [source["id"], blob["id"], node["id"]]
    assert stopped["policy_stop"]["reason"] == "BusinessNG" and stopped["policy_stop"]["workflow"] == flow["id"]
    assert stopped["policy_stop"]["call"]["node"] == node["id"] and outputs(stopped, node)["result_text"] == "NG"
    skipped = next(r for r in stopped["nodes"] if r["id"] == archive["id"])
    assert skipped["skip_reason"] == "BusinessNG" and skipped["invocation"] is None and skipped["outputs"] == []
    assert any(edge["close_reason"] == "BusinessNG" for edge in stopped["control_links"])
    whole = json.loads(subprocess.run([cli, "run-solution", "--solution", manifest],
                                      capture_output=True, timeout=30, check=True).stdout)
    assert whole["status"] == "Succeeded" and whole["policy_stop"] == whole["runs"][0]["policy_stop"]
    assert whole["runs"][0]["call_order"] == stopped["call_order"] and not whole["deliveries"]
    triggered = json.loads(subprocess.run([cli, "trigger", "--solution", manifest, "--workflow", flow["id"],
                                           "--advance-ms", "100", "--advance-ms", "350"],
                                          capture_output=True, timeout=30, check=True).stdout)
    assert len(triggered["events"]) == 1 and triggered["events"][0]["result"]["policy_stop"]["reason"] == "BusinessNG"
    assert files == {p: p.stat().st_mtime_ns for p in (manifest.parent / "results").rglob("*") if p.is_file()}
    del model["graph"], flow["run_policy"]
    model["format_version"] = original_version

    value(node, "judge_mode")["value"] = "Any"
    check("OK", ["OK", "NG"])

    # The float row can explicitly select a field inside a list element.
    upstream = value(node, "condition_area")
    upstream["output"]["id"] = "items"
    upstream["selector"] = [{"kind": "element", "index": "0"}, {"kind": "field", "field": "centroid"},
                            {"kind": "field", "field": "x"}]
    field(bounds, "minimum")["value"] = field(bounds, "maximum")["value"] = 27.5
    measurements, _ = check("OK", ["OK", "OK"])
    assert measurements["actual"] == 27.5
    upstream["selector"][0]["index"] = "99"
    run("IndexOutOfRange")  # Any still requires both inputs.
    upstream["selector"].clear()
    run("UnsupportedConversion")  # No collection-to-scalar coercion.
    upstream["output"]["id"] = "total_area"

    field(bounds, "minimum")["value"] = 100
    run("ConstraintViolation")
    field(bounds, "minimum")["value"] = 0
    field(rows[1], "condition_id")["value"] = "condition_count"
    run("DuplicateIdentity")
    field(rows[1], "condition_id")["value"] = "condition_area"
    original = copy.deepcopy(node["bindings"])
    node["bindings"] = [b for b in original if b["target"]["id"] != "condition_area"]
    run("MissingRequiredValue")
    node["bindings"] = original
    set_fields(node, subscribe(flow["id"], source["id"], "image", "condition_area"))
    run("UnsupportedConversion")
    # A bound Optional with no measurement still invalidates an otherwise passing Any.
    set_fields(blob, real("area_min", 99))
    node["bindings"] = original
    count_bounds = field(value(node, "conditions")["value"][0], "integer_range")["value"]
    for end in ("minimum", "maximum"):
        field(count_bounds, end)["value"] = "0"
    set_fields(node, subscribe(flow["id"], blob["id"], "largest_area", "condition_area.minimum"))
    run("InputUnavailable")  # An absent subscribed limit cannot fall back to manual zero.
    node["bindings"] = original
    set_fields(node, subscribe(flow["id"], blob["id"], "largest_area", "condition_area"))
    run("InputUnavailable")
    node["bindings"] = [b for b in original if b["target"]["kind"] == "parameter"]
    value(node, "conditions")["value"] = []
    run("MissingRequiredValue")


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as folder:
        root = Path(folder) / "sample"
        shutil.copytree(sys.argv[2], root, ignore=shutil.ignore_patterns("results"))
        exercise(Path(sys.argv[1]).resolve(), root / "solution.json")

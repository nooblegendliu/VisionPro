"""Replay the saved integer branch through the production CLI and inspect actual control links."""

import copy
import json
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

from blob_analysis_tests import outputs, set_fields
from condition_detection_tests import field, value
from image_output_cli_tests import binding, constant, identifier, subscribe


def exercise(cli, root):
    manifest = root / "solution.json"
    sequence = root / "runs.json"
    model = json.loads(manifest.read_bytes())
    flow = model["workflows"][0]
    _, _, condition, branch, ok, review = flow["nodes"]
    route_links = {e["output"]: e["id"] for e in flow["control_links"] if e["source"] == branch["id"]}

    def command(*args, error=None):
        process = subprocess.run([cli, *args], capture_output=True, timeout=30)
        assert process.returncode == (1 if error else 0), (args, process.stderr, process.stdout[-500:])
        if error:
            assert error in [d["code"] for d in json.loads(process.stderr)["diagnostics"]], process.stderr
        return json.loads(process.stdout) if process.stdout.strip() else None

    def write():
        manifest.write_text(json.dumps(model, ensure_ascii=False), encoding="utf-8")

    def run(error=None):
        write()
        return command("run", "--solution", manifest, "--workflow", flow["id"], error=error)

    def record(report, node):
        return next(n for n in report["nodes"] if n["id"] == node["id"])

    def check(report, number, *selected):
        actual = record(report, branch)
        assert actual["status"] == "Succeeded" and actual["judgement"] == "NotEvaluated"
        assert actual["selected_outputs"] == list(selected)
        data = outputs(report, branch)
        assert int(data["transfer_flag"]) == number and int(data["module_status"]) == 1 and data["elapsed_ms"] >= 0
        names = {"pass": "合格", "review": "复核"}
        assert data["branch_route"] == "、".join(names[route] for route in selected)
        for route, node in (("pass", ok), ("review", review)):
            edge = next(e for e in report["control_links"] if e["id"] == route_links[route])
            trace = record(report, node)
            if route in selected:
                assert edge["status"] == "Arrived" and trace["status"] == "Succeeded"
            else:
                assert (edge["status"], edge["close_reason"]) == ("Closed", "NotSelected")
                assert trace["status"] == "Skipped" and trace["invocation"] is None and not outputs(report, node)

    def replay():
        reports = command("replay", "--solution", manifest, "--sequence", sequence, error="IndexOutOfRange")["runs"]
        first, second, failed = reports
        assert len({r["run"] for r in reports}) == 3
        check(first, 1, "pass")
        check(second, 0, "review")
        assert outputs(first, ok)["passed"] is True
        archived = outputs(second, review)
        image = Path(archived["rendered_path"]) / archived["rendered_name"]
        assert image.parent.samefile(root / "results/review") and image.read_bytes().startswith(b"\x89PNG")
        assert failed["status"] == "Failed" and record(failed, condition)["status"] == "Failed"
        for node in (branch, ok, review):
            assert record(failed, node)["status"] == "Skipped" and not record(failed, node)["selected_outputs"]
            assert not outputs(failed, node)
        for edge in failed["control_links"]:
            if edge["id"] in route_links.values():
                assert (edge["status"], edge["close_reason"]) == ("Closed", "Failed")

    def replay_bits():
        flags, appearance, dimension, total = model["workflows"][1]["nodes"]
        reports = command("replay", "--solution", manifest, "--sequence", root / "bit-runs.json")["runs"]
        expected = [
            (0, [], "", [None, None, None]),
            (1, ["appearance"], "外观复核", [1, None, 1]),
            (4, ["dimension"], "尺寸复核", [None, 1, 2]),
            (5, ["appearance", "dimension"], "外观复核、尺寸复核", [2, 2, 3]),
        ]
        assert len(reports) == len(expected)
        for report, (number, selected, text, counts) in zip(reports, expected):
            assert record(report, flags)["selected_outputs"] == selected
            data = outputs(report, flags)
            assert (int(data["transfer_flag"]), data["branch_route"]) == (number, text)
            for n, count in zip((appearance, dimension, total), counts):
                if count is None:
                    assert record(report, n)["status"] == "Skipped" and not outputs(report, n)
                else:
                    assert report["call_order"].count(n["id"]) == 1 and int(outputs(report, n)["value"]) == count
            if selected:
                assert report["call_order"][-1] == total["id"]

    replay()
    replay_bits()
    command("save", "--solution", manifest)
    model = json.loads(manifest.read_bytes())
    flow = model["workflows"][0]
    _, _, condition, branch, ok, review = flow["nodes"]
    bit_flow = model["workflows"][1]
    flags, appearance, dimension, total = bit_flow["nodes"]
    assert value(branch, "mode")["value"] == "Value" and value(flags, "mode")["value"] == "Bit"
    replay()
    replay_bits()

    # Two selected outlets feed the same counter. The join consumes the actual output of each postprocessor.
    shared = {"id": identifier(), "source": flags["id"], "output": "appearance", "target": dimension["id"]}
    bit_flow["control_links"].append(shared)
    counter_config, counter_bindings = total["configuration"], total["bindings"]
    total["configuration"] = {"kind": "tool", "type": "visionpro.calc.int64", "config_version": 1}
    total["bindings"] = [subscribe(bit_flow["id"], appearance["id"], "value", "left"),
                         subscribe(bit_flow["id"], dimension["id"], "value", "right")]
    write()
    merged = command("run", "--solution", manifest, "--workflow", bit_flow["id"], "--input", "flags=5")
    assert merged["call_order"].count(dimension["id"]) == 1 and int(outputs(merged, dimension)["value"]) == 1
    assert merged["call_order"].count(total["id"]) == 1 and merged["call_order"][-1] == total["id"]
    assert int(outputs(merged, total)["value"]) == 2 and all(e["status"] == "Arrived" for e in merged["control_links"])
    bit_flow["control_links"].remove(shared)
    total["configuration"], total["bindings"] = counter_config, counter_bindings

    branch_input = next(b for b in branch["bindings"] if b["target"]["id"] == "value")
    override = constant("value", 2)
    override["target"]["kind"] = "input"
    set_fields(branch, override)
    check(run(), 2)

    # Reconfigure this inspection branch in place. Both named routes retain their original links.
    value(branch, "value")["value"] = "5"
    value(branch, "mode")["value"] = "Bit"
    routes = value(branch, "routes")["value"]
    field(routes[0], "value")["value"], field(routes[1], "value")["value"] = "0", "2"
    both = run()
    check(both, 5, "pass", "review")
    assert outputs(both, ok)["passed"] is True
    image = outputs(both, review)
    assert (Path(image["rendered_path"]) / image["rendered_name"]).is_file()
    field(routes[1], "value")["value"] = "64"
    run("ConstraintViolation")
    value(branch, "mode")["value"] = "Value"
    field(routes[0], "value")["value"], field(routes[1], "value")["value"] = "1", "0"
    branch["bindings"].remove(override)
    run("MissingRequiredValue")
    branch["bindings"].append(branch_input)

    # A recovery outlet is separate from the routes for good and defective parts.
    recovery = copy.deepcopy(ok)
    recovery.update(id=identifier(), name="处理输入错误")
    flow["nodes"].append(recovery)
    on_error = {"id": identifier(), "source": branch["id"], "output": "error", "target": recovery["id"]}
    flow["control_links"].append(on_error)
    branch["execution_policy"] = {"timeout_ms": 0, "max_retries": 0, "error_output": "error"}
    bad_input = subscribe(flow["id"], condition["id"], "condition_statuses", "value")
    bad_input["sources"][0]["value"]["selector"] = [{"kind": "element", "index": "99"}]
    set_fields(branch, bad_input)
    recovered = run()
    assert record(recovered, branch)["status"] == "Failed" and not record(recovered, branch)["selected_outputs"]
    assert record(recovered, recovery)["status"] == "Succeeded"
    assert all(record(recovered, n)["status"] == "Skipped" for n in (ok, review))
    set_fields(branch, branch_input)
    del branch["execution_policy"]
    flow["nodes"].remove(recovery)
    flow["control_links"].remove(on_error)

    # The persisted graph rejects an unnamed or deleted outlet before either successor is invoked.
    edge = next(e for e in flow["control_links"] if e["id"] == route_links["pass"])
    edge["output"] = None
    run("InvalidControlLink")
    edge["output"] = "deleted_route"
    run("InvalidControlLink")
    edge["output"] = "pass"

    rows = value(branch, "routes")["value"]
    field(rows[1], "route_id")["value"] = "pass"
    run("DuplicateIdentity")
    field(rows[1], "route_id")["value"] = "review"

    # On either value, the shared successor runs once; the accepted outlet can also fan out.
    shared_link = {"id": identifier(), "source": branch["id"], "output": "pass", "target": review["id"]}
    flow["control_links"].append(shared_link)
    write()
    shared = command("replay", "--solution", manifest, "--sequence", sequence, error="IndexOutOfRange")["runs"]
    assert [r["call_order"].count(review["id"]) for r in shared] == [1, 1, 0]
    assert [r["call_order"].count(ok["id"]) for r in shared] == [1, 0, 0]
    flow["control_links"].remove(shared_link)

    # Both mutually exclusive predecessors feed the same ordinary join.
    join = copy.deepcopy(ok)
    join.update(id=identifier(), name="汇合")
    flow["nodes"].append(join)
    incoming = [{"id": identifier(), "source": n["id"], "target": join["id"], "output": None} for n in (ok, review)]
    flow["control_links"].extend(incoming)
    write()
    reports = command("replay", "--solution", manifest, "--sequence", sequence, error="IndexOutOfRange")["runs"]
    assert [r["call_order"].count(join["id"]) for r in reports] == [1, 1, 0]

    # If the join explicitly needs a value from the unselected side, it must diagnose the missing producer.
    join["configuration"]["type"] = "visionpro.logic.condition"
    join["bindings"] = [subscribe(flow["id"], ok["id"], "passed", "condition")]
    write()
    passed, absent = command("replay", "--solution", manifest, "--sequence", sequence, error="InputUnavailable")["runs"]
    assert record(passed, join)["selected_outputs"] == ["true"]
    assert record(absent, join)["status"] == "Failed" and not record(absent, join)["selected_outputs"]
    flow["nodes"].remove(join)
    for link in incoming:
        flow["control_links"].remove(link)

    # Group control exports bind the same named route as a link within the group.
    group_id = identifier()
    group_input = copy.deepcopy(flow["interface"]["inputs"][0])
    bindings = [binding("input", group_input["id"], {"kind": "public_input", "value":
               {"workflow": flow["id"], "group": None, "input": group_input["id"], "selector": []}})]
    group_config = {"kind": "group", "interface": {"id": "branch.group", "version": 1, "inputs": [group_input],
                    "outputs": [], "control_outputs": [{"id": "accepted", "display_name": "合格"}]},
                    "entries": flow["entries"], "outputs": [], "control_exports": [
                        {"output": "accepted", "source": branch["id"], "source_output": "pass"}]}
    group = {"id": group_id, "name": "检验组", "enabled": True, "join": "all_activated", "resources": [],
             "configuration": group_config, "bindings": bindings}
    flow["containment"] = [{"child": n["id"], "parent": group_id} for n in flow["nodes"]]
    flow["entries"] = [group_id]
    flow["nodes"].append(group)
    index_source = next(b for b in condition["bindings"] if b["target"]["id"] == "condition_area")
    index_source["sources"][0]["value"]["selector"][0]["source"]["value"]["group"] = group_id
    write()
    group_reports = command("replay", "--solution", manifest, "--sequence", sequence, error="IndexOutOfRange")["runs"]
    check(group_reports[0], 1, "pass")
    check(group_reports[1], 0, "review")
    assert [record(r, group)["selected_outputs"] for r in group_reports] == [["accepted"], [], []]
    assert record(group_reports[0], branch)["scope"] == group_reports[0]["groups"][0]["scope"]
    group_config["control_exports"][0]["source_output"] = None
    run("InvalidControlLink")


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as folder:
        root = Path(folder) / "sample"
        shutil.copytree(sys.argv[2], root, ignore=shutil.ignore_patterns("results"))
        exercise(Path(sys.argv[1]).resolve(), root)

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
        numbers = {"pass": "5", "review": "6"}
        assert data["branch_route"] == ",".join(numbers[route] for route in selected)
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
        assert outputs(first, ok)["result_text"] == "OK"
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
            (0, [], "", None),
            (1, ["appearance"], "2", "A=外观复核"),
            (4, ["dimension"], "3", "B=尺寸复核"),
            (5, ["appearance", "dimension"], "2,3", "A=外观复核;B=尺寸复核"),
        ]
        assert len(reports) == len(expected)
        for report, (number, selected, text, merged_text) in zip(reports, expected):
            assert record(report, flags)["selected_outputs"] == selected
            data = outputs(report, flags)
            assert (int(data["transfer_flag"]), data["branch_route"]) == (number, text)
            for route, node in (("appearance", appearance), ("dimension", dimension)):
                if route in selected:
                    assert record(report, node)["status"] == "Succeeded" and report["call_order"].count(node["id"]) == 1
                else:
                    assert record(report, node)["status"] == "Skipped" and not outputs(report, node)
            if selected:
                assert report["call_order"].count(total["id"]) == 1 and report["call_order"][-1] == total["id"]
                assert outputs(report, total)["text"] == merged_text
            else:
                assert record(report, total)["status"] == "Skipped" and not outputs(report, total)

    def migrate_legacy_links(case):
        legacy = copy.deepcopy(model)
        old_flow = legacy["workflows"][1]
        decision, left, right, _ = old_flow["nodes"]
        routes = value(decision, "routes")
        for schema in [routes["type"]["element"], *(row["type"] for row in routes["value"])]:
            schema["version"] = 1
            schema["fields"] = [f for f in schema["fields"] if f["id"] != "configured"]
        for row in routes["value"]:
            row["value"] = [f for f in row["value"] if f["id"] != "configured"]
        edges = [e for e in old_flow["control_links"] if e["source"] == decision["id"]]
        if case == "fan_out":
            routes["value"].pop()
            edges[1]["output"] = edges[0]["output"]
        else:
            duplicate = dict(edges[1], id=identifier())
            if case == "conflict":
                extra = copy.deepcopy(routes["value"][1])
                field(extra, "route_id")["value"] = duplicate["output"] = "another"
                field(extra, "value")["value"] = "1"
                routes["value"].append(extra)
            old_flow["control_links"].append(duplicate)

        manifest.write_text(json.dumps(legacy, ensure_ascii=False), encoding="utf-8")
        original = manifest.read_bytes()
        invoke = ("run", "--solution", manifest, "--workflow", old_flow["id"], "--input", "flags=5")
        if case == "conflict":
            command(*invoke, error="MissingRequiredValue")
        else:
            report = command(*invoke)
            assert outputs(report, decision)["branch_route"] == "2,3"
            assert all(report["call_order"].count(n["id"]) == 1 for n in (left, right))
        assert manifest.read_bytes() == original
        saved = command("save", "--solution", manifest)
        assert any(d["code"] == "IncompatibleSchemaVersion" for d in saved["load_diagnostics"]), saved
        converted = json.loads(manifest.read_bytes())
        migrated = converted["workflows"][1]
        active = [e for e in migrated["control_links"] if e["source"] == decision["id"]]
        assert len(active) == 2 and {e["target"] for e in active} == {left["id"], right["id"]}
        assert len({e["output"] for e in active}) == 2
        if case == "fan_out":
            assert {e["id"] for e in active} == {e["id"] for e in edges}
        rows = value(migrated["nodes"][0], "routes")
        assert rows["type"]["element"]["version"] == 2
        by_id = {field(row, "route_id")["value"]: row for row in rows["value"]}
        by_target = {e["target"]: by_id[e["output"]] for e in active}
        assert field(by_target[left["id"]], "configured")["value"] is True
        right_row = by_target[right["id"]]
        assert field(right_row, "configured")["value"] == (case != "conflict")
        if case == "conflict":
            command(*invoke, error="MissingRequiredValue")
            field(right_row, "value")["value"] = "2"
            field(right_row, "configured")["value"] = True
            manifest.write_text(json.dumps(converted, ensure_ascii=False), encoding="utf-8")
        report = command("run", "--solution", manifest, "--workflow", old_flow["id"], "--input", "flags=1")
        assert outputs(report, decision)["branch_route"] == ("2,3" if case == "fan_out" else "2")

    replay()
    replay_bits()
    command("save", "--solution", manifest)
    model = json.loads(manifest.read_bytes())
    flow = model["workflows"][0]
    _, _, condition, branch, ok, review = flow["nodes"]
    bit_flow = model["workflows"][1]
    flags, appearance, dimension, total = bit_flow["nodes"]
    assert value(branch, "mode")["value"] == "Value" and value(flags, "mode")["value"] == "Bit"
    assert all(value(n, "routes")["type"]["element"]["version"] == 2 for n in (branch, flags))
    replay()
    replay_bits()

    for case in ("conflict", "identical", "fan_out"):
        migrate_legacy_links(case)

    # Current configuration must refuse a second direct link, even from another outlet.
    shared = {"id": identifier(), "source": flags["id"], "output": "appearance", "target": dimension["id"]}
    bit_flow["control_links"].append(shared)
    write()
    command("run", "--solution", manifest, "--workflow", bit_flow["id"], "--input", "flags=5", error="InvalidControlLink")
    bit_flow["control_links"].remove(shared)

    # Changing display numbers updates the subscribed text without changing selection or rule order.
    subscriber = next(b for b in total["bindings"] if b["target"]["id"] == "appearance")
    previous = subscriber["sources"]
    subscriber["sources"] = subscribe(bit_flow["id"], flags["id"], "branch_route", "appearance")["sources"]
    bit_flow["nodes"][1:3] = [dimension, appearance]
    write()
    merged = command("run", "--solution", manifest, "--workflow", bit_flow["id"], "--input", "flags=5")
    assert record(merged, flags)["selected_outputs"] == ["appearance", "dimension"]
    assert outputs(merged, flags)["branch_route"] == "3,2"
    assert merged["call_order"].count(total["id"]) == 1 and merged["call_order"][-1] == total["id"]
    assert outputs(merged, total)["text"] == "A=3,2;B=尺寸复核"
    bit_flow["nodes"][1:3] = [appearance, dimension]
    subscriber["sources"] = previous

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
    assert outputs(both, ok)["result_text"] == "OK"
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

    # Two different targets can share a setting.
    field(rows[1], "value")["value"] = "1"
    write()
    shared = command("replay", "--solution", manifest, "--sequence", sequence, error="IndexOutOfRange")["runs"]
    assert outputs(shared[0], branch)["branch_route"] == "5,6"
    assert [r["call_order"].count(review["id"]) for r in shared] == [1, 0, 0]
    assert [r["call_order"].count(ok["id"]) for r in shared] == [1, 0, 0]
    field(rows[1], "value")["value"] = "0"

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
    join["configuration"] = copy.deepcopy(branch["configuration"])
    join["bindings"] = copy.deepcopy(branch["bindings"])
    set_fields(join, subscribe(flow["id"], ok["id"], "result_int", "value"))
    write()
    passed, absent = command("replay", "--solution", manifest, "--sequence", sequence, error="InputUnavailable")["runs"]
    assert record(passed, join)["selected_outputs"] == ["pass"]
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
    # An export alone still selects the Group outlet, but contributes no direct module number.
    exported = copy.deepcopy(rows[0])
    field(exported, "route_id")["value"] = "exported"
    field(rows[0], "value")["value"] = "2"
    rows.append(exported)
    group_config["control_exports"][0]["source_output"] = "exported"
    write()
    only_export = command("run", "--solution", manifest, "--workflow", flow["id"], "--input", "part_index=0")
    assert record(only_export, branch)["selected_outputs"] == ["exported"]
    assert outputs(only_export, branch)["branch_route"] == ""
    assert record(only_export, group)["selected_outputs"] == ["accepted"]
    assert all(record(only_export, n)["status"] == "Skipped" for n in (ok, review))
    group_config["control_exports"][0]["source_output"] = None
    run("InvalidControlLink")


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as folder:
        root = Path(folder) / "sample"
        shutil.copytree(sys.argv[2], root, ignore=shutil.ignore_patterns("results"))
        exercise(Path(sys.argv[1]).resolve(), root)

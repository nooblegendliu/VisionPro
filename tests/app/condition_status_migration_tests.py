"""Exercise legacy condition subscriptions with the production loader, runner and saver."""

import json
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile


def exercise(cli, manifest):
    model = json.loads(manifest.read_bytes())
    flow = model["workflows"][0]
    _, _, condition, branch, follow_up, _ = flow["nodes"]
    condition["configuration"].pop("condition_status_version", None)

    def write():
        manifest.write_text(json.dumps(model, ensure_ascii=False), encoding="utf-8")
        return manifest.read_bytes()

    def command(action, *args, error=False):
        proc = subprocess.run([cli, action, "--solution", manifest, *args], capture_output=True, timeout=30)
        assert proc.returncode == int(error), (proc.returncode, proc.stderr, proc.stdout[-500:])
        return json.loads(proc.stderr if error else proc.stdout)

    def run(index=1):
        report = command("run", "--workflow", flow["id"], "--input", f"part_index={index}")
        nodes = {node["id"]: node for node in report["nodes"]}
        source = nodes[condition["id"]]
        verdict, flag, route = ("OK", 1, "pass") if index == 0 else ("NG", 0, "review")
        assert (source["status"], source["judgement"], source["module_status"]) == ("Succeeded", verdict, flag)
        assert nodes[branch["id"]]["selected_outputs"] == [route]
        assert int(next(x["value"] for x in nodes[branch["id"]]["outputs"] if x["id"] == "transfer_flag")) == flag
        return report["load_diagnostics"]

    def branch_source(node):
        return next(b for b in node["bindings"] if b["target"]["id"] == "value")["sources"][0]["value"]

    variable = {"id": "985d4a72-5a09-42a2-b1bc-a5be3bbf321d", "name": "质检结果", "type": {"kind": "int64"},
                "initial_value": {"type": {"kind": "int64"}, "value": "1"}}
    model["variables"].append(variable)
    mapping = {"output": "module_status", "scope": "global", "variable": variable["id"]}
    # Same port on a different tool and condition.result_int are both unaffected.
    branch["result_variables"] = [mapping]
    write()
    assert run() == []

    condition["result_variables"] = branch.pop("result_variables")
    branch_source(branch)["output"]["id"] = "module_status"
    # Even a skipped arm can use this result as the dynamic index of another output.
    coordinate = next(b for b in follow_up["bindings"] if b["target"]["id"] == "condition_x")
    coordinate["sources"][0]["value"]["selector"][0] = {
        "kind": "dynamic_element", "source": {"kind": "run_output", "value": branch_source(branch)}}
    original = write()
    warnings = run()
    assert run(0) == warnings
    assert len(warnings) == 3, warnings
    assert all(d["severity"] == "Warning" and condition["name"] in d["message"] and "NG" in d["message"]
               and d["location"]["workflow"] == flow["id"] for d in warnings), warnings
    by_node = {d["location"]["node"]: d for d in warnings}
    assert by_node[branch["id"]]["location"]["input"] == "value"
    assert branch["name"] in by_node[branch["id"]]["message"]
    assert by_node[follow_up["id"]]["location"]["input"] == "condition_x"
    assert "索引" in by_node[follow_up["id"]]["message"]
    assert by_node[condition["id"]]["location"]["variable"] == variable["id"]
    assert variable["name"] in by_node[condition["id"]]["message"]
    assert manifest.read_bytes() == original

    assert command("save")["load_diagnostics"] == warnings
    saved = json.loads(manifest.read_bytes())
    saved_condition, saved_branch = saved["workflows"][0]["nodes"][2:4]
    assert saved_condition["configuration"]["config_version"] == 1
    assert saved_condition["configuration"]["condition_status_version"] == 2
    assert "condition_status_version" not in saved_branch["configuration"]
    assert branch_source(saved_branch) == branch_source(branch)
    assert saved_condition["result_variables"] == [mapping]
    assert run() == []
    assert run(0) == []

    # A global binding reads the view captured at the start of each run. The next
    # run must see the preceding write, independently of the direct subscription.
    variable["initial_value"]["value"] = "-1"
    value_input = next(b for b in branch["bindings"] if b["target"]["id"] == "value")
    value_input["sources"] = [{"kind": "global_read", "value": {
        "variable": variable["id"], "required_revision": None, "selector": []}}]
    write()
    sequence = manifest.parent / "variable_check.json"
    sequence.write_text(json.dumps([{"workflow": flow["id"], "inputs": {"part_index": str(i)}}
                                    for i in (0, 1, 0)]), encoding="utf-8")
    reports = command("replay", "--sequence", sequence)["runs"]
    assert len(reports) == 3
    for report, previous in zip(reports, [-1, 1, 0]):
        consumer = next(n for n in report["nodes"] if n["id"] == branch["id"])
        assert int(next(x["value"] for x in consumer["outputs"] if x["id"] == "transfer_flag")) == previous

    condition["configuration"]["condition_status_version"] = 99
    original = write()
    assert command("save", error=True)["diagnostics"][0]["code"] == "UnsupportedSolutionContent"
    assert manifest.read_bytes() == original


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as temp:
        package = shutil.copytree(sys.argv[2], Path(temp) / "legacy", ignore=shutil.ignore_patterns("results"))
        exercise(sys.argv[1], package / "solution.json")

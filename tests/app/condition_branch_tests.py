"""Exercise direct-target routing through the production loader, saver and CLI."""

import json
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile


def exercise(cli, package):
    manifest = package / "solution.json"
    model = json.loads(manifest.read_bytes())
    flow = model["workflows"][0]
    _, _, branch, circle, line = flow["nodes"]

    def command(action, *args, error=False):
        proc = subprocess.run([cli, action, "--solution", manifest, *args], capture_output=True, timeout=30)
        assert proc.returncode == int(error), (proc.returncode, proc.stderr, proc.stdout[-500:])
        return json.loads(proc.stderr if error else proc.stdout)

    def check(run, selected, route):
        nodes = {node["id"]: node for node in run["nodes"]}
        decision = nodes[branch["id"]]
        assert (decision["status"], decision["module_status"]) == ("Succeeded", 1)
        assert decision["selected_outputs"] == selected
        outputs = {item["id"]: item["value"] for item in decision["outputs"]}
        assert outputs["branch_route"] == route and outputs["elapsed_ms"] >= 0
        for key, target, text in (("circle", circle, "圆定位成功"), ("line", line, "直线定位成功")):
            count = run["call_order"].count(target["id"])
            if key in selected:
                assert count == 1 and nodes[target["id"]]["status"] == "Succeeded"
                result = {item["id"]: item["value"] for item in nodes[target["id"]]["outputs"]}
                assert result["text"] == text and int(result["module_status"]) == 1
            else:
                assert count == 0 and nodes[target["id"]]["status"] == "Skipped"
                assert not nodes[target["id"]]["outputs"]

    def replay():
        reports = command("replay", "--sequence", package / "runs.json")["runs"]
        expected = [(["circle", "line"], "4,5"), ([], ""), (["circle"], "4"), (["line"], "5")]
        assert len(reports) == len(expected)
        for report, (selected, route) in zip(reports, expected):
            check(report, selected, route)

    replay()
    command("save")
    replay()
    # The persisted references still target the same nodes after renumbering.
    flow["nodes"][-2:] = [line, circle]
    manifest.write_text(json.dumps(model, ensure_ascii=False), encoding="utf-8")
    check(command("run", "--workflow", flow["id"]), ["circle", "line"], "5,4")
    flow["control_links"].pop()
    manifest.write_text(json.dumps(model, ensure_ascii=False), encoding="utf-8")
    failure = command("run", "--workflow", flow["id"], error=True)
    assert any(d["code"] == "InvalidControlLink" and d["location"]["node"] == branch["id"]
               and d["location"]["parameter"] == "rows" for d in failure["diagnostics"]), failure


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as temp:
        exercise(sys.argv[1], shutil.copytree(sys.argv[2], Path(temp) / "branch"))

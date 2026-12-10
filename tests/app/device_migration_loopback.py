"""Check address migration without allowing retired PLC nodes to contact either device."""
import json
from pathlib import Path
import subprocess
import sys
import tempfile

from communication_cli_tests import serving


def field(record, name):
    return next(item["value"] for item in record["value"] if item["id"] == name)


def main():
    cli, migrator, legacy = (Path(arg).resolve() for arg in sys.argv[1:])
    with tempfile.TemporaryDirectory() as scratch, serving("modbus") as chosen, serving("modbus") as other:
        old = Path(scratch, "old")
        old.mkdir()
        source = json.loads(legacy.read_bytes())
        field(source["resources"][0]["location"]["configuration"], "port")["value"] = str(chosen.server_address[1])
        old_manifest = old / "solution.json"
        old_manifest.write_text(json.dumps(source, ensure_ascii=False), encoding="utf-8")
        original = old_manifest.read_bytes()
        flow = source["workflows"][0]
        blocked = subprocess.run([cli, "run", "--solution", old_manifest, "--workflow", flow["id"]],
                                 capture_output=True, timeout=12)
        assert blocked.returncode != 0 and json.loads(blocked.stderr)["stage"] == "device_migration", blocked.stderr
        targets = [Path(scratch, "migrated"), Path(scratch, "new")]
        for target, choice in zip(targets, ("bind-plc", "new-plc")):
            result = subprocess.run([migrator, old, target, choice, str(other.server_address[1])],
                                    capture_output=True, timeout=12)
            assert result.returncode == 0, result.stderr
        assert old_manifest.read_bytes() == original
        assert chosen.connections == other.connections == 0 and not chosen.requests and not other.requests
        identities = []
        for target in targets:
            manifest = target / "solution.json"
            saved = json.loads(manifest.read_bytes())
            assert saved["device_format_version"] == 2
            device = saved["resources"][0]
            config = device["location"]["configuration"]
            assert field(config, "managed")["value"] is True
            rows = field(config, "addresses")["value"]
            assert len(rows) == 2
            identities.append({device["id"], *(field(row, "id")["value"] for row in rows)})
            if target == targets[0]:
                imported, = saved["send_definitions"]
                writer = saved["workflows"][0]["nodes"][0]
                assert imported["device"] == writer["resources"][0]["resource"]["id"] == device["id"]
                reference = next(b for b in writer["bindings"] if b["target"]["id"] == "plc_address_id")
                assert imported["address"] == reference["sources"][0]["value"]["value"]
            original_target = manifest.read_bytes()
            blocked = subprocess.run([cli, "run", "--solution", manifest, "--workflow", flow["id"]],
                                     capture_output=True, timeout=12)
            assert blocked.returncode != 0, blocked.stdout
            assert any(d["code"] == "UnknownTool" for d in json.loads(blocked.stderr)["diagnostics"]), blocked.stderr
            assert manifest.read_bytes() == original_target
        assert identities[0].isdisjoint(identities[1])
        assert chosen.connections == other.connections == 0 and not chosen.requests and not other.requests


if __name__ == "__main__":
    main()

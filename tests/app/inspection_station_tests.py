"""Verify tray results and fault isolation using real CLI processes and loopback TCP."""

import hashlib
import json
from pathlib import Path
import shutil
import socket
import subprocess
import sys
import tempfile

from blob_analysis_tests import outputs
import inspection_station_plc as plc
from solution_preflight_loopback import collect


def parameters(node):
    return {b["target"]["id"]: b["sources"][0]["value"]["value"] for b in node["bindings"]
            if b["target"]["kind"] == "parameter" and b["sources"][0]["kind"] == "constant"}


def check_station(model, cases):
    flow, = model["workflows"]
    assert flow["enabled"] and not flow["interface"]["inputs"]
    assert model["graph"] == {"entries": [flow["id"]], "links": [], "bindings": []}
    source, threshold, blob, _, archive, _ = flow["nodes"]
    parts = [c["part_id"] for c in cases]
    assert parts == [f"P{i:04d}" for i in range(1, 7)], parts
    origin = parameters(source)
    assert origin["auto_next"] and origin["stop_at_end"]
    assert [v["value"] for v in origin["source_names"]] == parts
    resources = model["resources"]
    sequence, = (r["location"] for r in resources if r["kind"] == "directory_sequence")
    assert sequence["sort"] == "explicit_order" and sequence["missing"] == "fail" and sequence["initial_index"] == "0"
    paths = sequence["selection"]["files"]
    assert all(p["base"] == "solution_directory" for p in paths)
    original = [f"images/{p}.png" for p in parts]
    assert origin["embed_images"] and [c["image"] for c in cases] == original
    if "embedded_sha256" in sequence:
        assert [item["value"] for item in origin["import_paths"]] == original
        assert len(sequence["embedded_sha256"]) == len(paths) == len(parts)
        for i, item in enumerate(paths):
            path = Path(item["path"])
            assert not path.is_absolute() and ".." not in path.parts and path.name == Path(original[i]).name
            assert path.parent.name == str(i + 1) and path.parts[0].startswith("images-")
    else:
        assert [p["path"] for p in paths] == original
    binary = parameters(threshold)
    assert binary["method"] == "Hard" and (int(binary["low_threshold"]), int(binary["high_threshold"])) == (0, 50)
    settings = parameters(blob)
    assert settings["threshold_method"] == "None" and settings["connectivity"] == "Eight"
    assert settings["area_filter_enabled"] and (settings["area_min"], settings["area_max"]) == (5, 307200)
    for name, low, high in (("count", 3, 3), ("area", 3200, 4000), ("total_area", 10000, 11600)):
        assert settings[f"judge_{name}_enabled"] is True, name
        bounds = tuple(float(settings[f"judge_{name}_{key}"]) for key in ("min", "max"))
        assert bounds == (low, high), (name, bounds)
    assert settings["judge_count_source"] == "Eligible"
    assert int(settings["max_results"]) >= max(c["count"] for c in cases)

    # Check destinations before even invoking save. Only the temporary copy may be written.
    storage = parameters(archive)
    assert storage["sync_storage"] and storage["save_rendered"] and not storage.get("ftp_enabled")
    for resource in resources:
        if resource["kind"] == "output_path":
            path = resource["location"]["directory"]
            assert path["base"] == "solution_directory" and path["path"] in {
                "results/OK", "results/NG", "results/unclassified"}, path
    device, = (r["location"] for r in resources if r["kind"] == "device")
    fields = {f["id"]: f["value"] for f in device["configuration"]["value"]}
    if device["adapter"] != "visionpro.tcp" or fields["host"]["value"] != "127.0.0.1":
        raise AssertionError("The inspection fixture requires one loopback TCP client")
    assert all(fields[name]["value"] for name in ("enabled", "managed", "auto_reconnect"))
    return sequence, fields["port"]


def check_measurements(root, flow, run, case):
    part, verdict = case["part_id"], case["product"]
    count, area = case["count"], case["area"]
    message = f"SN={part},RESULT={verdict},COUNT={count},AREA={area:.3f}\r\n"
    source, _, blob, formatted = [outputs(run, node) for node in flow["nodes"][:4]]
    assert source["file_name"] == part and Path(source["file_path"]) == root / case["stored_image"], part
    assert (int(source["image_width"]), int(source["image_height"])) == (640, 480), part
    assert int(source["pixel_format"]) == 0x01080001, part  # Mono8
    assert int(blob["candidate_count"]) == count + 1, part  # One isolated noise pixel per tray.
    assert blob["truncated"] is False and blob["eligible_count"] == blob["count"] == str(count), part
    assert blob["total_area"] == area and blob["judgement_text"] == verdict, part
    assert blob["areas"] == case["areas"] and list(map(int, blob["item_statuses"])) == case["item_statuses"], part
    assert len(blob["items"]) == len(case["areas"]) == len(case["item_statuses"]) == count, part
    for item, size, status in zip(blob["items"], case["areas"], case["item_statuses"]):
        assert item["area"] == size and int(item["item_status"]) == status, (part, item)
        assert item["item_judgement"]["member"] == ("OK" if status else "NG"), (part, item)
    assert next(n for n in run["nodes"] if n["id"] == flow["nodes"][2]["id"])["judgement"] == verdict, part
    assert set(formatted) == {"text", "module_status", "elapsed_ms"} and formatted["text"] == message, part
    assert int(formatted["module_status"]) == 1 and formatted["elapsed_ms"] >= 0, part
    return message


def check_archive(root, archive, case):
    part, verdict = case["part_id"], case["product"]
    path = Path(archive["rendered_path"]) / archive["rendered_name"]
    assert path.parent == root / "results" / verdict and path.name.startswith(f"{part}-{verdict}-"), path
    assert path.suffix.lower() == ".png" and path.is_file(), path
    encoded = path.read_bytes()
    assert encoded.startswith(b"\x89PNG\r\n\x1a\n") and encoded.endswith(b"IEND\xaeB\x60\x82"), path
    assert (archive["image"]["width"], archive["image"]["height"]) == (640, 480), part
    return path


def check_case(root, flow, run, case, *, fc16=False):
    part, verdict = case["part_id"], case["product"]
    count, area = case["count"], case["area"]
    assert run["status"] == "Succeeded", part
    assert all(n["status"] == "Succeeded" and len(n["attempts"]) == 1 for n in run["nodes"]), part
    assert run["workflow"] == flow["id"] and run["call_order"] == [node["id"] for node in flow["nodes"]]
    message = check_measurements(root, flow, run, case)
    public = run["public_result"]["outputs"]
    assert len(public) == 5 and all(p["status"] == "Produced" for p in public), public
    assert {p["id"]: p["value"] for p in public} == {
        "part_id": part, "product": {"schema": "visionpro.judgement", "version": 1, "member": verdict},
        "count": str(count), "area": area, "message": message}, public

    archive, sent = [outputs(run, node) for node in flow["nodes"][4:]]
    path = check_archive(root, archive, case)
    assert sent["sent_count"] == "1" and sent["skipped_count"] == "0", part
    receipt = sent["receipt"]
    item, = receipt["items"]
    assert receipt["destination"] == "device" and item["state"] == "sent", receipt
    wire = message.encode()
    if fc16:
        assert receipt["bytes_sent"] is None and receipt["payload"] is None, receipt
        assert item["row_id"] == "data.message" and item["summary"] == f"块写已确认，地址 24，值 {message}", item
    else:
        assert bytes.fromhex(receipt["payload"]["hex"]) == wire, (part, receipt)
        assert int(receipt["bytes_sent"]) == receipt["payload"]["size"] == len(wire), receipt
    transport = "FC16 confirmed" if fc16 else f"TCP={len(wire)} bytes"
    print(f"{part} {case['scenario']} {verdict} count={count} area={area} {path.name} {transport}")
    return path, wire


def command(cli, root, action, *, error=None):
    args = [cli, action, "--solution", root / "solution.json"]
    if action == "replay":
        args.extend(["--sequence", root / "runs.json"])
    result = subprocess.run(args, capture_output=True, timeout=30)
    assert result.returncode == (1 if error else 0), (args, result.returncode, result.stderr.decode("utf-8", "replace"))
    if error:
        failure = json.loads(result.stderr)
        primary = failure["diagnostics"][0]
        assert primary["severity"] == "Error" and primary["code"] == error, failure
        if error == "ResourceNotFound":
            assert failure["stage"] == "load" and not result.stdout, failure
            assert "P0002.png" in primary["message"], primary
            return None
        assert failure["stage"] == ("execute" if action == "replay" else "solution"), failure
    report = json.loads(result.stdout)
    if error:
        assert report["runs"][-1]["diagnostics"] == failure["diagnostics"], failure
        if action == "run-solution":
            assert report["status"] == report["runs"][-1]["status"] and report["diagnostics"] == failure["diagnostics"]
    return report


def check_failure(root, flow, run, case, error):
    # Only a completed prefix can supply measurements. Never publish a partial product.
    index = {"InvalidImage": 0, "SolutionIoFailure": 4, "SourceTimedOut": 5,
             "ExternalEffectUnknown": 5, "IndexOutOfRange": 5}[error]
    status = "TimedOut" if error == "SourceTimedOut" else "Failed"
    ids = [n["id"] for n in flow["nodes"]]
    assert run["workflow"] == flow["id"] and run["status"] == status, error
    assert run["call_order"] == ids[:index + 1], run["call_order"]
    public = run["public_result"]["outputs"]
    assert len(public) == 5 and {p["id"] for p in public} == {"part_id", "product", "count", "area", "message"}
    assert all(p["status"] == "NotProduced" and p["reason"] == status and "value" not in p for p in public), public
    nodes = {n["id"]: n for n in run["nodes"]}
    for key in ids[:index]:
        assert nodes[key]["status"] == "Succeeded" and len(nodes[key]["attempts"]) == 1, key
    failed = nodes[ids[index]]
    attempt, = failed["attempts"]
    assert failed["attempt"] == attempt["attempt"] == "0", attempt
    assert failed["status"] == attempt["status"] == status and failed["judgement"] == "NotEvaluated", error
    assert failed["diagnostics"][0]["code"] == error, failed["diagnostics"]
    expected = {} if error == "InvalidImage" else {"module_status": "0"}
    assert outputs(run, flow["nodes"][index]) == expected, error
    for key in ids[index + 1:]:
        skipped = nodes[key]
        assert skipped["status"] == "Skipped" and skipped["skip_reason"] == "FailFast", key
        assert not skipped["attempts"] and not skipped["outputs"] and skipped["judgement"] is None, key
    primary = run["diagnostics"][0]
    call = primary["location"]["call"]
    assert call == {"node": failed["id"], "run": run["run"], "scope": failed["scope"],
                    "invocation": failed["invocation"]}, primary
    if error != "InvalidImage":
        check_measurements(root, flow, run, case)
    if index == 5:
        assert primary["operation_key"] == dict(call, session=run["session"]), primary
        unknown = [d for d in run["diagnostics"] if d["code"] == "ExternalEffectUnknown"]
        if error == "IndexOutOfRange":
            assert not unknown, run["diagnostics"]
        else:
            assert len(unknown) == 1 and unknown[0]["operation_key"] == primary["operation_key"], unknown
        return check_archive(root, outputs(run, flow["nodes"][4]), case)
    return None


def exercise_failure(cli, template, cases, error, reference):
    root = shutil.copytree(template, template.with_name(error), ignore=shutil.ignore_patterns("results"))
    manifest = root / "solution.json"
    model = json.loads(manifest.read_bytes())
    flow, = model["workflows"]
    sequence, port = check_station(model, cases)
    first, second = cases[:2]
    image = root / second["stored_image"]
    blocker = root / "results" / second["product"]
    if error == "InvalidImage":
        image.write_bytes(b"corrupt image")
        # Exercise the decoder, independently of the package integrity check.
        sequence["embedded_sha256"][1] = hashlib.sha256(image.read_bytes()).hexdigest()
    elif error == "ResourceNotFound":
        image.unlink()
    elif error == "SolutionIoFailure":
        blocker.parent.mkdir()
        blocker.write_bytes(b"not a directory")

    with socket.socket() as server:
        # Bind without listening on the offline path to keep the port reserved.
        server.bind(("127.0.0.1", 0))
        if error != "SourceTimedOut":
            server.listen()
        port["value"] = str(server.getsockname()[1])
        sequence["initial_index"] = "1"
        manifest.write_text(json.dumps(model, ensure_ascii=False), encoding="utf-8")
        report = command(cli, root, "run-solution", error=error)
        expected_images = set()
        if report is not None:
            run, = report["runs"]
            retained = check_failure(root, flow, run, second, error)
            if retained:
                assert retained.read_bytes() == reference.read_bytes(), retained
                expected_images.add(retained)
        if error != "SourceTimedOut":
            packets = collect(server)
            assert not any(packets), packets
            if error == "ResourceNotFound":
                assert not packets, packets
        assert set((root / "results").rglob("*.png")) == expected_images, error
        if error == "SolutionIoFailure":
            assert blocker.read_bytes() == b"not a directory"
        status = report["status"] if report else "load rejected"
        tcp = "offline, ExternalEffectUnknown" if error == "SourceTimedOut" else "0 bytes"
        print(f"run-solution P0002 {error} ({status}) exit=1 public=0 PNG={len(expected_images)} TCP={tcp}")

        if error in ("InvalidImage", "SolutionIoFailure"):
            # The six-step replay must stop on P0002 without reusing P0001's OK or starting P0003.
            sequence["initial_index"] = "0"
            manifest.write_text(json.dumps(model, ensure_ascii=False), encoding="utf-8")
            good, bad = command(cli, root, "replay", error=error)["runs"]
            assert good["session"] == bad["session"] and good["snapshot"] == bad["snapshot"]
            assert good["run"] != bad["run"]
            path, wire = check_case(root, flow, good, first)
            check_failure(root, flow, bad, second, error)
            assert collect(server) == [wire], error
            assert set((root / "results").rglob("*.png")) == {path}, error
            if error == "SolutionIoFailure":
                assert blocker.read_bytes() == b"not a directory"
            print(f"replay P0001 OK -> P0002 {error} stopped, one PNG and one TCP message")


def exercise_plc(cli, template, cases, references, fault):
    root = shutil.copytree(template, template.with_name("plc-" + fault), ignore=shutil.ignore_patterns("results"))
    manifest = root / "solution.json"
    model = json.loads(manifest.read_bytes())
    flow, = model["workflows"]
    sequence, _ = check_station(model, cases)
    with socket.create_server(("127.0.0.1", 0)) as server:
        plc.configure(model, server.getsockname()[1])
        if fault == "confirmed":
            action, error = "replay", None
            messages = [wire for _, wire in references]
        else:
            sequence["initial_index"] = "1"
            action = "run-solution"
            error = "IndexOutOfRange" if fault == "reject" else "ExternalEffectUnknown"
            messages = [references[1][1]]
        manifest.write_text(json.dumps(model, ensure_ascii=False), encoding="utf-8")
        report = plc.exchange(server, lambda: command(cli, root, action, error=error), messages, fault)

    if error:
        run, = report["runs"]
        retained = check_failure(root, flow, run, cases[1], error)
        assert retained.read_bytes() == references[1][0].read_bytes()
        assert set((root / "results").rglob("*.png")) == {retained}
        diagnostic, = run["diagnostics"]
        external = diagnostic["external"]
        assert external["provider"] == "visionpro.modbus.tcp", diagnostic
        if fault == "lost-ack":
            assert external["operation"] == "SourceTimedOut", diagnostic
        elif fault == "wrong-address":
            assert external["operation"] == "modbus.echo.address" and external["raw_code"] == "25", diagnostic
            assert "FC16" in diagnostic["message"] and "FC06" not in diagnostic["message"], diagnostic
        elif fault == "wrong-count":
            assert external["operation"] == "modbus.echo.value" and external["raw_code"] == "31", diagnostic
        else:
            assert external["provider_domain"] == "modbus.exception" and external["raw_code"] == "2", diagnostic
            assert external["operation"] == "FC16", diagnostic
        print(f"P0002 {error} {external['operation']} attempt=0 no receipt, PNG retained")
    else:
        assert len(report["runs"]) == len(cases)
        saved = set()
        for run, case, (reference, _) in zip(report["runs"], cases, references):
            path, _ = check_case(root, flow, run, case, fc16=True)
            assert path.read_bytes() == reference.read_bytes(), path
            saved.add(path)
        assert set((root / "results").rglob("*.png")) == saved


def exercise(cli, sample, root):
    shutil.copytree(sample, root, ignore=shutil.ignore_patterns("results"))
    manifest = root / "solution.json"
    cases = json.loads((root / "cases.json").read_bytes())["cases"]

    with socket.create_server(("127.0.0.1", 0)) as server:
        model = json.loads(manifest.read_bytes())
        _, port = check_station(model, cases)
        assert int(port["value"]) == 19124
        port["value"] = str(server.getsockname()[1])
        manifest.write_text(json.dumps(model, ensure_ascii=False), encoding="utf-8")
        result = command(cli, root, "save")
        assert result["status"] == "Committed", result
        assert not collect(server) and not list((root / "results").rglob("*.png"))
        model = json.loads(manifest.read_bytes())
        sequence, port = check_station(model, cases)
        for case, item, digest in zip(cases, sequence["selection"]["files"], sequence["embedded_sha256"], strict=True):
            case["stored_image"] = item["path"]
            data = (root / case["stored_image"]).read_bytes()
            assert data == (root / case["image"]).read_bytes() and hashlib.sha256(data).hexdigest() == digest
        assert int(port["value"]) == server.getsockname()[1]
        flow, = model["workflows"]
        replay_root = shutil.copytree(root, root.with_name("replay"))
        print("run-solution: one solution report per starting index")
        saved = {}
        for index, case in enumerate(cases):
            if index:
                sequence["initial_index"] = str(index)
                manifest.write_text(json.dumps(model, ensure_ascii=False), encoding="utf-8")
            report = command(cli, root, "run-solution")
            assert report["status"] == "Succeeded", case["part_id"]
            run, = report["runs"]
            path, wire = check_case(root, flow, run, case)
            assert collect(server) == [wire], case["part_id"]
            saved[case["part_id"]] = path
            assert len(set(saved.values())) == index + 1, case["part_id"]
            assert set((root / "results").rglob("*.png")) == set(saved.values()), case["part_id"]

        print("replay: six workflow calls in one session")
        runs = command(cli, replay_root, "replay")["runs"]
        assert len(runs) == len(cases), len(runs)
        assert len({(run["session"], run["snapshot"]) for run in runs}) == 1
        assert len({run["run"] for run in runs}) == len(cases)
        checked = [check_case(replay_root, flow, run, case) for run, case in zip(runs, cases)]
        for case, (path, _) in zip(cases, checked):
            assert path.read_bytes() == saved[case["part_id"]].read_bytes(), case["part_id"]
        # Compare the entire TCP stream, independent of how recv split the CRLF lines.
        assert collect(server) == [b"".join(wire for _, wire in checked)]
        files = set((replay_root / "results").rglob("*.png"))
        assert len(files) == len(cases) and files == {path for path, _ in checked}, files

    for error in ("InvalidImage", "ResourceNotFound", "SolutionIoFailure", "SourceTimedOut"):
        exercise_failure(cli, replay_root, cases, error, saved[cases[1]["part_id"]])
    for fault in ("confirmed", "lost-ack", "wrong-address", "wrong-count", "reject"):
        exercise_plc(cli, replay_root, cases, checked, fault)


if __name__ == "__main__":
    sys.stdout.reconfigure(encoding="utf-8")
    with tempfile.TemporaryDirectory() as folder:
        # Windows TEMP can use an 8.3 alias while the CLI reports the full path.
        exercise(Path(sys.argv[1]).resolve(), Path(sys.argv[2]).resolve(), Path(folder).resolve() / "station")

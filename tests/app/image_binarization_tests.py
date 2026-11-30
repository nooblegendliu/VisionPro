"""Run the three production nodes and read the saved Mono8 BMP from disk."""

import copy
import json
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile

from image_output_cli_tests import binding, constant, subscribe


ENUMS = {
    "method": [("Hard", "硬阈值二值化"), ("Mean", "均值二值化"), ("Gaussian", "高斯二值化"),
               ("Sauvola", "Sauvola二值化"), ("Auto", "自动"), ("Legacy", "旧版单阈值")],
    "comparison": [("GreaterEqual", "≥"), ("LessEqual", "≤"), ("Equal", "="), ("NotEqual", "≠")],
    "polarity": [("Bright", "亮于背景"), ("Dark", "暗于背景")],
    "outside": [("Black", "黑色"), ("Original", "原图")],
    "roi_mode": [("Geometry", "图形类型"), ("Image", "图像类型")],
}


def parameter(name, value):
    if name not in ENUMS:
        return constant(name, value)
    enum = {"kind": "enum", "schema": "visionpro.image.threshold." + name, "version": 1,
            "members": [{"id": key, "display_name": label} for key, label in ENUMS[name]]}
    return binding("parameter", name, {"kind": "constant", "value": {"type": enum, "value": value}})


def read_mono_bmp(path):
    data = path.read_bytes()
    assert data[:2] == b"BM", path
    offset = struct.unpack_from("<I", data, 10)[0]
    dib, width, height, planes, bpp, compression = struct.unpack_from("<IiiHHI", data, 14)
    assert (width, abs(height), planes, bpp, compression) == (19, 9, 1, 8, 0)
    palette = data[14 + dib:offset]
    assert all(palette[i * 4:i * 4 + 3] == bytes([i]) * 3 for i in range(256))
    stride = (width + 3) & ~3
    rows = [data[offset + y * stride:offset + y * stride + width] for y in range(abs(height))]
    return b"".join(reversed(rows) if height > 0 else rows)


def slot_map(node):
    return {slot["id"]: slot["value"] for slot in node["outputs"] if slot["status"] == "Produced"}


class Chain:
    def __init__(self, cli, folder):
        self.cli = cli
        self.folder = folder
        self.manifest = folder / "solution.json"
        self.template = json.loads(self.manifest.read_bytes())

    def run(self, settings, roi=None, output_port="binary", inherit_shield=False,
            mask_from=None, receiver_settings=None, config_version=3, expect_missing_port=False):
        solution = copy.deepcopy(self.template)
        flow = solution["workflows"][0]
        source, threshold, output = flow["nodes"]
        threshold["configuration"]["config_version"] = config_version
        threshold["bindings"] = [b for b in threshold["bindings"] if b["target"]["id"] in ("roi", "image")]
        threshold["bindings"].extend(parameter(k, v) for k, v in settings.items())
        region = next(b["sources"][0]["value"]["value"] for b in threshold["bindings"] if b["target"]["id"] == "roi")
        if roi:
            region.update(roi)
        producer = threshold
        if inherit_shield or mask_from:
            receiver = copy.deepcopy(threshold)
            receiver["id"] = "b45b6fb3-6505-455b-ba03-000000000014"
            receiver["name"] = "继承屏蔽区" if inherit_shield else "图像类型检测区"
            receiver_roi = next(b for b in receiver["bindings"] if b["target"]["id"] == "roi")
            if inherit_shield:
                receiver_roi["sources"][0]["value"]["value"]["exclusions"] = []
                receiver["bindings"].append(subscribe(flow["id"], threshold["id"], "shield_string", "shield_source"))
            else:
                receiver["bindings"] = [b for b in receiver["bindings"] if b["target"]["id"] in ("image", "roi")]
                receiver["bindings"].extend(parameter(k, v) for k, v in receiver_settings.items())
                receiver["bindings"].append(parameter("roi_mode", "Image"))
                mask_node = source if mask_from == "image" else threshold
                receiver["bindings"].append(subscribe(flow["id"], mask_node["id"], mask_from, "mask_source"))
            flow["nodes"].insert(2, receiver)
            flow["control_links"][-1]["target"] = receiver["id"]
            flow["control_links"].append({"id": "b45b6fb3-6505-455b-ba03-000000000023",
                                         "source": receiver["id"], "output": None, "target": output["id"]})
            producer = receiver
        output["bindings"] = [b for b in output["bindings"] if b["target"]["id"] != "image"]
        output["bindings"].append(subscribe(flow["id"], producer["id"], output_port, "image"))
        self.manifest.write_text(json.dumps(solution, ensure_ascii=False), encoding="utf-8")
        prior_files = set((self.folder / "results").glob("*.bmp")) if expect_missing_port else None
        process = subprocess.run([self.cli, "run", "--solution", self.manifest, "--workflow", flow["id"]],
                                 capture_output=True, timeout=30)
        if expect_missing_port:
            assert process.returncode != 0 and output_port.encode() in process.stdout + process.stderr, (
                process.stdout, process.stderr)
            assert set((self.folder / "results").glob("*.bmp")) == prior_files
            return
        assert process.returncode == 0, (process.stdout.decode(), process.stderr.decode())
        report = json.loads(process.stdout)
        assert report["status"] == "Succeeded", report
        nodes = {node["id"]: slot_map(node) for node in report["nodes"]}
        assert nodes[source["id"]]["file_name"] == "gray-levels.png"
        fields = nodes[producer["id"]]
        assert tuple(int(fields[k]) for k in ("image_width", "image_height", "pixel_format")) == (19, 9, 17301505)
        mask_fields = ("mask_width", "mask_height", "mask_pixel_format")
        if (receiver_settings or settings).get("output_mask", True):
            assert tuple(int(fields[k]) for k in mask_fields) == (19, 9, 17301505)
            assert "mask_image" in fields
        else:
            assert not fields.keys() & {"mask_image", *mask_fields}
        if mask_from:
            assert "effective_roi" not in fields
        assert fields["module_status"] == "1" and float(fields["elapsed_ms"]) >= 0
        receipt = nodes[output["id"]]
        path = Path(receipt["original_path"]) / receipt["original_name"]
        assert path.parent.samefile(self.folder / "results")
        saved = read_mono_bmp(path)
        if output_port == "binary":
            assert saved == bytes.fromhex(fields["image_data"]["hex"])
        return saved


def exercise(chain):
    width, height = 19, 9
    gray = bytearray(([20] * 4 + [100] * 11 + [220] * 4) * height)
    dark, bright, flat = 4 * width + 7, 4 * width + 11, width + 8
    gray[dark], gray[bright] = 20, 220
    hard = {"method": "Hard", "low_threshold": 50, "high_threshold": 150}
    expected = bytes(255 if value == 100 else 0 for value in gray)
    assert chain.run(hard) == expected
    assert chain.run({**hard, "low_threshold": 150, "high_threshold": 50}) == bytes(255 - v for v in expected)
    assert chain.run({"method": "Auto"}) == bytes(255 if value == 220 else 0 for value in gray)
    for settings, sampled in [
        ({"method": "Mean", "kernel_width": 3, "kernel_height": 3, "offset": 10}, (0, 255, 0)),
        ({"method": "Gaussian", "gaussian_kernel": 3, "comparison": "LessEqual", "offset": -10}, (255, 0, 0)),
        ({"method": "Sauvola", "sauvola_width": 3, "sauvola_height": 3, "polarity": "Dark"}, (255, 0, 0)),
    ]:
        saved = chain.run(settings)
        assert set(saved) == {0, 255}
        assert (saved[dark], saved[bright], saved[flat]) == sampled, settings

    # A one-pixel window and dark polarity classify the entire sample as background.
    old_sauvola = {"method": "Sauvola", "kernel_width": 1, "kernel_height": 1, "polarity": "Dark"}
    new_sauvola = {"method": "Sauvola", "sauvola_width": 1, "sauvola_height": 1, "polarity": "Dark"}
    assert chain.run(old_sauvola, config_version=2) == chain.run(new_sauvola) == bytes(len(gray))

    def rect(x, y, w, h):
        return {"kind": "primitive", "coordinate_frame": "binarization.image", "unit": "pixel",
                "local_direction_radians": 0, "transform": None,
                "geometry": {"kind": "axis_aligned_rect", "x": x, "y": y, "width": w, "height": h}}

    roi = {"source": rect(2, 1, 15, 7), "exclusions": [rect(6, 3, 3, 3)]}
    mask = bytes(255 if 2 <= x < 17 and 1 <= y < 8 and not (6 <= x < 9 and 3 <= y < 6) else 0
                 for y in range(height) for x in range(width))
    assert chain.run(hard, roi, "mask_image") == mask
    assert chain.run(hard, roi, "mask_image", inherit_shield=True) == mask
    chain.run({**hard, "output_mask": False}, roi, "mask_image", expect_missing_port=True)
    assert chain.run(hard, roi) == bytes(value if m else 0 for value, m in zip(expected, mask))
    preserved = chain.run({**hard, "outside": "Original"}, roi)
    assert preserved == bytes(value if m else raw for value, m, raw in zip(expected, mask, gray))

    # A second real threshold node receives either membership or foreground from the first.
    # Select every intensity so the receiver's output exposes its detection domain exactly.
    all_white = {"method": "Hard", "low_threshold": 0, "high_threshold": 255}
    assert chain.run(hard, roi, mask_from="mask_image", receiver_settings=all_white) == mask
    assert chain.run(hard, mask_from="binary", receiver_settings=all_white) == expected
    assert chain.run(hard, mask_from="binary", receiver_settings={**all_white, "outside": "Original",
                     "output_mask": False}) == bytes(255 if m else raw for m, raw in zip(expected, gray))
    # The raw source has only 20, 100, and 220: all are nonzero members.
    assert chain.run(hard, mask_from="image", receiver_settings=all_white) == bytes([255]) * len(gray)


if __name__ == "__main__":
    with tempfile.TemporaryDirectory(prefix="visionpro-binarization-") as scratch:
        folder = Path(scratch) / "solution"
        shutil.copytree(sys.argv[2], folder, ignore=shutil.ignore_patterns("results"))
        exercise(Chain(Path(sys.argv[1]).resolve(), folder))

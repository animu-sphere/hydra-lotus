#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Opt-in LOTUS-TRANSPORT-02 static controls. Run from the repository root."""

import argparse
import json
import math
from pathlib import Path
from statistics import median

import performance_baseline as baseline
from quality_curve import read_pfm, require, total_ms

SCENES = ("cornell-v1", "many-lights-v1")
STARTS = (65536, 131072, 196608)
SPP = (4, 16, 64)
MODES = ("reference", "wavefront")


def cells():
    for scene in SCENES:
        for start in (0, 4096):
            yield scene, "reference", start, 4096, 1
        for spp in SPP:
            for i, start in enumerate(STARTS):
                for mode in (MODES if i % 2 == 0 else MODES[::-1]):
                    yield scene, mode, start, spp, 2


def directory(root, scene, mode, start, spp):
    return root / scene / f"{mode}-{start}-{spp}"


def capture(root, executable, label, *, campaign=None):
    root.mkdir(parents=True)
    for scene, mode, start, spp, runs in (cells() if campaign is None else campaign):
        capture_cell(root, executable, label, scene, mode, start, spp, runs)


def capture_cell(root, executable, label, scene, mode, start, spp, runs):
    path = directory(root, scene, mode, start, spp)
    path.parent.mkdir(exist_ok=True)
    manifest = baseline.load_manifest(Path("validation/performance-workloads.json"))
    manifest["settings"].update(frames=spp, runs=runs, warmup=8, size=128)
    manifest["workloads"] = [scene]
    source = path.with_suffix(".json")
    source.write_text(json.dumps(manifest), encoding="utf-8")
    code = baseline.main(["--manifest", str(source), "--output", str(path),
                          "--headless", str(executable), "--label", label,
                          "--integrator", mode, "--sample-index", str(start),
                          "--clocks", "unlocked", "--gpu-telemetry", "nvidia-smi"])
    if code:
        raise SystemExit(code)


def metrics(images, target, size=128):
    """Each image is one independent stream, never a timing repetition."""
    count = len(images)
    require(count >= 2 and size > 0 and size % 16 == 0 and len(target) == size * size * 3
            and all(len(image) == len(target) for image in images), "invalid population")
    tiles = [0.] * (size // 16) ** 2
    bias = [0.] * 3
    variance = 0.
    for i, values in enumerate(zip(*images)):
        y, x = divmod(i // 3, size)
        mean = sum(values) / count
        bias[i % 3] += mean - target[i]
        variance += sum((v - mean) ** 2 for v in values) / (count - 1)
        tiles[y // 16 * (size // 16) + x // 16] += sum(
            (v - target[i]) ** 2 for v in values) / count
    return {"mse": sum(tiles) / len(target), "worst_tile_mse": max(tiles) / (16 * 16 * 3),
            "bias_rgb": [v / (size * size) for v in bias], "variance": variance / len(target)}


def load(path):
    return json.loads(path.read_text(encoding="utf-8"))


def checkpoint(curve, threshold):
    """First checkpoint of the final consecutive stretch below the threshold."""
    hit = None
    for point in curve:
        if point["mse"] > threshold:
            hit = None
        elif hit is None:
            hit = point
    return hit


def target_time(curve, threshold):
    hit = checkpoint(curve, threshold)
    return hit["gpu_total_ms"] if hit else None


def measure(path, scene, mode, start, spp, runs, identity, *, reuse=None):
    run = load(path / "run.json")
    require(run["status"] == "pass" and len(run["runs"]) == runs, "incomplete capture")
    attempts = []
    for i, entry in enumerate(run["runs"]):
        report = path / entry["report"]
        settings = dict(size=128, frames=spp, warmup=8, sample_index=start)
        digest = baseline.check_report(report, "headless", scene, mode, settings)["image_sha256"]
        require(entry["run"] == i and entry["status"] == "pass" and
                digest == entry["image_sha256"] == run["runs"][0]["image_sha256"],
                "changed image or inconsistent repetition")
        data = load(report)
        proc = data["procedure"]
        require(proc["max_bounces"] == 64 and proc["samples_per_frame"] == 1
                and proc["light_grid"] is None, "transport settings changed")
        m = data["scenes"][0]["measurements"]
        require(m.get("gi_reuse") == reuse, "unexpected GI reuse mode")
        gpu = load(path / entry["gpu_telemetry"]["report"])
        require(gpu["status"] == "available" and len(gpu["devices"]) == 1,
                "expected telemetry from one device")
        device = next(iter(gpu["devices"].values()))
        current = dict(build=data["build"], device=m["device"], driver=device["driver_version"],
                       clocks=run["clock_conditions"])
        require(not identity or current == identity, "mixed build or device")
        identity.update(current)
        clocks = [s["devices"][0]["graphics_clock_mhz"] for s in gpu["samples"]
                  if s["phase"] == "process_window"]
        attempt = {"gpu_ms": total_ms(m["gpu_frame_ms"], spp),
                   "clock_mhz": median(clocks) if clocks else None,
                   "device_mib_max": device["ranges"]["device_memory_used_mib"]["max"],
                   "pool_bytes": m["scene_pool_reserved_bytes"]}
        if reuse:
            for key in ("gi_surface", "gi_reprojection"):
                attempt[key + "_ms"] = total_ms(m[key + "_gpu_ms"], spp) / spp
        if mode == "wavefront":
            for key in ("camera", "intersect", "shade", "tail"):
                values = m["wavefront"][key + "_gpu_ms"]["raw"]
                require(len(values) == spp and all(math.isfinite(v) and v >= 0 for v in values),
                        "invalid pass timings")
                attempt[key + "_ms"] = sum(values) / spp
        attempts.append(attempt)
        if i == 0:
            shape, image = read_pfm(path / m["image"])
            require(shape == (128, 128), "unexpected image dimensions")
    return image, digest, attempts


def summarize(root):
    result = {"identity": {}, "scenes": {}}
    for scene in SCENES:
        def read(mode, start, spp, runs):
            return measure(directory(root, scene, mode, start, spp), scene, mode,
                           start, spp, runs, result["identity"])

        refs = [read("reference", start, 4096, 1) for start in (0, 4096)]
        pairs = list(zip(refs[0][0], refs[1][0]))
        target = [(a + b) / 2 for a, b in pairs]
        noise = sum((a - b) ** 2 for a, b in pairs) / (4 * len(target))
        row = result["scenes"][scene] = {
            "target_noise_mse": noise, "reference_sha256": [r[1] for r in refs],
            "reference_attempts": [r[2][0] for r in refs]}
        for mode in MODES:
            curve = row[mode] = []
            for spp in SPP:
                streams = [read(mode, start, spp, 2) for start in STARTS]
                attempts = [a for stream in streams for a in stream[2]]
                point = metrics([s[0] for s in streams], target)
                point.update(samples=spp, sha256=[s[1] for s in streams],
                             gpu_total_ms=median(a["gpu_ms"] for a in attempts),
                             attempts=attempts)
                curve.append(point)
        threshold = row["target_mse"] = row["wavefront"][1]["mse"] / 2
        row["converged"] = noise <= .05 * row["wavefront"][-1]["mse"]
        for mode in MODES:
            row[mode + "_target_ms"] = target_time(row[mode], threshold)
    return result


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path)
    parser.add_argument("--headless", type=Path)
    parser.add_argument("--label")
    args = parser.parse_args()
    if args.headless:
        if not args.label:
            parser.error("--label is required for capture")
        capture(args.output, args.headless, args.label)
    summary = summarize(args.output)
    (args.output / "summary.json").write_text(
        json.dumps(summary, indent=2, allow_nan=False) + "\n", encoding="utf-8")

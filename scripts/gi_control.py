#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Check the opt-in Wavefront K=1 replay against independent transport controls."""

import argparse
import json
import os
from pathlib import Path
import subprocess
from statistics import median

import transport_baseline as controls
from quality_curve import read_pfm, require


def error(actual, expected):
    require(len(actual) == len(expected) > 0, "inconsistent image lengths")
    return max(abs(a - b) / max(1., abs(b)) for a, b in zip(actual, expected))


def split(root, executable, scene):
    def render(mode, frames=1):
        path = root / scene / mode
        if frames != 1:
            path = path / str(frames)
        path.mkdir(parents=True)
        report = path / "frame.json"
        subprocess.run([executable, "--benchmark", report, "--benchmark-label", mode,
                        "--benchmark-workload", scene, "--benchmark-integrator", "wavefront",
                        "--benchmark-light-sampling", "mis", "--benchmark-size", "64",
                        "--benchmark-frames", str(frames), "--benchmark-warmup", "8",
                        "--benchmark-sample-index", "65536"], check=True,
                       env=dict(os.environ, LOTUS_GI_CONTROL=mode))
        controls.baseline.check_report(report, "headless", scene, "wavefront",
                                       dict(size=64, frames=frames, warmup=8, sample_index=65536))
        measured = controls.load(report)["scenes"][0]["measurements"]
        if mode.endswith("-reuse"):
            require(measured.get("gi_reuse") == mode, "missing GI reuse pipeline")
            for key in ("gi_surface_gpu_ms", "gi_reprojection_gpu_ms"):
                values = measured[key]["raw"]
                require(len(values) == frames and all(v > 0 for v in values),
                        "missing GI metadata timestamps")
        shape, image = read_pfm(path / measured["image"])
        require(shape == (64, 64), "unexpected image size")
        return image

    errors = check_split(scene, render)
    path = root / scene / "replay"
    measured = controls.load(path / "frame.json")["scenes"][0]["measurements"]
    check_static_reuse(render, read_pfm(path / measured["image"])[1])
    return errors


def check_static_reuse(render, local):
    temporal, spatial, combined = modes = ("temporal-reuse", "spatial-reuse", "combined-reuse")
    require(error(render(temporal), local) <= 1e-5, "warmup leaked into temporal reuse")
    neighbour = render(spatial)
    require(error(neighbour, local) > 1e-5 and render(combined) == neighbour,
            "unexpected cold spatial reuse")
    images = [render(mode, 4) for mode in ("replay", *modes)]
    for i, image in enumerate(images):
        require(all(error(image, other) > 1e-5 for other in images[:i]),
                "indistinguishable progressive GI modes")


def check_split(scene, render):
    full = render("off")
    original = render("original-term")
    replay = render("replay-term")
    stored = render("stored-replay")
    residual = render("residual")
    combined = render("replay")
    dark = render("dark-replay")
    require(any(original) and any(residual), "empty lighting component")
    require(len(original) % 3 == 0, "incomplete RGB pixel")
    # Destination targets (0, t, 3t) give scales 4/3 and 4/9.
    # The third candidate carries three times the original in GBR order.
    retained = [4 * a / 3 for a in original]
    replaced = [retained[i + c] for i in range(0, len(retained), 3) for c in (1, 2, 0)]
    errors = dict(term=error(replay, original),
                  stored_replay=error(stored, original),
                  dark_replay=error([3 * a for a in dark], original),
                  retain_replay=error(render("retain-replay"), retained),
                  replace_replay=error(render("replace-replay"), replaced),
                  residual=error(residual, [a - b for a, b in zip(full, original)]),
                  sum=error(combined, full),
                  split=error([a + b for a, b in zip(residual, replay)], full))
    print(scene, errors, flush=True)
    require(max(errors.values()) <= 1e-5, "contribution gate failed")
    return errors


def check_zero(image):
    require(len(image) == 64 * 64 * 3 and not any(image), "zero-weight replay was not black")


def check_persistent(first, mean, original, width=64):
    require(len(first) == len(mean) == len(original) == width * 64 * 3 and not any(first),
            "persistent capture must start black")
    require(any(original), "empty persistent control")
    # The second readback is the mean of a black capture and the replay.
    delta = error([2 * value for value in mean], original)
    require(delta <= 1e-5, "persistent replay failed")
    return delta


HISTORY_EVENTS = ("entry", "replay", "continuous", "cut", "after_cut",
                  "key", "after_key", "gap", "after_gap", "crossing", "after_crossing",
                  "ordinary", "after_ordinary", "return", "after_return")


def check_history(original, mean, frames):
    # Two progressive samples precede the temporal calls. Recover the new
    # contribution from consecutive means so a stale replay cannot hide.
    require(len(frames) == len(HISTORY_EVENTS) and any(original), "incomplete GI history check")
    black = [0.] * len(original)
    errors = {}
    for count, (event, frame) in enumerate(zip(HISTORY_EVENTS, frames), 3):
        require(len(frame) == len(mean) == len(original), "inconsistent GI frame sizes")
        sample = [count * a - (count - 1) * b for a, b in zip(frame, mean)]
        expected = black if event in ("entry", "cut", "key", "gap", "crossing",
                                      "ordinary", "return") else original
        errors[event] = error(sample, expected)
        require(errors[event] <= 1e-5, f"GI history failed at {event}")
        mean = frame
    return errors


def check_motion(image):
    require(len(image) == 64 * 64 * 3, "invalid motion image")
    stripes = [0] * 8
    outside = 0
    for index in range(64 * 64):
        rgb = image[3 * index:3 * index + 3]
        if not any(rgb):  # No eligible primary receiver.
            continue
        row, column = divmod(index, 64)
        x, y = column + 12, 63 - row + 8  # PFM rows run bottom to top.
        if x >= 64 or y >= 64:
            require(rgb == [0, 0, 2], f"outside lookup at {index}")
            outside += 1
        else:
            stripe = x % 8
            status = (1, 3, 4, 5, 6, 7, 1, 1)[stripe]
            require(rgb == [x + 1, y + 1, status], f"wrong previous pixel or status at {index}: {rgb}")
            stripes[stripe] += 1
    require(all(stripes) and outside, "missing motion coverage")
    return dict(accepted=stripes[0] + sum(stripes[6:]), outside=outside,
                invalid=stripes[1], instance=stripes[2], primitive=stripes[3],
                depth=stripes[4], normal=stripes[5])


def check_reuse(load):
    control, first = load("control"), load("first")
    require(any(control) and any(first), "empty GI control")
    require(error(load("cut"), control) <= 1e-5 and error(load("restart"), first) <= 1e-5,
            "GI capture after a cut retained history")
    forward = load("reuse")
    require(forward == load("again"), "GI source recovery was not deterministic")

    def compare(fresh, reused, dx, dy):
        require(len(fresh) == len(reused) == 64 * 64 * 3, "wrong GI reuse size")
        changed = 0
        for i in range(64 * 64):
            row, x = divmod(i, 64)
            start = 3 * i
            rgb = reused[start:start + 3]
            require(max(map(abs, rgb)) < 65536, "invalid GI reservoir")
            if error(rgb, fresh[start:start + 3]) > 1e-5:
                require(0 <= x + dx < 64 and 0 <= 63 - row + dy < 64,
                        "GI reuse outside the previous view")
                changed += 1
        require(changed, "no visible GI reuse")
        return changed

    return dict(forward=compare(control, forward, 12, 8), reverse=compare(first, load("reverse"), -12, -8))


def check_modes(load):
    # A cold combined frame has only the spatial candidates. A cold
    # temporal frame has only the local proposal. Check both directions.
    for event, baseline in (("combined-cold", "spatial-old"), ("combined-return", "spatial-old"),
                            ("temporal-cold", "first"), ("temporal-return", "first"),
                            ("temporal", "reuse"), ("spatial-return", "spatial")):
        require(load(event) == load(baseline), f"GI history mismatch at {event}")
    control, spatial, combined = load("control"), load("spatial"), load("combined")
    require(len(control) == len(spatial) == len(combined) == 64 * 64 * 3, "wrong mode image size")
    require(error(spatial, control) > 1e-5 and error(combined, spatial) > 1e-5 and
            error(combined, load("reuse")) > 1e-5, "missing spatial or temporal contribution")
    for row in range(64):
        end = (row + 1) * 64 * 3
        require(error(spatial[end - 3:end], control[end - 3:end]) <= 1e-5,
                "right neighbour wrapped to the next row")
    require(max(map(abs, spatial + combined)) < 65536, "invalid GI mode output")


def check_release(load):
    for event, baseline in (("disabled", "control"), ("enabled", "first"),
                            ("enabled-warm", "reuse"), ("restored", "control"),
                            ("restored-warm", "reverse")):
        require(error(load(event), load(baseline)) <= 1e-5, f"GI release mismatch at {event}")


def check_resets(root):
    errors = {}
    path = root / "persistent-replay"
    for event in ("opaque", "geometry", "material", "lighting", "camera", "bounces",
                  "mis", "wavefront", "data", "display", "resize"):
        width = 72 if event == "resize" else 64
        first = read_pfm(path / f"{event}.pfm")
        mean = read_pfm(path / f"{event}-mean.pfm")
        original = read_pfm(root / "original-term" / f"{event}.pfm")
        require(first[0] == mean[0] == original[0] == (width, 64), f"wrong extent at {event}")
        errors[event] = check_persistent(first[1], mean[1], original[1], width)
    for event in ("bsdf", "reference"):
        bypass = read_pfm(path / f"{event}.pfm")[1]
        control = read_pfm(root / "original-term" / f"{event}.pfm")[1]
        require(any(bypass) and error(bypass, control) <= 1e-5, f"failed GI bypass at {event}")
    return errors


def boundaries(root, executable, shaders):
    def render(mode):
        path = root / mode
        path.mkdir(parents=True)
        flags = ["--pairs"] if mode in ("persistent-replay", "original-term") else []
        subprocess.run([executable, shaders, path, *flags], check=True,
                       env=dict(os.environ, LOTUS_GI_CONTROL=mode))
        for name in ("one.pfm", "fractional.pfm"):
            image = read_pfm(path / name)[1]
            require(any(image) and error(image, read_pfm(root / "off" / name)[1]) <= 1e-5,
                    f"{name} did not bypass {mode}")
        return read_pfm(path / "mixed.pfm")[1]

    errors = check_split("mixed", render)
    # The general benchmark rejects black images. Use the raw boundary probe.
    check_zero(render("zero-replay"))
    render("persistent-replay")
    errors["resets"] = check_resets(root)
    path = root / "persistent-replay"
    for key, first, mean in (("persistent", "mixed.pfm", "mean.pfm"),
                             ("restart", "restart.pfm", "restart-mean.pfm")):
        errors[key] = check_persistent(read_pfm(path / first)[1], read_pfm(path / mean)[1],
                                       read_pfm(root / "original-term" / first)[1])
    # Keep the sample-index restart above independent of temporal stream changes.
    path = root / "history"
    path.mkdir()
    subprocess.run([executable, shaders, path, "--history"], check=True,
                   env=dict(os.environ, LOTUS_GI_CONTROL="persistent-replay"))
    history = check_history(read_pfm(root / "original-term" / "mixed.pfm")[1],
                            read_pfm(path / "mean.pfm")[1],
                            [read_pfm(path / f"history-{i}.pfm")[1] for i in range(len(HISTORY_EVENTS))])
    errors.update({f"history_{key}": value for key, value in history.items()})
    path = root / "motion"
    path.mkdir()
    subprocess.run([executable, shaders, path, "--motion"], check=True,
                   env=dict(os.environ, LOTUS_GI_CONTROL="reproject"))
    for event in ("capture", "expired", "interrupt", "resumed"):
        check_zero(read_pfm(path / f"{event}.pfm")[1])
    motion = read_pfm(path / "motion.pfm")[1]
    errors["motion"] = check_motion(motion)
    require(read_pfm(path / "recovered.pfm")[1] == motion, "GI reprojection did not recover")
    path = root / "reuse"
    path.mkdir()
    subprocess.run([executable, shaders, path, "--reuse"], check=True,
                   env=dict(os.environ, LOTUS_GI_CONTROL="temporal-reuse"))

    def load_reuse(event):
        return read_pfm(path / f"{event}.pfm")[1]

    errors["reuse"] = check_reuse(load_reuse)
    check_modes(load_reuse)
    check_release(load_reuse)
    return errors


def campaign(root, baseline, executable):
    """Use the frozen controls for correctness. Timings are descriptive only."""
    os.environ["LOTUS_GI_CONTROL"] = "replay"
    cells = (cell for cell in controls.cells() if cell[1] == "wavefront")
    controls.capture(root, executable, "GI-K1-replay", campaign=cells)
    return summarize(root, baseline)


def summarize(root, baseline):
    result = {"identity": {}, "scenes": {}}
    frozen = controls.load(Path("docs/reports/2026-12-25-transport-baseline.json"))
    for scene in controls.SCENES:
        control = frozen["scenes"][scene]
        require(control["converged"], "unconverged fixture")
        refs = [controls.measure(controls.directory(baseline, scene, "reference", start, 4096),
                                 scene, "reference", start, 4096, 1, {}) for start in (0, 4096)]
        require([r[1] for r in refs] == control["reference_sha256"], "reference changed")
        target = [(a + b) / 2 for a, b in zip(refs[0][0], refs[1][0])]
        curve = []
        for spp, point in zip(controls.SPP, control["wavefront"], strict=True):
            images, attempts, errors = [], [], []
            for start, digest in zip(controls.STARTS, point["sha256"], strict=True):
                def read(folder, identity):
                    path = controls.directory(folder, scene, "wavefront", start, spp)
                    return controls.measure(path, scene, "wavefront", start, spp, 2, identity)

                original, sha, _ = read(baseline, {})
                require(sha == digest, "Wavefront control changed")
                image, _, runs = read(root, result["identity"])
                errors.append(error(image, original))
                require(errors[-1] <= 1e-5, "paired replay failed")
                images.append(image)
                attempts.extend(runs)
            values = controls.metrics(images, target)
            values.update(samples=spp, max_scaled_error=max(errors),
                          gpu_total_ms=median(a["gpu_ms"] for a in attempts), attempts=attempts)
            curve.append(values)
        point = control["wavefront"][-1]
        require(curve[-1]["worst_tile_mse"] <= 1.1 * point["worst_tile_mse"] and
                all(abs(a) <= abs(b) + .001 for a, b in zip(curve[-1]["bias_rgb"], point["bias_rgb"])),
                "64 spp quality gate failed")
        result["scenes"][scene] = dict(replay=curve,
                                       target_ms=controls.target_time(curve, control["target_mse"]))
    return result


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path)
    parser.add_argument("--headless", type=Path, required=True)
    parser.add_argument("--probe", type=Path, help="lotus-gi-control from the same build")
    parser.add_argument("--controls", type=Path, help="also run the static campaign")
    args = parser.parse_args()
    args.output.mkdir(parents=True)
    results = {scene: split(args.output, args.headless, scene) for scene in controls.SCENES}
    if args.probe:
        results["mixed"] = boundaries(args.output / "boundaries", args.probe,
                                      args.headless.parent / "shaders")
    (args.output / "split.json").write_text(json.dumps(results, indent=2) + "\n", encoding="utf-8")
    if args.controls:
        summary = campaign(args.output / "campaign", args.controls, args.headless)
        summary["split"] = results
        (args.output / "summary.json").write_text(
            json.dumps(summary, indent=2, allow_nan=False) + "\n", encoding="utf-8")

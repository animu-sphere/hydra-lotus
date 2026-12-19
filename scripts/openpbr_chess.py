#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Write two local USD overlays for the Open Chess Set viewport benchmark."""

import argparse
from pathlib import Path


def write_overlay(source, output, openpbr):
    from pxr import Gf, Sdf, Usd, UsdGeom, UsdLux, UsdShade

    stage = Usd.Stage.CreateInMemory()
    UsdGeom.SetStageUpAxis(stage, "Y")
    UsdGeom.SetStageMetersPerUnit(stage, 1)
    stage.GetRootLayer().subLayerPaths = [source.as_posix()]
    camera = UsdGeom.Camera.Define(stage, "/Camera")
    view = Gf.Matrix4d().SetLookAt(
        Gf.Vec3d(0.53, 0.64, 0.85), Gf.Vec3d(0, 0.04, 0), Gf.Vec3d(0, 1, 0)
    )
    camera.MakeMatrixXform().Set(view.GetInverse())
    camera.CreateClippingRangeAttr((0.01, 10))
    camera.CreateFocalLengthAttr(32)
    camera.CreateHorizontalApertureAttr(36)
    camera.CreateVerticalApertureAttr(20.25)
    UsdLux.DomeLight.Define(stage, "/Sky").CreateIntensityAttr(0.25)
    key = UsdLux.DistantLight.Define(stage, "/Key")
    key.CreateIntensityAttr(3)
    key.CreateAngleAttr(0)
    key.AddRotateXYZOp().Set((-50, 25, 0))

    colors = {
        "Black": (0.035, 0.05, 0.08),
        "White": (0.9, 0.83, 0.7),
        "Chessboard": (0.32, 0.16, 0.08),
    }
    for name, color in colors.items():
        path = "/Looks/" + name
        material = UsdShade.Material.Define(stage, path)
        shader = UsdShade.Shader.Define(stage, path + "/Surface")
        shader.CreateIdAttr("ND_open_pbr_surface_surfaceshader" if openpbr else "UsdPreviewSurface")
        shader.CreateInput(
            "base_color" if openpbr else "diffuseColor", Sdf.ValueTypeNames.Color3f
        ).Set(color)
        values = {"specular_roughness" if openpbr else "roughness": 0.35}
        if openpbr:
            values.update(coat_weight=0.6, coat_roughness=0.2, fuzz_weight=0.25,
                          base_diffuse_roughness=0.5)
        for key, value in values.items():
            shader.CreateInput(key, Sdf.ValueTypeNames.Float).Set(value)
        port = shader.CreateOutput("out" if openpbr else "surface", Sdf.ValueTypeNames.Token)
        material.CreateSurfaceOutput("mtlx" if openpbr else "").ConnectToSource(port)
        prim = stage.GetPrimAtPath("/ChessSet/" + name)
        if not prim:
            raise ValueError(f"missing Open Chess Set group {name}")
        UsdShade.MaterialBindingAPI.Apply(prim).Bind(material, UsdShade.Tokens.strongerThanDescendants)

    counts = dict.fromkeys(colors, 0)
    for prim in stage.Traverse():
        if prim.IsA(UsdGeom.Mesh):
            bound, _ = UsdShade.MaterialBindingAPI(prim).ComputeBoundMaterial()
            group = str(prim.GetPath()).split("/")[2]
            if not bound or bound.GetPath() != Sdf.Path("/Looks/" + group):
                raise ValueError(f"unexpected material on {prim.GetPath()}")
            counts[group] += 1
    if not all(counts.values()):
        raise ValueError(f"missing geometry in {counts}")
    if not stage.GetRootLayer().Export(str(output)):
        raise OSError(f"could not write {output}")
    print(output, counts)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("chess_set", type=Path, help="path to OpenChessSet/chess_set.usda")
    parser.add_argument("--output", type=Path, default=Path("build"))
    args = parser.parse_args()
    source = args.chess_set.resolve(strict=True)
    args.output.mkdir(parents=True, exist_ok=True)
    for model in ("openpbr", "preview"):
        output = args.output / f"chess-{model}.usda"
        if output.resolve() == source:
            parser.error("the overlay would overwrite the source")
        write_overlay(source, output, model == "openpbr")


if __name__ == "__main__":
    main()

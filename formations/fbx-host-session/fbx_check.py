# SPDX-License-Identifier: Apache-2.0
"""Check the imported FBX triangle and capture the converged Lotus viewport."""
import time

from pxr import UsdGeom


def check_stage(stage):
    assert stage.GetRootLayer().GetFileFormat().formatId == "openstrata-fbx"
    assert str(stage.GetDefaultPrim().GetPath()) == "/Root"
    mesh = UsdGeom.Mesh.Get(stage, "/Root/Scene/Triangle/Geometry/Mesh")
    assert mesh, "Expected the imported FBX triangle mesh"
    assert len(mesh.GetPointsAttr().Get()) == 3
    assert list(mesh.GetFaceVertexCountsAttr().Get()) == [3]
    assert list(mesh.GetFaceVertexIndicesAttr().Get()) == [0, 1, 2]


def testUsdviewInputFunction(appController):
    model = appController._dataModel
    check_stage(model.stage)

    view = appController._stageView
    assert str(view.GetCurrentRendererId()) == "HdLotusRendererPlugin", \
        view.GetCurrentRendererId()
    model.viewSettings.showBBoxes = False
    model.viewSettings.showHUD = False
    model.selection.clearPrims()
    view.SetForceRefresh(True)
    view.updateView()
    # Keep requesting paints until the progressive image has converged.
    deadline = time.monotonic() + 60
    appController._processEvents(iterations=10, waitForConvergence=False)
    while not view._renderer.IsConverged() and time.monotonic() < deadline:
        view.update()
        appController._processEvents(iterations=10, waitForConvergence=False)
    assert view._renderer.IsConverged(), "Lotus did not converge"

    image = appController.GrabViewportShot()
    assert not image.isNull(), "usdview returned an empty viewport image"
    assert image.save("fbx-triangle.png", "PNG"), "Could not save the FBX viewport image"
    print("Lotus opened the FBX triangle in usdview")

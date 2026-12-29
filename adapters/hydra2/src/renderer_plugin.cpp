// SPDX-License-Identifier: Apache-2.0
#include "adapter.hpp"

#include <pxr/pxr.h>

#include <pxr/base/tf/registryManager.h>
#include <pxr/imaging/hd/version.h>
#include <pxr/imaging/hd/rendererCreateArgs.h>
#include <pxr/imaging/hd/rendererPlugin.h>
#include <pxr/imaging/hd/rendererPluginRegistry.h>
#include <pxr/imaging/hd/retainedDataSource.h>
#include <pxr/imaging/hd/sceneIndexPlugin.h>
#include <pxr/imaging/hd/sceneIndexPluginRegistry.h>
#include <pxr/imaging/hd/tokens.h>
#include <pxr/imaging/hdsi/implicitSurfaceSceneIndex.h>

#include <string>

PXR_NAMESPACE_OPEN_SCOPE

class HdLotusImplicitSurfaceSceneIndexPlugin final : public HdSceneIndexPlugin {
protected:
  HdSceneIndexBaseRefPtr _AppendSceneIndex(const HdSceneIndexBaseRefPtr& input,
      const HdContainerDataSourceHandle&) override {
    const auto mesh = HdRetainedTypedSampledDataSource<TfToken>::New(
        HdsiImplicitSurfaceSceneIndexTokens->toMesh);
    const auto args = HdRetainedContainerDataSource::New(
        HdPrimTypeTokens->capsule, mesh, HdPrimTypeTokens->cone, mesh,
        HdPrimTypeTokens->cube, mesh, HdPrimTypeTokens->cylinder, mesh,
        HdPrimTypeTokens->plane, mesh, HdPrimTypeTokens->sphere, mesh);
    return HdsiImplicitSurfaceSceneIndex::New(input, args);
  }
};

TF_REGISTRY_FUNCTION(HdSceneIndexPlugin) {
  HdSceneIndexPluginRegistry::GetInstance().RegisterSceneIndexForRenderer(
      "Lotus", TfToken("HdLotusImplicitSurfaceSceneIndexPlugin"), nullptr,
      0, HdSceneIndexPluginRegistry::InsertionOrderAtStart);
}

class HdLotusRendererPlugin final : public HdRendererPlugin {
public:
  bool IsSupported(const HdRendererCreateArgs& args,
      std::string* reason_why_not) const override {
    // OpenUSD 26.08 uses a container schema; an absent source means enabled.
#if HD_API_VERSION >= 98
    const auto gpu_enabled_source = args.GetGpuEnabled();
    const bool gpu_enabled =
        !gpu_enabled_source || gpu_enabled_source->GetTypedValue(0.0F);
#else
    const bool gpu_enabled = args.gpuEnabled;
#endif
    if (!gpu_enabled) {
      if (reason_why_not != nullptr) {
        *reason_why_not = "Lotus requires a Vulkan-capable GPU";
      }
      return false;
    }
    return true;
  }

  HdRenderDelegate* CreateRenderDelegate() override {
    return CreateRenderDelegate(HdRenderSettingsMap());
  }

  HdRenderDelegate* CreateRenderDelegate(
      const HdRenderSettingsMap& settings) override {
    auto* delegate = new HdLotusRenderDelegate(settings);
    delegate->SetFallbackEnvironment(
        HdLotusRenderDelegate::PackagedFallbackEnvironment());
    return delegate;
  }

  void DeleteRenderDelegate(HdRenderDelegate* delegate) override {
    delete delegate;
  }
};

TF_REGISTRY_FUNCTION(TfType) {
  HdRendererPluginRegistry::Define<HdLotusRendererPlugin>();
  HdSceneIndexPluginRegistry::Define<HdLotusImplicitSurfaceSceneIndexPlugin>();
}

PXR_NAMESPACE_CLOSE_SCOPE

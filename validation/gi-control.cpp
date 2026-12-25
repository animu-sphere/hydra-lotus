// SPDX-License-Identifier: Apache-2.0
// Opt-in GI ownership and reservoir probes for scripts/gi_control.py.
#include "../adapters/common/reference.hpp"
#include <lotus/vulkan_backend.hpp>

#include <cstring>
#include <iostream>
#include <stdexcept>

int main(int argc, char** argv) try {
  using namespace Lotus;
  const bool pairs = argc == 4 && std::strcmp(argv[3], "--pairs") == 0;
  if (argc != 3 && !pairs)
    throw std::runtime_error("expected shader and output directories and optional --pairs");
  const auto shaders = ShadersIn(argv[1]);
  FrameStatus status;
  std::string detail;
  auto renderer = CreateOffscreenRenderer(shaders.vertex, shaders.fragment, status, detail, shaders.ray_query);
  if (!renderer)
    throw std::runtime_error(detail);
  RenderWorld world;
  LotusHeadless::SetCornellBox(world);
  world.RemoveMesh("/cornell/light");
  world.RemoveMaterial("/materials/light");
  Light sun;
  sun.shape = LightShape::Distant;
  sun.angle = 0;
  world.SetLight("/sun", sun);
  Material glass;
  Preview(glass).transmission = 0.5F;
  Preview(glass).roughness = 0;
  world.SetMaterial("/materials/red", glass);

  SceneExtraction extraction;
  OffscreenTarget target;
  target.width = target.height = 64;
  PathTracingSettings settings;
  settings.integrator = Integrator::Wavefront;
  settings.sample_index = 65536;
  auto render = [&](const char* name, unsigned bounces, const char* replay = nullptr) {
    const auto snapshot = world.Commit();
    const auto upload = renderer->UpdateScene(extraction.Update(snapshot));
    if (upload.status != FrameStatus::Pass || upload.validation_message_count)
      throw std::runtime_error(upload.detail);
    settings.max_bounces = bounces;
    auto capture = [&](const char* file) {
      const auto frame = renderer->RenderScene(ExtractDrawSummary(snapshot), target, 1, settings);
      if (frame.status != FrameStatus::Pass || frame.validation_message_count ||
          frame.color.payload.size() != 64 * 64 * 16)
        throw std::runtime_error(frame.detail);
      LotusHeadless::RgbImage image{64, 64, {}};
      image.values.resize(64 * 64 * 3);
      for (std::size_t i = 0; i < 64 * 64; ++i)
        std::memcpy(image.values.data() + 3 * i, frame.color.payload.data() + 16 * i, 12);
      const auto error = LotusHeadless::WritePfm(std::filesystem::path(argv[2]) / file, image);
      if (!error.empty())
        throw std::runtime_error(error);
    };
    capture(name);
    if (replay)
      capture(replay);
  };
  render("one.pfm", 1);
  render("mixed.pfm", 2, pairs ? "mean.pfm" : nullptr);
  if (pairs) {
    ++settings.sample_index;
    render("restart.pfm", 2, "restart-mean.pfm");
    --settings.sample_index;
  }
  glass.geometry.opacity = 0.5F;
  world.SetMaterial("/materials/red", glass);
  render("fractional.pfm", 2);
  return 0;
} catch (const std::exception& error) {
  std::cerr << error.what() << '\n';
  return 1;
}

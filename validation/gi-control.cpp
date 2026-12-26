// SPDX-License-Identifier: Apache-2.0
// Opt-in GI ownership and reservoir probes for scripts/gi_control.py.
#include "../adapters/common/reference.hpp"
#include <lotus/vulkan_backend.hpp>

#include <cstring>
#include <iostream>
#include <stdexcept>
#include <string>

int main(int argc, char** argv) try {
  using namespace Lotus;
  const bool history = argc == 4 && std::strcmp(argv[3], "--history") == 0;
  const bool motion = argc == 4 && std::strcmp(argv[3], "--motion") == 0;
  const bool pairs = history || (argc == 4 && std::strcmp(argv[3], "--pairs") == 0);
  if (argc != 3 && !pairs && !motion)
    throw std::runtime_error("expected shader and output directories and optional --pairs, --history or --motion");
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
  auto render = [&](const char* name, unsigned bounces, const char* replay = nullptr,
                    bool check_history = false) {
    const auto snapshot = world.Commit();
    const auto upload = renderer->UpdateScene(extraction.Update(snapshot));
    if (upload.status != FrameStatus::Pass || upload.validation_message_count)
      throw std::runtime_error(upload.detail);
    settings.max_bounces = bounces;
    auto save = [&](const std::string& file, const GpuFrameEvidence& frame) {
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
    if (motion) {
      TemporalFrameSettings temporal;
      auto previous = snapshot;
      // At 64x64 the old camera sees each point 12 pixels right and 8 down.
      previous.camera.projection[8] -= 0.375F;
      previous.camera.projection[9] = 0.25F;
      save("capture.pfm", renderer->RenderTemporalScene(previous, target, 1, temporal, settings));
      ++temporal.frame_index;
      save(name, renderer->RenderTemporalScene(snapshot, target, 1, temporal, settings));
      return;
    }
    const auto draw = ExtractDrawSummary(snapshot);
    save(name, renderer->RenderScene(draw, target, 1, settings));
    if (replay)
      save(replay, renderer->RenderScene(draw, target, 1, settings));
    if (check_history) {
      // Keep the progressive mean intact across each temporal discontinuity.
      TemporalFrameSettings temporal;
      for (unsigned i = 0; i < 9; ++i) {
        temporal.camera_cut = i == 3;
        if (i == 5)
          ++temporal.history_key;
        if (i == 7)
          ++temporal.frame_index;
        const auto frame = renderer->RenderTemporalScene(snapshot, target, 1, temporal, settings);
        save("history-" + std::to_string(i) + ".pfm", frame);
        if (frame.samples_per_pixel != i + 3)
          throw std::runtime_error("GI reset disturbed progressive radiance");
        ++temporal.frame_index;
      }
    }
  };
  if (motion) {
    // Offset both cameras by a quarter pixel to avoid exact shared-edge
    // hits on the diagonal of the back wall.
    auto camera = world.Commit().camera;
    camera.projection[8] = 1.0F / 128;
    world.SetCamera(camera);
    render("motion.pfm", 2);
    return 0;
  }
  render("one.pfm", 1);
  render("mixed.pfm", 2, pairs ? "mean.pfm" : nullptr, history);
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

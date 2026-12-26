// SPDX-License-Identifier: Apache-2.0
// Opt-in GI ownership and reservoir probes for scripts/gi_control.py.
#include "../adapters/common/reference.hpp"
#include "../backend/vulkan/gi_reuse.hpp"
#include <lotus/vulkan_backend.hpp>

#include <cstring>
#include <iostream>
#include <stdexcept>
#include <string>

int main(int argc, char** argv) try {
  using namespace Lotus;
  const bool history = argc == 4 && std::strcmp(argv[3], "--history") == 0;
  const bool motion = argc == 4 && std::strcmp(argv[3], "--motion") == 0;
  const bool reuse = argc == 4 && std::strcmp(argv[3], "--reuse") == 0;
  const bool pairs = history || (argc == 4 && std::strcmp(argv[3], "--pairs") == 0);
  if (argc != 3 && !pairs && !motion && !reuse)
    throw std::runtime_error("expected shader and output directories and optional --pairs, --history, --motion or --reuse");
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
      const std::size_t pixels = std::size_t{target.width} * target.height;
      if (frame.status != FrameStatus::Pass || frame.validation_message_count ||
          frame.color.payload.size() != pixels * 16)
        throw std::runtime_error(frame.detail);
      LotusHeadless::RgbImage image{target.width, target.height, {}};
      image.values.resize(pixels * 3);
      for (std::size_t i = 0; i < pixels; ++i)
        std::memcpy(image.values.data() + 3 * i, frame.color.payload.data() + 16 * i, 12);
      const auto error = LotusHeadless::WritePfm(std::filesystem::path(argv[2]) / file, image);
      if (!error.empty())
        throw std::runtime_error(error);
    };
    if (motion || reuse) {
      TemporalFrameSettings temporal;
      auto previous = snapshot;
      // At 64x64 the old camera sees each point 12 pixels right and 8 down.
      previous.camera.projection[8] -= 0.375F;
      previous.camera.projection[9] = 0.25F;
      if (reuse) {
        const auto check_storage = [&](unsigned expected) {
          std::uint64_t bytes = 0;
          unsigned allocations = 0;
          for (const auto& group : renderer->Residency().groups) {
            if (group.owner == "gi.sources") {
              bytes += group.bytes;
              allocations += group.allocations;
            }
          }
          if (allocations != expected || (!expected && bytes) ||
              bytes < std::uint64_t{expected} * target.width * target.height * 64)
            throw std::runtime_error("unexpected GI source residency");
          std::cout << "GI sources " << allocations << " allocations, " << bytes << " bytes\n";
        };
        // Alternate cameras to reset progressive colour without expiring GI.
        save("control.pfm", renderer->RenderScene(ExtractDrawSummary(snapshot), target, 1, settings));
        check_storage(0);
        const auto step = [&](const char* file, const FrameSnapshot& view, bool cut) {
          temporal.camera_cut = cut;
          const auto frame = renderer->RenderTemporalScene(view, target, 1, temporal, settings);
          save(file, frame);
          if (frame.samples_per_pixel != 1)
            throw std::runtime_error("expected a fresh colour sample");
          ++temporal.frame_index;
        };
        step("first.pfm", previous, false);
        check_storage(2);
        step("reuse.pfm", snapshot, false);
        step("reverse.pfm", previous, false);
        step("cut.pfm", snapshot, true);
        step("restart.pfm", previous, true);
        step("again.pfm", snapshot, false);
        using vulkan_internal::gi::Mode;
        using vulkan_internal::gi::SetMode;
        // Cover all directed transitions without a cut or a new renderer.
        SetMode(*renderer, Mode::Spatial);
        check_storage(1);
        step("spatial-old.pfm", previous, false);
        step("spatial.pfm", snapshot, false);
        check_storage(1);
        SetMode(*renderer, Mode::Combined);
        step("combined-cold.pfm", previous, false);
        SetMode(*renderer, Mode::Combined); // Idempotent, keep the capture.
        step("combined.pfm", snapshot, false);
        check_storage(2);
        SetMode(*renderer, Mode::Temporal);
        step("temporal-cold.pfm", previous, false);
        step("temporal.pfm", snapshot, false);
        SetMode(*renderer, Mode::Combined);
        step("combined-return.pfm", previous, false);
        SetMode(*renderer, Mode::Spatial);
        step("spatial-return.pfm", snapshot, false);
        SetMode(*renderer, Mode::Temporal);
        step("temporal-return.pfm", previous, false);
        check_storage(2);
        SetMode(*renderer, std::nullopt);
        check_storage(0);
        step("disabled.pfm", snapshot, false);
        check_storage(0);
        SetMode(*renderer, Mode::Temporal);
        check_storage(0); // Lazy allocation.
        step("enabled.pfm", previous, false);
        check_storage(2);
        step("enabled-warm.pfm", snapshot, false);
        settings.light_sampling = LightSampling::Bsdf;
        step("bypass.pfm", previous, false);
        check_storage(0);
        settings.light_sampling = LightSampling::Mis;
        step("restored.pfm", snapshot, false);
        check_storage(2);
        step("restored-warm.pfm", previous, false);
        SetMode(*renderer, std::nullopt);
        check_storage(0);
        return;
      }
      save("capture.pfm", renderer->RenderTemporalScene(previous, target, 1, temporal, settings));
      ++temporal.frame_index;
      save(name, renderer->RenderTemporalScene(snapshot, target, 1, temporal, settings));
      // A lookup cannot become the next frame's fresh source.
      ++temporal.frame_index;
      save("expired.pfm", renderer->RenderTemporalScene(previous, target, 1, temporal, settings));
      // Interrupt a live capture. With no prior temporal frame, the next
      // call must capture again even though the scene and settings match.
      save("interrupt.pfm", renderer->RenderScene(ExtractDrawSummary(snapshot), target, 1, settings));
      ++temporal.frame_index;
      const auto resumed = renderer->RenderTemporalScene(previous, target, 1, temporal, settings);
      if (!resumed.temporal.previous.empty() ||
          resumed.temporal.reset_reason != TemporalResetReason::RenderSettingsChanged)
        throw std::runtime_error("missing temporal discontinuity");
      save("resumed.pfm", resumed);
      ++temporal.frame_index;
      save("recovered.pfm", renderer->RenderTemporalScene(snapshot, target, 1, temporal, settings));
      return;
    }
    const auto draw = ExtractDrawSummary(snapshot);
    save(name, renderer->RenderScene(draw, target, 1, settings));
    if (replay)
      save(replay, renderer->RenderScene(draw, target, 1, settings));
    if (check_history) {
      // Keep the progressive mean intact across each temporal discontinuity.
      TemporalFrameSettings temporal;
      for (unsigned i = 0; i < 15; ++i) {
        temporal.camera_cut = i == 3;
        if (i == 5)
          ++temporal.history_key;
        if (i == 7)
          ++temporal.frame_index;
        if (i == 9)
          settings.light_crossing = LightCrossing::Linear;
        // Ordinary submissions explicitly reset the temporal stream. Keep
        // the frame index contiguous to isolate the reset from a gap.
        const bool ordinary = i == 11 || i == 12;
        const auto frame = ordinary ? renderer->RenderScene(draw, target, 1, settings)
                                    : renderer->RenderTemporalScene(snapshot, target, 1, temporal, settings);
        if (i == 13 && (!frame.temporal.previous.empty() ||
                           frame.temporal.reset_reason != TemporalResetReason::RenderSettingsChanged))
          throw std::runtime_error("expected reset on returning to temporal rendering");
        save("history-" + std::to_string(i) + ".pfm", frame);
        if (frame.samples_per_pixel != i + 3)
          throw std::runtime_error("GI reset disturbed progressive radiance");
        if (!ordinary)
          ++temporal.frame_index;
      }
    }
  };
  if (motion || reuse) {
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
  if (pairs && !history) {
    // Each pair starts from the previous pair's live source. The original
    // term process supplies the independent first-sample image after each edit.
    auto pair = [&](const std::string& event, unsigned bounces = 2) {
      render((event + ".pfm").c_str(), bounces, (event + "-mean.pfm").c_str());
    };
    glass.geometry.opacity = 1;
    world.SetMaterial("/materials/red", glass);
    pair("opaque");
    world.RemoveMesh("/cornell/short");
    pair("geometry");
    Preview(glass).roughness = 0.25F;
    world.SetMaterial("/materials/red", glass);
    pair("material");
    sun.radiance = {2, 1, 1};
    world.SetLight("/sun", sun);
    pair("lighting");
    auto camera = world.Commit().camera;
    camera.view[12] += 0.1F;
    world.SetCamera(camera);
    pair("camera");
    pair("bounces", 3);
    settings.light_sampling = LightSampling::Bsdf;
    render("bsdf.pfm", 3);
    settings.light_sampling = LightSampling::Mis;
    pair("mis", 3);
    settings.integrator = Integrator::Reference;
    render("reference.pfm", 3);
    settings.integrator = Integrator::Wavefront;
    pair("wavefront", 3);
    target.data_window = {4, 4, 56, 56};
    pair("data", 3);
    target.display_window = {2, 2, 60, 60};
    pair("display", 3);
    target.width = 72;
    pair("resize", 3);
  }
  return 0;
} catch (const std::exception& error) {
  std::cerr << error.what() << '\n';
  return 1;
}

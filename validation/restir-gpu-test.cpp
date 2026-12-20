// SPDX-License-Identifier: Apache-2.0
#include <lotus/vulkan_backend.hpp>
#include "../backend/vulkan/reservoir.hpp"
#include "../adapters/common/reference.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <iostream>
#include <stdexcept>
#include <vector>

namespace {
using namespace Lotus;
constexpr double kPi = 3.14159265358979323846;
std::filesystem::path image_root;
void Check(bool value, const char* message) {
  if (!value) throw std::runtime_error(message);
}
void Near(double value, double expected, double tolerance, const char* message) {
  if (!std::isfinite(value) || std::abs(value - expected) > tolerance) {
    std::cerr << message << ": actual=" << value << " expected=" << expected << '\n';
    throw std::runtime_error(message);
  }
}
Matrix4 Translation(float x, float y, float z) {
  auto m = IdentityMatrix();
  m[12] = x; m[13] = y; m[14] = z;
  return m;
}
Camera Perspective(float zoom = 1) {
  Camera camera;
  camera.projection = {zoom, 0, 0, 0, 0, zoom, 0, 0, 0, 0, -1.2F, -1, 0, 0, -2.2F, 0};
  return camera;
}
const MeshGeometry kPlane{
    {{-12, -12, -4}, {12, -12, -4}, {12, 12, -4}, {-12, 12, -4}},
    {{0, 1, 2}, {0, 2, 3}}, {0, 0}};
MeshGeometry Panel(float x0, float x1, float y0, float y1, float z) {
  return {{{x0, y0, z}, {x1, y0, z}, {x1, y1, z}, {x0, y1, z}},
      {{0, 1, 2}, {0, 2, 3}}, {0, 0}};
}
Material Diffuse() {
  Material m; Lotus::Preview(m).ior = 1; Lotus::Preview(m).base_color = {0.5F, 0.75F, 1};
  return m;
}
void PlaneWorld(RenderWorld& world, float zoom = 1) {
  world.SetCamera(Perspective(zoom));
  world.SetMesh("/plane", kPlane, {});
  world.SetMaterial("/diffuse", Diffuse());
  world.BindMaterial("/plane", "/diffuse");
}
std::uint32_t Hash(std::uint32_t value) {
  const auto state = value * 747796405U + 2891336453U;
  const auto word = ((state >> ((state >> 28U) + 4U)) ^ state) * 277803737U;
  return (word >> 22U) ^ word;
}
float Random(std::uint32_t& state) {
  state = state * 747796405U + 2891336453U;
  const auto word = ((state >> ((state >> 28U) + 4U)) ^ state) * 277803737U;
  return float(((word >> 22U) ^ word) >> 8U) * (1.0F / 16777216.0F);
}
std::array<double, 3> Mean(const GpuFrameEvidence& frame) {
  std::array<double, 3> result{};
  for (std::size_t i = 0; i < frame.color.payload.size() / 16; ++i) {
    float rgba[4];
    std::memcpy(rgba, frame.color.payload.data() + 16 * i, 16);
    for (int c = 0; c < 3; ++c) {
      Check(std::isfinite(rgba[c]), "nonfinite radiance");
      result[c] += rgba[c];
    }
  }
  for (auto& v : result) v /= frame.color.payload.size() / 16;
  return result;
}
void Save(const GpuFrameEvidence& frame, const std::string& name) {
  if (image_root.empty()) return;
  std::filesystem::create_directories(image_root);
  LotusHeadless::RgbImage image{frame.color.width, frame.color.height, {}};
  image.values.resize(std::size_t{image.width} * image.height * 3);
  for (std::size_t i = 0; i < image.values.size() / 3; ++i)
    std::memcpy(image.values.data() + 3 * i, frame.color.payload.data() + 16 * i, 12);
  const auto error = LotusHeadless::WritePfm(image_root / (name + ".pfm"), image);
  Check(error.empty(), error.c_str());
}
struct Fixture {
  OffscreenRenderer& renderer;
  RenderWorld world;
  SceneExtraction extraction;
  OffscreenTarget target;
  PathTracingSettings settings;
  GpuSceneStats scene;
  std::uint64_t frame_index = 0;
  Fixture(OffscreenRenderer& r, Integrator integrator, unsigned size = 8) : renderer(r) {
    target.width = target.height = size;
    settings.integrator = integrator;
    settings.light_sampling = LightSampling::RestirInitial;
    settings.max_bounces = 1;
    settings.sample_index = 17;
  }
  GpuFrameEvidence Render(unsigned samples = 1) {
    auto snapshot = world.Commit();
    const auto upload = renderer.UpdateScene(extraction.Update(snapshot));
    Check(upload.status == FrameStatus::Pass, upload.detail.c_str());
    auto frame = renderer.RenderScene(ExtractDrawSummary(snapshot), target, samples, settings);
    Check(frame.status == FrameStatus::Pass, frame.detail.c_str());
    Check(frame.validation_message_count == 0, frame.validation_detail.c_str());
    return frame;
  }
  GpuFrameEvidence Temporal(TemporalFrameSettings temporal = {}, bool reuse = true) {
    settings.restir_temporal = reuse;
    temporal.frame_index = frame_index;
    auto snapshot = world.Commit();
    const auto upload = renderer.UpdateScene(extraction.Update(snapshot));
    Check(upload.status == FrameStatus::Pass, upload.detail.c_str());
    scene = upload.stats;
    auto frame = renderer.RenderTemporalScene(snapshot, target, 1, temporal, settings);
    Check(frame.status == FrameStatus::Pass, frame.detail.c_str());
    Check(frame.validation_message_count == 0, frame.validation_detail.c_str());
    ++frame_index;
    return frame;
  }
};

void SpatialArithmetic(OffscreenRenderer& renderer, Integrator integrator,
    RestirProposal proposal = RestirProposal::Power) {
  Fixture f(renderer, integrator, 64); PlaneWorld(f.world);
  f.settings.restir_proposal = proposal;
  const std::array<std::array<float, 3>, 3> colors{{{2, 0.5F, 1}, {0.2F, 2, 1.5F}, {1, 1, 1}}};
  for (unsigned i = 0; i < 3; ++i) {
    Light light; light.shape = LightShape::Distant; light.angle = 0; light.radiance = colors[i];
    if (i == 2) light.world_from_light[10] = -1;
    f.world.SetLight(std::to_string(i), light);
  }
  f.settings.restir_candidates = 2;
  f.settings.restir_max_history_candidates = 3;
  f.settings.restir_spatial = true;
  unsigned zero_sources = 0;
  for (bool temporal : {false, true}) {
    GpuFrameEvidence previous;
    for (unsigned frame = 0; frame < 6; ++frame) {
      const auto actual = f.Temporal({}, temporal);
      Check(actual.restir.spatial.size() == 4096 && actual.restir.spatial_sources.size() == 4096 &&
          actual.restir.spatial_row_pitch == 64 * sizeof(RestirReusePixel), "spatial debug extent");
      // Temporal's 768 plus the spatial input and sources with their mirrors.
      Check(actual.restir.reservoir_bytes == 928 * 4096, "spatial memory accounting");
      if (actual.restir.timestamp_available)
        Check(actual.restir.spatial_gpu_ms > 0, "spatial timestamp missing");
      Check(actual.restir.history_available == (temporal && frame != 0), "spatial temporal availability");
      if (temporal && frame != 0)
        Check(std::memcmp(actual.restir.previous.data(), previous.restir.spatial.data(),
            4096 * sizeof(RestirReusePixel)) == 0, "spatial output not retained as immutable history");
      for (unsigned slot = 0; slot < 4096; ++slot) {
        const auto& centre = actual.restir.temporal[slot];
        auto expected = vulkan_internal::Reservoir{};
        auto uv = centre.reservoir.uv;
        auto Merge = [&](const RestirReusePixel& source, unsigned cap, float random) {
          const auto& p = source.reservoir;
          const float target = p.light == 0 ? 1.0F / float(kPi) : p.light == 1 ? 1.5F / float(kPi) : 0;
          if (p.weight_sum == 0) ++zero_sources;
          if (vulkan_internal::MergeReevaluatedReservoir(expected,
                  {p.light, p.weight_sum, p.selected_target, p.candidate_count},
                  source.normalization, target, cap, random)) uv = p.uv;
        };
        Merge(centre, UINT32_MAX, 0);
        auto rng = Hash(slot ^ Hash((f.settings.sample_index + frame) ^ 0x369DEA0FU));
        unsigned supporting = centre.reservoir.candidate_count;
        const unsigned x = slot % 64, y = slot / 64;
        const std::array<unsigned, 4> neighbours{x != 0 ? slot - 1 : UINT32_MAX,
            x != 63 ? slot + 1 : UINT32_MAX, y != 0 ? slot - 64 : UINT32_MAX,
            y != 63 ? slot + 64 : UINT32_MAX};
        if (actual.restir.spatial_sources[slot] != neighbours) {
          std::cerr << "spatial slot=" << slot << " flags=" << centre.reservoir.flags << " actual=";
          for (auto s : actual.restir.spatial_sources[slot]) std::cerr << s << ',';
          std::cerr << " expected="; for (auto s : neighbours) std::cerr << s << ',';
          std::cerr << '\n';
        }
        Check(actual.restir.spatial_sources[slot] == neighbours, "spatial stencil/edge sources");
        for (auto source : neighbours) if (source != UINT32_MAX) {
          Merge(actual.restir.temporal[source], 3, Random(rng));
          supporting += std::min(actual.restir.temporal[source].reservoir.candidate_count, 3U);
        }
        if (expected.weight_sum == 0) supporting = 0;
        const auto& r = actual.restir.spatial[slot];
        Check(r.reservoir.light == expected.sample && r.reservoir.uv == uv &&
            r.reservoir.candidate_count == expected.candidate_count && r.supporting_candidates == supporting,
            "spatial CPU/GPU selection/count/support");
        Near(r.reservoir.weight_sum, expected.weight_sum, 2e-5, "spatial CPU/GPU weights");
        const auto w = vulkan_internal::ReservoirReuseNormalization(expected, supporting);
        Near(r.normalization, w, 8e-6, "spatial corrected normalization");
        if (expected.weight_sum > 0) for (int c = 0; c < 3; ++c)
          Near(r.reservoir.contribution[c], Lotus::Preview(Diffuse()).base_color[c] * colors[expected.sample][c] / kPi * w,
              1e-5, "spatial independent RGB");
        Check(r.reservoir.candidate_count <= (temporal ? 17U : 10U), "spatial counts uncapped");
      }
      previous = actual;
    }
    const auto mean = Mean(previous);
    for (int c = 0; c < 3; ++c)
      Near(mean[c], Lotus::Preview(Diffuse()).base_color[c] * (colors[0][c] + colors[1][c]) / kPi, 0.03,
          "spatial independent discrete integral");
    std::cout << "spatial CPU/GPU: temporal=" << temporal << " 6 x 4096; spatial_ms="
              << previous.restir.spatial_gpu_ms << " mean_R=" << mean[0] << '\n';
  }
  Check(zero_sources != 0, "spatial all-zero sources not covered");
}

void SpatialBoundaries(OffscreenRenderer& renderer, Integrator integrator) {
  Fixture f(renderer, integrator, 32);
  f.world.SetCamera(Perspective(100));
  f.world.SetMaterial("/diffuse", Diffuse());
  Light light; light.shape = LightShape::Distant; light.angle = 0; light.radiance = {2, 1, 0.5F};
  f.world.SetLight("/light", light);
  f.settings.restir_spatial = true;
  auto Panels = [&](float depth, float normal_x, bool material_boundary) {
    auto left = Panel(-12, 0, -12, 12, -4);
    auto right = Panel(0, 12, -12, 12, depth);
    right.normals.assign(6, {normal_x, 0, std::sqrt(1 - normal_x * normal_x)});
    f.world.SetMesh("/left", left, {}); f.world.SetMesh("/right", right, {});
    f.world.BindMaterial("/left", "/diffuse");
    f.world.SetMaterial("/other", Diffuse());
    f.world.BindMaterial("/right", material_boundary ? "/other" : "/diffuse");
  };
  for (unsigned boundary = 0; boundary < 5; ++boundary) {
    Panels(boundary == 1 ? -6.0F : -4.0F, boundary == 2 ? 0.6F : 0.0F, boundary == 3);
    if (boundary == 4) {
      auto right = Panel(0, 12, -12, 12, -4);
      for (auto& position : right.positions) position[2] -= 0.6F * position[0];
      right.normals.assign(6, {0, 0, 1});
      f.world.SetMesh("/right", right, {});
      f.world.BindMaterial("/right", "/diffuse");
    }
    const auto frame = f.Temporal({}, false);
    for (unsigned y = 1; y < 31; ++y) {
      const unsigned left = y * 32 + 15, right = left + 1;
      Check((frame.restir.spatial_sources[left][1] != UINT32_MAX) == (boundary == 0) &&
          (frame.restir.spatial_sources[right][0] != UINT32_MAX) == (boundary == 0),
          "spatial depth/normal/material boundary acceptance");
    }
    f.settings.restir_spatial = false; f.settings.light_sampling = LightSampling::Mis;
    const auto baseline = f.Render();
    for (unsigned i = 0; i < frame.color.payload.size() / sizeof(float); ++i) {
      float a, b;
      std::memcpy(&a, frame.color.payload.data() + sizeof(float) * i, sizeof(float));
      std::memcpy(&b, baseline.color.payload.data() + sizeof(float) * i, sizeof(float));
      Near(a, b, 4e-6, "spatial boundary image vs NEE/MIS");
    }
    f.settings.restir_spatial = true; f.settings.light_sampling = LightSampling::RestirInitial;
  }
  // Cropped source records must be overwritten and rejected by neighbours.
  f.target.data_window = {8, 8, 16, 16};
  const auto crop = f.Temporal({}, false);
  for (unsigned i = 0; i < 1024; ++i) {
    if (i % 32 < 8 || i % 32 >= 24 || i / 32 < 8 || i / 32 >= 24) {
      Check(crop.restir.spatial[i].reservoir.flags == 0 &&
          crop.restir.spatial[i].reservoir.candidate_count == 0, "spatial crop stale records");
    }
    for (auto source : crop.restir.spatial_sources[i]) if (source != UINT32_MAX)
      Check(source % 32 >= 8 && source % 32 < 24 && source / 32 >= 8 && source / 32 < 24,
          "spatial neighbour read outside data window");
  }
  std::cout << "spatial boundaries: depth, geometric/shading normal, material, cross-instance support and crop PASS\n";
}

void SpatialSupport(OffscreenRenderer& renderer, Integrator integrator) {
  Fixture f(renderer, integrator, 64);
  f.world.SetCamera(Perspective()); f.world.SetMaterial("/diffuse", Diffuse());
  for (unsigned i = 0; i < 2; ++i) {
    auto panel = Panel(i == 0 ? -12.0F : 0.0F, i == 0 ? 0.0F : 12.0F, -12, 12, -4);
    panel.normals.assign(6, {i == 0 ? -0.2F : 0.2F, 0, std::sqrt(0.96F)});
    f.world.SetMesh(std::to_string(i), panel, {}); f.world.BindMaterial(std::to_string(i), "/diffuse");
    Light light; light.shape = LightShape::Distant; light.angle = 0; light.radiance = {2, 1, 0.5F};
    light.world_from_light[8] = i == 0 ? -std::sqrt(0.9975F) : std::sqrt(0.9975F);
    light.world_from_light[10] = 0.05F;
    f.world.SetLight(std::to_string(i), light);
  }
  f.settings.restir_spatial = true; f.settings.restir_candidates = 1;
  f.settings.restir_max_history_candidates = 1;
  unsigned corrected = 0, zero_sources = 0;
  for (unsigned frame = 0; frame < 16; ++frame) {
    const auto actual = f.Temporal({}, false);
    for (unsigned y = 1; y < 63; ++y) for (unsigned x : {31U, 32U}) {
      const unsigned slot = y * 64 + x;
      const auto& p = actual.restir.spatial[slot];
      Check(actual.restir.spatial_sources[slot][x == 31 ? 1 : 0] != UINT32_MAX,
          "complementary support neighbours rejected");
      Check(p.reservoir.candidate_count == 5, "complementary support count");
      if (p.reservoir.weight_sum > 0) {
        Check(p.supporting_candidates == 4, "spatial normalized by total count across complementary support");
        ++corrected;
      }
      for (auto source : actual.restir.spatial_sources[slot])
        zero_sources += actual.restir.temporal[source].reservoir.weight_sum == 0;
    }
  }
  Check(corrected > 1000 && zero_sources > 0, "spatial differing/zero support coverage");
  const auto estimate = Mean(f.Temporal({}, false));
  f.settings.restir_spatial = false; f.settings.light_sampling = LightSampling::Mis;
  const auto baseline = Mean(f.Render(1024));
  for (int c = 0; c < 3; ++c) Near(estimate[c], baseline[c], 0.008,
      "spatial differing support vs NEE/MIS");
  std::cout << "spatial support: corrected=" << corrected << " zero_sources=" << zero_sources
            << " mean_R=" << estimate[0] << " mis_R=" << baseline[0] << '\n';
}

void SpatialLifecycle(OffscreenRenderer& renderer, Integrator integrator) {
  Fixture f(renderer, integrator, 8); PlaneWorld(f.world);
  Light light; light.shape = LightShape::Distant; light.angle = 0;
  f.world.SetLight("/light", light); f.settings.restir_spatial = true;
  (void)f.Temporal();
  const auto previous = f.Temporal();
  auto snapshot = f.world.Commit();
  TemporalFrameSettings temporal; temporal.frame_index = f.frame_index;
  for (unsigned test = 0; test < 6; ++test) {
    auto bad = f.settings;
    if (test == 0) bad.restir_spatial_radius = 0;
    if (test == 1) bad.restir_spatial_radius = 33;
    if (test == 2) bad.restir_max_history_candidates = 0;
    if (test == 3) bad.restir_max_history_candidates = 65537;
    if (test == 4) bad.light_sampling = LightSampling::Mis;
    if (test == 5) bad.output = SceneOutput::Albedo;
    const auto rejected = renderer.RenderTemporalScene(snapshot, f.target, 1, temporal, bad);
    Check(rejected.status == FrameStatus::Fail && !rejected.restir.available && !rejected.temporal.available,
        "invalid spatial request published products");
  }
  Check(renderer.RenderScene(ExtractDrawSummary(snapshot), f.target, 1, f.settings).status == FrameStatus::Fail,
      "ordinary RenderScene accepted spatial reuse");
  Check(renderer.RenderTemporalScene(snapshot, f.target, 2, temporal, f.settings).status == FrameStatus::Fail,
      "spatial reuse accepted multiple samples");
  const auto resumed = f.Temporal();
  Check(resumed.restir.history_available && std::memcmp(resumed.restir.previous.data(),
      previous.restir.spatial.data(), 64 * sizeof(RestirReusePixel)) == 0,
      "rejected spatial request consumed history");
  f.settings.restir_spatial_radius = 32;
  const auto isolated = f.Temporal();
  Check(!isolated.restir.history_available &&
      isolated.temporal.reset_reason == TemporalResetReason::RenderSettingsChanged,
      "spatial radius change did not reset history");
  Check(std::memcmp(isolated.restir.spatial.data(), isolated.restir.temporal.data(),
      64 * sizeof(RestirReusePixel)) == 0, "no-neighbour spatial result changed estimator");
  f.settings.restir_spatial = false;
  const auto disabled = f.Temporal();
  Check(!disabled.restir.history_available && disabled.restir.spatial.empty() &&
      disabled.restir.reservoir_bytes == isolated.restir.reservoir_bytes,
      "spatial switch failed reset or discarded retained capacity");
  std::cout << "spatial lifecycle: rejected requests preserve history; radius/mode resets; isolated passthrough PASS\n";
}

void SpatialOverflow(OffscreenRenderer& renderer, Integrator integrator) {
  Fixture f(renderer, integrator, 8); PlaneWorld(f.world);
  auto material = Diffuse(); Lotus::Preview(material).base_color = {1, 1, 1}; f.world.SetMaterial("/diffuse", material);
  Light light; light.shape = LightShape::Distant; light.angle = 0; light.radiance.fill(2.4e38F);
  f.world.SetLight("/light", light);
  f.settings.restir_candidates = 1; f.settings.restir_spatial = true;
  auto snapshot = f.world.Commit();
  Check(renderer.UpdateScene(f.extraction.Update(snapshot)).status == FrameStatus::Pass, "spatial overflow upload");
  TemporalFrameSettings temporal;
  const auto failed = renderer.RenderTemporalScene(snapshot, f.target, 1, temporal, f.settings);
  Check(failed.status == FrameStatus::Fail && !failed.restir.available && !failed.temporal.available &&
      failed.detail.find("spatial reservoir arithmetic") != std::string::npos,
      "spatial overflow published a frame or failed before spatial pass");
  Check(renderer.RenderTemporalScene(snapshot, f.target, 1, temporal, f.settings).status == FrameStatus::Fail,
      "spatial GPU arithmetic failure did not latch");
  std::cout << "spatial overflow: finite input streams, failed merge, no products PASS\n";
}

void SpatialMeasurements(OffscreenRenderer& renderer, Integrator integrator) {
  Fixture f(renderer, integrator, 32); PlaneWorld(f.world);
  std::array<double, 3> integral{};
  for (unsigned i = 0; i < 32; ++i) {
    Light light; light.shape = LightShape::Distant; light.angle = 0;
    light.radiance = {0.2F + float(i % 7) * 0.2F, 0.1F + float(i % 5) * 0.3F,
        0.3F + float(i % 3) * 0.4F};
    f.world.SetLight(std::to_string(i), light);
    for (int c = 0; c < 3; ++c) integral[c] += Lotus::Preview(Diffuse()).base_color[c] * light.radiance[c] / kPi;
  }
  f.settings.restir_candidates = 2; f.settings.restir_max_history_candidates = 8;
  for (unsigned mode = 0; mode < 4; ++mode) {
    f.settings.restir_spatial = (mode & 2) != 0;
    f.settings.restir_temporal = (mode & 1) != 0;
    f.settings.sample_index = 17; f.settings.light_sampling = LightSampling::RestirInitial;
    std::array<double, 3> mean{};
    double squared_error = 0, squared_delta = 0, gpu_ms = 0, initial_ms = 0, temporal_ms = 0, spatial_ms = 0;
    GpuFrameEvidence previous;
    // Four independent 16-frame sequences bound recursive correlations.
    constexpr unsigned frames = 64;
    for (unsigned frame = 0; frame < frames; ++frame) {
      auto camera = Perspective(); camera.view[12] = 0.02F * float(frame);
      f.world.SetCamera(camera);
      GpuFrameEvidence actual;
      if (mode == 0) {
        f.settings.sample_index = 17 + (frame / 16) * 4099 + frame % 16;
        actual = f.Render();
      }
      else {
        f.settings.sample_index = 17 + (frame / 16) * 4099;
        actual = f.Temporal({}, (mode & 1) != 0);
      }
      const auto rgb = Mean(actual);
      for (int c = 0; c < 3; ++c) mean[c] += rgb[c] / frames;
      for (unsigned slot = 0; slot < 1024; ++slot) for (int c = 0; c < 3; ++c) {
        float value; std::memcpy(&value, actual.color.payload.data() + slot * 16 + c * 4, 4);
        squared_error += std::pow(value - integral[c], 2);
        if (frame % 16 != 0) {
          float old; std::memcpy(&old, previous.color.payload.data() + slot * 16 + c * 4, 4);
          squared_delta += std::pow(value - old, 2);
        }
      }
      gpu_ms += actual.primary_ray_gpu_ms / frames;
      initial_ms += actual.restir.initial_gpu_ms / frames;
      temporal_ms += actual.restir.temporal_gpu_ms / frames;
      spatial_ms += actual.restir.spatial_gpu_ms / frames;
      previous = actual;
    }
    for (int c = 0; c < 3; ++c) Near(mean[c], integral[c], 0.025 * integral[c],
        "moving many-light mode against independent integral");
    const std::string prefix = integrator == Integrator::Reference ? "spatial-reference-" : "spatial-wavefront-";
    Save(previous, prefix + "mode" + std::to_string(mode));
    std::cout << "spatial measurement: integrator=" << (integrator == Integrator::Reference ? "reference" : "wavefront")
              << " mode=" << mode << " mean_RGB=" << mean[0] << ',' << mean[1] << ',' << mean[2]
              << " RMSE=" << std::sqrt(squared_error / (64 * 1024 * 3))
              << " frame_delta=" << std::sqrt(squared_delta / (60 * 1024 * 3))
              << " gpu_ms=" << gpu_ms << " initial_ms=" << initial_ms << " temporal_ms=" << temporal_ms
              << " spatial_ms=" << spatial_ms << " bytes=" << previous.restir.reservoir_bytes << '\n';
  }
  f.settings.restir_temporal = false; f.settings.restir_spatial = false;
  f.settings.light_sampling = LightSampling::Mis;
  const auto baseline = f.Render(512);
  const auto mean = Mean(baseline);
  for (int c = 0; c < 3; ++c) Near(mean[c], integral[c], 0.01 * integral[c], "many-light NEE/MIS integral");
  Save(baseline, integrator == Integrator::Reference ? "spatial-reference-mis" : "spatial-wavefront-mis");
  std::cout << "many-light independent RGB=" << integral[0] << ',' << integral[1] << ',' << integral[2]
            << " NEE/MIS=" << mean[0] << ',' << mean[1] << ',' << mean[2] << '\n';
}

void TemporalArithmetic(OffscreenRenderer& renderer, Integrator integrator) {
  Fixture f(renderer, integrator, 64);
  PlaneWorld(f.world);
  const std::array<std::array<float, 3>, 3> colors{{{2, 1, 0.5F}, {1, 2, 0.5F}, {0.5F, 1, 2}}};
  for (unsigned i = 0; i < 3; ++i) {
    Light light; light.shape = LightShape::Distant; light.angle = 0; light.radiance = colors[i];
    if (i == 2) light.world_from_light[10] = -1;
    f.world.SetLight(std::to_string(i), light);
  }
  f.settings.restir_candidates = 2;
  f.settings.restir_max_history_candidates = 3;
  GpuFrameEvidence previous;
  std::size_t zero_sources = 0;
  for (unsigned frame = 0; frame < 12; ++frame) {
    const auto actual = f.Temporal();
    Check(actual.restir.available && actual.restir.temporal.size() == 4096 &&
        actual.restir.temporal_row_pitch == 64 * sizeof(RestirReusePixel) &&
        actual.restir.history_available == (frame != 0), "temporal reservoir publication");
    // Initial 48 + 48, two 64-byte histories and their mirror, two 208-byte
    // surfaces without one.
    Check(actual.restir.reservoir_bytes == 768 * 4096, "temporal reservoir memory accounting");
    if (actual.restir.timestamp_available)
      Check(actual.restir.temporal_gpu_ms > 0, "temporal reservoir timestamp");
    if (frame != 0)
      Check(std::memcmp(actual.restir.previous.data(), previous.restir.temporal.data(),
          4096 * sizeof(RestirReusePixel)) == 0, "published history is not immutable preceding output");
    for (unsigned slot = 0; slot < 4096; ++slot) {
      const auto& initial = actual.restir.initial[slot];
      auto expected = vulkan_internal::Reservoir{initial.light, initial.weight_sum,
          initial.selected_target, initial.candidate_count};
      auto uv = initial.uv;
      unsigned supporting = initial.candidate_count;
      if (frame != 0) {
        const auto& old = previous.restir.temporal[slot];
        const auto& p = old.reservoir;
        const auto source = vulkan_internal::Reservoir{p.light, p.weight_sum, p.selected_target, p.candidate_count};
        auto rng = Hash(slot ^ Hash((f.settings.sample_index + frame) ^ 0x94D049BBU));
        const float target = p.light == 0 ? 1.0F / float(kPi)
                            : p.light == 1 ? 1.5F / float(kPi) : 0;
        if (p.weight_sum == 0) ++zero_sources;
        if (vulkan_internal::MergeReevaluatedReservoir(expected, source,
                old.normalization, target, 3, Random(rng)))
          uv = p.uv;
        if (expected.weight_sum > 0)
          supporting += std::min(p.candidate_count, 3U);
        else supporting = 0;
      }
      const auto& r = actual.restir.temporal[slot];
      if (!(r.reservoir.light == expected.sample && r.reservoir.uv == uv &&
          r.reservoir.candidate_count == expected.candidate_count &&
          r.supporting_candidates == supporting &&
          r.previous_index == (frame != 0 ? slot : UINT32_MAX)))
        std::cerr << "frame=" << frame << " slot=" << slot << " light=" << r.reservoir.light
                  << '/' << expected.sample << " M=" << r.reservoir.candidate_count << '/' << expected.candidate_count
                  << " support=" << r.supporting_candidates << '/' << supporting
                  << " prev=" << r.previous_index << " flags=" << r.reservoir.flags << '\n';
      Check(r.reservoir.light == expected.sample && r.reservoir.uv == uv &&
          r.reservoir.candidate_count == expected.candidate_count &&
          r.supporting_candidates == supporting &&
          r.previous_index == (frame != 0 ? slot : UINT32_MAX), "temporal CPU/GPU payload/count/support");
      Near(r.reservoir.weight_sum, expected.weight_sum, 4e-6, "temporal CPU/GPU sum");
      const auto w = frame == 0 ? vulkan_internal::ReservoirNormalization(expected)
          : vulkan_internal::ReservoirReuseNormalization(expected, supporting);
      Near(r.normalization, w, 4e-6, "temporal resolved normalization");
      if (expected.weight_sum > 0)
        for (int c = 0; c < 3; ++c)
          Near(r.reservoir.contribution[c], Lotus::Preview(Diffuse()).base_color[c] * colors[expected.sample][c] / kPi * w,
              5e-6, "temporal selected RGB against independent Lambert");
      Check(r.reservoir.candidate_count <= 5, "history candidate cap not applied to count");
    }
    previous = actual;
  }
  Check(zero_sources != 0, "zero observed history streams were not covered");
  const auto mean = Mean(previous);
  for (int c = 0; c < 3; ++c)
    Near(mean[c], Lotus::Preview(Diffuse()).base_color[c] * (colors[0][c] + colors[1][c]) / kPi,
        0.025, "temporal independent integral");
  std::cout << "temporal CPU/GPU oracle: 12 x 4096; capped M<=5; zero sources=" << zero_sources
            << " reuse_ms=" << previous.restir.temporal_gpu_ms << '\n';
}

void TemporalLifecycle(OffscreenRenderer& renderer, Integrator integrator) {
  Fixture f(renderer, integrator, 16); PlaneWorld(f.world);
  Light light; light.shape = LightShape::Distant; light.angle = 0; light.radiance = {2, 1, 0.5F};
  f.world.SetLight("/light", light);
  auto first = f.Temporal();
  Check(!first.restir.history_available, "first reservoir frame reused history");
  auto reused = f.Temporal();
  Check(reused.restir.history_available && reused.restir.temporal[128].reservoir.candidate_count == 16,
      "static history not reused");
  auto camera = Perspective(); camera.view = Translation(-0.25F, 0, 0);
  f.world.SetCamera(camera);
  const auto moving = f.Temporal();
  Check(moving.restir.history_available, "camera motion reset reservoir stream");
  std::size_t valid = 0, displaced = 0;
  for (unsigned i = 0; i < moving.restir.temporal.size(); ++i) {
    const auto& p = moving.restir.temporal[i];
    if (p.previous_index != UINT32_MAX) {
      ++valid; displaced += p.previous_index != i;
      Check(p.previous_index == moving.temporal.validity[i].previous_index,
          "reservoir did not use shared reprojection");
    }
  }
  Check(valid > 0 && displaced > 0, "camera motion did not reproject reservoirs");
  MeshInstance placement; placement.world_from_object = Translation(0.25F, 0, 0);
  f.world.SetMesh("/plane", kPlane, placement);
  Check(f.Temporal().restir.history_available, "nonemissive rigid motion cut reservoir history");
  auto reset = [&](TemporalResetReason reason, TemporalFrameSettings temporal = {}) {
    auto frame = f.Temporal(temporal);
    Check(!frame.restir.history_available && frame.restir.previous.empty() &&
        frame.temporal.reset_reason == reason, "reservoir reset reason/history");
    for (unsigned i = 0; i < frame.restir.initial.size(); ++i)
      Check(std::memcmp(&frame.restir.initial[i], &frame.restir.temporal[i].reservoir,
          sizeof(RestirPixel)) == 0, "reset did not resolve initial-only estimator");
    return frame;
  };
  light.radiance = {4, 2, 1}; f.world.SetLight("/light", light);
  reset(TemporalResetReason::SceneChanged);
  (void)f.Temporal();
  f.settings.restir_max_history_candidates = 1;
  reset(TemporalResetReason::RenderSettingsChanged);
  (void)f.Temporal();
  TemporalFrameSettings cut; cut.camera_cut = true;
  reset(TemporalResetReason::CameraCut, cut);
  (void)f.Temporal();
  f.frame_index += 2;
  reset(TemporalResetReason::FrameGap);
  (void)f.Temporal();
  f.target.width = f.target.height = 8;
  reset(TemporalResetReason::TargetChanged);
  (void)f.Temporal();
  f.settings.restir_candidates = 1;
  reset(TemporalResetReason::RenderSettingsChanged);
  (void)f.Temporal();
  auto snapshot = f.world.Commit();
  auto bad = f.settings; bad.restir_max_history_candidates = 0;
  TemporalFrameSettings t; t.frame_index = f.frame_index;
  auto failed = renderer.RenderTemporalScene(snapshot, f.target, 1, t, bad);
  Check(failed.status == FrameStatus::Fail && !failed.restir.available && !failed.temporal.available,
      "invalid reuse request published history");
  Check(f.Temporal().restir.history_available, "invalid request consumed preceding history");
  // Reject incompatible settings before reallocating a differently sized
  // target's metadata; returning to the last target must keep its history.
  t.frame_index = f.frame_index;
  auto other_target = f.target; other_target.width = other_target.height = 12;
  bad = f.settings; bad.integrator = static_cast<Integrator>(99);
  failed = renderer.RenderTemporalScene(snapshot, other_target, 1, t, bad);
  Check(failed.status == FrameStatus::Fail && !failed.restir.available,
      "invalid integrator with resized target was accepted");
  Check(f.Temporal().restir.history_available, "invalid resized request destroyed history");
  bad = f.settings; bad.restir_max_history_candidates = 65537;
  t.frame_index = f.frame_index;
  Check(renderer.RenderTemporalScene(snapshot, f.target, 1, t, bad).status == FrameStatus::Fail,
      "history cap above 65536 accepted");
  f.settings.restir_max_history_candidates = 65536;
  reset(TemporalResetReason::RenderSettingsChanged);
  Check(f.Temporal().restir.history_available, "maximum valid history cap rejected");
  f.settings.restir_temporal = false;
  (void)f.Render();
  reset(TemporalResetReason::RenderSettingsChanged);
  // Reservoir and radiance histories can be enabled together.
  TemporalFrameSettings radiance; radiance.accumulate_radiance = true;
  auto both = f.Temporal(radiance);
  Check(both.restir.available && both.temporal.radiance_available, "combined history unavailable");
  std::cout << "temporal lifecycle: camera/rigid motion, settings/light/cut/gap/target/ordinary resets PASS\n";
}

// Emissive-state animation: emission edits, toggles, visibility and emitter
// motion reset reservoir and radiance history; while table-backed emissive
// triangles exist any scene edit resets conservatively, camera motion does
// not. Each integrator's frames are kept so the second can be compared.
struct EmissiveFrame {
  TemporalResetReason reason;
  std::vector<RestirReusePixel> reservoirs;
  std::vector<std::uint8_t> color;
};
std::vector<EmissiveFrame> emissive_frames[2];
void EmissiveLifecycle(OffscreenRenderer& renderer, Integrator integrator, bool spatial) {
  using R = TemporalResetReason;
  Fixture f(renderer, integrator, 16); PlaneWorld(f.world);
  f.settings.restir_spatial = spatial;
  Light light; light.shape = LightShape::Distant; light.angle = 0; light.radiance = {0.5F, 0.5F, 0.5F};
  f.world.SetLight("/light", light);
  f.world.SetMesh("/emitter", Panel(0.5F, 1.5F, -0.5F, 0.5F, -2), {});
  Material emitter; Lotus::Preview(emitter).ior = 1; Lotus::Preview(emitter).base_color = {0, 0, 0}; Lotus::Preview(emitter).emission = {4, 2, 1};
  f.world.SetMaterial("/emitter", emitter); f.world.BindMaterial("/emitter", "/emitter");
  TemporalFrameSettings radiance; radiance.accumulate_radiance = true;
  std::vector<EmissiveFrame> frames;
  auto step = [&](R expected, std::uint32_t emissive) {
    auto frame = f.Temporal(radiance);
    const bool history = expected == R::None;
    Check(frame.temporal.reset_reason == expected && frame.restir.history_available == history &&
        frame.restir.previous.empty() != history && frame.temporal.radiance_available &&
        frame.temporal.previous_radiance.empty() != history, "emissive reset reason/history");
    Check(f.scene.emissive_triangles == emissive, "emissive light table size");
    std::size_t reused = 0, accumulated = 0;
    for (unsigned i = 0; i < frame.restir.temporal.size(); ++i) {
      const auto& p = frame.restir.temporal[i];
      reused += p.previous_index != UINT32_MAX;
      accumulated += frame.temporal.radiance[i].sample_count > 1;
      if (!history)
        Check(p.previous_index == UINT32_MAX && p.age == 0 && frame.temporal.radiance[i].sample_count <= 1 &&
            std::memcmp(&frame.restir.initial[i], &p.reservoir, sizeof(RestirPixel)) == 0,
            "reset reused a stale reservoir or radiance sample");
    }
    Check(history == (reused != 0) && history == (accumulated != 0), "retained history unused");
    frames.push_back({expected, spatial ? frame.restir.spatial : frame.restir.temporal, frame.color.payload});
  };
  step(R::FirstFrame, 2);
  step(R::None, 2);
  auto camera = Perspective(); camera.view = Translation(-0.25F, 0, 0);
  f.world.SetCamera(camera);
  step(R::None, 2);
  Lotus::Preview(emitter).emission = {1, 2, 4}; f.world.SetMaterial("/emitter", emitter);
  step(R::SceneChanged, 2);
  step(R::None, 2);
  MeshInstance placement; placement.world_from_object = Translation(0.25F, 0, 0);
  f.world.SetMesh("/plane", kPlane, placement);
  step(R::SceneChanged, 2);
  f.world.SetMesh("/emitter", Panel(0.5F, 1.5F, -0.5F, 0.5F, -2), placement);
  step(R::SceneChanged, 2);
  Lotus::Preview(emitter).emission = {0, 0, 0}; f.world.SetMaterial("/emitter", emitter);
  step(R::SceneChanged, 0);
  placement.world_from_object = Translation(0, 0, 0);
  f.world.SetMesh("/plane", kPlane, placement);
  step(R::None, 0);
  Lotus::Preview(emitter).emission = {4, 2, 1}; f.world.SetMaterial("/emitter", emitter);
  step(R::SceneChanged, 2);
  MeshInstance hidden = placement; hidden.world_from_object = Translation(0.25F, 0, 0); hidden.visible = false;
  f.world.SetMesh("/emitter", Panel(0.5F, 1.5F, -0.5F, 0.5F, -2), hidden);
  step(R::SceneChanged, 0);
  hidden.visible = true;
  f.world.SetMesh("/emitter", Panel(0.5F, 1.5F, -0.5F, 0.5F, -2), hidden);
  step(R::SceneChanged, 2);
  step(R::None, 2);
  auto& slot = emissive_frames[spatial ? 1 : 0];
  if (integrator == Integrator::Reference) {
    slot = std::move(frames);
  } else {
    Check(slot.size() == frames.size(), "emissive reference sequence missing");
    for (std::size_t i = 0; i < frames.size(); ++i)
      Check(slot[i].reason == frames[i].reason && slot[i].color == frames[i].color &&
          slot[i].reservoirs.size() == frames[i].reservoirs.size() &&
          std::memcmp(slot[i].reservoirs.data(), frames[i].reservoirs.data(),
              frames[i].reservoirs.size() * sizeof(RestirReusePixel)) == 0,
          "integrators differ under emissive animation");
  }
  std::cout << "emissive lifecycle" << (spatial ? " (spatial)" : "")
            << ": emission/toggle/visibility/emitter/conservative resets, camera and nonemissive retention PASS\n";
}

void TemporalSupport(OffscreenRenderer& renderer, Integrator integrator, bool spatial = false) {
  Fixture f(renderer, integrator, 64); PlaneWorld(f.world, 100);
  f.settings.restir_spatial = spatial;
  f.settings.restir_candidates = 1;
  f.settings.restir_max_history_candidates = 1;
  for (unsigned i = 0; i < 2; ++i) {
    Light light; light.shape = LightShape::Distant; light.angle = 0;
    light.radiance = {2, 1, 0.5F};
    light.world_from_light[8] = i == 0 ? -0.8F : 0.8F;
    light.world_from_light[10] = 0.6F;
    f.world.SetLight(std::to_string(i), light);
  }
  auto Tilt = [](float sine) {
    MeshInstance instance;
    instance.world_from_object = {0.5F, 0, -sine, 0, 0, 1, 0, 0,
        sine, 0, 0.5F, 0, 4 * sine, 0, -2, 1};
    return instance;
  };
  f.world.SetMeshInstance("/plane", Tilt(-0.8660254F));
  const auto source = f.Temporal();
  f.world.SetMeshInstance("/plane", Tilt(0.8660254F));
  TemporalFrameSettings temporal;
  temporal.validation.minimum_normal_cosine = -1;
  temporal.validation.relative_depth_tolerance = 1;
  const auto received = f.Temporal(temporal);
  unsigned covered = 0, zero_source = 0, receiving_zero = 0;
  for (unsigned i = 0; i < received.restir.temporal.size(); ++i) {
    const auto& r = received.restir.temporal[i];
    if (r.previous_index == UINT32_MAX) continue;
    ++covered;
    const auto& old = source.restir.temporal[r.previous_index];
    zero_source += old.reservoir.weight_sum == 0;
    receiving_zero += old.reservoir.weight_sum > 0;
    Check(r.reservoir.candidate_count == 2, "differing support lost zero-target history draws");
    if (r.reservoir.weight_sum > 0) {
      // Light 1 is supported only at the current tilted receiver. Source
      // draws must not enter the support denominator, even when observed zero.
      Check(r.reservoir.light == 1 && r.supporting_candidates == 1,
          "complementary support normalized by total represented count");
      Near(r.normalization, vulkan_internal::ReservoirReuseNormalization(
          {r.reservoir.light, r.reservoir.weight_sum, r.reservoir.selected_target, r.reservoir.candidate_count}, 1),
          2e-6, "GPU differing-support normalization");
    }
  }
  Check(covered > 1000 && zero_source > 0 && receiving_zero > 0,
      "complementary source support fixture did not exercise both streams");
  const auto estimate = Mean(received);
  f.settings.restir_temporal = false; f.settings.restir_spatial = false;
  f.settings.light_sampling = LightSampling::Mis;
  const auto baseline = Mean(f.Render(1024));
  for (int c = 0; c < 3; ++c)
    Near(estimate[c], baseline[c], 0.025, "moving differing-support temporal vs NEE/MIS");
  std::cout << "complementary support: accepted=" << covered << " zero streams=" << zero_source
            << " temporal_R=" << estimate[0] << " mis_R=" << baseline[0] << '\n';
}

void TemporalDisocclusion(OffscreenRenderer& renderer, Integrator integrator, bool spatial = false) {
  Fixture f(renderer, integrator, 32); PlaneWorld(f.world);
  f.settings.restir_spatial = spatial;
  f.world.SetMesh("/front", Panel(-1, 1, -1, 1, -3), {});
  auto front = Diffuse(); Lotus::Preview(front).base_color = {0.9F, 0.2F, 0.1F};
  f.world.SetMaterial("/front", front); f.world.BindMaterial("/front", "/front");
  Light light; light.shape = LightShape::Distant; light.angle = 0;
  light.radiance = {2, 1, 0.5F};
  light.world_from_light[8] = 0.8F; light.world_from_light[10] = 0.6F;
  f.world.SetLight("/light", light);
  (void)f.Temporal(); (void)f.Temporal();
  MeshInstance moved; moved.world_from_object = Translation(1.5F, 0, 0);
  f.world.SetMeshInstance("/front", moved);
  const auto frame = f.Temporal();
  Check(frame.restir.history_available, "rigid occluder edit globally reset reservoirs");
  unsigned rejected = 0, reused = 0;
  for (unsigned i = 0; i < frame.restir.temporal.size(); ++i) {
    const auto& p = frame.restir.temporal[i];
    if (frame.temporal.validity[i].valid == 0) {
      ++rejected;
      Check(p.previous_index == UINT32_MAX && p.reservoir.candidate_count == 8,
          "disoccluded surface reused reservoir history");
    } else reused += p.previous_index != UINT32_MAX;
  }
  Check(rejected != 0 && reused != 0, "moving occluder did not exercise validity boundary");
  f.settings.restir_temporal = false; f.settings.restir_spatial = false;
  f.settings.light_sampling = LightSampling::Mis;
  f.settings.sample_index += 2;
  const auto baseline = f.Render();
  // One discrete parallel light makes both estimators exact, including the
  // newly cast shadow; use identical jitter and compare every RGB channel.
  for (unsigned i = 0; i < frame.color.payload.size() / sizeof(float); ++i) {
    float a, b;
    std::memcpy(&a, frame.color.payload.data() + sizeof(float) * i, sizeof(float));
    std::memcpy(&b, baseline.color.payload.data() + sizeof(float) * i, sizeof(float));
    Near(a, b, 3e-6, "moving visibility/disocclusion temporal vs NEE/MIS pixel");
  }
  Save(frame, integrator == Integrator::Reference ? "temporal-disocclusion-reference" : "temporal-disocclusion-wavefront");
  std::cout << "disocclusion/current visibility: rejected=" << rejected << " reused=" << reused
            << "; per-channel NEE/MIS delta <=3e-6\n";
}

void Arithmetic(OffscreenRenderer& renderer, Integrator integrator) {
  Fixture f(renderer, integrator, 64);
  PlaneWorld(f.world);
  const std::array<std::array<float, 3>, 3> colors{{{2, 1, 0.5F}, {1, 2, 0.5F}, {0.5F, 1, 2}}};
  // Equal estimated powers give a uniform three-column alias table. Third
  // light is below the receiver, so its target is zero but its draws count.
  for (unsigned i = 0; i < 3; ++i) {
    Light light; light.shape = LightShape::Distant; light.angle = 0; light.radiance = colors[i];
    if (i == 2) light.world_from_light[10] = -1;
    f.world.SetLight(std::to_string(i), light);
  }
  const auto frame = f.Render();
  Check(frame.restir.available && frame.restir.initial.size() == 4096 &&
      frame.restir.row_pitch == 64 * sizeof(RestirPixel), "reservoir product extent");
  Check(frame.restir.reservoir_bytes == 2 * 4096 * sizeof(RestirPixel), "reservoir memory accounting");
  if (frame.restir.timestamp_available)
    Check(frame.restir.initial_gpu_ms > 0, "reservoir timestamp");
  std::size_t all_zero = 0;
  for (unsigned slot = 0; slot < 4096; ++slot) {
    auto rng = Hash(slot ^ Hash(f.settings.sample_index ^ 0xD1B54A35U));
    vulkan_internal::Reservoir expected;
    std::array<float, 2> selected_uv{};
    for (unsigned draw = 0; draw < f.settings.restir_candidates; ++draw) {
      const auto light = std::min(unsigned(Random(rng) * 3.0F), 2U);
      (void)Random(rng); // alias threshold is one
      const std::array<float, 2> uv{Random(rng), Random(rng)};
      const float random = Random(rng);
      const float target = light == 2 ? 0.0F : (light == 0 ? 1.0F : 1.5F) / float(kPi);
      if (vulkan_internal::StreamReservoirCandidate(expected, light, target, 1.0F / 3.0F, random))
        selected_uv = uv;
    }
    const auto& actual = frame.restir.initial[slot];
    Check(actual.flags == 1 && actual.light == expected.sample &&
        actual.candidate_count == expected.candidate_count && actual.uv == selected_uv,
        "GPU selection/payload/count differs from CPU oracle");
    Near(actual.weight_sum, expected.weight_sum, 2e-6, "GPU weight sum");
    Near(actual.selected_target, expected.selected_target, 2e-7, "GPU target");
    if (expected.weight_sum == 0) { ++all_zero; continue; }
    const auto normalization = vulkan_internal::ReservoirNormalization(expected);
    for (int c = 0; c < 3; ++c) {
      const double contribution = Lotus::Preview(Diffuse()).base_color[c] * colors[expected.sample][c] / kPi;
      Near(actual.contribution[c], contribution * normalization, 2e-6, "selected RGB resolve");
    }
    Near(actual.contribution[3], 1, 0, "unshadowed visibility");
  }
  std::cout << "CPU/GPU oracle: 4096 reservoirs; all-zero streams=" << all_zero
            << " initial_ms=" << frame.restir.initial_gpu_ms << '\n';
  // Deterministic integrator equivalence including selected payloads.
  f.settings.integrator = integrator == Integrator::Reference ? Integrator::Wavefront : Integrator::Reference;
  const auto other = f.Render();
  Check(std::memcmp(frame.restir.initial.data(), other.restir.initial.data(),
      frame.restir.initial.size() * sizeof(RestirPixel)) == 0, "integrators changed reservoirs");
  Check(frame.color.payload == other.color.payload, "parallel-light integrator mismatch");
  f.settings.integrator = integrator;
  // All-zero material still represents all candidate draws.
  auto black = Diffuse(); Lotus::Preview(black).base_color = {0, 0, 0}; f.world.SetMaterial("/diffuse", black);
  for (const auto& p : f.Render().restir.initial)
    Check(p.light == UINT32_MAX && p.weight_sum == 0 && p.candidate_count == 8 &&
        p.contribution == std::array<float, 4>{}, "all-zero target normalization");
}

void Visibility(OffscreenRenderer& renderer, Integrator integrator, bool spatial = false) {
  Fixture f(renderer, integrator, 16);
  f.settings.restir_spatial = spatial;
  PlaneWorld(f.world);
  Light light; light.shape = LightShape::Distant; light.angle = 0;
  const float x = std::sqrt(25.0F / 26.0F), z = std::sqrt(1.0F / 26.0F);
  light.world_from_light[8] = x; light.world_from_light[10] = z;
  light.radiance = {2, 1, 0.5F}; f.world.SetLight("/light", light);
  f.world.SetMesh("/blocker", Panel(5, 15, -6, 6, -2), {});
  Material blocker; Lotus::Preview(blocker).ior = 1; Lotus::Preview(blocker).base_color = {0, 0, 0};
  f.world.BindMaterial("/blocker", "/blocker");
  for (float opacity : {0.0F, 0.75F, 1.0F}) {
    blocker.geometry.opacity = opacity; f.world.SetMaterial("/blocker", blocker);
    const auto frame = spatial ? f.Temporal({}, false) : f.Render();
    for (unsigned i = 0; i < frame.restir.initial.size(); ++i) {
      const auto& p = spatial ? frame.restir.spatial[i].reservoir : frame.restir.initial[i];
      Check(p.flags == 1 && (spatial ? p.candidate_count >= 8 : p.candidate_count == 8) &&
          p.light == 0, "shadow affected candidate stream");
      Near(p.contribution[3], 1 - opacity, 1e-6, "selected transmittance");
    }
    const auto mean = Mean(frame);
    for (int c = 0; c < 3; ++c)
      Near(mean[c], Lotus::Preview(Diffuse()).base_color[c] * light.radiance[c] * z / kPi * (1 - opacity),
          2e-6, "shadowed independent irradiance");
  }
  std::cout << "visibility: transparent, fractional and opaque PASS\n";
}

void VisibilitySampleIdentity(OffscreenRenderer& renderer, Integrator integrator, bool spatial) {
  Fixture f(renderer, integrator, 32); PlaneWorld(f.world, 4);
  f.settings.restir_candidates = 1;
  f.settings.restir_spatial = spatial;
  Light light; light.shape = LightShape::Rect; light.width = 8; light.height = 4;
  light.world_from_light = Translation(6, 0, 0);
  light.radiance = {2, 1, 0.5F}; f.world.SetLight("/light", light);
  f.world.SetMesh("/blocker", Panel(1, 3, -10, 10, -2), {});
  Material blocker; blocker.geometry.opacity = 0.75F;
  f.world.SetMaterial("/blocker", blocker); f.world.BindMaterial("/blocker", "/blocker");
  unsigned same = 0, different = 0, changed_visibility = 0;
  for (unsigned frame_index = 0; frame_index < 6; ++frame_index) {
    // Rigid blocker motion retains history while changing current shadows.
    const float shift = float(frame_index % 2);
    MeshInstance moved; moved.world_from_object = Translation(shift, 0, 0);
    f.world.SetMeshInstance("/blocker", moved);
    const auto frame = f.Temporal();
    Check(frame.restir.history_available == (frame_index != 0), "visibility fixture lost history");
    for (unsigned slot = 0; slot < 1024; ++slot) {
      auto rng = Hash(slot ^ Hash(f.settings.sample_index + frame_index));
      const double receiver_x = 2.0 * (double(slot % 32) + Random(rng)) / 32 - 1.0;
      const double receiver_y = 1.0 - 2.0 * (double(slot / 32) + Random(rng)) / 32;
      // Independent ray/plane intersection: receiver z=-4 offset by 256
      // float ULPs towards +Z, rect point x=2+8u, blocker plane z=-2.
      constexpr double origin_z = -4.0 + 256.0 / 4194304.0;
      constexpr double t = (-2.0 - origin_z) / -origin_z;
      auto Verify = [&](const RestirPixel& p, double normalization) {
        Check(p.flags == 1 && p.light == 0, "area visibility fixture missed receiver/light");
        // Independent Lambert/rect Jacobian in the unit-square measure:
        // area * cos(receiver) * cos(light) / distance^2. The two cosines
        // equal -origin_z / distance here. Include both UV coordinates and
        // the exact current receiver, even when a neighbour/history wins.
        const double dx = 2.0 + 8.0 * p.uv[0] - receiver_x;
        const double dy = -2.0 + 4.0 * p.uv[1] - receiver_y;
        const double distance2 = dx * dx + dy * dy + origin_z * origin_z;
        const double jacobian = 32.0 * origin_z * origin_z / (distance2 * distance2);
        Near(p.selected_target, jacobian / kPi, 3e-6,
            "selected area target at current jittered receiver");
        for (unsigned c = 0; c < 3; ++c) {
          const double expected = Lotus::Preview(Diffuse()).base_color[c] * light.radiance[c] / kPi *
              jacobian * p.contribution[3] * normalization;
          Near(p.contribution[c], expected, 4e-6,
              "resolved area contribution at current jittered receiver");
        }
        const double crossing_x = receiver_x + t * (2.0 + 8.0 * p.uv[0] - receiver_x);
        // Leave a margin for float camera/triangle reconstruction at an edge.
        if (std::abs(crossing_x - (1 + shift)) < 1e-4 ||
            std::abs(crossing_x - (3 + shift)) < 1e-4) return;
        const double expected = crossing_x > 1 + shift && crossing_x < 3 + shift ? 0.25 : 1;
        Near(p.contribution[3], expected, 1e-6, "current receiver area-sample transmittance");
      };
      auto Compare = [&](const RestirReusePixel& reuse, const RestirPixel& input) {
        const auto& resolved = reuse.reservoir;
        Verify(resolved, reuse.normalization);
        if (resolved.light == input.light && resolved.uv == input.uv) ++same;
        else {
          ++different;
          changed_visibility += resolved.contribution[3] != input.contribution[3];
        }
      };
      const auto& initial = frame.restir.initial[slot];
      Verify(initial, vulkan_internal::ReservoirNormalization(
          {initial.light, initial.weight_sum, initial.selected_target, initial.candidate_count}));
      Compare(frame.restir.temporal[slot], initial);
      if (spatial)
        Compare(frame.restir.spatial[slot], frame.restir.temporal[slot].reservoir);
    }
  }
  Check(same != 0 && different != 0 && changed_visibility != 0,
      "area visibility fixture did not exercise retained and changed shadow rays");
  std::cout << "current area-sample target/RGB/visibility: retained=" << same << " changed=" << different
            << " changed transmittance=" << changed_visibility << " PASS\n";
}

void ProposalArithmetic(OffscreenRenderer& renderer, Integrator integrator) {
  Fixture f(renderer, integrator, 64); PlaneWorld(f.world);
  // Powers 1:3 give probabilities 1/4 and 3/4, and alias column zero
  // has threshold 1/2. This oracle enumerates the two-light integral without
  // consuming backend light-table records or shader sampling functions.
  for (unsigned i = 0; i < 2; ++i) {
    Light light; light.shape = LightShape::Distant; light.angle = 0;
    const float scale = i == 0 ? 1.0F : 3.0F;
    light.radiance = {scale, scale * 0.5F, scale * 0.25F};
    f.world.SetLight(std::to_string(i), light);
  }
  for (auto proposal : {RestirProposal::Power, RestirProposal::Uniform, RestirProposal::PowerUniform}) {
    f.settings.restir_proposal = proposal;
    const auto frame = f.Render();
    Check(frame.samples_per_pixel == 1, "proposal retained progressive accumulation");
    unsigned first_light = 0;
    for (unsigned slot = 0; slot < 4096; ++slot) {
      auto rng = Hash(slot ^ Hash(f.settings.sample_index ^ 0xD1B54A35U));
      vulkan_internal::Reservoir expected;
      std::array<float, 2> selected_uv{};
      float selected_q = 0;
      for (unsigned draw = 0; draw < f.settings.restir_candidates; ++draw) {
        const auto column = std::min(unsigned(Random(rng) * 2.0F), 1U);
        float choice = Random(rng);
        bool uniform = proposal == RestirProposal::Uniform;
        if (proposal == RestirProposal::PowerUniform) {
          uniform = choice < 0.5F;
          choice = (choice - 0.5F) * 2.0F;
        }
        const unsigned light = uniform || column == 1 || choice < 0.5F ? column : 1U;
        const float power = light == 0 ? 0.25F : 0.75F;
        const float q = proposal == RestirProposal::Uniform ? 0.5F :
            proposal == RestirProposal::PowerUniform ? 0.5F * (power + 0.5F) : power;
        const std::array<float, 2> uv{Random(rng), Random(rng)};
        const float random = Random(rng);
        const float target = (light == 0 ? 0.5F : 1.5F) / float(kPi);
        if (vulkan_internal::StreamReservoirCandidate(expected, light, target, q, random)) {
          selected_uv = uv;
          selected_q = q;
        }
      }
      const auto& actual = frame.restir.initial[slot];
      Check(actual.flags == 1 && actual.light == expected.sample && actual.uv == selected_uv &&
          actual.candidate_count == expected.candidate_count, "proposal CPU/GPU payload/count");
      Near(actual.proposal, selected_q, 1e-7, "selected marginal proposal density");
      Near(actual.selected_target, expected.selected_target, 2e-7, "proposal changed target measure");
      Near(actual.weight_sum, expected.weight_sum, 3e-6, "proposal CPU/GPU streaming weight");
      const double w = vulkan_internal::ReservoirNormalization(expected);
      for (unsigned c = 0; c < 3; ++c) {
        const double radiance = (expected.sample == 0 ? 1.0 : 3.0) * std::pow(0.5, c);
        Near(actual.contribution[c], Lotus::Preview(Diffuse()).base_color[c] * radiance / kPi * w,
            3e-6, "proposal independent selected RGB");
      }
      first_light += actual.light == 0;
    }
    Check(first_light > 0 && first_light < 4096, "proposal failed to select both lights");
    const auto converged = f.Render(255);
    Check(converged.samples_per_pixel == 256, "proposal progressive continuation");
    for (unsigned c = 0; c < 3; ++c)
      Near(Mean(converged)[c], Lotus::Preview(Diffuse()).base_color[c] * 4.0 * std::pow(0.5, c) / kPi,
          0.002, "proposal independent discrete integral");
  }
  auto snapshot = f.world.Commit();
  auto invalid = f.settings; invalid.restir_proposal = static_cast<RestirProposal>(99);
  Check(renderer.RenderScene(ExtractDrawSummary(snapshot), f.target, 1, invalid).status == FrameStatus::Fail,
      "unknown reservoir proposal accepted");
  Check(f.Render().samples_per_pixel == 257, "invalid proposal mutated accumulation");
  f.settings.restir_spatial = true;
  TemporalFrameSettings temporal; temporal.accumulate_radiance = true;
  for (auto proposal : {RestirProposal::Power, RestirProposal::Uniform, RestirProposal::PowerUniform}) {
    f.settings.restir_proposal = proposal;
    const auto first = f.Temporal(temporal);
    Check(!first.restir.history_available && !first.temporal.history_available &&
        (f.frame_index == 1 || first.temporal.reset_reason == TemporalResetReason::RenderSettingsChanged),
        "proposal retained incompatible reservoir/radiance history");
    const auto second = f.Temporal(temporal);
    Check(second.restir.history_available && second.temporal.history_available,
        "unchanged proposal lost reservoir/radiance history");
  }
  std::cout << "proposals: power/uniform/mixture CPU/GPU weights, integrals and history resets PASS\n";
}

// Double midpoint quadrature, independent of shader sampling and densities.
double PanelIntegral(bool disk) {
  double sum = 0;
  constexpr unsigned steps = 512;
  for (unsigned i = 0; i < steps; ++i) for (unsigned j = 0; j < steps; ++j) {
    double x, y, area;
    if (disk) {
      const double radius = 0.5 * std::sqrt((i + 0.5) / steps);
      const double phi = 2 * kPi * (j + 0.5) / steps;
      x = 1 + radius * std::cos(phi); y = radius * std::sin(phi); area = 0.25 * kPi;
    } else {
      x = 0.5 + (i + 0.5) / steps; y = -0.5 + (j + 0.5) / steps; area = 1;
    }
    const double distance2 = x * x + y * y + 4;
    sum += 4 / (distance2 * distance2) * area;
  }
  return sum / (steps * steps * kPi);
}
void Lighting(OffscreenRenderer& renderer, Integrator integrator,
    RestirProposal proposal = RestirProposal::Power) {
  SceneExtraction extraction;
  for (const char* name : {"rect", "disk", "sphere", "sphere-large", "distant", "emissive", "environment", "constant"}) {
    Fixture f(renderer, integrator);
    f.settings.restir_proposal = proposal;
    f.extraction = std::move(extraction);
    PlaneWorld(f.world, 100);
    const std::array<float, 3> radiance{4, 2, 1};
    double factor = 0;
    const std::string kind = name;
    if (kind == "emissive") {
      f.world.SetMesh("/emitter", Panel(0.5F, 1.5F, -0.5F, 0.5F, -2), {});
      Material emitter; Lotus::Preview(emitter).ior = 1; Lotus::Preview(emitter).base_color = {0, 0, 0}; Lotus::Preview(emitter).emission = radiance;
      f.world.SetMaterial("/emitter", emitter); f.world.BindMaterial("/emitter", "/emitter");
      factor = PanelIntegral(false);
    } else if (kind == "environment") {
      Texture texture; texture.width = 4; texture.height = 2; texture.format = TextureFormat::Rgba32Float;
      const float rgba[4]{4, 2, 1, 1};
      texture.texels.resize(8 * 16);
      for (unsigned i = 0; i < 8; ++i) std::memcpy(texture.texels.data() + i * 16, rgba, 16);
      f.world.SetTexture("/env", std::move(texture));
      EnvironmentMap map; map.texture = "/env"; f.world.SetEnvironmentMap(map); factor = 1;
    } else if (kind == "constant") {
      f.world.SetEnvironment(radiance); factor = 1;
    } else {
      Light light; light.radiance = radiance; light.world_from_light = Translation(1, 0, -2);
      if (kind == "rect") { light.shape = LightShape::Rect; factor = PanelIntegral(false); }
      if (kind == "disk") { light.shape = LightShape::Disk; factor = PanelIntegral(true); }
      if (kind == "sphere") { light.shape = LightShape::Sphere; factor = 0.25 / 5 * (2 / std::sqrt(5.0)); }
      if (kind == "sphere-large") {
        light.shape = LightShape::Sphere; light.radius = 1.5F;
        factor = 2.25 / 5 * (2 / std::sqrt(5.0));
      }
      if (kind == "distant") { light.shape = LightShape::Distant; light.angle = 60; factor = 0.25; }
      f.world.SetLight("/light", light);
    }
    // Alternative proposals need multiple unequal table probabilities to
    // detect accidental mixing of proposal q with area/environment Jacobians.
    const bool mixed = proposal != RestirProposal::Power;
    if (mixed) {
      Light parallel; parallel.shape = LightShape::Distant; parallel.angle = 0;
      parallel.radiance = {0.25F, 0.125F, 0.0625F};
      f.world.SetLight("/parallel", parallel);
    }
    const auto initial = f.Render(1024);
    const auto mean = Mean(initial);
    f.settings.light_sampling = LightSampling::Mis;
    const auto mis = f.Render(1024);
    const auto baseline = Mean(mis);
    const std::string prefix = std::string(integrator == Integrator::Reference ? "reference-" : "wavefront-") +
        (proposal == RestirProposal::Uniform ? "uniform-" :
            proposal == RestirProposal::PowerUniform ? "mixture-" : "");
    Save(initial, prefix + kind + "-initial");
    Save(mis, prefix + kind + "-mis");
    for (int c = 0; c < 3; ++c) {
      const double expected = Lotus::Preview(Diffuse()).base_color[c] *
          (radiance[c] * factor + (mixed ? 0.25 * std::pow(0.5, c) / kPi : 0.0));
      const double tolerance = expected * 0.02 + 0.0001;
      Near(mean[c], expected, tolerance, "initial-only independent lighting integral");
      Near(baseline[c], expected, tolerance, "NEE/MIS independent lighting integral");
      Near(mean[c], baseline[c], tolerance, "initial-only versus converged NEE/MIS");
    }
    std::cout << name << ": expected_R=" << Lotus::Preview(Diffuse()).base_color[0] * radiance[0] * factor
              << " initial_R=" << mean[0] << " mis_R=" << baseline[0]
              << " initial_ms=" << initial.restir.initial_gpu_ms << '\n';
    extraction = std::move(f.extraction);
  }
}

// Independently reconstruct both branches of a single fresh Lambert sample.
// Two full-sphere distant lights have exact power probabilities 1/4 and 3/4.
// Their BSDF-hit densities differ from candidate q for alternative proposals.
void BsdfPartition(OffscreenRenderer& renderer, Integrator integrator) {
  Fixture f(renderer, integrator);
  PlaneWorld(f.world);
  f.settings.restir_candidates = 1;
  for (unsigned j = 0; j < 2; ++j) {
    Light light; light.shape = LightShape::Distant; light.angle = 360;
    const float scale = j ? 3.0F : 1.0F;
    light.radiance = {scale, 2 * scale, 4 * scale};
    f.world.SetLight(j ? "/b" : "/a", light);
  }
  for (auto proposal : {RestirProposal::Power, RestirProposal::Uniform, RestirProposal::PowerUniform}) {
    for (unsigned mode = 0; mode < 4; ++mode) {
      f.settings.restir_proposal = proposal;
      f.settings.restir_spatial = (mode & 2) != 0;
      for (unsigned frame_index = 0; frame_index < (mode ? 3U : 1U); ++frame_index) {
        TemporalFrameSettings temporal; temporal.camera_cut = frame_index == 0;
        const auto frame = f.Temporal(temporal, (mode & 1) != 0);
        for (unsigned slot = 0; slot < 64; ++slot) {
          const auto& p = mode & 2 ? frame.restir.spatial[slot].reservoir :
              mode & 1 ? frame.restir.temporal[slot].reservoir : frame.restir.initial[slot];
          double light_weight = 0;
          if (p.weight_sum > 0) {
            Check(p.light < 2, "partition selected light");
            const double probability = p.light ? 0.75 : 0.25;
            const double cosine = 1 - 2 * double(p.uv[0]);
            Check(cosine > 0, "partition selected backface");
            light_weight = probability * probability /
                (probability * probability + 16 * cosine * cosine);
          }
          auto rng = Hash(slot ^ Hash(f.settings.sample_index + frame_index));
          Random(rng); Random(rng); // Camera jitter.
          const double cosine2 = 1 - double(Random(rng)); // Squared disk radius.
          float rgba[4];
          std::memcpy(rgba, frame.color.payload.data() + 16 * slot, 16);
          for (int c = 0; c < 3; ++c) {
            double expected = p.contribution[c] * light_weight;
            for (unsigned j = 0; j < 2; ++j) {
              const double probability = j ? 0.75 : 0.25;
              const double radiance = (j ? 3 : 1) * std::pow(2.0, c);
              expected += Lotus::Preview(Diffuse()).base_color[c] * radiance *
                  (16 * cosine2 / (16 * cosine2 + probability * probability));
            }
            if (std::abs(rgba[c] - expected) > 2e-5)
              std::cerr << "partition context: proposal=" << unsigned(proposal) << " mode=" << mode
                  << " frame=" << frame_index << " slot=" << slot << " channel=" << c
                  << " light=" << p.light << " uv=" << p.uv[0] << " bsdf_cos2=" << cosine2
                  << " light_rgb=" << p.contribution[c] << " light_weight=" << light_weight << '\n';
            Near(rgba[c], expected, 2e-5, "independent per-sample reservoir/BSDF partition");
          }
        }
      }
    }
  }
  std::cout << "BSDF partition: independent fresh RGB, 3 proposals x 4 modes; 3 reuse frames PASS\n";
}

// With one delta light every candidate has the same direction. Re-evaluating
// it on the stored receiver must recover the fresh hit's RGB, even when the
// coat has its own normal and the layers have different tints.
void MaterialReuse(OffscreenRenderer& renderer, Integrator integrator,
    const char* model, Material material, bool profile = false) {
  Fixture f(renderer, integrator, 64);
  PlaneWorld(f.world);
  auto plane = kPlane;
  plane.texcoords["st"] = {{0, 0}, {1, 0}, {1, 1}, {0, 0}, {1, 1}, {0, 1}};
  f.world.SetMesh("/plane", plane, {});
  f.world.SetTexture("/tilt", Texture{1, 1, TextureFormat::Rgba8Unorm, {128, 0, 221, 153}});
  material.geometry.texcoords = "st";
  f.world.SetMaterial("/diffuse", material);
  Light light;
  light.shape = LightShape::Distant;
  light.angle = 0;
  light.radiance = {1, 2, 3};
  f.world.SetLight("/sun", light);
  f.settings.restir_spatial = true;
  double max_error = 0;
  bool changed_uv = false;
  std::vector<double> temporal_ms, spatial_ms;
  const unsigned frames = profile ? 256 : 18;
  const char* name = integrator == Integrator::Reference ? "Reference" : "Wavefront";
  for (unsigned i = 0; i < frames; ++i) {
    const auto start = std::chrono::system_clock::now();
    const auto frame = f.Temporal();
    const auto& r = frame.restir;
    if (profile) {
      using namespace std::chrono;
      Check(r.timestamp_available, "MaterialX profiling requires GPU timestamps");
      std::cout << "sample," << name << ',' << i << ','
                << duration_cast<milliseconds>(start.time_since_epoch()).count() << ','
                << duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count() << ','
                << r.temporal_gpu_ms << ',' << r.spatial_gpu_ms << '\n';
    }
    Check(r.initial.size() == 4096 && r.temporal.size() == 4096 && r.spatial.size() == 4096 &&
        r.history_available == (i != 0), "MaterialX reservoir products");
    Check(r.reservoir_bytes == 928 * r.initial.size(), "MaterialX reservoir memory");
    // Keep the cold samples in the trace, out of the timing summary.
    if (profile && i >= frames / 2) {
      temporal_ms.push_back(r.temporal_gpu_ms);
      spatial_ms.push_back(r.spatial_gpu_ms);
    }
    for (std::size_t slot = 0; slot < r.initial.size(); ++slot) {
      const auto& fresh = r.initial[slot];
      const auto& temporal = r.temporal[slot].reservoir;
      const auto& spatial = r.spatial[slot].reservoir;
      Check(i == 0 || temporal.candidate_count > fresh.candidate_count, "MaterialX temporal reuse");
      Check(spatial.candidate_count > temporal.candidate_count, "MaterialX spatial reuse");
      changed_uv |= spatial.uv != temporal.uv;
      Check(spatial.selected_target == temporal.selected_target,
          "parallel light target changed at the same MaterialX receiver");
      for (int c = 0; c < 3; ++c) {
        const float expected = fresh.contribution[c];
        Check(expected > 0, "MaterialX fresh contribution");
        for (const auto* reused : {&temporal, &spatial}) {
          const double value = reused->contribution[c];
          Near(value, expected, 2e-5, "MaterialX reused RGB");
          max_error = std::max(max_error, std::abs(value - expected));
        }
      }
    }
  }
  Check(changed_uv, "MaterialX spatial reuse never changed the parallel light UV");
  std::cout << model << " " << name << " max RGB error=" << max_error;
  if (profile) {
    const auto median = [](std::vector<double>& samples) {
      std::sort(samples.begin(), samples.end());
      const auto n = samples.size();
      return (samples[(n - 1) / 2] + samples[n / 2]) / 2;
    };
    std::cout << " second-half median GPU ms temporal=" << median(temporal_ms)
              << " spatial=" << median(spatial_ms);
  }
  std::cout << '\n';

  if (profile) return;
  // A distant light with a finite cone must still use the winning UV.
  // At 60 degrees half-angle its solid angle is pi, cancelling the
  // Lambertian 1/pi. Unit blue reflectance leaves just cos(theta).
  f.world.SetMaterial("/diffuse", Diffuse());
  light.angle = 120;
  light.normalize = false;
  light.radiance = {1, 1, 1};
  f.world.SetLight("/sun", light);
  const auto cone = f.Temporal({}, false);
  const auto& r = cone.restir;
  Check(r.spatial.size() == 4096 && r.temporal.size() == 4096, "finite cone products");
  changed_uv = false;
  for (std::size_t slot = 0; slot < r.spatial.size(); ++slot) {
    const auto& selected = r.spatial[slot].reservoir;
    changed_uv |= selected.uv != r.temporal[slot].reservoir.uv;
    Near(selected.selected_target, 1.0 - 0.5 * selected.uv[0], 2e-6,
        "finite cone spatial target ignored the selected UV");
  }
  Check(changed_uv, "finite cone spatial reuse never changed the UV");
}

TextureInput TiltedCoat() {
  return TextureInput{"/tilt", 0, TextureWrap::Clamp, TextureWrap::Clamp};
}

void OpenPbrReuse(OffscreenRenderer& renderer, Integrator integrator, bool profile = false) {
  Material material;
  auto& surface = material.surface.emplace<OpenPbr>();
  surface.base_color = {0.2F, 0.6F, 0.8F};
  surface.base_diffuse_roughness = 0.8F;
  surface.base_metalness = 0.4F;
  surface.specular_roughness = 0.45F;
  surface.coat_normal_texture = TiltedCoat();
  surface.coat_weight_texture = surface.coat_normal_texture;
  surface.coat_weight_texture->channel = 3;
  surface.coat_roughness = 0.35F;
  surface.coat_color = {0.9F, 0.7F, 0.5F};
  surface.fuzz_weight = 0.7F;
  surface.fuzz_color = {0.3F, 0.6F, 0.9F};
  MaterialReuse(renderer, integrator, "OpenPBR", material, profile);
}

void GltfReuse(OffscreenRenderer& renderer, Integrator integrator) {
  Material material;
  auto& surface = material.surface.emplace<GltfPbr>();
  surface.base_color.value = {0.2F, 0.6F, 0.8F};
  surface.metallic.value = 0.4F;
  surface.roughness.value = 0.45F;
  surface.clearcoat_normal_texture = TiltedCoat();
  surface.clearcoat.value = 0.6F;
  surface.clearcoat_roughness.value = 0.35F;
  surface.sheen_color.value = {0.3F, 0.6F, 0.9F};
  surface.sheen_roughness.value = 0.5F;
  MaterialReuse(renderer, integrator, "glTF PBR", material);
}

void StandardReuse(OffscreenRenderer& renderer, Integrator integrator) {
  Material material;
  auto& surface = material.surface.emplace<StandardSurface>();
  surface.base_color.value = {0.2F, 0.6F, 0.8F};
  surface.metalness.value = 0.4F;
  surface.specular_roughness.value = 0.45F;
  surface.coat_normal_texture = TiltedCoat();
  surface.coat.value = 0.6F;
  surface.coat_roughness.value = 0.35F;
  surface.sheen.value = 0.7F;
  surface.sheen_color.value = {0.3F, 0.6F, 0.9F};
  MaterialReuse(renderer, integrator, "Standard Surface", material);
}

// Reuse must reconstruct the coated dielectric and its underlying sheen
// from the stored terms, even on frames with both reuse passes active.
void StandardSurfaceFurnace(OffscreenRenderer& renderer, Integrator integrator) {
  Fixture f(renderer, integrator, 64);
  PlaneWorld(f.world, 100);
  Material material;
  auto& surface = material.surface.emplace<StandardSurface>();
  surface.base_color.value = {1, 1, 1};
  surface.specular_roughness.value = 0.55F;
  surface.coat.value = 0.65F;
  surface.coat_roughness.value = 0.45F;
  surface.sheen.value = 0.5F;
  surface.sheen_roughness.value = 0.6F;
  f.world.SetMaterial("/diffuse", material);
  Light sky;
  sky.shape = LightShape::Distant;
  sky.angle = 360;
  sky.radiance = {1, 2, 3};
  f.world.SetLight("/sky", sky);
  f.settings.restir_spatial = true;
  f.settings.restir_temporal = true;
  std::array<double, 3> mean{};
  for (unsigned i = 0; i < 16; ++i) {
    const auto frame = f.Temporal();
    Check(!frame.restir.spatial.empty() && (i == 0 || frame.restir.history_available),
        "Standard Surface reservoir history unavailable");
    const auto value = Mean(frame);
    for (int c = 0; c < 3; ++c) mean[c] += value[c] / 16;
  }
  for (int c = 0; c < 3; ++c)
    Near(mean[c], sky.radiance[c], 0.02 * sky.radiance[c], "Standard Surface reuse furnace");
}

void GlossyFurnace(OffscreenRenderer& renderer, Integrator integrator) {
  const std::array<float, 3> reflectance{0.9F, 0.55F, 0.2F};
  std::array<double, 3> integral{};
  // Normal-incidence GGX half-vector quadrature in double precision, using
  // its inverse NDF CDF rather than the shader's visible-normal sampler.
  constexpr unsigned steps = 65536;
  constexpr double alpha = 0.08 * 0.08;
  for (unsigned i = 0; i < steps; ++i) {
    const double u = (i + 0.5) / steps;
    const double h_z = 1 / std::sqrt(1 + alpha * alpha * u / (1 - u));
    const double wi_z = 2 * h_z * h_z - 1;
    if (wi_z <= 0) continue;
    const double g = 2 / (1 + std::sqrt(1 + alpha * alpha * (1 - wi_z * wi_z) / (wi_z * wi_z)));
    for (unsigned c = 0; c < 3; ++c)
      integral[c] += (reflectance[c] + (1 - reflectance[c]) * std::pow(1 - h_z, 5)) * g / steps;
  }
  Fixture f(renderer, integrator);
  PlaneWorld(f.world, 100);
  Material metal; Lotus::Preview(metal).base_color = reflectance; Lotus::Preview(metal).metallic = 1; Lotus::Preview(metal).roughness = 0.08F;
  f.world.SetMaterial("/diffuse", metal);
  f.settings.restir_candidates = 1;
  Light light; light.shape = LightShape::Distant; light.angle = 360; light.radiance = {1, 3, 2};
  f.world.SetLight("/distant", light);
  Texture texture; texture.width = 4; texture.height = 2; texture.format = TextureFormat::Rgba32Float;
  const float rgba[4]{2, 1, 4, 1};
  texture.texels.resize(8 * 16);
  for (unsigned i = 0; i < 8; ++i) std::memcpy(texture.texels.data() + i * 16, rgba, 16);
  f.world.SetTexture("/env", std::move(texture));
  EnvironmentMap map; map.texture = "/env"; f.world.SetEnvironmentMap(map);
  f.world.SetEnvironment({0.125F, 0.25F, 0.5F});
  for (auto proposal : {RestirProposal::Power, RestirProposal::Uniform, RestirProposal::PowerUniform}) {
    for (unsigned mode = 0; mode < 4; ++mode) {
      f.settings.restir_proposal = proposal;
      f.settings.restir_temporal = (mode & 1) != 0;
      f.settings.restir_spatial = (mode & 2) != 0;
      std::array<double, 3> mean{};
      if (mode == 0) {
        mean = Mean(f.Render(8));
      } else {
        for (unsigned frame_index = 0; frame_index < 8; ++frame_index) {
          TemporalFrameSettings temporal; temporal.camera_cut = frame_index == 0;
          const auto frame = f.Temporal(temporal, (mode & 1) != 0);
          const auto fresh = Mean(frame);
          for (unsigned c = 0; c < 3; ++c) mean[c] += fresh[c] / 8;
        }
      }
      const std::array<double, 3> incoming{3.125, 4.25, 6.5};
      for (unsigned c = 0; c < 3; ++c)
        Near(mean[c], incoming[c] * integral[c], 0.006 * incoming[c] * integral[c],
            "roughness-0.08 independent mixed-light furnace integral");
    }
  }
  std::cout << "glossy furnace: independent GGX quadrature, 3 proposals x 4 modes PASS\n";
}

void Lifecycle(OffscreenRenderer& renderer, Integrator integrator) {
  Fixture f(renderer, integrator, 4); PlaneWorld(f.world);
  Light light; light.shape = LightShape::Distant; light.angle = 0; f.world.SetLight("/light", light);
  f.settings.max_samples = 2;
  const auto first = f.Render(2);
  Check(first.samples_per_pixel == 2 && first.restir.available, "fresh sample publication");
  const auto frozen = f.Render();
  Check(frozen.samples_per_pixel == 2 && !frozen.restir.available &&
        frozen.color.payload == first.color.payload, "sample cap stale publication");
  auto snapshot = f.world.Commit();
  for (unsigned count : {0U, 65U}) {
    auto invalid = f.settings; invalid.restir_candidates = count;
    Check(renderer.RenderScene(ExtractDrawSummary(snapshot), f.target, 1, invalid).status == FrameStatus::Fail,
        "invalid candidate count accepted");
  }
  f.settings.restir_candidates = 3;
  Check(f.Render().samples_per_pixel == 1, "candidate count did not reset accumulation");
  for (unsigned count : {1U, 64U}) {
    f.settings.restir_candidates = count;
    const auto changed = f.Render();
    Check(changed.samples_per_pixel == 1, "candidate endpoint did not reset accumulation");
    for (const auto& p : changed.restir.initial)
      Check(p.candidate_count == count, "candidate endpoint count");
  }
  f.settings.restir_candidates = 3;
  f.target.width = 3; f.target.height = 2; f.target.data_window = {1, 0, 1, 2};
  const auto crop = f.Render();
  for (unsigned i = 0; i < 6; ++i) {
    const auto& p = crop.restir.initial[i];
    if (i % 3 == 1) Check(p.flags == 1 && p.candidate_count == 3, "cropped surface");
    else Check(p.flags == 0 && p.light == UINT32_MAX && p.candidate_count == 0, "stale out-of-window reservoir");
  }
  light.radiance[0] = 2; f.world.SetLight("/light", light);
  const auto edited = f.Render();
  Check(edited.samples_per_pixel == 1 && edited.restir.scene_generation > crop.restir.scene_generation,
      "light edit retained accumulation/domain identity");
  f.settings.max_bounces = 0;
  const auto emission_only = f.Render();
  for (unsigned i = 0; i < emission_only.restir.initial.size(); ++i) {
    const auto& p = emission_only.restir.initial[i];
    Check(p.flags == (i % 3 == 1 ? 1U : 0U) && p.candidate_count == 0 && p.light == UINT32_MAX,
        "zero scattering limit generated candidates");
  }
  f.settings.max_bounces = 1;
  // Camera rays missing an existing TLAS must overwrite stale products.
  auto moved_camera = Perspective(); moved_camera.view = Translation(-100, 0, 0);
  f.world.SetCamera(moved_camera);
  for (const auto& p : f.Render().restir.initial)
    Check(p.flags == 0 && p.light == UINT32_MAX && p.candidate_count == 0, "camera miss stale reservoir");
  f.world.SetCamera(Perspective());
  f.world.RemoveMesh("/plane");
  const auto empty = f.Render();
  for (const auto& p : empty.restir.initial)
    Check(p.flags == 0 && p.light == UINT32_MAX && p.candidate_count == 0, "empty scene stale reservoir");

  // Reservoir state stays outside shared temporal validity/radiance buffers.
  Fixture t(renderer, integrator, 4); PlaneWorld(t.world); t.world.SetLight("/light", light);
  t.extraction = std::move(f.extraction);
  snapshot = t.world.Commit();
  Check(renderer.UpdateScene(t.extraction.Update(snapshot)).status == FrameStatus::Pass, "temporal upload");
  TemporalFrameSettings temporal; temporal.accumulate_radiance = true;
  const auto Render = [&]() {
    auto frame = renderer.RenderTemporalScene(snapshot, t.target, 1, temporal, t.settings);
    Check(frame.status == FrameStatus::Pass, frame.detail.c_str());
    Check(frame.validation_message_count == 0, frame.validation_detail.c_str());
    ++temporal.frame_index;
    return frame;
  };
  (void)Render();
  Check(Render().temporal.history_available, "stationary temporal radiance missing");
  t.settings.restir_candidates = 4;
  const auto changed = Render();
  Check(!changed.temporal.history_available &&
      changed.temporal.reset_reason == TemporalResetReason::RenderSettingsChanged,
      "candidate count retained incompatible temporal radiance");
  std::cout << "lifecycle: limits, resets, crop, resize, empty scene, temporal key PASS\n";
}
void Cornell(OffscreenRenderer& renderer, Integrator integrator) {
  Fixture f(renderer, integrator, 32);
  LotusHeadless::SetCornellBox(f.world); f.settings.max_bounces = 16;
  const auto initial_frame = f.Render(1024);
  const auto initial = Mean(initial_frame);
  f.settings.light_sampling = LightSampling::Mis;
  const auto baseline_frame = f.Render(1024);
  const auto baseline = Mean(baseline_frame);
  for (int c = 0; c < 3; ++c)
    Near(initial[c], baseline[c], 0.02 * baseline[c] + 0.001, "multibounce NEE/MIS comparison");
  // Compare image regions as well as the global mean.
  for (unsigned y = 0; y < 32; y += 8) for (unsigned x = 0; x < 32; x += 8) {
    std::array<double, 3> a{}, b{};
    for (unsigned dy = 0; dy < 8; ++dy) for (unsigned dx = 0; dx < 8; ++dx) {
      const auto offset = ((y + dy) * 32 + x + dx) * 16;
      float av[4], bv[4];
      std::memcpy(av, initial_frame.color.payload.data() + offset, 16);
      std::memcpy(bv, baseline_frame.color.payload.data() + offset, 16);
      for (int c = 0; c < 3; ++c) { a[c] += av[c] / 64; b[c] += bv[c] / 64; }
    }
    for (int c = 0; c < 3; ++c)
      Near(a[c], b[c], 0.05 * b[c] + 0.005, "Cornell image tile comparison");
  }
  const std::string prefix = integrator == Integrator::Reference ? "reference-" : "wavefront-";
  Save(initial_frame, prefix + "cornell-initial");
  Save(baseline_frame, prefix + "cornell-mis");
  std::cout << "Cornell mean RGB: initial=" << initial[0] << ',' << initial[1] << ',' << initial[2]
            << " mis=" << baseline[0] << ',' << baseline[1] << ',' << baseline[2] << '\n';
}
void Overflow(OffscreenRenderer& renderer, Integrator integrator) {
  Fixture f(renderer, integrator, 4); PlaneWorld(f.world);
  Light light; light.shape = LightShape::Distant; light.angle = 0;
  light.radiance.fill(std::numeric_limits<float>::max());
  f.world.SetLight("/light", light);
  auto snapshot = f.world.Commit();
  const auto upload = renderer.UpdateScene(f.extraction.Update(snapshot));
  Check(upload.status == FrameStatus::Pass, upload.detail.c_str());
  const auto failed = renderer.RenderScene(ExtractDrawSummary(snapshot), f.target, 2, f.settings);
  if (failed.detail.find("reservoir arithmetic") == std::string::npos)
    std::cerr << "overflow diagnostic: " << failed.detail << '\n';
  Check(failed.status == FrameStatus::Fail && !failed.restir.available &&
      failed.detail.find("reservoir arithmetic") != std::string::npos,
      "GPU reservoir overflow published a successful frame");
  Check(renderer.RenderScene(ExtractDrawSummary(snapshot), f.target, 1, f.settings).status == FrameStatus::Fail,
      "failed renderer resumed accumulation");
  std::cout << "overflow: batch failure rejected, no products published PASS\n";
}

void TemporalOverflow(OffscreenRenderer& renderer, Integrator integrator) {
  Fixture f(renderer, integrator, 4); PlaneWorld(f.world);
  auto material = Diffuse(); Lotus::Preview(material).base_color = {1, 1, 1};
  f.world.SetMaterial("/diffuse", material);
  Light light; light.shape = LightShape::Distant; light.angle = 0;
  light.radiance.fill(1.6e38F); f.world.SetLight("/light", light);
  f.settings.restir_candidates = 1;
  f.settings.restir_max_history_candidates = 64;
  f.settings.restir_temporal = true;
  auto snapshot = f.world.Commit();
  Check(renderer.UpdateScene(f.extraction.Update(snapshot)).status == FrameStatus::Pass,
      "temporal overflow upload");
  bool failed = false;
  for (unsigned i = 0; i < 12; ++i) {
    TemporalFrameSettings temporal; temporal.frame_index = i;
    const auto frame = renderer.RenderTemporalScene(snapshot, f.target, 1, temporal, f.settings);
    if (frame.status == FrameStatus::Fail) {
      Check(i > 0 && !frame.restir.available && !frame.temporal.available &&
          frame.detail.find("temporal reservoir arithmetic") != std::string::npos,
          "GPU merge overflow published history or failed in initial-only pass");
      Check(renderer.RenderTemporalScene(snapshot, f.target, 1, temporal, f.settings).status == FrameStatus::Fail,
          "GPU merge failure did not latch");
      failed = true; break;
    }
    Check(frame.status == FrameStatus::Pass && frame.restir.available, frame.detail.c_str());
  }
  Check(failed, "temporal merge overflow fixture stayed finite");
  std::cout << "temporal overflow: valid initial draws, failed merge, no history publication PASS\n";
}
} // namespace

template <class T>
bool SameBytes(const std::vector<T>& a, const std::vector<T>& b) {
  return a.size() == b.size() && std::memcmp(a.data(), b.data(), a.size() * sizeof(T)) == 0;
}

std::uint32_t MirrorAllocations(OffscreenRenderer& renderer) {
  std::uint32_t allocations = 0;
  for (const auto& group : renderer.Residency().groups)
    if (group.owner.ends_with(".readback") && group.owner != "wavefront.readback")
      allocations += group.allocations;
  return allocations;
}

// Host mirrors are allocated by the first frame that reads back. Frames
// before it keep every product on the GPU; the read-back frame must report
// the same bytes as a renderer that read back every frame.
void MirrorLifecycle(OffscreenRenderer& always, OffscreenRenderer& lazy, Integrator integrator) {
  Fixture a(always, integrator, 16), l(lazy, integrator, 16);
  for (auto* f : {&a, &l}) {
    PlaneWorld(f->world);
    Light light; light.shape = LightShape::Distant; light.angle = 0;
    f->world.SetLight("/light", light);
    f->settings.restir_spatial = true;
  }
  TemporalFrameSettings temporal; temporal.accumulate_radiance = true;
  temporal.filter_iterations = kTemporalFilterIterations;
  for (unsigned frame = 0; frame < 3; ++frame) {
    l.target.read_back = frame == 2;
    const auto expected = a.Temporal(temporal);
    const auto actual = l.Temporal(temporal);
    Check(actual.temporal.available && actual.temporal.radiance_available && actual.restir.available,
        "mirror lifecycle frame missing products");
    if (frame < 2) {
      Check(actual.color.payload.empty() && actual.temporal.current.empty() &&
          actual.temporal.radiance.empty() && actual.restir.initial.empty() && actual.restir.spatial.empty(),
          "a frame without readback returned host products");
      Check(MirrorAllocations(lazy) == 0, "a frame without readback allocated host mirrors");
      Check(actual.restir.reservoir_bytes < expected.restir.reservoir_bytes &&
          actual.temporal.surface_bytes < expected.temporal.surface_bytes,
          "memory accounting counted unallocated mirrors");
      continue;
    }
    Check(MirrorAllocations(lazy) == MirrorAllocations(always), "read-back frame mirrors differ");
    Check(actual.restir.reservoir_bytes == expected.restir.reservoir_bytes &&
        actual.temporal.surface_bytes == expected.temporal.surface_bytes &&
        actual.temporal.validity_bytes == expected.temporal.validity_bytes &&
        actual.temporal.radiance_bytes == expected.temporal.radiance_bytes,
        "read-back frame memory accounting differs");
    Check(actual.restir.history_available && actual.temporal.history_available,
        "GPU-only frames did not keep history");
    Check(SameBytes(actual.color.payload, expected.color.payload) &&
        SameBytes(actual.depth.payload, expected.depth.payload) &&
        SameBytes(actual.temporal.current, expected.temporal.current) &&
        SameBytes(actual.temporal.previous, expected.temporal.previous) &&
        SameBytes(actual.temporal.validity, expected.temporal.validity) &&
        SameBytes(actual.temporal.radiance, expected.temporal.radiance) &&
        SameBytes(actual.temporal.previous_radiance, expected.temporal.previous_radiance) &&
        SameBytes(actual.temporal.batch, expected.temporal.batch) &&
        SameBytes(actual.restir.initial, expected.restir.initial) &&
        SameBytes(actual.restir.temporal, expected.restir.temporal) &&
        SameBytes(actual.restir.spatial, expected.restir.spatial) &&
        SameBytes(actual.restir.spatial_sources, expected.restir.spatial_sources) &&
        SameBytes(actual.restir.previous, expected.restir.previous),
        "products after GPU-only frames differ from always-read-back products");
  }
  std::cout << "mirror lifecycle: GPU-only frames allocate no mirrors; first read-back products identical PASS\n";
}

int main(int argc, char** argv) try {
  const RendererShaders shader_set = ShadersIn(argc > 1 ? argv[1] : "");
  const std::string& vertex = shader_set.vertex;
  const std::string& fragment = shader_set.fragment;
  const RayQueryShaders& shaders = shader_set.ray_query;
  if (argc > 2) image_root = argv[2];
  FrameStatus status; std::string detail;
  auto renderer = CreateOffscreenRenderer(vertex, fragment, status, detail, shaders);
  if (!renderer) {
    std::cout << (status == FrameStatus::Skip ? "SKIP: " : "FAIL: ") << detail << '\n';
    return status == FrameStatus::Skip ? 77 : 1;
  }
  if (!renderer->RayQueryCapability().available) {
    std::cout << "SKIP: " << renderer->RayQueryCapability().detail << '\n'; return 77;
  }
  const std::string mode = argc > 3 ? argv[3] : "";
  const bool profile = mode == "--openpbr-profile" || mode == "--openpbr-profile-reverse";
  if (mode == "--standard-only" || mode == "--openpbr-only" || profile) {
    std::array order{Integrator::Reference, Integrator::Wavefront};
    if (mode == "--openpbr-profile-reverse") std::swap(order[0], order[1]);
    if (profile) std::cout << "sample,integrator,frame,start_ms,end_ms,temporal_ms,spatial_ms\n";
    for (auto integrator : order) {
      if (integrator != order.front()) {
        renderer = CreateOffscreenRenderer(vertex, fragment, status, detail, shaders);
        Check(renderer != nullptr, detail.c_str());
      }
      if (mode == "--standard-only") StandardSurfaceFurnace(*renderer, integrator);
      else OpenPbrReuse(*renderer, integrator, profile);
    }
    std::cout << "PASS: " << (mode == "--standard-only" ? "Standard Surface" : "OpenPBR")
              << " temporal and spatial reuse under both integrators\n";
    return 0;
  }
  for (auto integrator : {Integrator::Reference, Integrator::Wavefront}) {
    // Fresh scene extraction and renderer ownership for each independent fixture.
    const unsigned first_test = mode == "--bsdf-only" ? 27U :
        mode == "--visibility-only" ? 25U :
        mode == "--spatial-only" ? 11U :
        mode == "--mirrors-only" ? 31U : 0U;
    for (unsigned test = first_test; test < 36; ++test) {
      renderer = CreateOffscreenRenderer(vertex, fragment, status, detail, shaders);
      Check(renderer != nullptr, detail.c_str());
      if (test == 0) Arithmetic(*renderer, integrator);
      if (test == 1) Visibility(*renderer, integrator);
      if (test == 2) Lighting(*renderer, integrator);
      if (test == 3) Lifecycle(*renderer, integrator);
      if (test == 4) Cornell(*renderer, integrator);
      if (test == 5) Overflow(*renderer, integrator);
      if (test == 6) TemporalArithmetic(*renderer, integrator);
      if (test == 7) TemporalLifecycle(*renderer, integrator);
      if (test == 8) TemporalSupport(*renderer, integrator);
      if (test == 9) TemporalOverflow(*renderer, integrator);
      if (test == 10) TemporalDisocclusion(*renderer, integrator);
      if (test == 11) SpatialArithmetic(*renderer, integrator);
      if (test == 12) SpatialBoundaries(*renderer, integrator);
      if (test == 13) SpatialSupport(*renderer, integrator);
      if (test == 14) TemporalDisocclusion(*renderer, integrator, true);
      if (test == 15) SpatialLifecycle(*renderer, integrator);
      if (test == 16) SpatialOverflow(*renderer, integrator);
      if (test == 17) SpatialMeasurements(*renderer, integrator);
      if (test == 18) Visibility(*renderer, integrator, true);
      if (test == 19) TemporalSupport(*renderer, integrator, true);
      if (test == 20) ProposalArithmetic(*renderer, integrator);
      if (test == 21) SpatialArithmetic(*renderer, integrator, RestirProposal::Uniform);
      if (test == 22) SpatialArithmetic(*renderer, integrator, RestirProposal::PowerUniform);
      if (test == 23) Lighting(*renderer, integrator, RestirProposal::Uniform);
      if (test == 24) Lighting(*renderer, integrator, RestirProposal::PowerUniform);
      if (test == 25) VisibilitySampleIdentity(*renderer, integrator, false);
      if (test == 26) VisibilitySampleIdentity(*renderer, integrator, true);
      if (test == 27) BsdfPartition(*renderer, integrator);
      if (test == 28) GlossyFurnace(*renderer, integrator);
      if (test == 29) EmissiveLifecycle(*renderer, integrator, false);
      if (test == 30) EmissiveLifecycle(*renderer, integrator, true);
      if (test == 31) {
        auto lazy = CreateOffscreenRenderer(vertex, fragment, status, detail, shaders);
        Check(lazy != nullptr, detail.c_str());
        MirrorLifecycle(*renderer, *lazy, integrator);
      }
      if (test == 32) StandardSurfaceFurnace(*renderer, integrator);
      if (test == 33) OpenPbrReuse(*renderer, integrator);
      if (test == 34) GltfReuse(*renderer, integrator);
      if (test == 35) StandardReuse(*renderer, integrator);
    }
  }
  std::cout << "PASS: initial, temporal and spatial reservoirs under both integrators\n";
  return 0;
} catch (const std::exception& error) {
  std::cerr << "FAIL: " << error.what() << '\n'; return 1;
}

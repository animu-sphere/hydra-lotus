// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "reservoir.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <optional>
#include <stdexcept>
#include <string_view>

namespace Lotus {
class OffscreenRenderer;
}

namespace Lotus::vulkan_internal::gi {

// CPU oracle for the fixed K=1 experiment. Each key identifies seven
// uniform coordinates. Only the receiver evaluates visibility after selection.
using Rgb = std::array<float, 3>;

inline float Target(Rgb unshadowed) {
  float target = 0;
  for (float channel : unshadowed) {
    if (!std::isfinite(channel))
      throw std::invalid_argument("non-finite GI replay");
    target = std::max(target, std::abs(channel));
  }
  return target;
}

inline Reservoir Fresh(std::uint32_t key, Rgb unshadowed) {
  Reservoir source;
  StreamReservoirCandidate(source, key, Target(unshadowed) + 0.0001F, 1, 0);
  return source;
}

inline void Merge(Reservoir& destination, const Reservoir& source, Rgb replay, float random) {
  if (source.candidate_count != 1 || source.sample == kNoReservoirSample)
    throw std::invalid_argument("expected a fresh GI source");
  MergeReevaluatedReservoir(destination, source, ReservoirNormalization(source), Target(replay), 1, random);
}

enum class Mode { Spatial,
  Temporal,
  Combined };

inline std::optional<Mode> ProcessMode() {
  const char* value = std::getenv("LOTUS_GI_CONTROL");
  const std::string_view name = value ? value : "";
  if (name == "temporal-reuse") return Mode::Temporal;
  if (name == "spatial-reuse") return Mode::Spatial;
  if (name == "combined-reuse") return Mode::Combined;
  return std::nullopt;
}

// Private opt-in renderer control. The public renderer ABI stays unchanged.
// A disengaged mode disables reuse and releases all source storage.
void SetMode(OffscreenRenderer& renderer, std::optional<Mode> mode);

struct HistoryKey {
  std::uint64_t scene_generation;
  std::uint64_t sampling_generation;
  std::uint32_t width;
  std::uint32_t height;
  Mode mode;
  bool operator==(const HistoryKey&) const = default;
};

// One per view. Publish only completed fresh writes. Consume the previous
// frame on begin so an aborted frame cannot leave stale history available.
class History {
public:
  bool Begin(HistoryKey key, std::uint64_t frame, bool camera_cut, bool has_reprojection) {
    const bool reuse = valid_ && key == key_ && key.mode != Mode::Spatial && !camera_cut &&
                       has_reprojection && frame > frame_ && frame - frame_ == 1;
    valid_ = false;
    key_ = key;
    frame_ = frame;
    return reuse;
  }

  void Publish() {
    valid_ = true;
  }
  void Reset() {
    valid_ = false;
  }

private:
  HistoryKey key_{};
  std::uint64_t frame_ = 0;
  bool valid_ = false;
};

struct Receiver {
  std::uint32_t instance;
  std::uint32_t primitive;
  float depth;
  std::array<float, 3> normal;
};

// Both depths in the source camera. Caller supplies valid, in-bounds
// surfaces and unit geometric normals in a common space.
inline bool Compatible(Receiver expected, Receiver source) {
  float dot = 0;
  for (std::size_t i = 0; i < 3; ++i)
    dot += expected.normal[i] * source.normal[i];
  return expected.instance == source.instance && expected.primitive == source.primitive &&
         std::isfinite(expected.depth) && expected.depth > 0 &&
         std::abs(source.depth - expected.depth) <= 0.01F * expected.depth &&
         std::isfinite(dot) && dot >= 0.95F;
}

} // namespace Lotus::vulkan_internal::gi

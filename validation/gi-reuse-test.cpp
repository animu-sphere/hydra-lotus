// SPDX-License-Identifier: Apache-2.0
#include "../backend/vulkan/gi_reuse.hpp"

#include <iostream>
#include <limits>

namespace {
using namespace Lotus::vulkan_internal;
using namespace Lotus::vulkan_internal::gi;

void Check(bool condition, const char* message) {
  if (!condition)
    throw std::runtime_error(message);
}

void Replay() {
  const auto dark = Fresh(0, {});
  const auto bright = Fresh(1, {0, 7, 0});
  Check(dark.sample == 0 && dark.selected_target == 0.0001F && ReservoirNormalization(dark) == 1,
      "dark source lost support");

  Reservoir result;
  Merge(result, bright, {}, 0);
  Merge(result, dark, {}, 0);
  Check(result.sample == kNoReservoirSample && result.candidate_count == 2 &&
            ReservoirNormalization(result) == 0,
      "all-zero replay must resolve to black");

  result = {};
  Merge(result, bright, {}, 0);
  Merge(result, dark, {0, 0, 6}, 0.99F);
  Merge(result, bright, {}, 0);
  Check(result.sample == 0 && result.candidate_count == 3 &&
            6 * ReservoirNormalization(result) == 2,
      "lost dark replay or omitted zero weights");

  // Enumerate the two selection intervals exactly. The second ray is
  // occluded, but its unshadowed target still determines selection.
  double mean = 0;
  for (float draw : {0.125F, 0.375F, 0.625F, 0.875F}) {
    result = {};
    Merge(result, dark, {-1, 0, 0}, 0);
    Merge(result, bright, {0, 3, 0}, draw);
    Check(result.sample == (draw < 0.75F ? 1U : 0U), "incorrect destination selection");
    if (result.sample == 0)
      mean -= ReservoirNormalization(result) / 4;
  }
  Check(mean == -0.5, "visibility changed the expected estimate");

  try {
    Reservoir next;
    Merge(next, result, {1, 1, 1}, 0);
    throw std::runtime_error("re-exported a merged reservoir");
  } catch (const std::invalid_argument&) {
  }

  for (float invalid : {std::numeric_limits<float>::infinity(), std::numeric_limits<float>::quiet_NaN()}) {
    try {
      Merge(result, bright, {1, invalid, 0}, 0);
      throw std::runtime_error("accepted non-finite GI weight");
    } catch (const std::invalid_argument&) {
    }
  }
}

void Invalidation() {
  const HistoryKey key{1, 2, 128, 128, Mode::Temporal};
  History history;
  Check(!history.Begin(key, 1, false, true), "cold start had history");
  history.Publish();
  Check(history.Begin(key, 2, false, true), "lost adjacent history");
  Check(!history.Begin(key, 3, false, true), "aborted frame published history");
  history.Publish();
  history.Reset();
  Check(!history.Begin(key, 4, false, true), "explicit reset failed");
  auto spatial = key;
  spatial.mode = Mode::Spatial;
  history.Begin(spatial, 5, false, true);
  history.Publish();
  Check(!history.Begin(spatial, 6, false, true), "spatial mode read temporal history");

  auto rejected = [&](HistoryKey next, std::uint64_t frame, bool cut = false, bool reprojection = true) {
    History previous;
    previous.Begin(key, 10, false, true);
    previous.Publish();
    Check(!previous.Begin(next, frame, cut, reprojection), "accepted incompatible history");
    previous.Publish();
    Check(previous.Begin(next, frame + 1, false, true), "failed to recover after reset");
  };
  rejected(key, 10);
  rejected(key, 12);
  rejected(key, 11, true);
  rejected(key, 11, false, false);
  rejected({2, 2, 128, 128, Mode::Temporal}, 11);
  rejected({1, 3, 128, 128, Mode::Temporal}, 11);
  rejected({1, 2, 256, 128, Mode::Temporal}, 11);
  rejected({1, 2, 128, 256, Mode::Temporal}, 11);
  rejected({1, 2, 128, 128, Mode::Combined}, 11);

  const Receiver expected{1, 2, 100, {0, 0, 1}};
  auto source = expected;
  source.depth = 101;
  source.normal = {std::sqrt(1 - 0.95F * 0.95F), 0, 0.95F};
  Check(Compatible(expected, source), "rejected inclusive thresholds");
  source.depth = 98;
  Check(!Compatible(expected, source), "accepted disocclusion");
  source = expected;
  source.normal = {1, 0, 0};
  Check(!Compatible(expected, source), "accepted incompatible normal");
  source = expected;
  ++source.instance;
  Check(!Compatible(expected, source), "accepted different instance");
  source = expected;
  ++source.primitive;
  Check(!Compatible(expected, source), "accepted different primitive");
}
} // namespace

int main() try {
  Replay();
  Invalidation();
  return 0;
} catch (const std::exception& error) {
  std::cerr << error.what() << '\n';
  return 1;
}

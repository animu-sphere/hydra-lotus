// SPDX-License-Identifier: Apache-2.0
// The reference light transport (design policy section 9), as the steps of
// one camera path: start it, scatter it at each hit, and end it on a miss.
// BSDF sampling, emissive surfaces, analytic lights, a constant environment,
// an environment image and Russian roulette, with emissive surfaces,
// analytic lights and the environment image found either by BSDF sampling
// alone (the brute-force reference estimator) or also by next event
// estimation, combined by multiple importance sampling (Renderer Phase 3). The reference integrator runs the steps in one loop
// per pixel; the wavefront integrator runs each as a kernel over a queue of
// paths. Both consume a path's random numbers in the same order, so a pixel
// and sample index select the same path in either.
module transport;

import bsdf.bsdf;
#ifdef LOTUS_GI_CONTROL
import bsdf.lobes;
import common.path_state;
import sampling.reservoir;
#endif
import sampling.sampling;
import common.spectrum;
import common.scene;
import common.restir;

// Bounces before Russian roulette may end a path.
static const uint kRouletteBounces = 3;
static const float kMaxSurvival = 0.95;

// Design policy section 8. Light-carrying values are Spectrum (DES-Q3).
public struct PathState {
  public RayDesc ray;
  public uint4 solids;
  public Spectrum throughput;
  public Spectrum radiance;
  public uint pixelIndex;
  // Scattering events so far.
  public uint depth;
  public uint rngState;
  // Solid-angle density of the last sampled direction, which weighs the
  // emission it finds against next event estimation's.
  public float lastPdf;
  public uint flags;
};

// PathState::flags: the last direction was a delta or transmitted one,
// which next event estimation cannot sample, so the light it finds is
// added unweighted and lastPdf is unused.
public static const uint kUnweightedLight = 1;

// Whether the light the path's ray finds is weighed against next event
// estimation's.
bool WeighFoundLight(PathState path) {
  return SampleLights() && (path.flags & kUnweightedLight) == 0;
}

// A pixel's camera path for the frame's sample index: its camera ray goes
// through a uniformly distributed point of the pixel (the 1-pixel box
// filter).
#ifdef LOTUS_GI_CONTROL
static const uint kReproject = 12;
static const uint kCaptureAddress = 13;
static const uint kTemporalReuse = 14;
static const uint kSpatialReuse = 15;
static const uint kCombinedReuse = 16;

bool LiveReuse() {
  return path_constants.gi_control >= kTemporalReuse && path_constants.gi_control <= kCombinedReuse;
}

static const uint kSourceAddress = 6;
static const uint kSourceGeometry = 7;
#endif
public PathState StartPath(uint2 pixel) {
  PathState path;
  path.solids = uint4(0);
  path.throughput = SpectrumConstant(1.0);
  path.radiance = SpectrumConstant(0.0);
  path.pixelIndex = pixel.y * path_constants.width + pixel.x;
  path.depth = 0;
  path.rngState = SeedRandom(path.pixelIndex, path_constants.sample_index);
  path.lastPdf = 0.0;
  path.flags = 0;
  float2 u;
  u.x = NextRandom(path.rngState);
  u.y = NextRandom(path.rngState);
  float2 film = float2(pixel) + 0.5 + SampleBoxFilter(u);
#ifdef LOTUS_GI_CONTROL
  if (LiveReuse())
    path_constants.gi_write[path.pixelIndex].receiver = uint4(0);
  if (path_constants.gi_control == kCaptureAddress || path_constants.gi_control == kReproject) {
    film = float2(pixel) + 0.5;
    if (path_constants.gi_control == kCaptureAddress)
      StoreSection(kSourceAddress, path.pixelIndex, uint4(path.pixelIndex, 0, 0, 0));
  }
#endif
  path.ray = CameraRay(film * path_constants.ndc_from_pixel.xy +
                       path_constants.ndc_from_pixel.zw);
  return path;
}

public bool SampleLights() {
  return path_constants.light_sampling != kBsdfSampling;
}

public bool ReservoirPrimary(uint depth) {
  return path_constants.light_sampling == kRestirInitialSampling && depth == 0;
}

// The light a sample carries to a surface through a shadow ray, weighed
// against BSDF sampling's density for its direction by the power heuristic
// unless only next event estimation finds it.
Spectrum ShadowedLight(SurfaceHit surface, ShadingFrame basis, float3 wo,
#ifdef LOTUS_GI_CONTROL
    float3 origin, LightSample sample, OpenPbrMedium medium, bool traceShadow = true) {
#else
    float3 origin, LightSample sample, OpenPbrMedium medium) {
#endif
  // As for a sampled direction, light below the geometric surface does not
  // reach it.
  if (!(sample.pdf > 0.0) || MaxComponent(sample.radiance) <= 0.0 ||
      dot(sample.direction, surface.normal) <= 0.0) {
    return SpectrumConstant(0.0);
  }
  // Nor does light below the shading normal: no estimator connects through
  // a transmissive surface (docs/design/BSDF_API.md section 6.1).
  const float3 wi = basis.ToLocal(sample.direction);
  if (wi.z <= 0.0) {
    return SpectrumConstant(0.0);
  }
  const Spectrum f = BsdfEvaluate(surface.bsdf, wo, wi);
  if (MaxComponent(f) <= 0.0) {
    return SpectrumConstant(0.0);
  }
  RayDesc shadow;
  shadow.Origin = origin;
  shadow.TMin = 0.0;
  shadow.Direction = sample.direction;
  shadow.TMax = sample.distance;
#ifdef LOTUS_GI_CONTROL
  float transmittance = 1.0;
  if (traceShadow) transmittance = ShadowTransmittance(shadow);
#else
  const float transmittance = ShadowTransmittance(shadow);
#endif
  if (transmittance <= 0.0) {
    return SpectrumConstant(0.0);
  }
  const float weight = sample.delta
      ? 1.0
      : PowerHeuristic(sample.pdf, BsdfPdf(surface.bsdf, wo, wi));
  const Spectrum contribution =
      f * sample.radiance * (transmittance * weight / sample.pdf) *
      OpenPbrTransmittance(medium, sample.distance);
  return IsFinite(contribution) ? contribution : SpectrumConstant(0.0);
}

// Next event estimation at a surface: one emissive triangle, analytic light
// or environment image direction, chosen from the light table, its light
// carried through a shadow ray. Draws four random numbers when the table has
// entries. The constant environment is left to BSDF sampling, whose
// cosine-weighted directions sample it better than uniform directions
// would.
Spectrum DirectLight(SurfaceHit surface, ShadingFrame basis, float3 wo,
    inout uint rng, OpenPbrMedium medium) {
  if (path_constants.light_count == 0) {
    return SpectrumConstant(0.0);
  }
  float4 u;
  u.x = NextRandom(rng);
  u.y = NextRandom(rng);
  u.z = NextRandom(rng);
  u.w = NextRandom(rng);
  const float3 origin = OffsetRayOrigin(surface.position, surface.normal);
  return ShadowedLight(surface, basis, wo, origin, SampleLight(u, origin), medium);
}

#ifdef LOTUS_GI_CONTROL
public static const uint kGiReceiver = 2;
static const uint kOriginalTerm = 1;
static const uint kReplayTerm = 2;
// Mode 3 keeps only the ordinary residual.
static const uint kReplay = 4;
static const uint kDarkReplay = 5;
static const uint kZeroReplay = 6;
static const uint kStoredReplay = 7;
static const uint kPersistentReplay = 8;
static const uint kCaptureSource = 9;
static const uint kRetainReplay = 10;
static const uint kReplaceReplay = 11;
// Extra sections allocated only for the two-submission probe.
static const uint kSourceBsdf = 6;
static const uint kSourceLight = 7;
static const uint kSourceHit = 8;

bool ContinuousReflection(BsdfClosure closure);

float ViewDepth(float4x4 viewMatrix, float3 position) {
  const float4 view = mul(viewMatrix, float4(position, 1.0));
  return all(isfinite(view)) && view.w > 0.0 ? -view.z / view.w : 0.0;
}

// Only fresh proposals cross the camera-to-shade barrier. K=1 implies W=1.
public void StoreGiProposal(uint slot, uint rng, Hit hit, float3 direction) {
  if ((path_constants.gi_control != kStoredReplay && !LiveReuse()) ||
      path_constants.light_count == 0) return;
  // Skip the four primary MIS light draws on a private RNG copy.
  for (uint i = 0; i < 4; ++i) NextRandom(rng);
  float4 bsdf;
  bsdf.x = NextRandom(rng);
  bsdf.y = NextRandom(rng);
  bsdf.z = NextRandom(rng);
  bsdf.w = 1.0;
  float4 light;
  light.x = NextRandom(rng);
  light.y = NextRandom(rng);
  light.z = NextRandom(rng);
  light.w = NextRandom(rng);
  if (LiveReuse()) {
    const SurfaceHit x = ReconstructHit(hit, direction);
    if (!x.valid_boundary || !ContinuousReflection(x.bsdf)) return;
    GiRecord fresh;
    fresh.receiver = uint4(slot, hit.instance, hit.primitive, 1);
    fresh.geometry = float4(x.normal, ViewDepth(path_constants.gi_current_view, x.position));
    fresh.bsdf = bsdf;
    fresh.light = light;
    path_constants.gi_write[slot] = fresh;
    return;
  }
  StoreSection(kOriginSection, slot, asuint(bsdf));
  StoreSection(kThroughputSection, slot, asuint(light));
}

bool CompetingWeights() {
  return path_constants.gi_control == kRetainReplay || path_constants.gi_control == kReplaceReplay;
}

bool ProbeReuse() {
  return path_constants.gi_control == kDarkReplay || path_constants.gi_control == kZeroReplay ||
      CompetingWeights();
}

bool TermOnly() {
  if (path_constants.gi_control == kCaptureAddress || path_constants.gi_control == kReproject)
    return true;
  return path_constants.gi_control == kOriginalTerm || path_constants.gi_control == kReplayTerm ||
      path_constants.gi_control == kStoredReplay ||
      path_constants.gi_control == kPersistentReplay ||
      path_constants.gi_control == kCaptureSource || ProbeReuse();
}

// Slot 0 is null. Slot 1 uses the original replay. For competing weights
// slot 2 triples and permutes its RGB, preserving the shadow segment.
bool ProbeNormalization(Spectrum unshadowed, out float scale, out bool useThird) {
  scale = 0.0;
  useThird = false;
  if (!IsFinite(unshadowed)) return false;
  const float3 rgb = abs(SpectrumToRgb(unshadowed));
  const float target = path_constants.gi_control == kZeroReplay ? 0.0 :
      max(rgb.x, max(rgb.y, rgb.z));
  Reservoir result = EmptyReservoir();
  // Straddle the third slot's replacement probability of 3/4.
  const bool replace = path_constants.gi_control == kReplaceReplay;
  for (uint slot = 0; slot < 3; ++slot) {
    Reservoir source = EmptyReservoir();
    bool selected;
    const float h = (slot == 1 ? 0.0 : 7.0) + 0.0001;
    if (!StreamReservoirCandidate(source, slot, h, 1.0, 0.0, selected)) return false;
    const float weight = slot == 1 ? target : (slot == 2 && CompetingWeights() ? 3.0 * target : 0.0);
    const float draw = slot == 2 && CompetingWeights() ? (replace ? 0.74 : 0.76) : 0.99;
    if (!MergeReevaluatedReservoir(result, source, ReservoirNormalization(source),
        weight, 1, draw, selected)) return false;
  }
  scale = ReservoirNormalization(result);
  useThird = result.sample == 2;
  return result.candidate_count == 3 && isfinite(scale) &&
      (target > 0.0 ? result.sample == (replace ? 2 : 1) && scale > 0.0 :
          result.sample == kNoReservoirSample && scale == 0.0);
}

bool ContinuousReflection(BsdfClosure closure) {
  if (closure.model == kPreviewSurfaceClosure)
    return closure.preview.transmission == 0.0;
  for (uint i = 0; i < closure.composed.count; ++i) {
    const Lobe lobe = closure.composed.lobes[i];
    if (LobeIsDelta(lobe) || LobeScattersToward(lobe, float3(0, 0, -1))) return false;
  }
  return closure.composed.count != 0;
}

uint PreviousGiSlot(float3 position) {
  const float4 clip = mul(path_constants.gi_previous_clip, float4(position, 1.0));
  const float4 mapping = path_constants.ndc_from_pixel;
  const float2 pixel = (clip.xy / clip.w - mapping.zw) / mapping.xy;
  const uint4 rect = path_constants.data_rect;
  if (!all(isfinite(clip)) || clip.w <= 0.0 || clip.z < 0.0 || clip.z > clip.w ||
      !all(isfinite(pixel)) || any(pixel < float2(rect.xy)) || any(pixel >= float2(rect.xy + rect.zw)))
    return kNoReservoirSample;
  return uint(pixel.y) * path_constants.width + uint(pixel.x);
}

// Same tolerances and denominator as gi::Compatible. Never read geometry
// from a miss or an excluded receiver.
uint ReceiverStatus(uint4 record, uint2 identity, float4 expected, float4 source) {
  if (record.w == 0) return 3;
  if (record.y != identity.x) return 4;
  if (record.z != identity.y) return 5;
  if (!isfinite(expected.w) || expected.w <= 0.0 || !isfinite(source.w) ||
      abs(source.w - expected.w) > 0.01 * expected.w) return 6;
  const float cosine = dot(source.xyz, expected.xyz);
  return isfinite(cosine) && cosine >= 0.95 ? 1 : 7;
}

Spectrum ProbeAddress(SurfaceHit x, uint slot) {
  const uint2 identity = LoadSection(kHitSection, slot).xy;
  float4 geometry = float4(x.normal, ViewDepth(path_constants.gi_source_view, x.position));
  if (path_constants.gi_control == kCaptureAddress) {
    uint4 record = uint4(slot, identity, 1);
    // Interleave known faults with real matches. Perturb only captured
    // metadata so the independent address expectation remains unchanged.
    const uint stripe = (slot % path_constants.width) % 8;
    if (stripe == 1) record.w = 0;
    if (stripe == 2) record.y ^= 1;
    if (stripe == 3) record.z ^= 1;
    if (stripe == 4) geometry.w *= 1.011;
    if (stripe == 5 || stripe == 7) {
      const float cosine = stripe == 5 ? 0.94 : 0.96;
      const float3 axis = abs(x.normal.x) < 0.9 ? float3(1, 0, 0) : float3(0, 1, 0);
      geometry.xyz = cosine * x.normal + sqrt(1.0 - cosine * cosine) * normalize(cross(x.normal, axis));
    }
    if (stripe == 6) geometry.w *= 0.991;
    StoreSection(kSourceAddress, slot, record);
    StoreSection(kSourceGeometry, slot, asuint(geometry));
    return SpectrumConstant(0.0);
  }
  const uint previous = PreviousGiSlot(x.position);
  if (previous == kNoReservoirSample) return SpectrumFromRgb(float3(0, 0, 2));
  const uint4 record = LoadSection(kSourceAddress, previous);
  if (record.x != previous) return SpectrumConstant(65536.0);
  const uint status = record.w == 0 ? 3 : ReceiverStatus(record, identity, geometry,
      asfloat(LoadSection(kSourceGeometry, previous)));
  return SpectrumFromRgb(float3(record.x % path_constants.width + 1,
      record.x / path_constants.width + 1, status));
}

// A null replay remains in the count. Live reuse defers the shadow ray
// until after selection. The older ownership probes return visible RGB.
Spectrum EvaluateGi(SurfaceHit x, ShadingFrame basis, float3 wo, float3 u, float4 light,
    uint rng, Spectrum throughput, out RayDesc shadow) {
  shadow = (RayDesc)0;
  BsdfSampleResult sample;
  if (!BsdfSample(x.bsdf, wo, u, sample)) return SpectrumConstant(0.0);
  RayDesc ray;
  ray.Origin = OffsetRayOrigin(x.position, x.normal);
  ray.Direction = normalize(basis.ToWorld(sample.wi));
  ray.TMin = 0.0;
  ray.TMax = kFloatMax;
  if (dot(ray.Direction, x.normal) <= 0.0) return SpectrumConstant(0.0);
  Hit hit;
  if (!Trace(ray, rng, hit)) return SpectrumConstant(0.0);
  const SurfaceHit y = ReconstructHit(hit, ray.Direction, SceneMedia(uint4(0)));
  if (!y.valid_boundary || !ContinuousReflection(y.bsdf)) return SpectrumConstant(0.0);
  const ShadingFrame frame = MakeShadingFrame(y.shading_normal);
  const float3 origin = OffsetRayOrigin(y.position, y.normal);
  const LightSample candidate = SampleLight(light, origin);
  const float3 outgoing = frame.ToLocal(-ray.Direction);
  if (LiveReuse()) {
    shadow.Origin = origin;
    shadow.Direction = candidate.direction;
    shadow.TMin = 0.0;
    shadow.TMax = candidate.distance;
    return throughput * sample.weight * ShadowedLight(y, frame, outgoing,
        origin, candidate, OpenPbrVacuum(), false);
  }
  float scale = 1.0;
  bool useThird = false;
  if (ProbeReuse()) {
    const Spectrum b = throughput * sample.weight * ShadowedLight(y, frame, outgoing,
        origin, candidate, OpenPbrVacuum(), false);
    // Surface invalid updates in the diagnostic image, including on zero runs.
    if (!ProbeNormalization(b, scale, useThird)) return SpectrumConstant(65536.0);
    if (scale == 0.0) return SpectrumConstant(0.0);
  }
  const Spectrum visible = throughput * sample.weight * ShadowedLight(y, frame, outgoing,
      origin, candidate, OpenPbrVacuum());
  return (useThird ? SpectrumFromRgb(SpectrumToRgb(visible).gbr * 3.0) : visible) * scale;
}

// K=1, W=1. Replay the original three BSDF and four light coordinates.
// The RNG copy supplies the light draws even for a null candidate.
Spectrum ReplayIndirect(SurfaceHit x, ShadingFrame basis, float3 wo, float3 u,
    uint rng, Spectrum throughput, uint slot) {
  if (path_constants.gi_control == kCaptureAddress || path_constants.gi_control == kReproject)
    return ProbeAddress(x, slot);
  float4 light;
  light.x = NextRandom(rng);
  light.y = NextRandom(rng);
  light.z = NextRandom(rng);
  light.w = NextRandom(rng);
  const bool persistent = path_constants.gi_control == kPersistentReplay;
  if (path_constants.gi_control == kCaptureSource) {
    StoreSection(kSourceBsdf, slot, asuint(float4(u, 1.0)));
    StoreSection(kSourceLight, slot, asuint(light));
    StoreSection(kSourceHit, slot, LoadSection(kHitSection, slot));
    return SpectrumConstant(0.0);
  }
  if (persistent) {
    if (any(LoadSection(kSourceHit, slot) != LoadSection(kHitSection, slot)))
      return SpectrumConstant(65536.0);
  }
  if (persistent || path_constants.gi_control == kStoredReplay) {
    const float4 source = asfloat(LoadSection(persistent ? kSourceBsdf : kOriginSection, slot));
    const float4 storedLight = asfloat(LoadSection(persistent ? kSourceLight : kThroughputSection, slot));
    // Check even draws that replay to null or are unused by a delta light.
    if (any(source != float4(u, 1.0)) || any(storedLight != light))
      return SpectrumConstant(65536.0);
    u = source.xyz;
    light = storedLight;
    throughput = throughput * source.w;
  }
  const bool reuse = LiveReuse();
  // The camera barrier makes the right neighbour's fresh record immutable.
  // Check the data rectangle before computing the linear address.
  bool spatial = false;
  if (path_constants.gi_control == kSpatialReuse || path_constants.gi_control == kCombinedReuse) {
    const uint4 rect = path_constants.data_rect;
    if (slot % path_constants.width + 1 < rect.x + rect.z) {
      const uint4 record = path_constants.gi_write[slot + 1].receiver;
      const float depth = ViewDepth(path_constants.gi_current_view, x.position);
      if (record.w != 0 && record.x == slot + 1)
        spatial = ReceiverStatus(record, LoadSection(kHitSection, slot).xy,
            float4(x.normal, depth), path_constants.gi_write[slot + 1].geometry) == 1;
    }
  }
  uint previous = kNoReservoirSample;
  if (reuse && path_constants.gi_read != 0) {
    const uint address = PreviousGiSlot(x.position);
    if (address != kNoReservoirSample) {
      GiRecord* history = (GiRecord*)path_constants.gi_read;
      const uint4 record = history[address].receiver;
      const float depth = ViewDepth(path_constants.gi_source_view, x.position);
      if (record.w != 0 && record.x == address &&
          ReceiverStatus(record, LoadSection(kHitSection, slot).xy,
              float4(x.normal, depth), history[address].geometry) == 1)
        previous = address;
    }
  }

  Reservoir result = EmptyReservoir();
  uint selection = SeedRandom(slot, path_constants.sample_index ^ 0x9e3779b9u);
  Spectrum chosen = SpectrumConstant(0.0);
  RayDesc segment = (RayDesc)0;
  const uint count = 1 + uint(spatial) + uint(previous != kNoReservoirSample);
  [loop] for (uint i = 0; i < count; ++i) {
    if (i != 0) {
      GiRecord source;
      if (i == 1 && spatial) {
        source = path_constants.gi_write[slot + 1];
      } else {
        GiRecord* history = (GiRecord*)path_constants.gi_read;
        source = history[previous];
      }
      if (source.bsdf.w != 1.0) return SpectrumConstant(65536.0);
      u = source.bsdf.xyz;
      light = source.light;
    }
    RayDesc shadow;
    const Spectrum b = EvaluateGi(x, basis, wo, u, light, rng, throughput, shadow);
    if (!reuse) return b;
    const float3 rgb = abs(SpectrumToRgb(b));
    const float target = max(rgb.x, max(rgb.y, rgb.z));
    bool selected;
    if (!IsFinite(b) || !StreamReservoirCandidate(result, i, target, 1.0,
        NextRandom(selection), selected)) return SpectrumConstant(65536.0);
    if (selected) {
      chosen = b;
      segment = shadow;
    }
  }
  if (result.sample == kNoReservoirSample) return SpectrumConstant(0.0);
  const float scale = ReservoirNormalization(result);
  if (!(scale > 0.0) || !isfinite(scale)) return SpectrumConstant(65536.0);
  return chosen * (scale * ShadowTransmittance(segment));
}
#endif

// Under BSDF sampling, the parallel lights no sampled direction finds: each
// through its own shadow ray, drawing no random numbers.
Spectrum ParallelLights(SurfaceHit surface, ShadingFrame basis, float3 wo,
    OpenPbrMedium medium) {
  const float3 origin = OffsetRayOrigin(surface.position, surface.normal);
  Spectrum sum = SpectrumConstant(0.0);
  for (uint index = 0; index < path_constants.analytic_count; ++index) {
    sum = sum + ShadowedLight(surface, basis, wo, origin, ParallelLight(index), medium);
  }
  return sum;
}

// The weight of emission a sampled direction found at a surface, against
// next event estimation's density for the same point.
float EmissionWeight(PathState path, Hit hit, SurfaceHit surface) {
  const float area_pdf = EmitterPdf(hit, surface.area);
  if (!(area_pdf > 0.0)) {
    return 1.0;
  }
  const float3 toward = surface.position - path.ray.Origin;
  const float cosine = abs(dot(surface.normal, path.ray.Direction));
  return PowerHeuristic(path.lastPdf, area_pdf * dot(toward, toward) / cosine);
}

// One scattering event at the path's hit: adds the surface's emission and,
// with light sampling, the direct light at it, then either ends the path
// (false) or samples the BSDF and leaves the continuation ray in path.ray
// (true).
public bool ScatterPath(inout PathState path, Hit hit) {
  OpenPbrMedia media = SceneMedia(path.solids);
  const SurfaceHit surface = ReconstructHit(hit, path.ray.Direction, media);
  if (!surface.valid_boundary) return false;
  const Spectrum incident = path.throughput;
  const OpenPbrMedium medium = OpenPbrCurrentMedium(media);
  if (medium.depth > 0.0) {
    path.throughput = incident * OpenPbrTransmittance(
        medium, length(surface.position - path.ray.Origin));
  }
  Spectrum emission = surface.emission;
  if (WeighFoundLight(path) && path.depth != 0 && MaxComponent(emission) > 0.0) {
    emission = emission * EmissionWeight(path, hit, surface);
  }
  path.radiance = path.radiance + path.throughput * emission;
  // The analytic lights the continuation ray crossed before the hit. Camera
  // rays do not see them.
  if (path.depth != 0 && path_constants.analytic_count != 0) {
    path.radiance = path.radiance + incident *
        CrossedLights(path.ray.Origin, path.ray.Direction,
            dot(surface.position - path.ray.Origin, path.ray.Direction),
            false, WeighFoundLight(path), path.lastPdf, medium);
  }
#ifdef LOTUS_GI_CONTROL
  if (TermOnly()) path.radiance = SpectrumConstant(0.0);
#endif
  if (path.depth >= path_constants.max_bounces) {
    return false;
  }
  if (path.depth >= kRouletteBounces) {
    // Long runs of internal reflection already pay the selection cost
    // of every layer. Avoid compounding that with another 1/0.95 per
    // high-throughput bounce. The same depth limit still applies.
    const bool inside_glass = surface.bsdf.model == kStandardSurfaceClosure &&
        surface.standard.eta < 1.0 && surface.standard.transmission > 0.0;
    const float survival = min(MaxComponent(path.throughput),
        inside_glass ? 1.0 : kMaxSurvival);
    if (NextRandom(path.rngState) >= survival) {
      return false;
    }
    path.throughput = path.throughput / survival;
  }
  const ShadingFrame basis = MakeShadingFrame(surface.shading_normal);
  const float3 wo = basis.ToLocal(-path.ray.Direction);
  if (ReservoirPrimary(path.depth)) {
    path.radiance = path.radiance + path.throughput * InitialDirectLight(path.pixelIndex, surface, basis, wo);
  } else if (SampleLights()) {
#ifdef LOTUS_GI_CONTROL
    const Spectrum direct = path.throughput * DirectLight(surface, basis, wo, path.rngState, medium);
    const bool owned = path.depth == 1 && (path.flags & kGiReceiver) != 0 &&
        ContinuousReflection(surface.bsdf);
    if (TermOnly()) {
      if (path.depth == 1) {
        if (owned) path.radiance = direct;
        return false;
      }
    } else if (!owned) {
      path.radiance = path.radiance + direct;
    }
#else
    path.radiance = path.radiance +
        path.throughput * DirectLight(surface, basis, wo, path.rngState, medium);
#endif
  } else if (path_constants.analytic_count != 0) {
    path.radiance = path.radiance +
        path.throughput * ParallelLights(surface, basis, wo, medium);
  }
  float3 u;
  u.x = NextRandom(path.rngState);
  u.y = NextRandom(path.rngState);
  u.z = NextRandom(path.rngState);
#ifdef LOTUS_GI_CONTROL
  if (path.depth == 0 && path_constants.gi_control != 0) {
    if (path_constants.light_count != 0 && media.count == 0 && ContinuousReflection(surface.bsdf)) {
      path.flags |= kGiReceiver;
      if (path_constants.gi_control == kReplay || LiveReuse() ||
          (TermOnly() && path_constants.gi_control != kOriginalTerm))
        path.radiance = path.radiance + ReplayIndirect(surface, basis, wo, u,
            path.rngState, path.throughput, path.pixelIndex);
    }
    if (TermOnly() && path_constants.gi_control != kOriginalTerm) return false;
  }
#endif
  BsdfSampleResult sample;
  if (!BsdfSample(surface.bsdf, wo, u, sample)) {
    return false;
  }
  const float3 wi = normalize(basis.ToWorld(sample.wi));
  // A reflected direction above the shading normal but below the geometric
  // surface, or a transmitted one below the shading normal but above it,
  // would leave on the side its lobe does not reach: the path ends.
  const float side = dot(wi, surface.normal);
  if (sample.transmitted ? side >= 0.0 : side <= 0.0) {
    return false;
  }
  if (sample.transmitted && surface.bsdf.model == kOpenPbrClosure) {
    if (!OpenPbrCrossBoundary(media, SceneSolid(hit.instance), surface.entering, true))
      return false;
    if (surface.entering) path.solids[media.count - 1] = hit.instance + 1;
    else path.solids[media.count] = 0;
  }
  path.throughput = path.throughput * sample.weight;
  path.lastPdf = sample.pdf;
  if (sample.delta || sample.transmitted) {
    path.flags |= kUnweightedLight;
  } else {
    path.flags &= ~kUnweightedLight;
  }
  path.ray.Origin = OffsetRayOrigin(surface.position,
      sample.transmitted ? -surface.normal : surface.normal);
  path.ray.Direction = wi;
  path.ray.TMin = 0.0;
  path.ray.TMax = kFloatMax;
  ++path.depth;
  return true;
}

// A continuation ray that leaves the scene ends its path with the
// environment's radiance, the image's weighed against light sampling, and
// that of the analytic lights it crossed.
public void MissPath(inout PathState path) {
#ifdef LOTUS_GI_CONTROL
  if (TermOnly()) return;
#endif
  Spectrum environment = SpectrumFromRgb(path_constants.environment.xyz);
  if (path_constants.environment_map != 0) {
    environment = environment + EnvironmentRadiance(
        path.ray.Direction, WeighFoundLight(path), path.lastPdf);
  }
  path.radiance = path.radiance + path.throughput * environment;
  if (path_constants.analytic_count != 0) {
    path.radiance = path.radiance + path.throughput *
        CrossedLights(path.ray.Origin, path.ray.Direction, kFloatMax, true,
            WeighFoundLight(path), path.lastPdf, OpenPbrVacuum());
  }
}

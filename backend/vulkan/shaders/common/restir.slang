// SPDX-License-Identifier: Apache-2.0
module restir;

import common.scene;
import common.spectrum;
import bsdf.bsdf;
import sampling.sampling;
import sampling.reservoir;
import common.temporal;

// Mirrors RestirPixel. The first 16 bytes mirror the CPU Reservoir.
public struct RestirPixel {
  public Reservoir reservoir;
  public float2 uv;
  public float proposal;
  public uint flags;
  public float4 contribution;
};
[[vk::binding(16, 0)]] public RWStructuredBuffer<RestirPixel> initial_reservoirs;

// Mirrors RestirReusePixel: the resolved reuse record.
struct RestirReuse {
  RestirPixel pixel;
  float normalization;
  uint supporting_candidates;
  uint previous_index;
  uint age;
};
[[vk::binding(17, 0)]] RWStructuredBuffer<RestirReuse> temporal_reservoirs;
[[vk::binding(18, 0)]] StructuredBuffer<RestirReuse> previous_reservoirs;
[[vk::binding(19, 0)]] RWStructuredBuffer<RestirReuse> spatial_reservoirs;
[[vk::binding(20, 0)]] RWStructuredBuffer<uint4> spatial_sources;

// 208-byte exact jittered source surface: its target function for support
// evaluation. Written once per frame by the temporal pass; the spatial pass
// reads it and its output shares it, so it is stored apart from the records.
// It stores the closure, packed per model, not the hit to re-evaluate
// (docs/design/BSDF_API.md section 6.3, docs/design/GLTF_PBR.md section
// 6.4). The preview closure's reflection-side fields fill the w components
// and the three vectors after `outgoing`; `model` holds the tag. A glTF
// PBR surface keeps its closure's terms (gltf_pbr.slang's PackGltfPbrTerms,
// docs/design/GLTF_PBR_EXTENSIONS.md section 6.7) in the same lanes and in
// `extension`.
struct RestirSurface {
  float4 origin;
  float4 normal; // w: dielectric_f90
  // w: the transmitted share, negated for a thin wall.
  float4 shading_normal;
  // w: the interface's relative index, negated when it is smooth.
  float4 outgoing;
  float4 base_alpha;
  float4 dielectric_metallic;
  float4 fresnel;
  // x: the closure's model.
  float4 model;
  // glTF PBR's terms beyond the lanes above.
  float4 extension;
  // Standard Surface fills 33 lanes, including the unused w components.
  float4 standard[3];
  uint64_t instance_id;
  uint64_t material_id;
};
[[vk::binding(22, 0)]] RWStructuredBuffer<RestirSurface> reservoir_surfaces;
[[vk::binding(23, 0)]] StructuredBuffer<RestirSurface> previous_surfaces;

// ReSTIR's targets and weights are the reflection side's (docs/design/
// BSDF_API.md section 6.1): no light reaches a surface from below its
// shading normal.
Spectrum ReflectionEvaluate(BsdfClosure closure, float3 wo, float3 wi) {
  return wi.z > 0.0 ? BsdfEvaluate(closure, wo, wi) : SpectrumConstant(0.0);
}

float ReflectionPdf(BsdfClosure closure, float3 wo, float3 wi) {
  return wi.z > 0.0 ? BsdfPdf(closure, wo, wi) : 0.0;
}

// The closure's reflection-side fields, packed into a stored surface whose
// `outgoing` is already set. glTF PBR's 22 terms fill the lanes the preview
// packing uses and `extension`.
void StoreClosure(SurfaceHit hit, inout RestirSurface surface) {
  const BsdfClosure closure = hit.bsdf;
  surface.model = float4(float(closure.model), 0.0, 0.0, 0.0);
  surface.extension = float4(0.0);
  [unroll] for (int i = 0; i < 3; ++i) surface.standard[i] = float4(0.0);
  if (closure.model == kOpenPbrClosure) {
    surface.base_alpha = hit.open_pbr.layers[0];
    surface.dielectric_metallic = hit.open_pbr.layers[1];
    surface.fresnel = hit.open_pbr.layers[2];
    surface.extension = hit.open_pbr.layers[3];
    [unroll] for (int i = 0; i < 3; ++i) surface.standard[i] = hit.open_pbr.layers[i + 4];
    surface.model.yzw = hit.open_pbr.coat_normal;
    return;
  }
  if (closure.model == kStandardSurfaceClosure) {
    float lanes[kStandardSurfaceLanes];
    PackStandardSurfaceTerms(hit.standard, lanes);
    surface.base_alpha = float4(lanes[0], lanes[1], lanes[2], lanes[3]);
    surface.dielectric_metallic = float4(lanes[4], lanes[5], lanes[6], lanes[7]);
    surface.fresnel = float4(lanes[8], lanes[9], lanes[10], lanes[11]);
    surface.extension = float4(lanes[12], lanes[13], lanes[14], lanes[15]);
    surface.standard[0] = float4(lanes[16], lanes[17], lanes[18], lanes[19]);
    surface.standard[1] = float4(lanes[20], lanes[21], lanes[22], lanes[23]);
    surface.standard[2] = float4(lanes[24], lanes[25], lanes[26], lanes[27]);
    surface.model.y = lanes[28];
    surface.model.z = lanes[29];
    surface.model.w = lanes[30];
    surface.normal.w = lanes[31];
    surface.shading_normal.w = lanes[32];
    surface.outgoing.w = 0.0;
    return;
  }
  if (closure.model == kGltfPbrClosure) {
    float lanes[kGltfPbrLanes];
    PackGltfPbrTerms(hit.gltf, lanes);
    surface.base_alpha = float4(lanes[0], lanes[1], lanes[2], lanes[3]);
    surface.dielectric_metallic =
        float4(lanes[7], lanes[8], lanes[9], lanes[4]);
    surface.model.yz = float2(lanes[5], lanes[6]);
    surface.model.w = lanes[10];
    surface.normal.w = lanes[11];
    surface.shading_normal.w = lanes[12];
    surface.outgoing.w = lanes[13];
    surface.fresnel = float4(lanes[14], lanes[15], lanes[16], lanes[20]);
    surface.extension = float4(lanes[17], lanes[18], lanes[19], lanes[21]);
    return;
  }
  const PreviewClosure bsdf = closure.preview;
  surface.normal.w = bsdf.dielectric_f90;
  surface.shading_normal.w = bsdf.thin_walled ? -bsdf.transmission : bsdf.transmission;
  surface.outgoing.w = bsdf.smooth ? -bsdf.eta : bsdf.eta;
  surface.base_alpha = float4(SpectrumToRgb(bsdf.base_color), bsdf.alpha);
  surface.dielectric_metallic = float4(SpectrumToRgb(bsdf.dielectric_f0), bsdf.metallic);
  surface.fresnel = float4(SpectrumToRgb(bsdf.f0), bsdf.f90);
}

BsdfClosure LoadClosure(RestirSurface source) {
  if (uint(source.model.x) == kOpenPbrClosure) {
    OpenPbrTerms terms;
    terms.layers[0] = source.base_alpha;
    terms.layers[1] = source.dielectric_metallic;
    terms.layers[2] = source.fresnel;
    terms.layers[3] = source.extension;
    [unroll] for (int i = 0; i < 3; ++i) terms.layers[i + 4] = source.standard[i];
    terms.coat_normal = source.model.yzw;
    return OpenPbrClosure(terms, source.outgoing.xyz, 1.0);
  }
  if (uint(source.model.x) == kStandardSurfaceClosure) {
    float lanes[kStandardSurfaceLanes];
    lanes[0] = source.base_alpha.x;
    lanes[1] = source.base_alpha.y;
    lanes[2] = source.base_alpha.z;
    lanes[3] = source.base_alpha.w;
    lanes[4] = source.dielectric_metallic.x;
    lanes[5] = source.dielectric_metallic.y;
    lanes[6] = source.dielectric_metallic.z;
    lanes[7] = source.dielectric_metallic.w;
    lanes[8] = source.fresnel.x;
    lanes[9] = source.fresnel.y;
    lanes[10] = source.fresnel.z;
    lanes[11] = source.fresnel.w;
    lanes[12] = source.extension.x;
    lanes[13] = source.extension.y;
    lanes[14] = source.extension.z;
    lanes[15] = source.extension.w;
    lanes[16] = source.standard[0].x;
    lanes[17] = source.standard[0].y;
    lanes[18] = source.standard[0].z;
    lanes[19] = source.standard[0].w;
    lanes[20] = source.standard[1].x;
    lanes[21] = source.standard[1].y;
    lanes[22] = source.standard[1].z;
    lanes[23] = source.standard[1].w;
    lanes[24] = source.standard[2].x;
    lanes[25] = source.standard[2].y;
    lanes[26] = source.standard[2].z;
    lanes[27] = source.standard[2].w;
    lanes[28] = source.model.y;
    lanes[29] = source.model.z;
    lanes[30] = source.model.w;
    lanes[31] = source.normal.w;
    lanes[32] = source.shading_normal.w;
    return MakeBsdfClosure(kStandardSurfaceClosure,
        MakeStandardSurfaceClosure(UnpackStandardSurfaceTerms(lanes), source.outgoing.xyz));
  }
  if (uint(source.model.x) == kGltfPbrClosure) {
    float lanes[kGltfPbrLanes];
    lanes[0] = source.base_alpha.x;
    lanes[1] = source.base_alpha.y;
    lanes[2] = source.base_alpha.z;
    lanes[3] = source.base_alpha.w;
    lanes[4] = source.dielectric_metallic.w;
    lanes[5] = source.model.y;
    lanes[6] = source.model.z;
    lanes[7] = source.dielectric_metallic.x;
    lanes[8] = source.dielectric_metallic.y;
    lanes[9] = source.dielectric_metallic.z;
    lanes[10] = source.model.w;
    lanes[11] = source.normal.w;
    lanes[12] = source.shading_normal.w;
    lanes[13] = source.outgoing.w;
    lanes[14] = source.fresnel.x;
    lanes[15] = source.fresnel.y;
    lanes[16] = source.fresnel.z;
    lanes[17] = source.extension.x;
    lanes[18] = source.extension.y;
    lanes[19] = source.extension.z;
    lanes[20] = source.fresnel.w;
    lanes[21] = source.extension.w;
    return MakeBsdfClosure(kGltfPbrClosure,
        MakeGltfPbrClosure(UnpackGltfPbrTerms(lanes), source.outgoing.xyz));
  }
  PreviewClosure bsdf;
  bsdf.base_color = SpectrumFromRgb(source.base_alpha.xyz);
  bsdf.alpha = source.base_alpha.w;
  bsdf.metallic = source.dielectric_metallic.w;
  bsdf.dielectric_f0 = SpectrumFromRgb(source.dielectric_metallic.xyz);
  bsdf.dielectric_f90 = source.normal.w;
  bsdf.f0 = SpectrumFromRgb(source.fresnel.xyz);
  bsdf.f90 = source.fresnel.w;
  // Targets are reflection-side, which the transmission colour never tints.
  bsdf.transmission = abs(source.shading_normal.w);
  bsdf.transmission_color = SpectrumConstant(1.0);
  bsdf.eta = abs(source.outgoing.w);
  bsdf.thin_walled = source.shading_normal.w < 0.0;
  bsdf.smooth = source.outgoing.w < 0.0;
  return MakeBsdfClosure(bsdf);
}

// f in the light's unit-square parameter measure. Reconstruction embeds the
// power selection p; its Jacobian is p / sample.pdf (area or solid angle).
// Candidate proposal q is separate and appears only in streaming weights.
// Max RGB covers every nonzero channel. Visibility is applied after selection.
Spectrum CandidateContribution(SurfaceHit surface, ShadingFrame basis,
    float3 wo, LightSample sample, float selection) {
  if (!(sample.pdf > 0.0) || dot(sample.direction, surface.normal) <= 0.0)
    return SpectrumConstant(0.0);
  return ReflectionEvaluate(surface.bsdf, wo, basis.ToLocal(sample.direction)) *
      sample.radiance * (selection / sample.pdf);
}

public void WriteInitialReservoir(uint2 pixel, RayDesc ray, inout uint camera_rng,
    bool active) {
  RestirPixel result;
  result.reservoir = EmptyReservoir();
  result.uv = float2(0.0);
  result.proposal = 0.0;
  result.flags = 0;
  result.contribution = float4(0.0);
  const uint slot = pixel.y * path_constants.width + pixel.x;
  // Preserve failures across all submissions of a progressive batch. The
  // final readback must also reject an overflow from an earlier sample.
  if (path_constants.accumulated != 0)
    result.flags = initial_reservoirs[slot].flags & 2;
  Hit hit;
  if (active && Trace(ray, camera_rng, hit)) {
    result.flags |= 1;
    const SurfaceHit surface = ReconstructHit(hit, ray.Direction);
    const ShadingFrame basis = MakeShadingFrame(surface.shading_normal);
    const float3 wo = basis.ToLocal(-ray.Direction);
    const float3 origin = OffsetRayOrigin(surface.position, surface.normal);
    // Separate candidate RNG stream: primary coverage and BSDF continuation
    // keep exactly the same draws under either integrator.
    uint rng = SeedRandom(slot, path_constants.sample_index ^ 0xD1B54A35u);
    if (path_constants.max_bounces != 0 && path_constants.light_count != 0) {
      for (uint i = 0; i < path_constants.restir_candidates; ++i) {
        float2 choice;
        choice.x = NextRandom(rng);
        choice.y = NextRandom(rng);
        float2 uv;
        uv.x = NextRandom(rng);
        uv.y = NextRandom(rng);
        const float random = NextRandom(rng);
        const uint light = ChooseReservoirLight(choice);
        const float proposal = ReservoirProposalPdf(light);
        const LightSample sample = ReconstructReservoirLight(light, uv, origin);
        // Reconstruction PDFs include the fixed power-table selection. Cancel
        // that factor for the target; q belongs only in the streaming weight.
        const Spectrum f = CandidateContribution(surface, basis, wo, sample,
            path_constants.lights[light].pdf);
        bool selected;
        if (!isfinite(sample.pdf) || !IsFinite(f) || !StreamReservoirCandidate(result.reservoir,
                light, MaxComponent(f), proposal, random, selected)) {
          result.flags |= 2;
          break;
        }
        if (selected) {
          result.uv = uv;
          result.proposal = proposal;
        }
      }
    }
    if ((result.flags & 2) == 0 && result.reservoir.weight_sum > 0.0) {
      const LightSample sample = ReconstructReservoirLight(
          result.reservoir.sample, result.uv, origin);
      RayDesc shadow;
      shadow.Origin = origin;
      shadow.Direction = sample.direction;
      shadow.TMin = 0.0;
      shadow.TMax = sample.distance;
      const float visibility = ShadowTransmittance(shadow);
      const float normalization = ReservoirNormalization(result.reservoir);
      const Spectrum estimate = CandidateContribution(surface, basis, wo,
          sample, path_constants.lights[result.reservoir.sample].pdf) * (visibility * normalization);
      if (!isfinite(normalization) || !IsFinite(estimate))
        result.flags |= 2;
      else
        result.contribution = float4(SpectrumToRgb(estimate), visibility);
    }
  }
  initial_reservoirs[slot] = result;
}

public Spectrum InitialDirectLight(uint pixel, SurfaceHit surface, ShadingFrame basis, float3 wo) {
  RestirPixel selected = initial_reservoirs[pixel];
  if (path_constants.restir_spatial != 0)
    selected = spatial_reservoirs[pixel].pixel;
  else if (path_constants.restir_temporal != 0)
    selected = temporal_reservoirs[pixel].pixel;
  // Failed streams are diagnosed by readback; never dereference their key.
  if ((selected.flags & 2) != 0 || !(selected.reservoir.weight_sum > 0.0) ||
      selected.reservoir.sample >= path_constants.light_count)
    return SpectrumConstant(0.0);
  const float3 origin = OffsetRayOrigin(surface.position, surface.normal);
  const LightSample sample = ReconstructReservoirLight(selected.reservoir.sample, selected.uv, origin);
  // Split the integrand, not the selected reservoir's unknown distribution.
  // The BSDF continuation uses the complementary power-table/BSDF weight.
  // Targets, support correction and diagnostic RGB remain unpartitioned.
  const float weight = sample.delta ? 1.0 : PowerHeuristic(
      ReservoirPartitionPdf(selected.reservoir.sample, sample, origin),
      ReflectionPdf(surface.bsdf, wo, basis.ToLocal(sample.direction)));
  return SpectrumFromRgb(selected.contribution.xyz) * weight;
}

Spectrum HistoryContribution(RestirSurface source, uint light, LightSample sample) {
  const BsdfClosure bsdf = LoadClosure(source);
  if (!(sample.pdf > 0.0) || dot(sample.direction, source.normal.xyz) <= 0.0)
    return SpectrumConstant(0.0);
  const ShadingFrame basis = MakeShadingFrame(source.shading_normal.xyz);
  return ReflectionEvaluate(bsdf, source.outgoing.xyz, basis.ToLocal(sample.direction)) *
      sample.radiance * (path_constants.lights[light].pdf / sample.pdf);
}

Spectrum HistoryContribution(RestirSurface source, uint light, float2 uv) {
  return HistoryContribution(source, light,
      ReconstructReservoirLight(light, uv, source.origin.xyz));
}

bool SameSample(RestirPixel a, RestirPixel b) {
  return a.reservoir.sample == b.reservoir.sample && all(a.uv == b.uv);
}

// SampleAnalytic ignores both variates for a parallel light. This equivalence
// is only for the unshadowed target at one surface, never for visibility.
bool SameParallelLight(uint a, uint b) {
  if (a != b || a == kNoReservoirSample)
    return false;
  const uint instance = path_constants.lights[a].instance;
  if (instance == kEnvironmentLight || (instance & kAnalyticLight) == 0)
    return false;
  return path_constants.analytic_lights[instance & ~kAnalyticLight].shape.x == kParallelLight;
}

// Always use the record belonging to the surface being evaluated. During
// spatial merging this is the centre, during support correction the neighbour.
float HistoryTarget(RestirReuse source, RestirSurface surface, RestirPixel selected,
    bool spatial, out bool valid) {
  if (SameSample(source.pixel, selected) ||
      (spatial && SameParallelLight(source.pixel.reservoir.sample, selected.reservoir.sample))) {
    valid = isfinite(source.pixel.reservoir.selected_target);
    return source.pixel.reservoir.selected_target;
  }
  const Spectrum contribution = HistoryContribution(surface, selected.reservoir.sample, selected.uv);
  valid = IsFinite(contribution);
  return MaxComponent(contribution);
}

// The input was resolved at this exact receiver earlier in the SAME frame.
// Light identity alone is insufficient for area/environment samples: their
// unit-square variates must match too. Never pass a neighbour or old history.
float ReceiverVisibility(RestirPixel selected, RestirPixel current, float3 origin,
    LightSample sample) {
  if (SameSample(selected, current))
    return current.contribution.w;
  RayDesc shadow;
  shadow.Origin = origin;
  shadow.Direction = sample.direction;
  shadow.TMin = 0.0;
  shadow.TMax = sample.distance;
  return ShadowTransmittance(shadow);
}

public void WriteTemporalReservoir(uint2 pixel, RayDesc ray, inout uint camera_rng,
    bool active) {
  const uint slot = pixel.y * path_constants.width + pixel.x;
  RestirReuse result = {};
  RestirSurface receiver = {};
  result.pixel = initial_reservoirs[slot];
  result.previous_index = 0xffffffffu;
  result.normalization = ReservoirNormalization(result.pixel.reservoir);
  result.supporting_candidates = result.pixel.reservoir.candidate_count;
  Hit hit;
  if (active && Trace(ray, camera_rng, hit)) {
    const SurfaceHit surface = ReconstructHit(hit, ray.Direction);
    const ShadingFrame basis = MakeShadingFrame(surface.shading_normal);
    const float3 wo = basis.ToLocal(-ray.Direction);
    const float3 origin = OffsetRayOrigin(surface.position, surface.normal);
    receiver.origin = float4(origin, CurrentViewDepth(surface.position));
    receiver.normal = float4(surface.normal, 0.0);
    receiver.shading_normal = float4(surface.shading_normal, 0.0);
    receiver.outgoing = float4(wo, 0.0);
    StoreClosure(surface, receiver);
    TemporalInstanceIdentity(hit.instance, receiver.instance_id, receiver.material_id);
    uint previous_index;
    if (path_constants.restir_history != 0 && (result.pixel.flags & 2) == 0 &&
        TemporalSampleHistory(slot, receiver.instance_id, receiver.material_id, previous_index)) {
      const RestirReuse source = previous_reservoirs[previous_index];
      // A jittered source can hit a different surface than its centre AOV.
      // Require its own identity too. Failed records are never published.
      // Its shading data is read only if support evaluation needs it.
      if ((source.pixel.flags & 1) != 0 && (source.pixel.flags & 2) == 0 &&
          previous_surfaces[previous_index].instance_id == receiver.instance_id &&
          previous_surfaces[previous_index].material_id == receiver.material_id) {
        const uint count = min(source.pixel.reservoir.candidate_count,
            path_constants.restir_max_history_candidates);
        Spectrum received = SpectrumConstant(0.0);
        if (source.pixel.reservoir.weight_sum > 0.0) {
          if (source.pixel.reservoir.sample >= path_constants.light_count)
            result.pixel.flags |= 2;
          else
            received = HistoryContribution(receiver, source.pixel.reservoir.sample, source.pixel.uv);
        }
        uint rng = SeedRandom(slot, path_constants.sample_index ^ 0x94D049BBu);
        bool selected;
        if (!IsFinite(received) || (result.pixel.flags & 2) != 0 ||
            !MergeReevaluatedReservoir(result.pixel.reservoir, source.pixel.reservoir,
                source.normalization, MaxComponent(received),
                path_constants.restir_max_history_candidates, NextRandom(rng), selected))
          result.pixel.flags |= 2;
        else {
          result.previous_index = previous_index;
          if (selected) {
            result.pixel.uv = source.pixel.uv;
            result.pixel.proposal = source.pixel.proposal;
            result.age = min(source.age, 65535u) + 1u;
          }
          // Resolve the FINAL selection's target at both participating surfaces.
          // Even an all-zero observed source contributes its support count.
          if (result.pixel.reservoir.weight_sum > 0.0) {
            bool valid_support;
            const float support = HistoryTarget(source, previous_surfaces[previous_index],
                result.pixel, false, valid_support);
            if (!valid_support)
              result.pixel.flags |= 2;
            result.supporting_candidates = initial_reservoirs[slot].reservoir.candidate_count +
                (support > 0.0 ? count : 0u);
          } else
            result.supporting_candidates = 0;
          result.normalization = ReservoirReuseNormalization(
              result.pixel.reservoir, result.supporting_candidates);
        }
      }
    }
    if ((result.pixel.flags & 2) == 0 && result.pixel.reservoir.weight_sum > 0.0) {
      const LightSample sample = ReconstructReservoirLight(
          result.pixel.reservoir.sample, result.pixel.uv, origin);
      const float visibility = ReceiverVisibility(result.pixel, initial_reservoirs[slot], origin, sample);
      const Spectrum estimate = HistoryContribution(receiver,
          result.pixel.reservoir.sample, sample) * (visibility * result.normalization);
      if (!isfinite(result.normalization) || result.normalization <= 0.0 || !IsFinite(estimate))
        result.pixel.flags |= 2;
      else
        result.pixel.contribution = float4(SpectrumToRgb(estimate), visibility);
    }
  }
  temporal_reservoirs[slot] = result;
  reservoir_surfaces[slot] = receiver;
}

// Geometry-only acceptance is independent of the random light selection.
// Do not gate on selected visibility or target: even all-zero observed
// streams can support the final selection and belong in its denominator.
bool SpatialCompatible(RestirSurface receiver, RestirReuse record, RestirSurface source) {
  return (record.pixel.flags & 3u) == 1u &&
      receiver.origin.w > 0.0 && source.origin.w > 0.0 &&
      receiver.material_id == source.material_id &&
      abs(receiver.origin.w - source.origin.w) <=
          0.01 + 0.02 * max(receiver.origin.w, source.origin.w) &&
      dot(receiver.normal.xyz, source.normal.xyz) >= 0.9 &&
      dot(receiver.shading_normal.xyz, source.shading_normal.xyz) >= 0.9;
}

public void WriteSpatialReservoir(uint2 pixel) {
  const uint slot = pixel.y * path_constants.width + pixel.x;
  const RestirReuse centre = temporal_reservoirs[slot];
  const RestirSurface receiver = reservoir_surfaces[slot];
  RestirReuse result = centre;
  uint4 sources = uint4(0xffffffffu);
  const int radius = int(path_constants.restir_spatial_radius);
  const int2 offsets[4] = {int2(-radius, 0), int2(radius, 0),
      int2(0, -radius), int2(0, radius)};
  if ((centre.pixel.flags & 3u) == 1u) {
    uint accepted = 0;
    for (uint i = 0; i < 4; ++i) {
      const int2 neighbour = int2(pixel) + offsets[i];
      if (any(neighbour < int2(0)) ||
          any(neighbour >= int2(path_constants.width,
              path_constants.path_capacity / path_constants.width)))
        continue;
      const uint index = uint(neighbour.y) * path_constants.width + uint(neighbour.x);
      if (SpatialCompatible(receiver, temporal_reservoirs[index], reservoir_surfaces[index])) {
        sources[i] = index;
        ++accepted;
      }
    }
    if (accepted != 0) {
      // Re-stream the centre's RESOLVED estimator; its raw sum can contain
      // a different support correction from the preceding temporal pass.
      result.pixel.reservoir = EmptyReservoir();
      bool selected;
      if (!MergeReevaluatedReservoir(result.pixel.reservoir, centre.pixel.reservoir,
              centre.normalization, centre.pixel.reservoir.selected_target,
              0xffffffffu, 0.0, selected))
        result.pixel.flags |= 2u;
      uint rng = SeedRandom(slot, path_constants.sample_index ^ 0x369DEA0Fu);
      for (uint i = 0; i < 4; ++i) {
        if (sources[i] == 0xffffffffu)
          continue;
        const RestirReuse source = temporal_reservoirs[sources[i]];
        float target = 0.0;
        bool valid = true;
        if (source.pixel.reservoir.weight_sum > 0.0)
          target = HistoryTarget(centre, receiver, source.pixel, true, valid);
        if (!valid || !MergeReevaluatedReservoir(result.pixel.reservoir,
                source.pixel.reservoir, source.normalization, target,
                path_constants.restir_max_history_candidates, NextRandom(rng), selected)) {
          result.pixel.flags |= 2u;
          break;
        }
        if (selected) {
          result.pixel.uv = source.pixel.uv;
          result.pixel.proposal = source.pixel.proposal;
          result.age = source.age; // spatial reuse does not advance frame age
        }
      }
      result.supporting_candidates = 0;
      result.pixel.contribution = float4(0.0);
      if ((result.pixel.flags & 2u) == 0 && result.pixel.reservoir.weight_sum > 0.0) {
        result.supporting_candidates = centre.pixel.reservoir.candidate_count;
        for (uint i = 0; i < 4; ++i) {
          if (sources[i] == 0xffffffffu)
            continue;
          const RestirReuse source = temporal_reservoirs[sources[i]];
          bool valid_support;
          const float support = HistoryTarget(source, reservoir_surfaces[sources[i]],
              result.pixel, true, valid_support);
          if (!valid_support)
            result.pixel.flags |= 2u;
          if (support > 0.0)
            result.supporting_candidates += min(source.pixel.reservoir.candidate_count,
                path_constants.restir_max_history_candidates);
        }
      }
      result.normalization = ReservoirReuseNormalization(
          result.pixel.reservoir, result.supporting_candidates);
      if ((result.pixel.flags & 2u) == 0 && result.pixel.reservoir.weight_sum > 0.0) {
        const LightSample sample = ReconstructReservoirLight(
            result.pixel.reservoir.sample, result.pixel.uv, receiver.origin.xyz);
        const float visibility = ReceiverVisibility(result.pixel, centre.pixel, receiver.origin.xyz, sample);
        const Spectrum estimate = HistoryContribution(receiver,
            result.pixel.reservoir.sample, sample) * (visibility * result.normalization);
        if (!isfinite(result.normalization) || result.normalization <= 0.0 || !IsFinite(estimate))
          result.pixel.flags |= 2u;
        else
          result.pixel.contribution = float4(SpectrumToRgb(estimate), visibility);
      }
    }
  }
  // Destination is never read by another pixel in this pass. The output
  // keeps the receiver's surface, which the temporal pass already stored.
  spatial_reservoirs[slot] = result;
  spatial_sources[slot] = sources;
}

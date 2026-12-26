// SPDX-License-Identifier: Apache-2.0
// What every scene pass reads: the GPU scene's records, the scene descriptor
// set, the camera, and ray traversal and hit reconstruction against them.
// The reference and wavefront integrators share it, so they trace and shade
// with the same code.
module scene;

import bsdf.bsdf;
import bsdf.lobes;
import sampling.sampling;
import common.spectrum;

public struct RayConstants {
  public float4x4 world_to_clip;
  public float4x4 clip_to_world;
};
[[vk::push_constant]] public ConstantBuffer<RayConstants> frame;

// Mirrors GpuInstanceRecord in gpu_scene.hpp.
public struct InstanceRecord {
  public float4x4 world_from_object;
  public float3* positions;
  public uint3* triangles;
  public uint geometry_slot;
  public uint material_slot;
  // The address of three float3 normals per triangle, or 0 without authored
  // normals. An address, not a pointer: comparing a pointer with null makes
  // slangc emit a pointer variable that the SPIR-V validator of Vulkan SDK
  // 1.3.290 rejects (no AliasedPointer decoration).
  public uint64_t normals;
  // The address of the three float2 texture coordinates per triangle that
  // the material's lookups read, or 0 without them.
  public uint64_t texcoords;
  public uint texcoord_set;
  public uint color_set;
  // The address of the colour set the base colour reads, or 0 without one:
  // three float3 per triangle, or one float3 when `colors_constant` is set.
  public uint64_t colors;
  public uint colors_constant;
  public uint reserved;
};

// Mirrors GpuTextureInputRecord in gpu_scene.hpp: one material input's
// texture lookup.
public struct TextureInputRecord {
  public uint texture;
  public uint sampler_index;
  public uint channel;
  public uint mode;
  public float4 scale;
  public float4 bias;
  public float4 fallback;
  // The lookup's coordinates: s' = dot(st_s.xyz, (s, t, 1)), and t' likewise.
  public float4 st_s;
  public float4 st_t;
};
static const uint kConstantInput = 0;
static const uint kTextureLookup = 1;
static const uint kFallbackLookup = 2;
// Texture-input slots (kOpacitySlot and the rest in material.hpp). The
// geometry's are the same in every model.
static const uint kOpacitySlot = 0;
static const uint kNormalSlot = 1;
static const uint kPreviewBaseColorSlot = 2;
static const uint kPreviewRoughnessSlot = 3;
static const uint kPreviewMetallicSlot = 4;
static const uint kPreviewEmissionSlot = 5;
static const uint kPreviewSpecularColorSlot = 6;
static const uint kGltfBaseColorSlot = 2;
static const uint kGltfMetallicSlot = 3;
static const uint kGltfRoughnessSlot = 4;
static const uint kGltfEmissiveSlot = 5;
static const uint kGltfSpecularSlot = 6;
static const uint kGltfSpecularColorSlot = 7;
static const uint kGltfTransmissionSlot = 8;
static const uint kGltfClearcoatSlot = 9;
static const uint kGltfClearcoatRoughnessSlot = 10;
static const uint kGltfClearcoatNormalSlot = 11;
static const uint kGltfSheenColorSlot = 12;
static const uint kGltfSheenRoughnessSlot = 13;
// ShadingModel, and UsdPreviewSurface's flags (gpu_scene.hpp).
static const uint kUsdPreviewSurface = 0;
static const uint kGltfPbr = 1;
static const uint kStandardSurface = 2;
static const uint kStandardThinWalled = 1;
static const uint kStandardBaseSlot = 2;
static const uint kStandardBaseColorSlot = 3;
static const uint kStandardDiffuseRoughnessSlot = 4;
static const uint kStandardMetalnessSlot = 5;
static const uint kStandardSpecularSlot = 6;
static const uint kStandardSpecularColorSlot = 7;
static const uint kStandardSpecularRoughnessSlot = 8;
static const uint kStandardTransmissionSlot = 9;
static const uint kStandardTransmissionColorSlot = 10;
static const uint kStandardSheenSlot = 11;
static const uint kStandardSheenColorSlot = 12;
static const uint kStandardSheenRoughnessSlot = 13;
static const uint kStandardCoatSlot = 14;
static const uint kStandardCoatColorSlot = 15;
static const uint kStandardCoatRoughnessSlot = 16;
static const uint kStandardCoatNormalSlot = 17;
static const uint kOpenPbrCoatDarkeningSlot = 18;
static const uint kStandardEmissionSlot = 18;
static const uint kStandardEmissionColorSlot = 19;
static const uint kMaterialFlagShift = 8;
static const uint kPreviewSpecularWorkflow = 1;
static const uint kPreviewThinWalled = 2;

// Mirrors GpuMaterialRecord in gpu_scene.hpp: one entry of the material
// table, the Lotus material IR (docs/design/MATERIAL_IR_V2.md section 5).
public struct MaterialRecord {
  // The model in the low byte, its flags above.
  public uint model_flags;
  // The first of the material's lookups in the binding table.
  public uint lookup_base;
  // The slots with a lookup: bits 0-31, then 32-63.
  public uint textured_low;
  public uint textured_high;
  // The texture coordinates without a set, opacity, opacity threshold.
  public float4 geometry_coverage;
  // The tangent-space normal.
  public float4 geometry_normal;
  // The model's constants. UsdPreviewSurface: base colour and roughness,
  // emission and metallic, specular colour and ior, transmission colour
  // and transmission. glTF PBR: base colour and roughness; emissive and
  // metallic; emissive strength, the dielectric's reflectance at normal
  // incidence, specular and transmission; specular colour and clearcoat;
  // sheen colour and roughness; clearcoat roughness and ior.
  // Standard Surface: six colour/weight pairs (base, specular, transmission,
  // sheen, coat, emission), eight scalar parameters, the two coat effects
  // and the specular and coat reflectances at normal incidence.
  // OpenPBR: five colour/weight pairs (base, specular, transmission, fuzz,
  // coat), diffuse roughness, metalness, specular roughness and IOR, fuzz
  // roughness, coat roughness, IOR and darkening, then transmission depth.
  public float4 parameters[9];
};

// Mirrors GpuLightRecord in gpu_scene.hpp: one emissive triangle of the
// light table, chosen by the alias method (Vose, "A Linear Algorithm for
// Generating Random Numbers with a Given Distribution", 1991).
public struct LightRecord {
  // The probability with which the table chooses this triangle.
  public float pdf;
  // The column's probability of keeping its own triangle, else its alias's.
  public float threshold;
  public uint alias;
  // The triangle's instance; its primitive is its entry's index less the
  // instance's first entry.
  public uint instance;
};
// An instance without entries in the light table.
public static const uint kNoLights = 0xFFFFFFFFu;
// A light table entry whose instance has this bit is an analytic light,
// which the other bits index.
public static const uint kAnalyticLight = 0x80000000u;

// Mirrors GpuAnalyticLightRecord in gpu_scene.hpp: one analytic light in
// world space.
public struct AnalyticLightRecord {
  // A sphere's, rect's or disk's centre; w: a sphere's radius.
  public float4 position;
  // A rect's or disk's half axes. A distant light's unit direction towards
  // it, and in w its cone's 1 - cos(theta_max).
  public float4 axis_u;
  public float4 axis_v;
  // A rect's or disk's unit normal on its emitting side; w: the light's
  // world-space area.
  public float4 normal;
  // The radiance, or a parallel light's irradiance; w: the probability
  // with which the light table chooses the light.
  public float4 radiance;
  // x: kSphereLight, kRectLight, kDiskLight, kDistantLight or
  // kParallelLight.
  public uint4 shape;
};
// The instance of the light table's entry for the environment image.
public static const uint kEnvironmentLight = 0xFFFFFFFFu;

// Mirrors GpuEnvironmentRecord in gpu_scene.hpp: the environment image,
// followed in its buffer by its sampling distribution over columns x rows
// cells, rows from the top: each cell's density per unit image area, the
// rows' cumulative distribution (rows + 1 floats), then each row's over its
// cells (columns + 1 floats each).
public struct EnvironmentRecord {
  // Rows of the rotation from world space to the image's frame.
  public float4 environment_from_world[3];
  public float4 scale;
  public uint texture;
  public uint sampler_index;
  public uint columns;
  public uint rows;
};
static const uint64_t kEnvironmentRecordBytes = 80;

// Mirrors GpuLightNode in gpu_scene.hpp: one interior node of the crossing
// hierarchy, holding its two children's bounds; w of a low corner is the
// child as bits.
public struct LightNode {
  public float4 low0;
  public float4 high0;
  public float4 low1;
  public float4 high1;
};
public static const uint kLightLeaf = 0x80000000u;
// Only a root over one light has an empty second child.
public static const uint kNoLightChild = 0xFFFFFFFFu;
// The hierarchy's depth is at most ceil(log2(lights)).
static const uint kLightStackSize = 32;

public static const uint kSphereLight = 0;
public static const uint kRectLight = 1;
public static const uint kDiskLight = 2;
public static const uint kDistantLight = 3;
public static const uint kParallelLight = 4;

// Mirrors PathConstants in vulkan_backend.cpp.
#ifdef LOTUS_GI_CONTROL
public struct GiRecord {
  public uint4 receiver;
  public float4 geometry;
  public float4 bsdf;
  public float4 light;
};
#endif
public struct PathConstants {
  public float4 environment;
  // What a camera sample that misses the scene contributes to its pixel:
  // the target's clear colour, unless environment_background shows the image.
  public float4 background;
  // Framebuffer pixel coordinates to normalized device coordinates:
  // ndc = pixel * xy + zw, from the display window.
  public float4 ndc_from_pixel;
  public InstanceRecord* instances;
  public MaterialRecord* materials;
  // The random sequence of the sample this frame adds.
  public uint sample_index;
  // Samples already in the accumulation image; 0 restarts it.
  public uint accumulated;
  // 0 writes the accumulated mean again without adding a sample.
  public uint add_sample;
  public uint max_bounces;
  public uint width;
  // What the surface pass writes: kShadingNormalOutput, kAlbedoOutput or
  // kRoughnessMetallicOutput.
  public uint surface_output;
  // The wavefront integrator's path slots: one per target pixel.
  public uint path_capacity;
  // kBsdfSampling or kMisLightSampling.
  public uint light_sampling;
  // The pixels the scene passes render, {x, y, width, height}: the data
  // window clamped to the target.
  public uint4 data_rect;
  // Per instance record, its first entry in the light table or kNoLights.
  public uint* light_offsets;
  public LightRecord* lights;
  public uint light_count;
  public uint analytic_count;
  public AnalyticLightRecord* analytic_lights;
  // The environment buffer's address, or 0 without an environment image,
  // and the probability with which the light table chooses the image.
  public uint64_t environment_map;
  public float environment_selection;
  public uint restir_candidates;
  public uint restir_temporal;
  public uint restir_history;
  public uint restir_max_history_candidates;
  public uint restir_spatial;
  public uint restir_spatial_radius;
  public uint restir_proposal;
  // The crossing hierarchy's nodes, followed by the distant lights'
  // indices, or 0 to test every analytic light in order.
  public uint64_t light_nodes;
  public uint light_node_count;
  public uint distant_count;
  // Whether a camera sample that misses shows the environment image instead
  // of `background`.
  public uint environment_background;
#ifdef LOTUS_GI_CONTROL
  public uint gi_control;
#endif
  // The material binding table: the lookups that MaterialInput finds.
  public TextureInputRecord* material_bindings;
  // The composed closures' directional albedo tables (albedo.slang).
  public float* albedo_tables;
#ifdef LOTUS_GI_CONTROL
  public float4x4 gi_previous_clip;
  public float4x4 gi_source_view;
  public float4x4 gi_current_view;
  public GiRecord* gi_write;
  public uint64_t gi_read;
#endif
};
public static const uint kBsdfSampling = 0;
public static const uint kMisLightSampling = 1;
public static const uint kRestirInitialSampling = 2;
[[vk::binding(0, 0)]] public RaytracingAccelerationStructure scene;
[[vk::binding(1, 0)]] public ConstantBuffer<PathConstants> path_constants;
// Per pixel: the sum of the radiance of the samples that hit the scene, and
// how many did.
[[vk::binding(2, 0)]] [[vk::image_format("rgba32f")]]
public RWTexture2D<float4> accumulation;
// The GPU scene's texture table (kMaxTextures in gpu_scene.hpp), written
// only where textures are resident, and one sampler per pair of wrap modes.
[[vk::binding(3, 0)]] public Texture2D<float4> textures[1024];
[[vk::binding(4, 0)]] public SamplerState samplers[16];

public static const float kFloatMax = 3.402823466e+38;

public struct Hit {
  public uint instance;
  public uint primitive;
  public float2 barycentrics;
  public float t;
};

// The camera ray through a point in normalized device coordinates. Starting
// at the unprojected Vulkan z=0 handles perspective and orthographic
// cameras, and clips geometry behind the near plane; z=1 bounds it.
public RayDesc CameraRay(float2 ndc) {
  float4 near_h = mul(frame.clip_to_world, float4(ndc, 0.0, 1.0));
  float4 far_h = mul(frame.clip_to_world, float4(ndc, 1.0, 1.0));
  RayDesc ray;
  ray.Origin = near_h.xyz / near_h.w;
  ray.Direction = normalize(far_h.xyz * near_h.w - near_h.xyz * far_h.w);
  ray.TMin = 0.0;
  ray.TMax = far_h.w == 0.0 ? kFloatMax :
      length(far_h.xyz / far_h.w - ray.Origin);
  return ray;
}

// Seven material rows and a local coat normal also fit the existing
// ReSTIR receiver. Bake depth-based tint into the interface colour.
public struct OpenPbrTerms {
  public float4 layers[7];
  public float3 coat_normal;
}

public struct SurfaceHit {
  public OpenPbrTerms open_pbr;
  public bool entering;
  public bool valid_boundary;
  public float3 position;
  // The geometric normal, facing the incoming ray. Surfaces are two-sided;
  // which side of a solid the ray is on is in `bsdf`.
  public float3 normal;
  // The normal the BSDF is evaluated around: on the geometric normal's side
  // and facing the incoming ray.
  public float3 shading_normal;
  // The triangle's world-space area.
  public float area;
  // The model's own inputs at the hit, after texture lookups, which the
  // debug outputs show.
  public float3 base_color;
  public float roughness;
  public float metallic;
  // The surface summary that consumers other than the BSDF read, whatever
  // the model (docs/design/MATERIAL_IR_V2.md section 6.2): the colour the
  // diffuse and transmitted light carry, and the dominant specular lobe's
  // roughness and share of the reflection.
  public float3 albedo;
  public float specular_roughness;
  public float specular_share;
  // The closure of the hit's shading model (docs/design/BSDF_API.md).
  public BsdfClosure bsdf;
  // What a glTF PBR hit's closure was built from, which a stored reservoir
  // surface keeps (docs/design/GLTF_PBR_EXTENSIONS.md section 6.7).
  public GltfPbrTerms gltf;
  public StandardSurfaceTerms standard;
  public Spectrum emission;
};

// A texture lookup as UsdUVTexture makes it: the bilinear texel at (s, t),
// whose rows run from the image's top, times scale plus bias; or the
// unscaled fallback when the input's texture is missing.
float4 Lookup(TextureInputRecord input, float2 st) {
  if (input.mode == kFallbackLookup) {
    return input.fallback;
  }
  const float3 from = float3(st, 1.0);
  const float4 texel =
      textures[NonUniformResourceIndex(input.texture)].SampleLevel(
          samplers[NonUniformResourceIndex(input.sampler_index)],
          float2(dot(input.st_s.xyz, from), 1.0 - dot(input.st_t.xyz, from)), 0.0);
  return texel * input.scale + input.bias;
}

// Only the preview radiance and shade modules can discard the other
// closures. The host checks the entire material table before binding them.
#ifdef LOTUS_PREVIEW_ONLY
static const bool kPreviewOnly = true;
#else
static const bool kPreviewOnly = false;
#endif

uint MaterialModel(MaterialRecord material) {
  if (kPreviewOnly) return kUsdPreviewSurface;
  return material.model_flags & ((1u << kMaterialFlagShift) - 1u);
}

bool MaterialFlag(MaterialRecord material, uint flag) {
  return ((material.model_flags >> kMaterialFlagShift) & flag) != 0;
}

// Whether any of the slots in a mask below 32 has a lookup.
bool Textured(MaterialRecord material, uint slots) {
  return (material.textured_low & slots) != 0;
}

// Slot `slot`'s lookup, or a constant input when it has none: a bit in the
// textured mask is a binding, found by counting the set bits below it.
TextureInputRecord MaterialInput(MaterialRecord material, uint slot) {
  const uint bit = 1u << (slot & 31u);
  const bool textured = slot < 32
      ? (material.textured_low & bit) != 0
      : (material.textured_high & bit) != 0;
  if (!textured) {
    TextureInputRecord constant = {};
    constant.mode = kConstantInput;
    return constant;
  }
  const uint below = slot < 32
      ? countbits(material.textured_low & (bit - 1u))
      : countbits(material.textured_low) +
            countbits(material.textured_high & (bit - 1u));
  return path_constants.material_bindings[material.lookup_base + below];
}

// The texture coordinates at a hit: the instance's set interpolated with the
// barycentrics, or the material's fallback.
float2 HitTexcoords(InstanceRecord instance, MaterialRecord material,
    Hit hit) {
  if (instance.texcoords == 0) {
    return material.geometry_coverage.xy;
  }
  const uint corner = hit.primitive * 3;
  const float2 t0 = ((float2*)instance.texcoords)[corner];
  const float2 t1 = ((float2*)instance.texcoords)[corner + 1];
  const float2 t2 = ((float2*)instance.texcoords)[corner + 2];
  return t0 + hit.barycentrics.x * (t1 - t0) + hit.barycentrics.y * (t2 - t0);
}

// The colour at a hit, from the instance's colour set.
float3 HitColor(InstanceRecord instance, Hit hit) {
  if (instance.colors_constant != 0) {
    return ((float3*)instance.colors)[0];
  }
  const uint corner = hit.primitive * 3;
  const float3 c0 = ((float3*)instance.colors)[corner];
  const float3 c1 = ((float3*)instance.colors)[corner + 1];
  const float3 c2 = ((float3*)instance.colors)[corner + 2];
  return c0 + hit.barycentrics.x * (c1 - c0) + hit.barycentrics.y * (c2 - c0);
}

// Alpha is surface coverage. Rejected candidates leave the ray's interval
// intact, with no offset, throughput change or scattering event. Geometry
// forbids duplicate candidates so a fractional test cannot be retried.
// The probability that a ray accepts a candidate: its opacity, or 0 or 1
// under binary masking.
float Coverage(Hit hit) {
  const InstanceRecord instance = path_constants.instances[hit.instance];
  const MaterialRecord material = path_constants.materials[instance.material_slot];
  float opacity = material.geometry_coverage.z;
  if (Textured(material, 1u << kOpacitySlot)) {
    const TextureInputRecord input = MaterialInput(material, kOpacitySlot);
    opacity = Lookup(input, HitTexcoords(instance, material, hit))[input.channel];
    // Lookup arithmetic can overflow even with finite float texels.
    opacity = isfinite(opacity) ? saturate(opacity) : 0.0;
  }
  const float threshold = material.geometry_coverage.w;
  if (threshold > 0.0) return opacity >= threshold ? 1.0 : 0.0;
  return opacity;
}

bool AcceptSurface(Hit hit, inout uint rng) {
  const float coverage = Coverage(hit);
  if (coverage <= 0.0) return false;
  if (coverage >= 1.0) return true;
  return NextRandom(rng) < coverage;
}

Hit CandidateHit<let Flags : int>(RayQuery<Flags> query) {
  Hit candidate;
  candidate.instance = query.CandidateInstanceIndex();
  candidate.primitive = query.CandidatePrimitiveIndex();
  candidate.barycentrics = query.CandidateTriangleBarycentrics();
  candidate.t = query.CandidateTriangleRayT();
  return candidate;
}

public bool Trace(RayDesc ray, inout uint rng, out Hit hit) {
  RayQuery<RAY_FLAG_NONE> query;
  query.TraceRayInline(scene, RAY_FLAG_NONE, 0xFF, ray);
  while (query.Proceed()) {
    if (query.CandidateType() == CANDIDATE_NON_OPAQUE_TRIANGLE) {
      if (AcceptSurface(CandidateHit(query), rng)) query.CommitNonOpaqueTriangleHit();
    }
  }
  hit = (Hit)0;
  if (query.CommittedStatus() != COMMITTED_TRIANGLE_HIT) return false;
  hit.instance = query.CommittedInstanceIndex();
  hit.primitive = query.CommittedPrimitiveIndex();
  hit.barycentrics = query.CommittedTriangleBarycentrics();
  hit.t = query.CommittedRayT();
  return true;
}

// The fraction of light a shadow ray carries through the surfaces on it:
// the product of their transparency, 1 - coverage, with no random numbers.
// Its expectation is the probability that a traced ray passes them all, as
// the coverage tests draw it.
public float ShadowTransmittance(RayDesc ray) {
  RayQuery<RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH> query;
  query.TraceRayInline(scene, RAY_FLAG_NONE, 0xFF, ray);
  float transmittance = 1.0;
  while (query.Proceed()) {
    if (query.CandidateType() == CANDIDATE_NON_OPAQUE_TRIANGLE) {
      const float coverage = Coverage(CandidateHit(query));
      if (coverage >= 1.0) {
        query.CommitNonOpaqueTriangleHit();
      } else if (coverage > 0.0) {
        transmittance *= 1.0 - coverage;
      }
    }
  }
  return query.CommittedStatus() == COMMITTED_TRIANGLE_HIT ? 0.0 : transmittance;
}

// A hit's object-space corner normals `n` (one per row) interpolated at the
// hit, in world space and turned to the geometric normal's side. The
// geometric normal stands in where the interpolated normal vanishes and
// where it faces away from the incoming ray, which the BSDF could not
// reflect.
float3 ShadingNormal(float3x3 n, float2 barycentrics,
    float4x4 world_from_object, float3 geometric, float3 direction) {
  const float3 object = n[0] + barycentrics.x * (n[1] - n[0]) +
                        barycentrics.y * (n[2] - n[0]);
  // Normals transform by the inverse transpose of the linear part. Its
  // cofactor matrix is that times the determinant, whose sign the
  // orientation below discards, and needs no inverse.
  const float3 c0 = mul(world_from_object, float4(1.0, 0.0, 0.0, 0.0)).xyz;
  const float3 c1 = mul(world_from_object, float4(0.0, 1.0, 0.0, 0.0)).xyz;
  const float3 c2 = mul(world_from_object, float4(0.0, 0.0, 1.0, 0.0)).xyz;
  const float3 world = cross(c1, c2) * object.x + cross(c2, c0) * object.y +
                       cross(c0, c1) * object.z;
  const float length2 = dot(world, world);
  if (!(length2 > 0.0) || isinf(length2)) {
    return geometric;
  }
  float3 shading = world * rsqrt(length2);
  if (dot(shading, geometric) < 0.0) {
    shading = -shading;
  }
  return dot(shading, direction) < 0.0 ? shading : geometric;
}

// UV differentials in world space, orthonormalized about the interpolated
// shading normal. Preserve the handedness of mirrored UVs and transforms.
// Missing, degenerate or ill-conditioned UVs use a stable normal-only frame.
// A normal map's lookup transforms the differentials as it does its
// coordinates; a constant normal has no lookup.
ShadingFrame TangentFrame(InstanceRecord instance, TextureInputRecord input,
    Hit hit, float3 edge1, float3 edge2, float3 normal) {
  ShadingFrame basis = MakeShadingFrame(normal);
  if (instance.texcoords == 0) {
    return basis;
  }
  const uint corner = hit.primitive * 3;
  const float2 st0 = ((float2*)instance.texcoords)[corner];
  float2 uv1 = ((float2*)instance.texcoords)[corner + 1] - st0;
  float2 uv2 = ((float2*)instance.texcoords)[corner + 2] - st0;
  if (input.mode != kConstantInput) {
    uv1 = float2(dot(input.st_s.xy, uv1), dot(input.st_t.xy, uv1));
    uv2 = float2(dot(input.st_s.xy, uv2), dot(input.st_t.xy, uv2));
  }
  const float uv_scale = max(max(abs(uv1.x), abs(uv1.y)),
      max(abs(uv2.x), abs(uv2.y)));
  const float edge_scale = max(max(max(abs(edge1.x), abs(edge1.y)), abs(edge1.z)),
      max(max(abs(edge2.x), abs(edge2.y)), abs(edge2.z)));
  if (!(uv_scale > 0.0) || isinf(uv_scale) ||
      !(edge_scale > 0.0) || isinf(edge_scale)) {
    return basis;
  }
  uv1 /= uv_scale;
  uv2 /= uv_scale;
  edge1 /= edge_scale;
  edge2 /= edge_scale;
  const float determinant = uv1.x * uv2.y - uv1.y * uv2.x;
  if (!(abs(determinant) > 1e-8)) {
    return basis;
  }
  // Only the determinant's sign matters after normalization.
  const float orientation = determinant < 0.0 ? -1.0 : 1.0;
  float3 tangent = orientation * (edge1 * uv2.y - edge2 * uv1.y);
  const float3 bitangent = orientation * (edge2 * uv1.x - edge1 * uv2.x);
  tangent -= normal * dot(normal, tangent);
  const float length2 = dot(tangent, tangent);
  if (!(length2 > 1e-16) || isinf(length2)) {
    return basis;
  }
  basis.tangent = tangent * rsqrt(length2);
  basis.bitangent = cross(normal, basis.tangent);
  if (dot(basis.bitangent, bitangent) < 0.0) {
    basis.bitangent = -basis.bitangent;
  }
  return basis;
}

// Normal inputs are already signed tangent-space data. A zero or non-finite
// vector leaves the mesh normal. Keep reflection on the geometric side and
// fall back to the mesh normal if the mapped normal faces away from the ray.
float3 MappedNormal(float3 tangent_normal, ShadingFrame basis,
    float3 geometric, float3 direction) {
  const float magnitude = max(max(abs(tangent_normal.x), abs(tangent_normal.y)),
      abs(tangent_normal.z));
  if (!(magnitude > 0.0) || !all(isfinite(tangent_normal))) {
    return basis.normal;
  }
  float3 shading = normalize(basis.ToWorld(tangent_normal / magnitude));
  if (dot(shading, geometric) < 0.0) {
    shading = -shading;
  }
  return dot(shading, direction) < 0.0 ? shading : basis.normal;
}

float TriangleArea(float3 p0, float3 p1, float3 p2) {
  return 0.5 * length(cross(p1 - p0, p2 - p0));
}

// The albedo tables as the scene passes read them: the GPU scene's buffer
// (docs/design/GLTF_PBR.md section 6.3).
public struct SceneAlbedoTables : IAlbedoTables {
  public float Fetch(uint index) {
    return path_constants.albedo_tables[index];
  }
};

// A UsdPreviewSurface material's emission at texture coordinates `st`.
float3 PreviewEmission(MaterialRecord material, float2 st) {
  if (!Textured(material, 1u << kPreviewEmissionSlot)) {
    return material.parameters[1].xyz;
  }
  return max(Lookup(MaterialInput(material, kPreviewEmissionSlot), st).xyz, 0.0);
}

// A glTF PBR material's emission at texture coordinates `st`: emissive
// times its strength.
float3 GltfEmission(MaterialRecord material, float2 st) {
  const float strength = material.parameters[2].x;
  if (!Textured(material, 1u << kGltfEmissiveSlot)) {
    return material.parameters[1].xyz * strength;
  }
  return max(Lookup(MaterialInput(material, kGltfEmissiveSlot), st).xyz, 0.0) *
      strength;
}

// A scalar in [0, 1] from a lookup channel or its constant.
float UnitScalar(MaterialRecord material, uint slot, float2 st,
    float constant) {
  if (!Textured(material, 1u << slot)) {
    return constant;
  }
  const TextureInputRecord input = MaterialInput(material, slot);
  if (input.mode == kConstantInput) {
    return constant;
  }
  return saturate(Lookup(input, st)[input.channel]);
}

float3 MeshNormal(InstanceRecord instance, Hit hit, float3 normal, float3 direction) {
  if (instance.normals != 0) {
    const uint corner = hit.primitive * 3;
    const float3x3 normals = float3x3(((float3*)instance.normals)[corner],
        ((float3*)instance.normals)[corner + 1],
        ((float3*)instance.normals)[corner + 2]);
    return ShadingNormal(normals, hit.barycentrics,
        instance.world_from_object, normal, direction);
  }
  return normal;
}

float3 UnitColor(MaterialRecord material, uint slot, float2 st, float3 constant) {
  if (!Textured(material, 1u << slot)) return constant;
  return saturate(Lookup(MaterialInput(material, slot), st).xyz);
}

float3 StandardEmission(MaterialRecord material, float2 st, float mu) {
  float strength = material.parameters[5].w;
  if (Textured(material, 1u << kStandardEmissionSlot)) {
    const TextureInputRecord input = MaterialInput(material, kStandardEmissionSlot);
    strength = max(0.0, Lookup(input, st)[input.channel]);
  }
  float3 color = material.parameters[5].xyz;
  if (Textured(material, 1u << kStandardEmissionColorSlot)) {
    color = max(0.0, Lookup(MaterialInput(material, kStandardEmissionColorSlot), st).xyz);
  }
  if (!(strength > 0.0)) return float3(0.0);
  const float coat = UnitScalar(material, kStandardCoatSlot, st, material.parameters[4].w);
  const float3 tint = UnitColor(material, kStandardCoatColorSlot, st, material.parameters[4].xyz);
  const Spectrum factor = StandardEmissionFromF0(coat, SpectrumFromRgb(tint),
      material.parameters[8].w, mu);
  return strength * color * SpectrumToRgb(factor);
}

float3 Emission(MaterialRecord material, float2 st, float mu) {
  switch (MaterialModel(material)) {
  case kStandardSurface:
    return StandardEmission(material, st, mu);
  case kOpenPbrClosure:
    return float3(0.0);
  case kGltfPbr:
    return GltfEmission(material, st);
  case kUsdPreviewSurface:
  default:
    return PreviewEmission(material, st);
  }
}

// A direction next event estimation chose towards a light.
public struct LightSample {
  // Unit length, from the shading point.
  public float3 direction;
  // Where the shadow ray ends.
  public float distance;
  // The radiance arriving along the direction, before shadowing: an
  // emissive triangle's emission times its coverage, the probability that
  // a ray reaching it stops there; a parallel light's irradiance.
  public Spectrum radiance;
  // The density of the direction per unit solid angle, the light's
  // selection included, or for a parallel light its selection's
  // probability; 0 when the light sends nothing towards the point.
  public float pdf;
  // A parallel light, which only next event estimation finds.
  public bool delta;
};

LightSample NoLight() {
  LightSample sample;
  sample.direction = float3(0.0, 0.0, 1.0);
  sample.distance = 0.0;
  sample.radiance = SpectrumConstant(0.0);
  sample.pdf = 0.0;
  sample.delta = false;
  return sample;
}

// A point uniformly by area on emissive triangle `light` of the table,
// seen from `origin`.
LightSample SampleTriangle(uint light, LightRecord chosen, float2 u,
    float3 origin) {
  Hit hit;
  hit.instance = chosen.instance;
  hit.primitive = light - path_constants.light_offsets[chosen.instance];
  // Uniform barycentrics (Pharr et al., Physically Based Rendering, 4th
  // edition, section A.5.5).
  const float root = sqrt(u.x);
  hit.barycentrics = float2(root * (1.0 - u.y), root * u.y);
  hit.t = 0.0;
  const InstanceRecord instance = path_constants.instances[hit.instance];
  const uint3 triangle = instance.triangles[hit.primitive];
  const float3 p0 = mul(instance.world_from_object,
      float4(instance.positions[triangle.x], 1.0)).xyz;
  const float3 p1 = mul(instance.world_from_object,
      float4(instance.positions[triangle.y], 1.0)).xyz;
  const float3 p2 = mul(instance.world_from_object,
      float4(instance.positions[triangle.z], 1.0)).xyz;
  const MaterialRecord material =
      path_constants.materials[instance.material_slot];
  const float3 position = p0 + hit.barycentrics.x * (p1 - p0) +
                          hit.barycentrics.y * (p2 - p0);
  const float3 normal = normalize(cross(p1 - p0, p2 - p0));
  const float area = TriangleArea(p0, p1, p2);
  const float3 toward = position - origin;
  const float distance2 = dot(toward, toward);
  float mu = 1.0;
  if (MaterialModel(material) == kStandardSurface && distance2 > 0.0) {
    const float3 direction = toward * rsqrt(distance2);
    const float3 facing = dot(normal, direction) > 0.0 ? -normal : normal;
    mu = dot(MeshNormal(instance, hit, facing, direction), -direction);
  }
  const Spectrum radiance = SpectrumFromRgb(
      Emission(material, HitTexcoords(instance, material, hit), mu) * Coverage(hit));
  if (!(area > 0.0) || !(distance2 > 0.0) || MaxComponent(radiance) <= 0.0) {
    return NoLight();
  }
  LightSample sample;
  sample.direction = toward * rsqrt(distance2);
  const float cosine = abs(dot(normal, sample.direction));
  if (!(cosine > 0.0)) {
    return NoLight();
  }
  // End the shadow ray off the light's surface, on the receiver's side.
  const float3 end = OffsetRayOrigin(position,
      dot(normal, sample.direction) > 0.0 ? -normal : normal);
  sample.distance = max(0.0, dot(end - origin, sample.direction));
  sample.radiance = radiance;
  sample.pdf = chosen.pdf / area * distance2 / cosine;
  sample.delta = false;
  return sample;
}

// The density per unit solid angle with which a sphere light's directions
// are sampled from outside it, given sin^2 of the angle it subtends: uniform
// over its cone.
float SphereConePdf(float sin2_max) {
  // 1 - cos(theta_max) without cancellation for small spheres.
  const float one_minus_cos = sin2_max < 0.00068523
      ? 0.5 * sin2_max
      : 1.0 - sqrt(max(0.0, 1.0 - sin2_max));
  return 1.0 / (2.0 * kPi * one_minus_cos);
}

// A direction towards an analytic light, chosen with probability
// `selection`: by solid angle over a sphere's cone or a distant light's,
// by area on a rect or disk.
LightSample SampleAnalytic(AnalyticLightRecord light, float selection,
    float2 u, float3 origin) {
  LightSample sample = NoLight();
  sample.radiance = SpectrumFromRgb(light.radiance.xyz);
  const uint shape = light.shape.x;
  if (shape == kSphereLight) {
    // Uniform over the sphere's cone, then the cone's direction's point on
    // the sphere's near side (Pharr et al., Physically Based Rendering, 4th
    // edition, section 6.2.4).
    const float3 centre = light.position.xyz;
    const float radius = light.position.w;
    const float3 to_centre = centre - origin;
    const float distance2 = dot(to_centre, to_centre);
    if (!(distance2 > radius * radius)) {
      return NoLight();
    }
    const float sin2_max = radius * radius / distance2;
    const float sin_max = sqrt(sin2_max);
    const float cos_max = sqrt(max(0.0, 1.0 - sin2_max));
    float cos_theta = (cos_max - 1.0) * u.x + 1.0;
    float sin2_theta = 1.0 - cos_theta * cos_theta;
    if (sin2_max < 0.00068523) {
      sin2_theta = sin2_max * u.x;
      cos_theta = sqrt(1.0 - sin2_theta);
    }
    // The angle at the centre between the origin and the point.
    const float cos_alpha = sin2_theta / sin_max +
        cos_theta * sqrt(max(0.0, 1.0 - sin2_theta / sin2_max));
    const float sin_alpha = sqrt(max(0.0, 1.0 - cos_alpha * cos_alpha));
    const float phi = 2.0 * kPi * u.y;
    const ShadingFrame frame = MakeShadingFrame(normalize(to_centre));
    const float3 outward = frame.ToWorld(
        -float3(sin_alpha * cos(phi), sin_alpha * sin(phi), cos_alpha));
    const float3 toward = centre + radius * outward - origin;
    sample.distance = length(toward);
    sample.direction = toward / sample.distance;
    sample.pdf = selection * SphereConePdf(sin2_max);
  } else if (shape == kRectLight || shape == kDiskLight) {
    const float2 ab = shape == kRectLight ? 2.0 * u - 1.0
                                          : SampleConcentricDisk(u);
    const float3 toward = light.position.xyz + ab.x * light.axis_u.xyz +
                          ab.y * light.axis_v.xyz - origin;
    const float distance2 = dot(toward, toward);
    if (!(distance2 > 0.0)) {
      return NoLight();
    }
    sample.distance = sqrt(distance2);
    sample.direction = toward / sample.distance;
    // Light leaves only the emitting side.
    const float cosine = -dot(light.normal.xyz, sample.direction);
    if (!(cosine > 0.0)) {
      return NoLight();
    }
    sample.pdf = selection * distance2 / (cosine * light.normal.w);
  } else if (shape == kDistantLight) {
    const ShadingFrame frame = MakeShadingFrame(light.axis_u.xyz);
    sample.direction =
        normalize(frame.ToWorld(SampleUniformCone(u, light.axis_u.w)));
    sample.distance = kFloatMax;
    sample.pdf = selection / (2.0 * kPi * light.axis_u.w);
  } else {
    sample.direction = light.axis_u.xyz;
    sample.distance = kFloatMax;
    sample.pdf = selection;
    sample.delta = true;
  }
  return sample;
}

EnvironmentRecord LoadEnvironment() {
  return ((EnvironmentRecord*)path_constants.environment_map)[0];
}

// The distribution's floats after the record: densities, then the rows'
// cumulative distribution, then each row's.
float EnvironmentFloat(uint64_t index) {
  return ((float*)(path_constants.environment_map +
      kEnvironmentRecordBytes))[index];
}

// The largest i in [0, count) with cdf[i] <= u, for a cumulative
// distribution of count + 1 floats from `first`.
uint FindInterval(uint64_t first, uint count, float u) {
  uint low = 0;
  uint length = count + 1;
  while (length > 0) {
    const uint half = length >> 1;
    const uint middle = low + half;
    if (EnvironmentFloat(first + middle) <= u) {
      low = middle + 1;
      length -= half + 1;
    } else {
      length = half;
    }
  }
  return clamp(low, 1u, count) - 1;
}

// A point of [0, 1) distributed as the cumulative distribution of count
// cells from `first`, and the cell it falls in (Pharr et al., Physically
// Based Rendering, 3rd edition, section 13.6.7).
float SampleCumulative(uint64_t first, uint count, float u, out uint cell) {
  cell = FindInterval(first, count, u);
  const float low = EnvironmentFloat(first + cell);
  const float width = EnvironmentFloat(first + cell + 1) - low;
  const float offset = width > 0.0 ? (u - low) / width : 0.5;
  return min((float(cell) + offset) / float(count), 0.99999994);
}

// The image coordinates of a direction in the image's frame, as OpenEXR
// lays out latitude-longitude maps: u from longitude +pi at the left edge to
// -pi at the right, v from +Y at the top to -Y at the bottom.
float2 EnvironmentUv(float3 local) {
  const float u = 0.5 - atan2(local.x, local.z) * (0.5 / kPi);
  const float v = acos(clamp(local.y, -1.0, 1.0)) * (1.0 / kPi);
  return float2(u - floor(u), v);
}

float3 EnvironmentDirection(float2 uv) {
  const float theta = kPi * uv.y;
  const float phi = kPi * (1.0 - 2.0 * uv.x);
  const float sin_theta = sin(theta);
  return float3(sin_theta * sin(phi), cos(theta), sin_theta * cos(phi));
}

// The image's radiance at `uv`: its bilinear texel times the scale.
Spectrum EnvironmentLookup(EnvironmentRecord environment, float2 uv) {
  const float4 texel =
      textures[NonUniformResourceIndex(environment.texture)].SampleLevel(
          samplers[NonUniformResourceIndex(environment.sampler_index)], uv, 0.0);
  return SpectrumFromRgb(max(texel.xyz, 0.0) * environment.scale.xyz);
}

// The density per unit solid angle with which the distribution chooses the
// direction at `uv`, before the image's selection: the cell's density per
// unit image area over the area's 2 pi^2 sin(theta) steradians.
float EnvironmentDirectionPdf(EnvironmentRecord environment, float2 uv) {
  const uint column = min(uint(uv.x * float(environment.columns)),
      environment.columns - 1);
  const uint row = min(uint(uv.y * float(environment.rows)),
      environment.rows - 1);
  const float sin_theta = sin(kPi * uv.y);
  if (!(sin_theta > 0.0)) {
    return 0.0;
  }
  return EnvironmentFloat(uint64_t(row) * environment.columns + column) /
         (2.0 * kPi * kPi * sin_theta);
}

// A direction of the environment image chosen with probability
// `selection`, then by its distribution: a row by u.x, a cell of the row by
// u.y, uniformly within the cell.
LightSample SampleEnvironment(float selection, float2 u) {
  const EnvironmentRecord environment = LoadEnvironment();
  const uint64_t cells = uint64_t(environment.columns) * environment.rows;
  uint row;
  uint column;
  float2 uv;
  uv.y = SampleCumulative(cells, environment.rows, u.x, row);
  uv.x = SampleCumulative(cells + environment.rows + 1 +
          uint64_t(row) * (environment.columns + 1),
      environment.columns, u.y, column);
  const float sin_theta = sin(kPi * uv.y);
  const float density =
      EnvironmentFloat(uint64_t(row) * environment.columns + column);
  if (!(sin_theta > 0.0) || !(density > 0.0)) {
    return NoLight();
  }
  const float3 local = EnvironmentDirection(uv);
  LightSample sample;
  sample.direction = normalize(
      local.x * environment.environment_from_world[0].xyz +
      local.y * environment.environment_from_world[1].xyz +
      local.z * environment.environment_from_world[2].xyz);
  sample.distance = kFloatMax;
  sample.radiance = EnvironmentLookup(environment, uv);
  sample.pdf = selection * density / (2.0 * kPi * kPi * sin_theta);
  sample.delta = false;
  return sample;
}

// The environment image's radiance arriving along unit world `direction`.
// With `weigh`, it is weighed against light sampling's density for the
// direction by the power heuristic, the direction's own density being `pdf`.
public Spectrum EnvironmentRadiance(float3 direction, bool weigh, float pdf) {
  const EnvironmentRecord environment = LoadEnvironment();
  const float3 local = float3(
      dot(environment.environment_from_world[0].xyz, direction),
      dot(environment.environment_from_world[1].xyz, direction),
      dot(environment.environment_from_world[2].xyz, direction));
  const float2 uv = EnvironmentUv(local);
  const Spectrum radiance = EnvironmentLookup(environment, uv);
  if (!weigh || !(path_constants.environment_selection > 0.0)) {
    return radiance;
  }
  return radiance * PowerHeuristic(pdf, path_constants.environment_selection *
      EnvironmentDirectionPdf(environment, uv));
}

// Chooses a light from the light table in proportion to its estimated
// power (u.x, u.y), then a direction towards it from `origin` (u.zw).
public LightSample SampleLight(float4 u, float3 origin) {
  const uint count = path_constants.light_count;
  const uint column = min(uint(u.x * float(count)), count - 1);
  const LightRecord record = path_constants.lights[column];
  const uint light = u.y < record.threshold ? column : record.alias;
  const LightRecord chosen = path_constants.lights[light];
  if (chosen.instance == kEnvironmentLight) {
    return SampleEnvironment(chosen.pdf, u.zw);
  }
  if ((chosen.instance & kAnalyticLight) != 0) {
    return SampleAnalytic(
        path_constants.analytic_lights[chosen.instance & ~kAnalyticLight],
        chosen.pdf, u.zw, origin);
  }
  return SampleTriangle(light, chosen, u.zw, origin);
}

// Reconstructible candidate domain: a light-table slot and two independent
// unit-square coordinates. Area lights use fixed surface points; sphere
// candidates cover the whole area, with back-facing points contributing zero.
// Environment inverse-CDF and distant cone maps are independent of receiver.
public uint ChooseReservoirLight(float2 u) {
  const uint column = min(uint(u.x * float(path_constants.light_count)),
      path_constants.light_count - 1);
  if (path_constants.restir_proposal == 1)
    return column;
  if (path_constants.restir_proposal == 2) {
    if (u.y < 0.5)
      return column;
    u.y = (u.y - 0.5) * 2.0;
  }
  const LightRecord record = path_constants.lights[column];
  return u.y < record.threshold ? column : record.alias;
}

public float ReservoirProposalPdf(uint index) {
  const float power = path_constants.lights[index].pdf;
  const float uniform = 1.0 / float(path_constants.light_count);
  if (path_constants.restir_proposal == 1)
    return uniform;
  if (path_constants.restir_proposal == 2)
    return 0.5 * (power + uniform);
  return power;
}

public LightSample ReconstructReservoirLight(uint index, float2 u, float3 origin) {
  const LightRecord chosen = path_constants.lights[index];
  if (chosen.instance == kEnvironmentLight)
    return SampleEnvironment(chosen.pdf, u);
  if ((chosen.instance & kAnalyticLight) == 0)
    return SampleTriangle(index, chosen, u, origin);
  const AnalyticLightRecord light =
      path_constants.analytic_lights[chosen.instance & ~kAnalyticLight];
  if (light.shape.x != kSphereLight)
    return SampleAnalytic(light, chosen.pdf, u, origin);
  const float z = 1.0 - 2.0 * u.x;
  const float radius_xy = sqrt(max(0.0, 1.0 - z * z));
  const float phi = 2.0 * kPi * u.y;
  const float3 normal = float3(radius_xy * cos(phi), radius_xy * sin(phi), z);
  const float3 toward = light.position.xyz + light.position.w * normal - origin;
  const float distance2 = dot(toward, toward);
  if (!(distance2 > 0.0))
    return NoLight();
  LightSample sample = NoLight();
  sample.distance = sqrt(distance2);
  sample.direction = toward / sample.distance;
  const float cosine = -dot(normal, sample.direction);
  if (!(cosine > 0.0))
    return NoLight();
  sample.radiance = SpectrumFromRgb(light.radiance.xyz);
  sample.pdf = chosen.pdf * distance2 /
      (cosine * 4.0 * kPi * light.position.w * light.position.w);
  return sample;
}

// A fixed partition of direct lighting shared by reservoirs and BSDF hits.
// This is SampleLight's power-table density, NOT a reservoir selection PDF.
// Sphere reservoirs use whole-area points, whereas SampleLight/CrossedLights
// use a cone; convert to that same cone density for complementary weights.
public float ReservoirPartitionPdf(uint index, LightSample sample, float3 origin) {
  const LightRecord chosen = path_constants.lights[index];
  if ((chosen.instance & kAnalyticLight) != 0 && chosen.instance != kEnvironmentLight) {
    const AnalyticLightRecord light =
        path_constants.analytic_lights[chosen.instance & ~kAnalyticLight];
    if (light.shape.x == kSphereLight) {
      const float3 offset = light.position.xyz - origin;
      return chosen.pdf * SphereConePdf(light.position.w * light.position.w / dot(offset, offset));
    }
  }
  return sample.pdf;
}

// The parallel light `index` of the analytic lights: its direction and
// irradiance, as a delta light of density 1.
public LightSample ParallelLight(uint index) {
  const AnalyticLightRecord light = path_constants.analytic_lights[index];
  if (light.shape.x != kParallelLight) {
    return NoLight();
  }
  LightSample sample;
  sample.direction = light.axis_u.xyz;
  sample.distance = kFloatMax;
  sample.radiance = SpectrumFromRgb(light.radiance.xyz);
  sample.pdf = 1.0;
  sample.delta = true;
  return sample;
}

// The probability density, per unit area, with which SampleLight chooses
// a point of the hit's emissive triangle.
public float EmitterPdf(Hit hit, float area) {
  const uint first = path_constants.light_offsets[hit.instance];
  if (first == kNoLights || !(area > 0.0)) {
    return 0.0;
  }
  return path_constants.lights[first + hit.primitive].pdf / area;
}

// The emission of analytic light `index` if a ray from `origin` along unit
// `direction` crosses it before `distance`, as the ray sees it: a sphere's
// near side from outside it, a rect's or disk's emitting side, and, for a
// ray that escapes the scene, a distant light whose cone holds its
// direction. With `weigh`, it is weighed against light sampling's density
// for the direction by the power heuristic, the ray's own density being
// `pdf`.
Spectrum CrossedLight(uint index, float3 origin, float3 direction,
    float distance, bool escaped, bool weigh, float pdf, OpenPbrMedium medium) {
  float travel = distance;
  const AnalyticLightRecord light = path_constants.analytic_lights[index];
  const uint shape = light.shape.x;
  // The density with which light sampling finds this direction.
  float light_pdf = 0.0;
  if (shape == kSphereLight) {
    // The nearer root without cancellation (Haines et al., "Precision
    // Improvements for Ray/Sphere Intersection", Ray Tracing Gems, 2019).
    const float radius = light.position.w;
    const float3 offset = origin - light.position.xyz;
    const float c = dot(offset, offset) - radius * radius;
    const float b = -dot(offset, direction);
    const float3 perpendicular = offset + b * direction;
    const float discriminant =
        radius * radius - dot(perpendicular, perpendicular);
    // Only from outside, towards the sphere.
    if (!(c > 0.0) || !(b > 0.0) || discriminant < 0.0) {
      return SpectrumConstant(0.0);
    }
    const float t = c / (b + sqrt(discriminant));
    if (!(t < distance)) {
      return SpectrumConstant(0.0);
    }
    travel = t;
    light_pdf = SphereConePdf(radius * radius / dot(offset, offset));
  } else if (shape == kRectLight || shape == kDiskLight) {
    const float facing = dot(direction, light.normal.xyz);
    if (!(facing < 0.0)) {
      return SpectrumConstant(0.0);
    }
    const float t = dot(light.position.xyz - origin, light.normal.xyz) / facing;
    if (!(t > 0.0) || !(t < distance)) {
      return SpectrumConstant(0.0);
    }
    // The point's coordinates along the half axes.
    const float3 q = origin + t * direction - light.position.xyz;
    const float3 u = light.axis_u.xyz;
    const float3 v = light.axis_v.xyz;
    const float uu = dot(u, u);
    const float uv = dot(u, v);
    const float vv = dot(v, v);
    const float qu = dot(q, u);
    const float qv = dot(q, v);
    const float determinant = uu * vv - uv * uv;
    const float a = (qu * vv - qv * uv) / determinant;
    const float b = (qv * uu - qu * uv) / determinant;
    if (shape == kRectLight ? !(abs(a) <= 1.0 && abs(b) <= 1.0)
                            : !(a * a + b * b <= 1.0)) {
      return SpectrumConstant(0.0);
    }
    travel = t;
    light_pdf = t * t / (-facing * light.normal.w);
  } else if (shape == kDistantLight && escaped) {
    const float3 toward = light.axis_u.xyz;
    const float one_minus_cos = light.axis_u.w;
    const float cosine = dot(direction, toward);
    // Within the cone, by its sine where the cosine is too coarse.
    if (one_minus_cos <= 1.0) {
      const float3 across = cross(direction, toward);
      if (!(cosine > 0.0) ||
          !(dot(across, across) <= one_minus_cos * (2.0 - one_minus_cos))) {
        return SpectrumConstant(0.0);
      }
    } else if (!(cosine >= 1.0 - one_minus_cos)) {
      return SpectrumConstant(0.0);
    }
    light_pdf = 1.0 / (2.0 * kPi * one_minus_cos);
  } else {
    return SpectrumConstant(0.0);
  }
  const float weight =
      weigh ? PowerHeuristic(pdf, light.radiance.w * light_pdf) : 1.0;
  return SpectrumFromRgb(light.radiance.xyz) * weight *
      OpenPbrTransmittance(medium, travel);
}

// Whether the segment [0, distance] of a ray from `origin`, with per-axis
// inverse direction `inverse`, overlaps the box [low, high].
bool OverlapsBox(float3 low, float3 high, float3 origin, float3 inverse,
    float distance) {
  const float3 t0 = (low - origin) * inverse;
  const float3 t1 = (high - origin) * inverse;
  const float3 near = min(t0, t1);
  const float3 far = max(t0, t1);
  return max(max(near.x, near.y), max(near.z, 0.0)) <=
         min(min(far.x, far.y), min(far.z, distance));
}

// The emission of the analytic lights that a ray from `origin` along unit
// `direction` crosses before `distance`, each as CrossedLight finds it.
// Lights neither block rays nor each other. With a crossing hierarchy, its
// leaves are the sphere, rect and disk lights whose bounds the ray
// overlaps, and only an escaping ray tests the distant lights.
public Spectrum CrossedLights(float3 origin, float3 direction, float distance,
    bool escaped, bool weigh, float pdf, OpenPbrMedium medium) {
  Spectrum sum = SpectrumConstant(0.0);
  if (path_constants.light_nodes == 0) {
    for (uint index = 0; index < path_constants.analytic_count; ++index) {
      sum = sum + CrossedLight(index, origin, direction, distance, escaped,
          weigh, pdf, medium);
    }
    return sum;
  }
  LightNode* nodes = (LightNode*)path_constants.light_nodes;
  if (path_constants.light_node_count != 0) {
    // A zero component's inverse is a large finite value of its sign, so
    // that the slab products stay ordered instead of 0 * inf.
    const float3 inverse = float3(
        1.0 / (abs(direction.x) > 1e-30 ? direction.x : (direction.x < 0.0 ? -1e-30 : 1e-30)),
        1.0 / (abs(direction.y) > 1e-30 ? direction.y : (direction.y < 0.0 ? -1e-30 : 1e-30)),
        1.0 / (abs(direction.z) > 1e-30 ? direction.z : (direction.z < 0.0 ? -1e-30 : 1e-30)));
    uint stack[kLightStackSize];
    uint depth = 0;
    uint node = 0;
    while (true) {
      const LightNode current = nodes[node];
      const uint child0 = asuint(current.low0.w);
      const uint child1 = asuint(current.low1.w);
      const bool enter0 = OverlapsBox(current.low0.xyz, current.high0.xyz,
          origin, inverse, distance);
      const bool enter1 = child1 != kNoLightChild &&
          OverlapsBox(current.low1.xyz, current.high1.xyz, origin, inverse,
              distance);
      uint next = 0xFFFFFFFFu;
      if (enter0) {
        if ((child0 & kLightLeaf) != 0) {
          sum = sum + CrossedLight(child0 & ~kLightLeaf, origin, direction,
              distance, escaped, weigh, pdf, medium);
        } else {
          next = child0;
        }
      }
      if (enter1) {
        if ((child1 & kLightLeaf) != 0) {
          sum = sum + CrossedLight(child1 & ~kLightLeaf, origin, direction,
              distance, escaped, weigh, pdf, medium);
        } else if (next == 0xFFFFFFFFu) {
          next = child1;
        } else {
          stack[depth++] = child1;
        }
      }
      if (next == 0xFFFFFFFFu) {
        if (depth == 0) {
          break;
        }
        next = stack[--depth];
      }
      node = next;
    }
  }
  if (escaped) {
    uint* distant =
        (uint*)(path_constants.light_nodes +
                uint64_t(path_constants.light_node_count) * 64);
    for (uint i = 0; i < path_constants.distant_count; ++i) {
      sum = sum + CrossedLight(distant[i], origin, direction, distance,
          escaped, weigh, pdf, medium);
    }
  }
  return sum;
}

// Correct winding for a mirrored instance before choosing the IOR ratio.
bool Entering(InstanceRecord instance, float3 normal, float3 direction) {
  const float3 c0 = mul(instance.world_from_object, float4(1.0, 0.0, 0.0, 0.0)).xyz;
  const float3 c1 = mul(instance.world_from_object, float4(0.0, 1.0, 0.0, 0.0)).xyz;
  const float3 c2 = mul(instance.world_from_object, float4(0.0, 0.0, 1.0, 0.0)).xyz;
  const float3 outward = dot(c0, cross(c1, c2)) < 0.0 ? -normal : normal;
  return dot(outward, direction) < 0.0;
}

// Evaluates a UsdPreviewSurface material at a hit whose geometry `surface`
// already holds: its inputs, the mapped shading normal, the BSDF, the
// emission and the surface summary. `normal` is the triangle's unit winding
// normal and the edges are its world-space edges from the first corner.
void EvaluatePreview(MaterialRecord material, InstanceRecord instance,
    Hit hit, float3 edge1, float3 edge2, float3 normal, float3 direction,
    inout SurfaceHit surface) {
  surface.base_color = instance.colors != 0
                           ? saturate(HitColor(instance, hit))
                           : material.parameters[0].xyz;
  surface.roughness = material.parameters[0].w;
  surface.metallic = material.parameters[1].w;
  float3 emission = material.parameters[1].xyz;
  float3 tangent_normal = material.geometry_normal.xyz;
  float3 specular = material.parameters[2].xyz;
  // A texture lookup replaces its input's constant, clamped into the
  // input's range.
  if (Textured(material, (1u << kNormalSlot) | (1u << kPreviewBaseColorSlot) |
          (1u << kPreviewRoughnessSlot) | (1u << kPreviewMetallicSlot) |
          (1u << kPreviewEmissionSlot) | (1u << kPreviewSpecularColorSlot))) {
    const float2 st = HitTexcoords(instance, material, hit);
    TextureInputRecord input = MaterialInput(material, kPreviewBaseColorSlot);
    if (input.mode != kConstantInput) {
      surface.base_color = saturate(Lookup(input, st).xyz);
    }
    input = MaterialInput(material, kPreviewRoughnessSlot);
    if (input.mode != kConstantInput) {
      surface.roughness = saturate(Lookup(input, st)[input.channel]);
    }
    input = MaterialInput(material, kPreviewMetallicSlot);
    if (input.mode != kConstantInput) {
      surface.metallic = saturate(Lookup(input, st)[input.channel]);
    }
    emission = PreviewEmission(material, st);
    input = MaterialInput(material, kNormalSlot);
    if (input.mode != kConstantInput) {
      tangent_normal = clamp(Lookup(input, st).xyz, -1.0, 1.0);
    }
    input = MaterialInput(material, kPreviewSpecularColorSlot);
    if (input.mode != kConstantInput) {
      const float3 value = Lookup(input, st).xyz;
      specular = all(isfinite(value)) ? saturate(value) : material.parameters[2].xyz;
    }
  }
  // Preserve the constant-material reference path exactly, including the
  // interpolated normal's rounding, when the input is the identity.
  if (any(tangent_normal != float3(0.0, 0.0, 1.0))) {
    surface.shading_normal = MappedNormal(tangent_normal,
        TangentFrame(instance, MaterialInput(material, kNormalSlot), hit,
            edge1, edge2, surface.shading_normal),
        surface.normal, direction);
  }
  // The solid's outward normal is the winding normal of its object-space
  // triangle, which a mirroring transform reverses in world space.
  bool entering = true;
  const float transmission = material.parameters[3].w;
  if (transmission > 0.0) {
    entering = Entering(instance, normal, direction);
  }
  const PreviewClosure closure = MakePreviewClosure(
      SpectrumFromRgb(surface.base_color),
      surface.roughness, surface.metallic, material.parameters[2].w,
      MaterialFlag(material, kPreviewSpecularWorkflow),
      SpectrumFromRgb(specular), transmission,
      SpectrumFromRgb(material.parameters[3].xyz),
      MaterialFlag(material, kPreviewThinWalled), entering);
  surface.bsdf = MakeBsdfClosure(closure);
  surface.emission = SpectrumFromRgb(emission);
  // Transmitted light is tinted by the transmission colour, not the base
  // colour, so the transmitted share carries that.
  surface.albedo = closure.transmission > 0.0
      ? lerp(surface.base_color, SpectrumToRgb(closure.transmission_color),
            closure.transmission)
      : surface.base_color;
  surface.specular_roughness = surface.roughness;
  surface.specular_share = surface.metallic + 0.04 * (1.0 - surface.metallic);
}

// Evaluates a glTF PBR material at a hit, as EvaluatePreview does a
// UsdPreviewSurface one (docs/design/GLTF_PBR.md sections 6 and 7,
// GLTF_PBR_EXTENSIONS.md section 6).
void EvaluateGltfPbr(MaterialRecord material, InstanceRecord instance,
    Hit hit, float3 edge1, float3 edge2, float3 direction,
    inout SurfaceHit surface) {
  surface.base_color = material.parameters[0].xyz;
  surface.roughness = material.parameters[0].w;
  surface.metallic = material.parameters[1].w;
  float3 emission = material.parameters[1].xyz * material.parameters[2].x;
  float3 tangent_normal = material.geometry_normal.xyz;
  // The extensions' inputs.
  const float dielectric_f0 = material.parameters[2].y;
  float specular = material.parameters[2].z;
  float transmission = material.parameters[2].w;
  float3 specular_color = material.parameters[3].xyz;
  float clearcoat = material.parameters[3].w;
  float3 sheen_color = material.parameters[4].xyz;
  float sheen_roughness = material.parameters[4].w;
  float clearcoat_roughness = material.parameters[5].x;
  // The coat lies about the mesh's shading normal unless it has a map of
  // its own; the base's map does not move it.
  const float3 mesh_normal = surface.shading_normal;
  float3 coat_tangent_normal = float3(0.0, 0.0, 1.0);
  // A texture lookup replaces its input's constant, clamped into the
  // input's range.
  if (Textured(material, (1u << kNormalSlot) | (1u << kGltfBaseColorSlot) |
          (1u << kGltfMetallicSlot) | (1u << kGltfRoughnessSlot) |
          (1u << kGltfEmissiveSlot))) {
    const float2 st = HitTexcoords(instance, material, hit);
    TextureInputRecord input = MaterialInput(material, kGltfBaseColorSlot);
    if (input.mode != kConstantInput) {
      surface.base_color = saturate(Lookup(input, st).xyz);
    }
    input = MaterialInput(material, kGltfRoughnessSlot);
    if (input.mode != kConstantInput) {
      surface.roughness = saturate(Lookup(input, st)[input.channel]);
    }
    input = MaterialInput(material, kGltfMetallicSlot);
    if (input.mode != kConstantInput) {
      surface.metallic = saturate(Lookup(input, st)[input.channel]);
    }
    emission = GltfEmission(material, st);
    input = MaterialInput(material, kNormalSlot);
    if (input.mode != kConstantInput) {
      tangent_normal = clamp(Lookup(input, st).xyz, -1.0, 1.0);
    }
  }
  if (Textured(material, (1u << kGltfSpecularSlot) |
          (1u << kGltfSpecularColorSlot) | (1u << kGltfTransmissionSlot) |
          (1u << kGltfClearcoatSlot) | (1u << kGltfClearcoatRoughnessSlot) |
          (1u << kGltfClearcoatNormalSlot) | (1u << kGltfSheenColorSlot) |
          (1u << kGltfSheenRoughnessSlot))) {
    const float2 st = HitTexcoords(instance, material, hit);
    specular = UnitScalar(material, kGltfSpecularSlot, st, specular);
    transmission =
        UnitScalar(material, kGltfTransmissionSlot, st, transmission);
    clearcoat = UnitScalar(material, kGltfClearcoatSlot, st, clearcoat);
    clearcoat_roughness = UnitScalar(material, kGltfClearcoatRoughnessSlot, st,
        clearcoat_roughness);
    sheen_roughness =
        UnitScalar(material, kGltfSheenRoughnessSlot, st, sheen_roughness);
    TextureInputRecord input = MaterialInput(material, kGltfSpecularColorSlot);
    if (Textured(material, 1u << kGltfSpecularColorSlot) &&
        input.mode != kConstantInput) {
      specular_color = max(Lookup(input, st).xyz, 0.0);
    }
    input = MaterialInput(material, kGltfSheenColorSlot);
    if (Textured(material, 1u << kGltfSheenColorSlot) &&
        input.mode != kConstantInput) {
      sheen_color = saturate(Lookup(input, st).xyz);
    }
    input = MaterialInput(material, kGltfClearcoatNormalSlot);
    if (Textured(material, 1u << kGltfClearcoatNormalSlot) &&
        input.mode != kConstantInput) {
      coat_tangent_normal = clamp(Lookup(input, st).xyz, -1.0, 1.0);
    }
  }
  if (any(tangent_normal != float3(0.0, 0.0, 1.0))) {
    surface.shading_normal = MappedNormal(tangent_normal,
        TangentFrame(instance, MaterialInput(material, kNormalSlot), hit,
            edge1, edge2, surface.shading_normal),
        surface.normal, direction);
  }
  // The closure's outgoing direction in the shading frame. Without a coat
  // only its cosine counts: no lobe is anisotropic or has a normal of its
  // own.
  const float cos_o = dot(surface.shading_normal, -direction);
  float3 wo = float3(sqrt(max(1.0 - cos_o * cos_o, 0.0)), 0.0, cos_o);
  GltfPbrInputs inputs = MakeGltfPbrInputs(
      SpectrumFromRgb(surface.base_color), surface.roughness,
      surface.metallic);
  inputs.dielectric_f0 = dielectric_f0;
  inputs.specular = specular;
  inputs.specular_color = SpectrumFromRgb(specular_color);
  inputs.transmission = transmission;
  inputs.clearcoat = clearcoat;
  inputs.clearcoat_roughness = clearcoat_roughness;
  inputs.sheen_color = SpectrumFromRgb(sheen_color);
  inputs.sheen_roughness = sheen_roughness;
  if (clearcoat > 0.0) {
    // The coat's normal in the frame the integrators evaluate the closure
    // in, which is a function of the shading normal alone.
    float3 coat_normal = mesh_normal;
    if (any(coat_tangent_normal != float3(0.0, 0.0, 1.0))) {
      coat_normal = MappedNormal(coat_tangent_normal,
          TangentFrame(instance,
              MaterialInput(material, kGltfClearcoatNormalSlot), hit, edge1,
              edge2, mesh_normal),
          surface.normal, direction);
    }
    const ShadingFrame basis = MakeShadingFrame(surface.shading_normal);
    wo.xy = basis.ToLocal(-direction).xy;
    inputs.clearcoat_normal = normalize(basis.ToLocal(coat_normal));
  }
  SceneAlbedoTables tables;
  surface.gltf = MakeGltfPbrTerms(inputs, wo, tables);
  surface.bsdf = MakeBsdfClosure(kGltfPbrClosure,
      MakeGltfPbrClosure(surface.gltf, wo));
  surface.emission = SpectrumFromRgb(emission);
  surface.albedo = surface.base_color;
  surface.specular_roughness = surface.roughness;
  // The base's principal lobe: the metal, and the dielectric's reflectance
  // at normal incidence.
  const float3 f0 = SpectrumToRgb(surface.gltf.f0);
  surface.specular_share = surface.metallic +
      max(f0.x, max(f0.y, f0.z)) * (1.0 - surface.metallic);
}

void EvaluateStandardSurface(MaterialRecord material, InstanceRecord instance,
    Hit hit, float3 edge1, float3 edge2, float3 normal, float3 direction,
    inout SurfaceHit surface) {
  const float2 st = HitTexcoords(instance, material, hit);
  const float3 mesh_normal = surface.shading_normal;
  StandardSurfaceInputs inputs = MakeStandardSurfaceInputs();
  inputs.base_color = SpectrumFromRgb(UnitColor(material, kStandardBaseColorSlot, st, material.parameters[0].xyz));
  inputs.base = UnitScalar(material, kStandardBaseSlot, st, material.parameters[0].w);
  inputs.specular_color = SpectrumFromRgb(UnitColor(material, kStandardSpecularColorSlot, st, material.parameters[1].xyz));
  inputs.specular = UnitScalar(material, kStandardSpecularSlot, st, material.parameters[1].w);
  inputs.transmission_color = SpectrumFromRgb(UnitColor(material, kStandardTransmissionColorSlot, st, material.parameters[2].xyz));
  inputs.transmission = UnitScalar(material, kStandardTransmissionSlot, st, material.parameters[2].w);
  inputs.sheen_color = SpectrumFromRgb(UnitColor(material, kStandardSheenColorSlot, st, material.parameters[3].xyz));
  inputs.sheen = UnitScalar(material, kStandardSheenSlot, st, material.parameters[3].w);
  inputs.coat_color = SpectrumFromRgb(UnitColor(material, kStandardCoatColorSlot, st, material.parameters[4].xyz));
  inputs.coat = UnitScalar(material, kStandardCoatSlot, st, material.parameters[4].w);
  inputs.diffuse_roughness = UnitScalar(material, kStandardDiffuseRoughnessSlot, st, material.parameters[6].x);
  inputs.metalness = UnitScalar(material, kStandardMetalnessSlot, st, material.parameters[6].y);
  inputs.specular_roughness = UnitScalar(material, kStandardSpecularRoughnessSlot, st, material.parameters[6].z);
  inputs.specular_ior = material.parameters[6].w;
  inputs.sheen_roughness = UnitScalar(material, kStandardSheenRoughnessSlot, st, material.parameters[7].x);
  inputs.coat_roughness = UnitScalar(material, kStandardCoatRoughnessSlot, st, material.parameters[7].y);
  inputs.coat_ior = material.parameters[7].z;
  inputs.transmission_extra_roughness = material.parameters[7].w;
  inputs.coat_affect_color = material.parameters[8].x;
  inputs.coat_affect_roughness = material.parameters[8].y;
  inputs.thin_walled = MaterialFlag(material, kStandardThinWalled);
  inputs.entering = Entering(instance, normal, direction);
  float3 tangent = material.geometry_normal.xyz;
  const TextureInputRecord map = MaterialInput(material, kNormalSlot);
  if (map.mode != kConstantInput) tangent = clamp(Lookup(map, st).xyz, -1.0, 1.0);
  if (any(tangent != float3(0.0, 0.0, 1.0))) {
    surface.shading_normal = MappedNormal(tangent,
        TangentFrame(instance, map, hit, edge1, edge2, mesh_normal), surface.normal, direction);
  }
  const ShadingFrame basis = MakeShadingFrame(surface.shading_normal);
  const float3 wo = basis.ToLocal(-direction);
  if (inputs.coat > 0.0) {
    float3 coat_normal = mesh_normal;
    const TextureInputRecord coat_map = MaterialInput(material, kStandardCoatNormalSlot);
    if (coat_map.mode != kConstantInput) {
      const float3 coat_tangent = clamp(Lookup(coat_map, st).xyz, -1.0, 1.0);
      if (any(coat_tangent != float3(0.0, 0.0, 1.0))) {
        coat_normal = MappedNormal(coat_tangent,
            TangentFrame(instance, coat_map, hit, edge1, edge2, mesh_normal), surface.normal, direction);
      }
    }
    inputs.coat_normal = normalize(basis.ToLocal(coat_normal));
  }
  SceneAlbedoTables tables;
  surface.standard = MakeStandardSurfaceTerms(inputs, wo, tables);
  surface.bsdf = MakeBsdfClosure(kStandardSurfaceClosure,
      MakeStandardSurfaceClosure(surface.standard, wo));
  surface.emission = SpectrumFromRgb(StandardEmission(material, st, dot(mesh_normal, -direction)));
  surface.base_color = inputs.base * SpectrumToRgb(inputs.base_color);
  surface.metallic = inputs.metalness;
  surface.roughness = inputs.specular_roughness;
  surface.specular_roughness = sqrt(surface.standard.alpha);
  surface.albedo = lerp(SpectrumToRgb(surface.standard.diffuse_color),
      SpectrumToRgb(inputs.transmission_color),
      inputs.transmission * (1.0 - inputs.metalness));
  surface.specular_share = lerp(inputs.specular * material.parameters[8].z,
      1.0, inputs.metalness);
}

public OpenPbrSolid SceneSolid(uint id) {
  const MaterialRecord material =
      path_constants.materials[path_constants.instances[id].material_slot];
  OpenPbrSolid solid;
  solid.id = id;
  solid.ior = material.parameters[5].w;
  solid.medium.color = SpectrumFromRgb(material.parameters[2].xyz);
  solid.medium.depth = material.parameters[7].x;
  return solid;
}

// Instance slots are stable for the frame. Zero means vacuum, otherwise
// encode slot + 1 so the wavefront queue carries just four words.
public OpenPbrMedia SceneMedia(uint4 ids) {
  OpenPbrMedia media;
  media.count = 0;
  if (kPreviewOnly) return media;
  for (uint i = 0; i < kOpenPbrMaxSolids; ++i) {
    if (ids[i] == 0) break;
    media.solids[i] = SceneSolid(ids[i] - 1);
    ++media.count;
  }
  return media;
}

public BsdfClosure OpenPbrClosure(OpenPbrTerms terms, float3 wo, float ambient) {
  const float4 base = terms.layers[0];
  const float4 specular = terms.layers[1];
  const float4 glass = terms.layers[2];
  const float4 fuzz = terms.layers[3];
  const float4 finish = terms.layers[4];
  const float4 shape = terms.layers[5];
  const float4 outer = terms.layers[6];
  const float3 n = float3(0, 0, 1);
  SceneAlbedoTables tables;
  ComposedBuilder builder = ComposedBegin();
  if (fuzz.w > 0.0) {
    ComposedAdd(builder, MakeFuzzLobe(SpectrumFromRgb(fuzz.xyz), outer.x, n), wo, tables);
    ComposedScale(builder, 0, 1, SpectrumConstant(fuzz.w));
  }
  const OpenPbrCoat coat = {finish.w, SpectrumFromRgb(finish.xyz),
      outer.y, outer.z, terms.coat_normal, outer.w};
  const OpenPbrMedium interior = {SpectrumFromRgb(glass.xyz), 0.0};
  OpenPbrAddBase(builder, SpectrumFromRgb(base.xyz), base.w, shape.x,
      SpectrumFromRgb(specular.xyz), specular.w, shape.z, shape.w, n,
      coat, ambient, shape.y, glass.w, interior, wo, tables);
  if (fuzz.w > 0.0) ComposedLayer(builder, 0, 1, builder.closure.count, wo);
  return MakeBsdfClosure(kOpenPbrClosure, ComposedFinalize(builder, wo));
}

void EvaluateOpenPbr(MaterialRecord material, InstanceRecord instance, Hit hit,
    float3 edge1, float3 edge2, float3 normal, float3 direction,
    OpenPbrMedia media, inout SurfaceHit surface) {
  const float3 mesh_normal = surface.shading_normal;
  const float2 st = HitTexcoords(instance, material, hit);
  const TextureInputRecord map = MaterialInput(material, kNormalSlot);
  float3 tangent = material.geometry_normal.xyz;
  if (map.mode != kConstantInput) {
    tangent = clamp(Lookup(map, st).xyz, -1.0, 1.0);
  }
  if (any(tangent != float3(0, 0, 1))) {
    surface.shading_normal = MappedNormal(tangent,
        TangentFrame(instance, map, hit, edge1, edge2, mesh_normal), surface.normal, direction);
  }
  const ShadingFrame basis = MakeShadingFrame(surface.shading_normal);
  OpenPbrTerms terms;
  [unroll] for (int i = 0; i < 7; ++i) terms.layers[i] = material.parameters[i];
  terms.layers[0].w = UnitScalar(material, kStandardBaseSlot, st, terms.layers[0].w);
  terms.layers[0].xyz = UnitColor(material, kStandardBaseColorSlot, st, terms.layers[0].xyz);
  terms.layers[5].x = UnitScalar(material, kStandardDiffuseRoughnessSlot, st, terms.layers[5].x);
  terms.layers[5].y = UnitScalar(material, kStandardMetalnessSlot, st, terms.layers[5].y);
  if (Textured(material, 1u << kStandardSpecularSlot)) {
    const TextureInputRecord weight = MaterialInput(material, kStandardSpecularSlot);
    terms.layers[1].w = max(0.0, Lookup(weight, st)[weight.channel]);
  }
  terms.layers[1].xyz = UnitColor(material, kStandardSpecularColorSlot, st, terms.layers[1].xyz);
  terms.layers[5].z = UnitScalar(material, kStandardSpecularRoughnessSlot, st, terms.layers[5].z);
  terms.layers[2].w = UnitScalar(material, kStandardTransmissionSlot, st, terms.layers[2].w);
  terms.layers[2].xyz = UnitColor(material, kStandardTransmissionColorSlot, st, terms.layers[2].xyz);
  terms.layers[3].w = UnitScalar(material, kStandardSheenSlot, st, terms.layers[3].w);
  terms.layers[3].xyz = UnitColor(material, kStandardSheenColorSlot, st, terms.layers[3].xyz);
  terms.layers[6].x = UnitScalar(material, kStandardSheenRoughnessSlot, st, terms.layers[6].x);
  terms.layers[4].w = UnitScalar(material, kStandardCoatSlot, st, terms.layers[4].w);
  terms.layers[4].xyz = UnitColor(material, kStandardCoatColorSlot, st, terms.layers[4].xyz);
  terms.layers[6].y = UnitScalar(material, kStandardCoatRoughnessSlot, st, terms.layers[6].y);
  terms.layers[6].w = UnitScalar(material, kOpenPbrCoatDarkeningSlot, st, terms.layers[6].w);
  float3 coat_normal = mesh_normal;
  if (terms.layers[4].w > 0.0 && Textured(material, 1u << kStandardCoatNormalSlot)) {
    const TextureInputRecord coat_map = MaterialInput(material, kStandardCoatNormalSlot);
    const float3 coat_tangent = clamp(Lookup(coat_map, st).xyz, -1.0, 1.0);
    if (any(coat_tangent != float3(0, 0, 1))) {
      coat_normal = MappedNormal(coat_tangent,
          TangentFrame(instance, coat_map, hit, edge1, edge2, mesh_normal), surface.normal, direction);
    }
  }
  terms.coat_normal = normalize(basis.ToLocal(coat_normal));
  const float3 transmission_color = terms.layers[2].xyz;
  if (material.parameters[7].x > 0.0) terms.layers[2].xyz = float3(1.0);
  surface.open_pbr = terms;
  surface.entering = Entering(instance, normal, direction);
  float ambient = 1.0;
  if (media.count > 0) ambient = media.solids[media.count - 1].ior;
  const float4 shape = terms.layers[5];
  const float t = terms.layers[2].w * (1.0 - shape.y);
  if (t > 0.0) {
    float target;
    surface.valid_boundary = OpenPbrBoundaryIndices(media, SceneSolid(hit.instance),
        surface.entering, ambient, target);
    surface.open_pbr.layers[5].w = target;
  }
  surface.bsdf = OpenPbrClosure(surface.open_pbr, basis.ToLocal(-direction), ambient);
  surface.emission = SpectrumConstant(0.0);
  surface.base_color = terms.layers[0].xyz * terms.layers[0].w;
  surface.metallic = shape.y;
  surface.roughness = shape.z;
  surface.specular_roughness = shape.z;
  surface.albedo = lerp(surface.base_color, transmission_color, t);
  const float eta = OpenPbrSpecularEta(surface.open_pbr.layers[5].w / ambient,
      terms.layers[1].w);
  surface.specular_share = lerp(FresnelDielectric(1.0, eta), 1.0, shape.y);
}

// Surface hit reconstruction from the instance record and the geometry and
// material it addresses. Interpolating the world-space corners keeps the
// position on the triangle's plane.
public SurfaceHit ReconstructHit(Hit hit, float3 direction, OpenPbrMedia media) {
  const InstanceRecord instance = path_constants.instances[hit.instance];
  const uint3 triangle = instance.triangles[hit.primitive];
  const float3 p0 = mul(instance.world_from_object,
      float4(instance.positions[triangle.x], 1.0)).xyz;
  const float3 p1 = mul(instance.world_from_object,
      float4(instance.positions[triangle.y], 1.0)).xyz;
  const float3 p2 = mul(instance.world_from_object,
      float4(instance.positions[triangle.z], 1.0)).xyz;
  SurfaceHit surface;
  surface.valid_boundary = true;
  surface.entering = false;
  [unroll] for (int i = 0; i < 7; ++i) surface.open_pbr.layers[i] = float4(0.0);
  surface.open_pbr.coat_normal = float3(0, 0, 1);
  surface.position = p0 + hit.barycentrics.x * (p1 - p0) +
                     hit.barycentrics.y * (p2 - p0);
  const float3 normal = normalize(cross(p1 - p0, p2 - p0));
  surface.area = TriangleArea(p0, p1, p2);
  surface.normal = dot(normal, direction) > 0.0 ? -normal : normal;
  surface.shading_normal = MeshNormal(instance, hit, surface.normal, direction);
  const MaterialRecord material =
      path_constants.materials[instance.material_slot];
  SceneAlbedoTables no_tables;
  surface.standard = MakeStandardSurfaceTerms(MakeStandardSurfaceInputs(),
      float3(0.0, 0.0, -1.0), no_tables);
  surface.gltf = MakeGltfPbrTerms(MakeGltfPbrInputs(SpectrumConstant(0.0),
      1.0, 0.0), float3(0.0, 0.0, -1.0), no_tables);
  switch (MaterialModel(material)) {
  case kStandardSurface:
    EvaluateStandardSurface(material, instance, hit, p1 - p0, p2 - p0, normal,
        direction, surface);
    break;
  case kOpenPbrClosure:
    EvaluateOpenPbr(material, instance, hit, p1 - p0, p2 - p0, normal,
        direction, media, surface);
    break;
  case kGltfPbr:
    EvaluateGltfPbr(material, instance, hit, p1 - p0, p2 - p0, direction,
        surface);
    break;
  case kUsdPreviewSurface:
  default:
    EvaluatePreview(material, instance, hit, p1 - p0, p2 - p0, normal,
        direction, surface);
    break;
  }
  return surface;
}

public SurfaceHit ReconstructHit(Hit hit, float3 direction) {
  return ReconstructHit(hit, direction, SceneMedia(uint4(0)));
}

// Moves a ray origin off its surface along the normal, by an amount that
// scales with the position's magnitude (Waechter and Binder, "A Fast and
// Robust Method for Avoiding Self-Intersection", Ray Tracing Gems, 2019).
public float3 OffsetRayOrigin(float3 position, float3 normal) {
  const float kOrigin = 1.0 / 32.0;
  const float kFloatScale = 1.0 / 65536.0;
  const float kIntScale = 256.0;
  float3 result;
  [unroll]
  for (int axis = 0; axis < 3; ++axis) {
    const int offset = int(kIntScale * normal[axis]);
    const float moved = asfloat(
        asint(position[axis]) + (position[axis] < 0.0 ? -offset : offset));
    result[axis] = abs(position[axis]) < kOrigin
                       ? position[axis] + kFloatScale * normal[axis]
                       : moved;
  }
  return result;
}

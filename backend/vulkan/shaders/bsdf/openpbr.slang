// SPDX-License-Identifier: Apache-2.0
// OpenPBR Surface base and coat (docs/design/OPENPBR.md).
module openpbr;

#ifndef LOTUS_OPENPBR
#error OpenPBR requires LOTUS_OPENPBR for the F82 lobe
#endif

import bsdf.albedo;
import bsdf.composed;
import bsdf.lobes;
import bsdf.preview;
import common.spectrum;

// eta is relative to the surrounding medium. Scale normal-incidence
// reflectance, retaining the sign for a denser surrounding medium.
// Limit the resulting contrast to the dielectric table's range.
public float OpenPbrSpecularEta(float eta, float weight) {
  const float limit = (kAlbedoMaxIndex - 1.0) / (kAlbedoMaxIndex + 1.0);
  const float e = clamp(sqrt(max(weight, 0.0)) * ((eta - 1.0) / (eta + 1.0)),
      -limit, limit);
  return (1.0 + e) / (1.0 - e);
}

// A homogeneous, purely absorbing solid. Depth and ray length use
// the same scene units. Depth zero means surface tint only.
public struct OpenPbrMedium {
  public Spectrum color;
  public float depth;
}

public OpenPbrMedium OpenPbrVacuum() {
  OpenPbrMedium medium;
  medium.color = SpectrumConstant(1.0);
  medium.depth = 0.0;
  return medium;
}

// Strictly nested, closed solids. Identity is per solid, not per material.
public struct OpenPbrSolid {
  public uint id;
  public float ior;
  public OpenPbrMedium medium;
}

public static const uint kOpenPbrMaxSolids = 4;

public struct OpenPbrMedia {
  public OpenPbrSolid solids[kOpenPbrMaxSolids];
  public uint count;
}

public OpenPbrMedium OpenPbrCurrentMedium(OpenPbrMedia media) {
  if (media.count == 0) return OpenPbrVacuum();
  return media.solids[media.count - 1].medium;
}

// Resolve absolute indices before sampling. On exit the stored entry
// controls the incident index, even if the surface inputs have changed.
public bool OpenPbrBoundaryIndices(OpenPbrMedia media, OpenPbrSolid solid,
    bool entering, out float incident, out float target) {
  incident = 1.0;
  target = 1.0;
  if (media.count > 0) incident = media.solids[media.count - 1].ior;
  if (entering) {
    for (uint i = 0; i < media.count; ++i) {
      if (media.solids[i].id == solid.id) return false;
    }
    target = solid.ior;
    return target > 0.0 && isfinite(target);
  }
  if (media.count == 0) return false;
  if (media.solids[media.count - 1].id != solid.id) return false;
  if (media.count > 1) target = media.solids[media.count - 2].ior;
  return true;
}

// Commit a validated boundary only after successful sampling. Even at
// capacity a reflection (including TIR) can continue without a push.
public bool OpenPbrCrossBoundary(inout OpenPbrMedia media,
    OpenPbrSolid solid, bool entering, bool transmitted) {
  if (!transmitted) return true;
  if (entering) {
    if (media.count == kOpenPbrMaxSolids) return false;
    media.solids[media.count++] = solid;
  } else {
    if (media.count == 0) return false;
    --media.count;
  }
  return true;
}

public Spectrum OpenPbrTransmittance(OpenPbrMedium medium, float distance) {
  if (medium.depth <= 0.0 || distance <= 0.0) return SpectrumConstant(1.0);
  // Beer-Lambert in reference-colour form. Handle black and white
  // explicitly even if distance / depth underflows or overflows.
  const float3 c = saturate(SpectrumToRgb(medium.color));
  const float ratio = distance / medium.depth;
  float3 result;
  [unroll]
  for (int i = 0; i < 3; ++i) {
    result[i] = c[i] == 0.0 || c[i] == 1.0 ? c[i] : pow(c[i], ratio);
  }
  return SpectrumFromRgb(result);
}

public struct OpenPbrCoat {
  public float weight;
  public Spectrum color;
  public float roughness;
  public float ior;
  public float3 normal;
  public float darkening;
}

// Cosine-weighted Fresnel average from inside the coat. Integrate from
// the less dense side to avoid the critical angle, then use reciprocity.
float OpenPbrInternalReflection(float eta) {
  const float index = max(eta, 1.0 / eta);
  // Eight-point Gauss-Legendre rule on [0, 1].
  const float nodes[4] = {0.01985507, 0.10166676, 0.23723380, 0.40828268};
  const float weights[4] = {0.05061427, 0.11119052, 0.15685332, 0.18134189};
  float average = 0.0;
  [unroll]
  for (int i = 0; i < 4; ++i) {
    const float t = nodes[i];
    average += 2.0 * weights[i] * (t * FresnelDielectric(t, index) +
        (1.0 - t) * FresnelDielectric(1.0 - t, index));
  }
  return eta > 1.0 ? 1.0 - (1.0 - average) / (eta * eta) : average;
}

Spectrum OpenPbrDarkening(OpenPbrCoat coat, float coat_eta, float3 wo,
    float base_eta, float roughness, Spectrum specular, Lobe diffuse,
    float base_weight, float metalness, Spectrum metal_f0) {
  // Estimate the normal-incidence slab albedo before coat absorption.
  const float f0 = FresnelDielectric(1.0, base_eta);
  const Spectrum dielectric = f0 * specular +
      ((1.0 - f0) * base_weight) * PrepareEon(diffuse, 1.0);
  const Spectrum albedo = dielectric * (1.0 - metalness) + metal_f0 * metalness;
  const float r = lerp(1.0, roughness, lerp(f0, 1.0, metalness));
  const float k = lerp(FresnelDielectric(dot(wo, coat.normal), coat_eta),
      OpenPbrInternalReflection(coat_eta), r);
  // Write 1 - Delta as a loss so white stays white even at K = 1.
  const float3 loss = k * (1.0 - saturate(SpectrumToRgb(albedo)));
  return SpectrumFromRgb(1.0 - coat.darkening * loss / max(1.0 - k + loss, 1e-8));
}

// All indices are absolute. Append after any outer fuzz lobe.
public void OpenPbrAddBase<T : IAlbedoTables>(
    inout ComposedBuilder builder, Spectrum base_color, float base_weight,
    float diffuse_roughness, Spectrum specular_color, float specular_weight,
    float specular_roughness, float ior, float3 normal, OpenPbrCoat coat,
    float ambient_ior, float metalness, float transmission,
    OpenPbrMedium interior, float3 wo,
    T tables) {
  const uint top = builder.closure.count;
  float relative_ior = ior / ambient_ior;
  if (coat.weight > 0.0) {
    // Independent lobes see the exterior angle. When the base is at
    // least as dense as the ambient, refraction into a denser coat
    // precludes TIR at a parallel base. Invert only the covered ratio
    // to preserve F0 without introducing a false critical angle.
    const float covered_ior = coat.ior > ior && ior >= ambient_ior
        ? coat.ior / ior : ior / coat.ior;
    relative_ior = lerp(relative_ior, covered_ior, coat.weight);
    if (coat.ior != ambient_ior) {
      ComposedAdd(builder, MakeGgxDielectricLobe(coat.ior / ambient_ior,
          SpectrumConstant(1.0), coat.roughness * coat.roughness,
          kScatterReflect, false, coat.normal, true), wo, tables);
    }
  }
  const uint begin = builder.closure.count;
  const float eta = OpenPbrSpecularEta(relative_ior, specular_weight);
  float alpha = specular_roughness * specular_roughness;
  if (coat.weight > 0.0 && coat.ior != ambient_ior && coat.roughness > 0.0) {
    // Two passes through the coat add two slope variances. Interpolate
    // coverage in perceptual roughness before converting back to GGX alpha.
    const float coat_alpha = coat.roughness * coat.roughness;
    const float variance = min(1.0, alpha * alpha + 2.0 * coat_alpha * coat_alpha);
    const float roughness = lerp(specular_roughness, sqrt(sqrt(variance)), coat.weight);
    alpha = roughness * roughness;
  }
  if (metalness < 1.0 && eta != 1.0) {
    ComposedAdd(builder, MakeGgxDielectricLobe(eta, specular_color,
        alpha, kScatterReflect, false, normal, true), wo, tables);
  }
  const Lobe diffuse = MakeEonLobe(base_color, diffuse_roughness, normal);
  const float diffuse_weight = base_weight * (1.0 - transmission);
  if (metalness < 1.0 && diffuse_weight > 0.0) {
    const uint base = ComposedAdd(builder,
        diffuse, wo, tables);
    ComposedScale(builder, base, base + 1, SpectrumConstant(diffuse_weight));
    if (base > begin) {
      ComposedLayer(builder, begin, base, base + 1, wo);
    }
  }
  // The opaque and translucent slabs share the reflection above.
  // Transmission already includes its Fresnel complement. At depth
  // zero only transmission_color tints the refracted light.
  if (metalness < 1.0 && transmission > 0.0) {
    Spectrum tint = interior.color;
    if (interior.depth > 0.0) tint = SpectrumConstant(1.0);
    const uint glass = ComposedAdd(builder, MakeGgxDielectricLobe(eta,
        tint, alpha, kScatterTransmit, false, normal, false),
        wo, tables);
    ComposedScale(builder, glass, glass + 1, SpectrumConstant(transmission));
  }
  const uint metal = builder.closure.count;
  if (metalness > 0.0) {
    if (specular_weight > 0.0) {
      Lobe lobe = MakeGgxSchlickLobe(base_color * base_weight,
          specular_color, alpha, normal, true);
      lobe.type = kGgxF82Lobe;
      ComposedAdd(builder, lobe, wo, tables);
    }
    ComposedScale(builder, begin, metal, SpectrumConstant(1.0 - metalness));
    ComposedScale(builder, metal, builder.closure.count,
        SpectrumConstant(metalness * specular_weight));
  }
  if (coat.weight > 0.0) {
    // Only the covered fraction sees absorption and interface loss.
    Spectrum through = SpectrumSaturate(SpectrumConstant(1.0) -
        ComposedAlbedo(builder, top, begin, wo));
    if (coat.darkening > 0.0 && coat.ior != ambient_ior) {
      through = through * OpenPbrDarkening(coat, coat.ior / ambient_ior, wo,
          eta, specular_roughness, specular_color, diffuse, diffuse_weight,
          metalness, base_color * (base_weight * specular_weight));
    }
#if LOTUS_COMPOSED_FULL
    // coat_color is the round trip at normal incidence. Attenuation
    // expects the transmittance for one crossing.
    ComposedAttenuate(builder, begin, builder.closure.count,
        SpectrumPow(coat.color, 0.5), coat.normal, coat.ior / ambient_ior,
        1.0 - coat.weight, coat.weight * through);
#else
    // Retain normal-incidence absorption in closures without path lengths.
    ComposedScale(builder, begin, builder.closure.count,
        SpectrumConstant(1.0 - coat.weight) + coat.weight * coat.color * through);
#endif
    ComposedScale(builder, top, begin, SpectrumConstant(coat.weight));
  }
}

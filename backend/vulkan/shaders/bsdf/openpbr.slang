// SPDX-License-Identifier: Apache-2.0
// OpenPBR Surface glossy-diffuse slab (docs/design/OPENPBR.md).
module openpbr;

import bsdf.albedo;
import bsdf.composed;
import bsdf.lobes;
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

public struct OpenPbrCoat {
  public float weight;
  public Spectrum color;
  public float roughness;
  public float ior;
  public float3 normal;
}

// All indices are absolute. Append after any outer fuzz lobe.
public void OpenPbrAddGlossyDiffuse<T : IAlbedoTables>(
    inout ComposedBuilder builder, Spectrum base_color, float base_weight,
    float diffuse_roughness, Spectrum specular_color, float specular_weight,
    float specular_roughness, float ior, float3 normal, OpenPbrCoat coat,
    float ambient_ior, float3 wo,
    T tables) {
  const uint top = builder.closure.count;
  float relative_ior = ior / ambient_ior;
  if (coat.weight > 0.0) {
    relative_ior = lerp(relative_ior, ior / coat.ior, coat.weight);
    if (coat.ior != ambient_ior) {
      ComposedAdd(builder, MakeGgxDielectricLobe(coat.ior / ambient_ior,
          SpectrumConstant(1.0), coat.roughness * coat.roughness,
          kScatterReflect, false, coat.normal, true), wo, tables);
    }
  }
  const uint begin = builder.closure.count;
  const float eta = OpenPbrSpecularEta(relative_ior, specular_weight);
  if (eta != 1.0) {
    float alpha = specular_roughness * specular_roughness;
    if (coat.weight > 0.0 && coat.ior != ambient_ior && coat.roughness > 0.0) {
      // Two passes through the coat add two slope variances. Interpolate
      // coverage in perceptual roughness before converting back to GGX alpha.
      const float coat_alpha = coat.roughness * coat.roughness;
      const float variance = min(1.0, alpha * alpha + 2.0 * coat_alpha * coat_alpha);
      const float roughness = lerp(specular_roughness, sqrt(sqrt(variance)), coat.weight);
      alpha = roughness * roughness;
    }
    ComposedAdd(builder, MakeGgxDielectricLobe(eta, specular_color,
        alpha, kScatterReflect, false, normal, true), wo, tables);
  }
  if (base_weight > 0.0) {
    const uint base = ComposedAdd(builder,
        MakeEonLobe(base_color, diffuse_roughness, normal), wo, tables);
    ComposedScale(builder, base, base + 1, SpectrumConstant(base_weight));
    if (base > begin) {
      ComposedLayer(builder, begin, base, base + 1, wo);
    }
  }
  if (coat.weight > 0.0) {
    // Only the covered fraction sees absorption and interface loss.
    const Spectrum through = SpectrumSaturate(SpectrumConstant(1.0) -
        ComposedAlbedo(builder, top, begin, wo));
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

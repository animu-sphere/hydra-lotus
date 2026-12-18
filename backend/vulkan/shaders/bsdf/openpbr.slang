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

// Append to an existing builder so outer layers can precede the slab.
public void OpenPbrAddGlossyDiffuse<T : IAlbedoTables>(
    inout ComposedBuilder builder, Spectrum base_color, float base_weight,
    float diffuse_roughness, Spectrum specular_color, float specular_weight,
    float specular_roughness, float relative_ior, float3 normal, float3 wo,
    T tables) {
  const uint begin = builder.closure.count;
  const float eta = OpenPbrSpecularEta(relative_ior, specular_weight);
  if (eta != 1.0) {
    ComposedAdd(builder, MakeGgxDielectricLobe(eta, specular_color,
        specular_roughness * specular_roughness, kScatterReflect, false,
        normal, true), wo, tables);
  }
  if (base_weight > 0.0) {
    const uint base = ComposedAdd(builder,
        MakeEonLobe(base_color, diffuse_roughness, normal), wo, tables);
    ComposedScale(builder, base, base + 1, SpectrumConstant(base_weight));
    if (base > begin) {
      ComposedLayer(builder, begin, base, base + 1, wo);
    }
  }
}

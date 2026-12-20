// SPDX-License-Identifier: Apache-2.0
// MaterialX's Standard Surface (docs/design/STANDARD_SURFACE.md section 6):
// the closure ND_standard_surface_surfaceshader 1.0.1's graph reduces to
// with anisotropy, subsurface and thin film at their defaults,
//
//   layer(dielectric_bsdf(R, coat, coat_IOR),
//     mix(layer(dielectric_bsdf(R, specular, specular_IOR),
//               mix(layer(sheen_bsdf, oren_nayar_diffuse),
//                   dielectric_bsdf(T), transmission)),
//         conductor_bsdf(artistic_ior), metalness) * mix(1, coat_color, coat))
//
// built from the composed closure's lobes. The reflecting GGX lobes are
// compensated for multiple scattering and floored at kMinAlpha. The
// reflecting and the transmitting dielectric are one interface, split by the
// layer's rule (section 6.3): the refraction has no Fresnel term of its own
// and takes what the reflection's albedo toward wo leaves. The refraction is
// the one lobe that becomes a delta, below the alpha floor or at index 1.
//
// The builder writes every lobe's weight itself, from terms that hold every
// table value at the outgoing direction, so that a stored reservoir surface
// rebuilds the closure without a table (section 6.7).
module standard_surface;

import bsdf.preview;
import bsdf.lobes;
import bsdf.albedo;
import bsdf.composed;
import common.spectrum;

// The model's inputs at a hit, as the scene pass evaluates them.
public struct StandardSurfaceInputs {
  public float base;
  public Spectrum base_color;
  public float diffuse_roughness;
  public float metalness;
  public float specular;
  public Spectrum specular_color;
  public float specular_roughness;
  // The dielectric's index against air, at least 1.
  public float specular_ior;
  public float transmission;
  public Spectrum transmission_color;
  public float transmission_extra_roughness;
  public bool thin_walled;
  // The outgoing direction lies outside the solid the surface bounds
  // (docs/design/TRANSMISSION.md section 3). Not read for a thin wall.
  public bool entering;
  public float sheen;
  public Spectrum sheen_color;
  public float sheen_roughness;
  public float coat;
  public Spectrum coat_color;
  public float coat_roughness;
  public float coat_ior;
  // The coat's unit normal in the shading frame.
  public float3 coat_normal;
  public float coat_affect_color;
  public float coat_affect_roughness;
};

// The definition's defaults.
public StandardSurfaceInputs MakeStandardSurfaceInputs() {
  StandardSurfaceInputs inputs;
  inputs.base = 1.0;
  inputs.base_color = SpectrumConstant(0.8);
  inputs.diffuse_roughness = 0.0;
  inputs.metalness = 0.0;
  inputs.specular = 1.0;
  inputs.specular_color = SpectrumConstant(1.0);
  inputs.specular_roughness = 0.2;
  inputs.specular_ior = 1.5;
  inputs.transmission = 0.0;
  inputs.transmission_color = SpectrumConstant(1.0);
  inputs.transmission_extra_roughness = 0.0;
  inputs.thin_walled = false;
  inputs.entering = true;
  inputs.sheen = 0.0;
  inputs.sheen_color = SpectrumConstant(1.0);
  inputs.sheen_roughness = 0.3;
  inputs.coat = 0.0;
  inputs.coat_color = SpectrumConstant(1.0);
  inputs.coat_roughness = 0.1;
  inputs.coat_ior = 1.5;
  inputs.coat_normal = float3(0.0, 0.0, 1.0);
  inputs.coat_affect_color = 0.0;
  inputs.coat_affect_roughness = 0.0;
  return inputs;
}

// What a Standard Surface closure is built from: the inputs at the hit
// reduced to what its lobes read, and every table value at its outgoing
// direction. A stored reservoir surface keeps the reflection side's,
// kStandardSurfaceLanes floats; the three terms of the refraction alone are
// not stored.
public struct StandardSurfaceTerms {
  // The diffuse lobe's colour, base * base_color^gamma, and its Oren-Nayar
  // roughness.
  public Spectrum diffuse_color;
  public float diffuse_roughness;
  // The sheen's colour times its weight, normalized where the lobe's albedo
  // exceeds 1, its roughness, and its weight times its albedo toward wo,
  // which is what it takes from the diffuse lobe.
  public Spectrum sheen_color;
  public float sheen_roughness;
  public float sheen_dim;
  // The specular reflection's tint times its weight and compensation, the
  // interface's relative index from wo's side, the reflecting lobes' alpha,
  // and the weight times the compensated albedo toward wo, which is what the
  // reflection takes from the layers below.
  public Spectrum specular_color;
  public float eta;
  public bool thin_walled;
  public float alpha;
  public float specular_dim;
  public float transmission;
  // The metal's complex index, its mix weight, and AlbedoGgx at alpha and
  // wo.z; 0 for wo.z <= 0.
  public Spectrum metal_n;
  public Spectrum metal_k;
  public float metalness;
  public float e1;
  // The coat's weight times its compensation, that times its albedo toward
  // wo, its alpha and index, its normal in the shading frame's upper
  // hemisphere, and the tint it gives everything below it.
  public float coat_scale;
  public float coat_dim;
  public float coat_alpha;
  public float coat_ior;
  public float3 coat_normal;
  public Spectrum coat_tint;
  // The refraction's tint and alpha, unfloored, and a rough thin wall's
  // compensation. Not stored: a stored surface is evaluated on the
  // reflection side.
  public Spectrum transmission_color;
  public float transmission_alpha;
  public float transmission_compensation;
};

// The share of light an interface of relative index eta reflects at
// cos_theta; a thin wall sums the interreflections inside it.
float InterfaceReflectance(float eta, bool thin_walled, float cos_theta) {
  const float r = FresnelDielectric(cos_theta, eta);
  return thin_walled ? 2.0 * r / (1.0 + r) : r;
}

// Gulbrandsen's artist-friendly complex index: reflectance `r` at normal
// incidence and `g` toward the grazing edge, per channel, as MaterialX's
// artistic_ior computes it.
void ArtisticIor(float3 reflectivity, float3 edge, out float3 n, out float3 k) {
  const float3 r = clamp(reflectivity, 0.0, 0.99);
  const float3 root = sqrt(r);
  const float3 n_min = (1.0 - r) / (1.0 + r);
  const float3 n_max = (1.0 + root) / (1.0 - root);
  n = lerp(n_max, n_min, edge);
  const float3 np1 = n + 1.0;
  const float3 nm1 = n - 1.0;
  k = sqrt(max((np1 * np1 * r - nm1 * nm1) / (1.0 - r), 0.0));
}

public StandardSurfaceTerms MakeStandardSurfaceTerms<T : IAlbedoTables>(
    StandardSurfaceInputs inputs, float3 wo, T tables) {
  StandardSurfaceTerms terms;
  const bool above = wo.z > 0.0;
  // The coat's effect on the roughness and the colour below it.
  const float roughen =
      inputs.coat_affect_roughness * inputs.coat * inputs.coat_roughness;
  const float roughness = lerp(inputs.specular_roughness, 1.0, roughen);
  const float transmission_roughness = lerp(
      saturate(inputs.specular_roughness + inputs.transmission_extra_roughness),
      1.0, roughen);
  const bool smooth = roughness * roughness < kMinAlpha;
  terms.alpha = max(roughness * roughness, kMinAlpha);
  terms.transmission_alpha = transmission_roughness * transmission_roughness;
  const float gamma = 1.0 + saturate(inputs.coat) * inputs.coat_affect_color;
  terms.diffuse_color = inputs.base_color;
  if (gamma != 1.0) {
    terms.diffuse_color = SpectrumPow(inputs.base_color, gamma);
  }
  terms.diffuse_color = terms.diffuse_color * inputs.base;
  terms.diffuse_roughness = inputs.diffuse_roughness;

  terms.e1 = above ? AlbedoGgx(tables, wo.z, terms.alpha) : 0.0;

  terms.sheen_roughness = max(inputs.sheen_roughness, kMinSheenRoughness);
  terms.sheen_color = inputs.sheen_color * inputs.sheen;
  terms.sheen_dim = 0.0;
  if (inputs.sheen > 0.0 && above) {
    const float e = AlbedoSheen(tables, wo.z, terms.sheen_roughness);
    if (e > 1.0) {
      terms.sheen_color = terms.sheen_color * (1.0 / e);
    }
    terms.sheen_dim = saturate(inputs.sheen * min(e, 1.0));
  }

  terms.thin_walled = inputs.thin_walled;
  terms.eta = inputs.thin_walled || inputs.entering
      ? inputs.specular_ior : 1.0 / inputs.specular_ior;
  terms.specular_color = SpectrumConstant(0.0);
  terms.specular_dim = 0.0;
  if (inputs.specular > 0.0 && inputs.specular_ior != 1.0 && above) {
    float reflected = 0.0;
    float compensation = 1.0;
    if (smooth) {
      // A smooth interface's albedo is its Fresnel reflectance, computed
      // (docs/design/LAYERED_BSDF.md section 4.1).
      reflected = InterfaceReflectance(terms.eta, terms.thin_walled, wo.z);
    } else {
      reflected = AlbedoDielectric(tables, wo.z, terms.alpha, terms.eta,
          terms.thin_walled);
      if (terms.e1 > 0.0) {
        compensation += InterfaceReflectance(terms.eta, terms.thin_walled,
            1.0) * (1.0 - terms.e1) / terms.e1;
      }
    }
    terms.specular_color =
        inputs.specular_color * (inputs.specular * compensation);
    terms.specular_dim = saturate(inputs.specular * compensation * reflected);
  }
  terms.transmission = inputs.transmission;
  terms.transmission_color = inputs.transmission_color;
  terms.transmission_compensation = 1.0;
  if (inputs.thin_walled && inputs.transmission > 0.0 && above &&
      terms.transmission_alpha >= kMinAlpha) {
    const float e = AlbedoGgx(tables, wo.z, terms.transmission_alpha);
    if (e > 0.0) {
      terms.transmission_compensation = 1.0 / e;
    }
  }

  float3 n;
  float3 k;
  ArtisticIor(SpectrumToRgb(inputs.base_color) * inputs.base,
      saturate(SpectrumToRgb(inputs.specular_color) * inputs.specular), n, k);
  terms.metal_n = SpectrumFromRgb(n);
  terms.metal_k = SpectrumFromRgb(k);
  terms.metalness = inputs.metalness;

  terms.coat_scale = 0.0;
  terms.coat_dim = 0.0;
  terms.coat_alpha =
      max(inputs.coat_roughness * inputs.coat_roughness, kMinAlpha);
  terms.coat_ior = inputs.coat_ior;
  // A coat normal in the shading frame's lower hemisphere is not stored: the
  // coat then lies about the base normal.
  terms.coat_normal = inputs.coat_normal.z > 0.0
      ? inputs.coat_normal : float3(0.0, 0.0, 1.0);
  terms.coat_tint = SpectrumConstant(1.0 - inputs.coat) +
      inputs.coat_color * inputs.coat;
  const float coat_cos = dot(wo, terms.coat_normal);
  if (inputs.coat > 0.0 && inputs.coat_ior != 1.0 && coat_cos > 0.0) {
    const float reflected = AlbedoDielectric(tables, coat_cos,
        terms.coat_alpha, inputs.coat_ior, false);
    const float coat_e1 = AlbedoGgx(tables, coat_cos, terms.coat_alpha);
    float compensation = 1.0;
    if (coat_e1 > 0.0) {
      compensation += FresnelDielectric(1.0, inputs.coat_ior) *
          (1.0 - coat_e1) / coat_e1;
    }
    terms.coat_scale = inputs.coat * compensation;
    terms.coat_dim = saturate(terms.coat_scale * reflected);
  }
  return terms;
}

// The number of floats a stored surface keeps of the terms.
public static const uint kStandardSurfaceLanes = 33;

// The terms as a stored reservoir surface keeps them, and back. The coat's
// normal is stored by its tangent components and a thin wall by a negative
// index.
public void PackStandardSurfaceTerms(StandardSurfaceTerms terms,
    out float lanes[kStandardSurfaceLanes]) {
  const float3 diffuse = SpectrumToRgb(terms.diffuse_color);
  const float3 sheen = SpectrumToRgb(terms.sheen_color);
  const float3 specular = SpectrumToRgb(terms.specular_color);
  const float3 n = SpectrumToRgb(terms.metal_n);
  const float3 k = SpectrumToRgb(terms.metal_k);
  const float3 tint = SpectrumToRgb(terms.coat_tint);
  lanes[0] = diffuse.x;
  lanes[1] = diffuse.y;
  lanes[2] = diffuse.z;
  lanes[3] = terms.diffuse_roughness;
  lanes[4] = sheen.x;
  lanes[5] = sheen.y;
  lanes[6] = sheen.z;
  lanes[7] = terms.sheen_roughness;
  lanes[8] = terms.sheen_dim;
  lanes[9] = specular.x;
  lanes[10] = specular.y;
  lanes[11] = specular.z;
  lanes[12] = terms.thin_walled ? -terms.eta : terms.eta;
  lanes[13] = terms.alpha;
  lanes[14] = terms.specular_dim;
  lanes[15] = terms.transmission;
  lanes[16] = n.x;
  lanes[17] = n.y;
  lanes[18] = n.z;
  lanes[19] = k.x;
  lanes[20] = k.y;
  lanes[21] = k.z;
  lanes[22] = terms.metalness;
  lanes[23] = terms.e1;
  lanes[24] = terms.coat_scale;
  lanes[25] = terms.coat_dim;
  lanes[26] = terms.coat_alpha;
  lanes[27] = terms.coat_ior;
  lanes[28] = terms.coat_normal.x;
  lanes[29] = terms.coat_normal.y;
  lanes[30] = tint.x;
  lanes[31] = tint.y;
  lanes[32] = tint.z;
}

public StandardSurfaceTerms UnpackStandardSurfaceTerms(
    float lanes[kStandardSurfaceLanes]) {
  StandardSurfaceTerms terms;
  terms.diffuse_color = SpectrumFromRgb(float3(lanes[0], lanes[1], lanes[2]));
  terms.diffuse_roughness = lanes[3];
  terms.sheen_color = SpectrumFromRgb(float3(lanes[4], lanes[5], lanes[6]));
  terms.sheen_roughness = lanes[7];
  terms.sheen_dim = lanes[8];
  terms.specular_color =
      SpectrumFromRgb(float3(lanes[9], lanes[10], lanes[11]));
  terms.thin_walled = lanes[12] < 0.0;
  terms.eta = abs(lanes[12]);
  terms.alpha = lanes[13];
  terms.specular_dim = lanes[14];
  terms.transmission = lanes[15];
  terms.metal_n = SpectrumFromRgb(float3(lanes[16], lanes[17], lanes[18]));
  terms.metal_k = SpectrumFromRgb(float3(lanes[19], lanes[20], lanes[21]));
  terms.metalness = lanes[22];
  terms.e1 = lanes[23];
  terms.coat_scale = lanes[24];
  terms.coat_dim = lanes[25];
  terms.coat_alpha = lanes[26];
  terms.coat_ior = lanes[27];
  const float2 tilt = float2(lanes[28], lanes[29]);
  terms.coat_normal = float3(tilt, sqrt(max(1.0 - dot(tilt, tilt), 0.0)));
  terms.coat_tint = SpectrumFromRgb(float3(lanes[30], lanes[31], lanes[32]));
  terms.transmission_color = SpectrumConstant(1.0);
  terms.transmission_alpha = terms.alpha;
  terms.transmission_compensation = 1.0;
  return terms;
}

// A constant estimate under which a lobe of weight `weight` is chosen in
// proportion to `selection` times the largest channel of `scale`.
Spectrum EstimateFor(Spectrum weight, float selection) {
  const float largest = MaxComponent(weight);
  return SpectrumConstant(largest > 0.0 ? selection / largest : 0.0);
}

// In scene passes the six positions are known at compile time. Missing
// lobes keep ComposedEmpty's black Lambert and zero estimate. The probe
// also builds the compact list to check the two representations agree.
void StandardAdd(inout ComposedBuilder builder, bool fixed_slots, uint slot,
    Lobe lobe, Spectrum weight, Spectrum estimate) {
  if (fixed_slots) {
    builder.closure.lobes[slot] = lobe;
    builder.closure.weights[slot] = weight;
    builder.estimates[slot] = estimate;
  } else {
    ComposedAddEstimated(builder, lobe, weight, estimate);
  }
}

// The closure for the outgoing direction the terms were made for.
public ComposedClosure MakeStandardSurfaceClosure(StandardSurfaceTerms terms,
    float3 wo, bool fixed_slots = true) {
  const float3 normal = float3(0.0, 0.0, 1.0);
  const Spectrum white = SpectrumConstant(1.0);
  ComposedBuilder builder = ComposedBegin();
  if (fixed_slots) builder.closure.count = 6;

  if (terms.coat_scale > 0.0) {
    StandardAdd(builder, fixed_slots, 0,
        MakeGgxDielectricLobe(terms.coat_ior, white, terms.coat_alpha,
            kScatterReflect, false, terms.coat_normal, false),
        SpectrumConstant(terms.coat_scale),
        SpectrumConstant(terms.coat_dim / terms.coat_scale));
  }
  // Everything under the coat: what the coat does not reflect, tinted.
  const Spectrum under = terms.coat_tint * (1.0 - terms.coat_dim);

  if (terms.metalness > 0.0) {
    Lobe lobe = MakeGgxConductorLobe(terms.metal_n, terms.metal_k,
        terms.alpha, normal);
    // The conductor's reflectance at normal incidence, the artistic index's
    // reflectivity.
    const float3 n = SpectrumToRgb(terms.metal_n);
    const float3 k = SpectrumToRgb(terms.metal_k);
    const float3 f0 = ((n - 1.0) * (n - 1.0) + k * k) /
        ((n + 1.0) * (n + 1.0) + k * k);
    if (terms.e1 > 0.0) {
      lobe.compensation = white +
          SpectrumFromRgb(f0) * ((1.0 - terms.e1) / terms.e1);
    }
    StandardAdd(builder, fixed_slots, 1, lobe, under * terms.metalness,
        SpectrumFromRgb(f0) * 0.95 + SpectrumConstant(0.05));
  }
  if (terms.metalness < 1.0) {
    const Spectrum dielectric = under * (1.0 - terms.metalness);
    if (MaxComponent(terms.specular_color) > 0.0) {
      // From inside rough glass, even a weak mean reflection can reach
      // one on facets past the critical angle. Select by the peak, as
      // for refraction, to bound the weight of repeated internal bounces.
      // Layer attenuation still uses the directional albedo.
      const float selection = terms.eta < 1.0 && terms.alpha > kMinAlpha &&
              terms.transmission > 0.0
          ? MaxComponent(terms.specular_color) : terms.specular_dim;
      StandardAdd(builder, fixed_slots, 2,
          MakeGgxDielectricLobe(terms.eta, white, terms.alpha, kScatterReflect,
              terms.thin_walled, normal, false),
          dielectric * terms.specular_color,
          EstimateFor(terms.specular_color, selection));
    }
    // What the interface's reflection leaves, by the layer's rule.
    const Spectrum inner = dielectric * (1.0 - terms.specular_dim);

    if (terms.transmission < 1.0) {
      const Spectrum scattered = inner * (1.0 - terms.transmission);
      if (terms.sheen_dim > 0.0) {
        StandardAdd(builder, fixed_slots, 3,
            MakeSheenLobe(white, terms.sheen_roughness, normal),
            scattered * terms.sheen_color,
            EstimateFor(terms.sheen_color, terms.sheen_dim));
      }
      const float sigma2 = terms.diffuse_roughness * terms.diffuse_roughness;
      StandardAdd(builder, fixed_slots, 4,
          MakeOrenNayarLobe(terms.diffuse_color, terms.diffuse_roughness, normal),
          scattered * (1.0 - terms.sheen_dim),
          terms.diffuse_color * (1.0 - 0.5 * sigma2 / (sigma2 + 0.33)));
    }
    if (terms.transmission > 0.0) {
      Lobe lobe;
      if (terms.thin_walled && terms.transmission_alpha >= kMinAlpha) {
        // A rough thin wall: the reflection lobe mirrored through the tangent
        // plane, with a constant Fresnel term, the tint, and compensated.
        lobe = MakeGgxSchlickLobe(terms.transmission_color,
            terms.transmission_color, terms.transmission_alpha, normal, false);
        lobe.transmit = true;
        lobe.compensation = SpectrumConstant(terms.transmission_compensation);
      } else {
        lobe = MakeGgxDielectricLobe(terms.eta, terms.transmission_color,
            terms.transmission_alpha, kScatterRefract, terms.thin_walled, normal,
            false);
      }
      // Chosen by its weight alone, whatever its tint, as a stored surface
      // rebuilds it.
      StandardAdd(builder, fixed_slots, 5, lobe, inner * terms.transmission, white);
    }
  }
  return ComposedFinalize(builder, wo);
}

// The factor on emission that leaves a coated surface at the cosine `mu`
// from its normal (section 6.5): mix(1, coat_color (1 - F0) (1 - (1 - mu)^5),
// coat), MaterialX's generalized_schlick_edf from 1 - F0 to 0.
public Spectrum StandardSurfaceEmissionFactor(float coat, Spectrum coat_color,
    float coat_ior, float mu) {
  return StandardEmissionFromF0(coat, coat_color,
      FresnelDielectric(1.0, coat_ior), mu);
}

// The scene has the host's double-precision F0 in the material record.
public Spectrum StandardEmissionFromF0(float coat, Spectrum coat_color,
    float f0, float mu) {
  if (!(coat > 0.0)) {
    return SpectrumConstant(1.0);
  }
  const float through = (1.0 - f0) *
      (1.0 - pow(saturate(1.0 - mu), 5.0));
  return SpectrumConstant(1.0 - coat) + coat_color * (coat * through);
}

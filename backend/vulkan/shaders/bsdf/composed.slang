// SPDX-License-Identifier: Apache-2.0
// Composed closures (docs/design/LAYERED_BSDF.md section 5): a flat list of
// lobes.slang's lobes, each with an RGB weight and an optional attenuation,
// which the mix, add, multiply and layer operations produce while a shading
// model builds the closure for its outgoing direction `wo`:
//
//   f(wo, wi) = sum_k W_k * A_k(wo, wi) * f_k(wo, wi)
//
// Everything that depends on wo alone (each lobe's albedo, compensation and
// selection probability, and the layers' factors) is computed while the
// closure is built, so a closure is evaluated, given a density and sampled
// only for the wo it was built for, and those functions read no table.
//
// A model builds its closure in a ComposedBuilder, which also holds what
// only the operations need, and ComposedFinalize hands over the closure the
// three functions read (docs/design/GLTF_PBR.md section 6.2).
//
// Directions are in the shading frame of the BSDF API (docs/design/
// BSDF_API.md section 4); each lobe evaluates in the frame about its own
// normal (section 5.3).
module composed;

import bsdf.preview;
import bsdf.lobes;
import bsdf.albedo;
import common.spectrum;

// The largest list an implemented model builds: glTF PBR's and Standard
// Surface's coat, sheen, dielectric reflection, diffuse, transmission and
// metal (docs/design/GLTF_PBR_EXTENSIONS.md section 6.1, STANDARD_SURFACE.md
// section 6.1).
#ifndef LOTUS_MAX_LOBES
#define LOTUS_MAX_LOBES 6
#endif
public static const uint kMaxLobes = LOTUS_MAX_LOBES;
// A layer's attenuation, which the scene passes leave out until a model
// builds it (docs/design/STANDARD_SURFACE.md section 6.6).
#ifndef LOTUS_COMPOSED_FULL
#define LOTUS_COMPOSED_FULL 0
#endif

// A lobe with a positive estimate is chosen at least this often, before
// renormalization (section 5.5).
static const float kSelectionFloor = 0.05;

// The absorption of a layer above a lobe (section 5.4): its transmittance
// T raised to the path length through it, 1 / mu_o + 1 / mu_i, with mu the
// cosines refracted into the layer about its normal. Symmetric in wo and
// wi for fixed builder weights, and at most 1.
public struct Attenuation {
  public bool active;
  // Partial coverage leaves a bare contribution and scales the absorbed
  // contribution by coverage times the interface throughput.
  public float bare;
  public Spectrum covered;
  public Spectrum transmittance;
  public float3 normal;
  // The layer's index relative to its surroundings.
  public float eta;
};

public struct ComposedClosure {
  public uint count;
  public Lobe lobes[kMaxLobes];
  public Spectrum weights[kMaxLobes];
  public Attenuation attenuations[kMaxLobes];
  // Set by ComposedFinalize.
  public float probabilities[kMaxLobes];
};

// A closure under construction, and what the operations need of each lobe
// beside it.
public struct ComposedBuilder {
  public ComposedClosure closure;
  // The lobe's albedo toward wo as a layer above it sees it: the energy it
  // reflects, compensation included, before a dielectric's tint (as
  // MaterialX's dielectric_bsdf leaves its tint out of a layer's
  // throughput). Zero where wo lies below the lobe's normal.
  public Spectrum albedos[kMaxLobes];
  // Its estimated contribution toward wo, tint included, every scatter
  // mode counted: the basis of its selection probability.
  public Spectrum estimates[kMaxLobes];
};

public ComposedClosure ComposedEmpty() {
  ComposedClosure closure;
  closure.count = 0;
  for (uint k = 0; k < kMaxLobes; ++k) {
    closure.lobes[k] = MakeLambertLobe(SpectrumConstant(0.0),
        float3(0.0, 0.0, 1.0));
    closure.weights[k] = SpectrumConstant(0.0);
    closure.probabilities[k] = 0.0;
    closure.attenuations[k].active = false;
    closure.attenuations[k].bare = 0.0;
    closure.attenuations[k].covered = SpectrumConstant(1.0);
    closure.attenuations[k].transmittance = SpectrumConstant(1.0);
    closure.attenuations[k].normal = float3(0.0, 0.0, 1.0);
    closure.attenuations[k].eta = 1.0;
  }
  return closure;
}

public ComposedBuilder ComposedBegin() {
  ComposedBuilder builder;
  builder.closure = ComposedEmpty();
  for (uint k = 0; k < kMaxLobes; ++k) {
    builder.albedos[k] = SpectrumConstant(0.0);
    builder.estimates[k] = SpectrumConstant(0.0);
  }
  return builder;
}

// The path length through an attenuating layer along w.
float PathLength(Attenuation attenuation, float3 w) {
  const float c = abs(dot(w, attenuation.normal));
  const float refracted2 =
      1.0 - (1.0 - c * c) / (attenuation.eta * attenuation.eta);
  return 1.0 / sqrt(max(refracted2, 1.0e-8));
}

public Spectrum AttenuationFactor(Attenuation attenuation, float3 wo,
    float3 wi) {
#if LOTUS_COMPOSED_FULL
  if (!attenuation.active) {
    return SpectrumConstant(1.0);
  }
  return SpectrumConstant(attenuation.bare) + attenuation.covered *
      SpectrumPow(attenuation.transmittance,
          PathLength(attenuation, wo) + PathLength(attenuation, wi));
#else
  return SpectrumConstant(1.0);
#endif
}

// Appends a lobe of weight 1 with its albedo and estimate, and returns its
// position.
uint ComposedPush(inout ComposedBuilder builder, Lobe lobe, Spectrum albedo,
    Spectrum estimate) {
  const uint k = builder.closure.count;
  if (k >= kMaxLobes) {
    return k;
  }
  builder.closure.count = k + 1;
  builder.closure.weights[k] = SpectrumConstant(1.0);
  builder.closure.lobes[k] = lobe;
  builder.albedos[k] = albedo;
  builder.estimates[k] = estimate;
  return k;
}

// Adds a Lambert lobe of weight 1 and returns its position.
public uint ComposedAddLambert(inout ComposedBuilder builder, Lobe lobe,
    float3 wo) {
  const Spectrum albedo = dot(wo, lobe.normal) > 0.0
      ? lobe.color : SpectrumConstant(0.0);
  return ComposedPush(builder, lobe, albedo, albedo);
}

// Adds a GgxSchlick lobe of weight 1 and returns its position. `e1` and
// `share` are AlbedoGgx and AlbedoSchlickShare at the lobe's alpha and wo's
// cosine about its normal, so lobes that share both share one lookup, and a
// closure is rebuilt from stored values without a table.
public uint ComposedAddSchlick(inout ComposedBuilder builder, Lobe added,
    float3 wo, float e1, float share) {
  Lobe lobe = added;
  Spectrum albedo = SpectrumConstant(0.0);
  if (dot(wo, lobe.normal) > 0.0) {
    if (lobe.compensate && e1 > 0.0) {
      lobe.compensation =
          SpectrumConstant(1.0) + lobe.color * ((1.0 - e1) / e1);
    }
    Spectrum grazing = lobe.f90;
#ifdef LOTUS_OPENPBR
    // Untinted Schlick bounds the F82 response for lobe selection.
    if (lobe.type == kGgxF82Lobe) grazing = SpectrumConstant(1.0);
#endif
    albedo = (lobe.color * (e1 - share) + grazing * share) *
        lobe.compensation;
  }
  // A mirrored lobe reflects nothing a layer above it would lose.
  return ComposedPush(builder, lobe,
      lobe.transmit ? SpectrumConstant(0.0) : albedo, albedo);
}

// Adds a Sheen lobe of weight 1 and returns its position. `e` is
// AlbedoSheen at the lobe's roughness and wo's cosine about its normal. A
// layer below a sheen is dimmed by that albedo uncoloured, as MaterialX's
// sheen_bsdf reports its throughput.
// Where the fit's albedo exceeds 1, toward grazing outgoing directions at
// small roughness, the lobe is scaled to reflect exactly what it receives.
public uint ComposedAddSheen(inout ComposedBuilder builder, Lobe added,
    float3 wo, float e) {
  Lobe lobe = added;
  float albedo = 0.0;
  if (dot(wo, lobe.normal) > 0.0) {
    albedo = min(e, 1.0);
    if (e > 1.0) {
      lobe.compensation = SpectrumConstant(1.0 / e);
    }
  }
  return ComposedPush(builder, lobe, SpectrumConstant(albedo),
      lobe.color * albedo);
}

// Adds a lobe whose weight, compensation and albedo toward wo the caller
// has computed, and returns its position: `albedo` is the lobe's as a layer
// above it sees it, before the weight.
public uint ComposedAddWeighted(inout ComposedBuilder builder, Lobe lobe,
    Spectrum weight, Spectrum albedo) {
  const uint k = ComposedPush(builder, lobe, albedo, albedo * lobe.color);
  if (k < kMaxLobes) {
    builder.closure.weights[k] = weight;
  }
  return k;
}

// Adds a lobe whose final weight the caller has computed, layers and
// mixes included, and returns its position: no operation follows it. The
// lobe is chosen in proportion to the largest channel of `weight` times
// `estimate`.
public uint ComposedAddEstimated(inout ComposedBuilder builder, Lobe lobe,
    Spectrum weight, Spectrum estimate) {
  const uint k = ComposedPush(builder, lobe, SpectrumConstant(0.0), estimate);
  if (k < kMaxLobes) {
    builder.closure.weights[k] = weight;
  }
  return k;
}

// Adds a lobe of weight 1 and returns its position. Computes its
// compensation, albedo and estimate for wo from the tables.
public uint ComposedAdd<T : IAlbedoTables>(inout ComposedBuilder builder,
    Lobe added, float3 wo, T tables) {
  Lobe lobe = added;
  const float mu = dot(wo, lobe.normal);
  switch (lobe.type) {
  case kLambertLobe:
    return ComposedAddLambert(builder, lobe, wo);
  case kEonLobe: {
    Spectrum albedo = SpectrumConstant(0.0);
    if (mu > 0.0) albedo = PrepareEon(lobe, mu);
    return ComposedPush(builder, lobe, albedo, albedo);
  }
  case kGgxConductorLobe: {
    // Compensated by its reflectance at normal incidence. Nothing is
    // layered over a conductor by its albedo, which no table holds: the
    // estimate is the lobe's value toward the mirror direction.
    const float3 n = SpectrumToRgb(lobe.color);
    const float3 k = SpectrumToRgb(lobe.f90);
    const float3 f0 = ((n - 1.0) * (n - 1.0) + k * k) /
        ((n + 1.0) * (n + 1.0) + k * k);
    if (mu > 0.0 && lobe.compensate) {
      const float e1 = AlbedoGgx(tables, mu, lobe.alpha);
      if (e1 > 0.0) {
        lobe.compensation =
            SpectrumConstant(1.0) + SpectrumFromRgb(f0) * ((1.0 - e1) / e1);
      }
    }
    const Spectrum estimate = mu > 0.0
        ? SpectrumFromRgb(f0) * 0.95 + SpectrumConstant(0.05)
        : SpectrumConstant(0.0);
    return ComposedPush(builder, lobe, SpectrumConstant(0.0), estimate);
  }
#ifdef LOTUS_OPENPBR
  case kGgxF82Lobe:
#endif
  case kGgxSchlickLobe: {
    float e1 = 0.0;
    float share = 0.0;
    if (mu > 0.0) {
      e1 = AlbedoGgx(tables, mu, lobe.alpha);
      share = AlbedoSchlickShare(tables, mu, lobe.alpha);
    }
    return ComposedAddSchlick(builder, lobe, wo, e1, share);
  }
  case kFuzzLobe: {
    // Fuzz colour tints only reflected light. Attenuation is achromatic.
    const float e = mu > 0.0 ? FuzzAlbedo(mu, lobe.alpha) : 0.0;
    return ComposedPush(builder, lobe, SpectrumConstant(e), lobe.color * e);
  }
  case kSheenLobe:
    return ComposedAddSheen(builder, lobe, wo,
        mu > 0.0 ? AlbedoSheen(tables, mu, lobe.alpha) : 0.0);
  default:
    break;
  }
  Spectrum albedo = SpectrumConstant(0.0);
  Spectrum estimate = SpectrumConstant(0.0);
  if (mu > 0.0) {
    const bool reflects = (lobe.scatter & kScatterReflect) != 0;
    const bool transmits = (lobe.scatter & kScatterTransmit) != 0;
    float reflected = 0.0;
    if (lobe.smooth) {
      reflected = DielectricReflectance(lobe, mu);
    } else {
      reflected = AlbedoDielectric(tables, mu, lobe.alpha, lobe.eta,
          lobe.thin_walled);
      const float e1 = AlbedoGgx(tables, mu, lobe.alpha);
      if (lobe.compensate && e1 > 0.0) {
        const float f0 = DielectricReflectance(lobe, 1.0);
        lobe.compensation = SpectrumConstant(1.0 + f0 * (1.0 - e1) / e1);
      }
    }
    const Spectrum reflected_albedo = lobe.compensation * reflected;
    if (reflects) {
      albedo = reflected_albedo;
      estimate = reflected_albedo;
    }
    if (transmits) {
      estimate = estimate + SpectrumConstant(
          (lobe.scatter & kScatterNoFresnel) != 0
              ? 1.0 : max(1.0 - reflected, 0.0));
    }
    estimate = estimate * lobe.color;
  }
  return ComposedPush(builder, lobe, albedo, estimate);
}

// MaterialX's multiply: scales the weights of lobes [begin, end).
public void ComposedScale(inout ComposedBuilder builder, uint begin, uint end,
    Spectrum scale) {
  for (uint k = begin; k < min(end, builder.closure.count); ++k) {
    builder.closure.weights[k] = builder.closure.weights[k] * scale;
  }
}

// MaterialX's mix, bg * (1 - m) + fg * m, of the background lobes
// [begin, split) and the foreground lobes [split, end). Concatenating two
// ranges is MaterialX's add.
public void ComposedMix(inout ComposedBuilder builder, uint begin, uint split,
    uint end, float mix) {
  ComposedScale(builder, begin, split, SpectrumConstant(1.0 - mix));
  ComposedScale(builder, split, end, SpectrumConstant(mix));
}

// The total albedo toward wo of lobes [begin, end), as a layer above them
// sees it: sum_k W_k * A_k(wo, wo) * E_k(wo).
public Spectrum ComposedAlbedo(ComposedBuilder builder, uint begin, uint end,
    float3 wo) {
  Spectrum albedo = SpectrumConstant(0.0);
  for (uint k = begin; k < min(end, builder.closure.count); ++k) {
    albedo = albedo + builder.closure.weights[k] *
        AttenuationFactor(builder.closure.attenuations[k], wo, wo) *
        builder.albedos[k];
  }
  return albedo;
}

// MaterialX's layer of the top lobes [begin, split) over the base lobes
// [split, end) (section 4.1): every base weight is scaled by
// 1 - E_top(wo).
public void ComposedLayer(inout ComposedBuilder builder, uint begin,
    uint split, uint end, float3 wo) {
  const Spectrum top = ComposedAlbedo(builder, begin, split, wo);
  ComposedScale(builder, split, end,
      SpectrumSaturate(SpectrumConstant(1.0) - top));
}

// The same under a coloured top whose reflectance dims the base by its
// largest channel, as glTF's specular extension defines its Fresnel mix
// (docs/design/GLTF_PBR_EXTENSIONS.md section 6.3). For a grey top it is
// ComposedLayer exactly.
public void ComposedLayerScalar(inout ComposedBuilder builder, uint begin,
    uint split, uint end, float3 wo) {
  const Spectrum top = ComposedAlbedo(builder, begin, split, wo);
  ComposedScale(builder, split, end,
      SpectrumSaturate(SpectrumConstant(1.0 - MaxComponent(top))));
}

// Attaches a layer's absorption (section 5.4) to lobes [begin, end),
// replacing any they had: a lobe has at most one.
public void ComposedAttenuate(inout ComposedBuilder builder, uint begin,
    uint end, Spectrum transmittance, float3 normal, float eta,
    float bare, Spectrum covered) {
  for (uint k = begin; k < min(end, builder.closure.count); ++k) {
    builder.closure.attenuations[k].active = true;
    builder.closure.attenuations[k].bare = bare;
    builder.closure.attenuations[k].covered = covered;
    builder.closure.attenuations[k].transmittance =
        SpectrumSaturate(transmittance);
    builder.closure.attenuations[k].normal = normal;
    builder.closure.attenuations[k].eta = eta;
  }
}

public void ComposedAttenuate(inout ComposedBuilder builder, uint begin,
    uint end, Spectrum transmittance, float3 normal, float eta) {
  ComposedAttenuate(builder, begin, end, transmittance, normal, eta,
      0.0, SpectrumConstant(1.0));
}

// The finished closure, with its selection probabilities (section 5.5):
// proportional to each lobe's estimated contribution toward wo, at least
// the floor for every lobe with a positive estimate, renormalized.
public ComposedClosure ComposedFinalize(ComposedBuilder builder, float3 wo) {
  ComposedClosure closure = builder.closure;
  float total = 0.0;
  for (uint k = 0; k < closure.count; ++k) {
    const float estimate = MaxComponent(closure.weights[k] *
        AttenuationFactor(closure.attenuations[k], wo, wo) *
        builder.estimates[k]);
    closure.probabilities[k] = estimate > 0.0 ? estimate : 0.0;
    total += closure.probabilities[k];
  }
  if (!(total > 0.0)) {
    return closure;
  }
  float floored = 0.0;
  for (uint k = 0; k < closure.count; ++k) {
    if (closure.probabilities[k] > 0.0) {
      closure.probabilities[k] =
          max(closure.probabilities[k] / total, kSelectionFloor);
      floored += closure.probabilities[k];
    }
  }
  for (uint k = 0; k < closure.count; ++k) {
    closure.probabilities[k] /= floored;
  }
  return closure;
}

// f(wo, wi) * |cos(theta_i)| of the non-delta lobes, each about its normal.
public Spectrum ComposedEvaluate(ComposedClosure closure, float3 wo,
    float3 wi) {
  Spectrum value = SpectrumConstant(0.0);
  for (uint k = 0; k < closure.count; ++k) {
    const Lobe lobe = closure.lobes[k];
    if (LobeIsDelta(lobe) || !LobeScattersToward(lobe, wi)) {
      continue;
    }
    const LobeFrame frame = MakeLobeFrame(lobe.normal);
    value = value + closure.weights[k] *
        AttenuationFactor(closure.attenuations[k], wo, wi) *
        LobeValue(lobe, ToLobe(frame, wo), ToLobe(frame, wi));
  }
  return value;
}

// The density with which ComposedSample returns wi as a non-delta sample:
// sum_k p_k * pdf_k(wo, wi).
public float ComposedPdf(ComposedClosure closure, float3 wo, float3 wi) {
  float pdf = 0.0;
  for (uint k = 0; k < closure.count; ++k) {
    const Lobe lobe = closure.lobes[k];
    if (LobeIsDelta(lobe) || !(closure.probabilities[k] > 0.0) ||
        !LobeScattersToward(lobe, wi)) {
      continue;
    }
    const LobeFrame frame = MakeLobeFrame(lobe.normal);
    pdf += closure.probabilities[k] *
        LobePdf(lobe, ToLobe(frame, wo), ToLobe(frame, wi));
  }
  return pdf;
}

// One choice among the lobes with u.z, then the chosen lobe's direction
// from u.xy and u.z rescaled (section 5.5). A non-delta sample's weight is
// the mixture ratio; a delta sample's is the chosen lobe's delta weight
// times its weight and attenuation, over its selection probability.
public bool ComposedSample(ComposedClosure closure, float3 wo, float3 u,
    out BsdfSampleResult sample) {
  sample.wi = float3(0.0, 0.0, 1.0);
  sample.weight = SpectrumConstant(0.0);
  sample.pdf = 0.0;
  sample.delta = false;
  sample.transmitted = false;
  // Rounding can leave u.z above the last cumulative probability; the last
  // candidate takes it.
  uint chosen = kMaxLobes;
  float start = 0.0;
  float end = 0.0;
  for (uint k = 0; k < closure.count; ++k) {
    const float p = closure.probabilities[k];
    if (!(p > 0.0)) {
      continue;
    }
    chosen = k;
    start = end;
    end += p;
    if (u.z < end) {
      break;
    }
  }
  if (chosen == kMaxLobes) {
    return false;
  }
  const float probability = closure.probabilities[chosen];
  u.z = clamp((u.z - start) / probability, 0.0, 0x1.fffffep-1);
  const Lobe lobe = closure.lobes[chosen];
  const LobeFrame frame = MakeLobeFrame(lobe.normal);
  LobeSampleResult local;
  if (!LobeSample(lobe, ToLobe(frame, wo), u, local)) {
    return false;
  }
  sample.wi = FromLobe(frame, local.wi);
  // A tilted lobe's reflection can land below the shading normal: no lobe
  // has a value there, so the sample fails.
  if (!LobeScattersToward(lobe, sample.wi)) {
    return false;
  }
  sample.transmitted = sample.wi.z < 0.0;
  if (local.delta) {
    sample.delta = true;
    sample.weight = closure.weights[chosen] *
        AttenuationFactor(closure.attenuations[chosen], wo, sample.wi) *
        local.delta_weight / probability;
    return IsFinite(sample.weight);
  }
  sample.pdf = ComposedPdf(closure, wo, sample.wi);
  if (!(sample.pdf > 0.0)) {
    return false;
  }
  sample.weight = ComposedEvaluate(closure, wo, sample.wi) / sample.pdf;
  return IsFinite(sample.weight);
}

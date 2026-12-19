// SPDX-License-Identifier: Apache-2.0
// The primitive lobes composed closures are built from (docs/design/
// LAYERED_BSDF.md section 5.1, GLTF_PBR_EXTENSIONS.md section 6,
// STANDARD_SURFACE.md section 6.2): Lambert and Oren-Nayar, GGX with
// Schlick's Fresnel, reflected or mirrored through the tangent plane, GGX
// with a conductor's, a GGX dielectric interface that reflects, transmits
// or both, with or without its Fresnel term, Conty-Kulla sheen and LTC fuzz.
// Each lobe has
// its own unit normal in the shading frame and evaluates in the frame about
// it (section 5.3); the functions here take directions already in that
// frame, z along the lobe's normal. Values are f * |cos(theta_i)| about the
// lobe's normal, in radiance mode, and exclude the lobe's delta components.
//
// The single-scattering functions reuse bsdf.slang's microfacet helpers. A
// lobe's multiple-scattering compensation is a factor its composed closure
// computes for its outgoing direction (section 4.2) and stores in the lobe.
module lobes;

import bsdf.preview;
import sampling.sampling;
import common.spectrum;

public static const uint kLambertLobe = 0;
public static const uint kGgxSchlickLobe = 1;
public static const uint kGgxDielectricLobe = 2;
public static const uint kSheenLobe = 3;
public static const uint kGgxConductorLobe = 4;
public static const uint kFuzzLobe = 5;
public static const uint kEonLobe = 6;
public static const uint kGgxF82Lobe = 7;

// The sheen's roughness floor, as MaterialX's sheen_bsdf clamps it.
public static const float kMinSheenRoughness = 0.005;

// A dielectric's scatter mode, MaterialX's `R`, `T` and `RT`.
public static const uint kScatterReflect = 1;
public static const uint kScatterTransmit = 2;
public static const uint kScatterBoth = 3;
// `T` without the Fresnel term: everything a microfacet does not reflect
// totally is refracted, and a layer above supplies the interface's split
// (docs/design/STANDARD_SURFACE.md section 6.3).
public static const uint kScatterNoFresnel = 4;
public static const uint kScatterRefract = kScatterTransmit | kScatterNoFresnel;

public struct Lobe {
  public uint type;
  // Unit, in the shading frame.
  public float3 normal;
  // Lambert's albedo, GgxSchlick's f0, GgxConductor's index n, Sheen's
  // colour, or GgxDielectric's tint, which scales what it reflects and
  // transmits.
  public Spectrum color;
  // GgxSchlick's f90, GgxF82's edge tint, GgxConductor's extinction k.
  public Spectrum f90;
  // GGX alpha, at least kMinAlpha; Sheen's roughness, at least
  // kMinSheenRoughness; Lambert's Oren-Nayar roughness, 0 for Lambert.
  public float alpha;
  // GgxDielectric's relative index eta_t / eta_i from the outgoing
  // direction's side, or a thin wall's index against its surroundings.
  public float eta;
  public uint scatter;
  public bool thin_walled;
  // GgxSchlick scatters into the lower hemisphere: its reflection mirrored
  // through the tangent plane, a thin surface's transmission without a
  // Fresnel term of its own (GLTF_PBR_EXTENSIONS.md section 6.2).
  public bool transmit;
  // GgxDielectric's alpha is below the floor or its index is 1: it reflects
  // and transmits along Dirac deltas.
  public bool smooth;
  // GGX reflection is compensated for multiple scattering.
  public bool compensate;
  // The compensation factor for the closure's outgoing direction, 1 when
  // the lobe is not compensated. Set by the composed closure. For Sheen it
  // is the normalization 1 / E where the lobe's albedo E exceeds 1.
  public Spectrum compensation;
};

Lobe MakeLobe(uint type, float3 normal) {
  Lobe lobe;
  lobe.type = type;
  lobe.normal = normal;
  lobe.color = SpectrumConstant(1.0);
  lobe.f90 = SpectrumConstant(1.0);
  lobe.alpha = 1.0;
  lobe.eta = 1.0;
  lobe.scatter = kScatterReflect;
  lobe.thin_walled = false;
  lobe.transmit = false;
  lobe.smooth = false;
  lobe.compensate = false;
  lobe.compensation = SpectrumConstant(1.0);
  return lobe;
}

// MaterialX's oren_nayar_diffuse_bsdf at roughness 0.
public Lobe MakeLambertLobe(Spectrum color, float3 normal) {
  Lobe lobe = MakeLobe(kLambertLobe, normal);
  lobe.color = color;
  lobe.alpha = 0.0;
  return lobe;
}

// MaterialX's oren_nayar_diffuse_bsdf without energy compensation: Oren and
// Nayar's qualitative model. At roughness 0 it is the Lambert lobe.
public Lobe MakeOrenNayarLobe(Spectrum color, float roughness, float3 normal) {
  Lobe lobe = MakeLobe(kLambertLobe, normal);
  lobe.color = color;
  lobe.alpha = roughness;
  return lobe;
}

// OpenPBR energy-preserving Oren-Nayar (docs/design/OPENPBR.md).
public Lobe MakeEonLobe(Spectrum color, float roughness, float3 normal) {
  Lobe lobe = MakeOrenNayarLobe(color, saturate(roughness), normal);
  if (lobe.alpha > 0.0) lobe.type = kEonLobe;
  return lobe;
}

static const float kFujiiC1 = 0.5 - 2.0 / (3.0 * kPi);
static const float kFujiiC2 = 2.0 / 3.0 - 28.0 / (15.0 * kPi);

// Directional single-scatter deficit divided by B = roughness * A.
// Rationalize (1 - sin^3) / mu to keep the grazing limit finite.
float EonDeficit(float cosine) {
  const float mu = saturate(cosine);
  const float s = sqrt(1.0 - mu * mu);
  const float ratio = mu * (1.0 + s * s / (1.0 + s));
  const float g = s * (acos(mu) - s * mu + (2.0 / 3.0) * (ratio - 1.0));
  return max(0.0, kFujiiC1 - g / kPi);
}

// Cache the outgoing part of the multiple-scatter term and return
// the full directional albedo. Cancel B before dividing by mean loss.
public Spectrum PrepareEon(inout Lobe lobe, float mu) {
  const float b = lobe.alpha / (1.0 + kFujiiC1 * lobe.alpha);
  const float loss = b * (kFujiiC1 - kFujiiC2);
  const float3 rho = SpectrumToRgb(lobe.color);
  const float3 ms = rho * rho * (1.0 - loss) / (1.0 - rho * loss);
  const float d = EonDeficit(mu);
  lobe.compensation = SpectrumFromRgb(ms * (d / (kFujiiC1 - kFujiiC2)));
  return SpectrumFromRgb(rho + (ms - rho) * (b * d));
}

// MaterialX's conductor_bsdf: GGX reflection with the unpolarized Fresnel
// term of a conductor of complex index n + i k, per channel.
public Lobe MakeGgxConductorLobe(Spectrum n, Spectrum k, float alpha,
    float3 normal) {
  Lobe lobe = MakeLobe(kGgxConductorLobe, normal);
  lobe.color = n;
  lobe.f90 = k;
  lobe.alpha = max(alpha, kMinAlpha);
  return lobe;
}

// MaterialX's generalized_schlick_bsdf in R mode with exponent 5. Its alpha
// is clamped at the floor rather than made a delta, as the preview
// closure's lobes are.
public Lobe MakeGgxSchlickLobe(Spectrum f0, Spectrum f90, float alpha,
    float3 normal, bool compensate) {
  Lobe lobe = MakeLobe(kGgxSchlickLobe, normal);
  lobe.color = f0;
  lobe.f90 = f90;
  lobe.alpha = max(alpha, kMinAlpha);
  lobe.compensate = compensate;
  return lobe;
}

// MaterialX's sheen_bsdf in its conty_kulla mode (Estevez and Kulla,
// "Production Friendly Microfacet Sheen BRDF", 2017), without Fresnel or
// shadowing, over MaterialX's smoothed denominator.
public Lobe MakeSheenLobe(Spectrum color, float roughness, float3 normal) {
  Lobe lobe = MakeLobe(kSheenLobe, normal);
  lobe.color = color;
  lobe.alpha = max(roughness, kMinSheenRoughness);
  return lobe;
}

// OpenPBR fuzz, a linearly transformed cosine (Zeltner et al.).
// Fit coefficients from MaterialX 1.39.5, mx_microfacet_sheen.glsl.
// The lobe uses the view projection directly in the local tangent plane.
public Lobe MakeFuzzLobe(Spectrum color, float roughness, float3 normal) {
  Lobe lobe = MakeLobe(kFuzzLobe, normal);
  lobe.color = color;
  lobe.alpha = clamp(roughness, 0.01, 1.0);
  return lobe;
}

public float FuzzAlbedo(float mu, float r) {
  const float width = r * (0.0206607 + 1.58491 * r) /
      (0.0379424 + r * (1.32227 + r));
  const float center = r * (-0.193854 + r * (-1.14885 + r *
      (1.7932 - 0.95943 * r * r))) / (0.046391 + r);
  const float offset = r * (0.000654023 + r * (-0.0207818 + 0.119681 * r)) /
      (1.26264 + r * (r - 1.92021));
  const float z = (saturate(mu) - center) / width;
  return saturate(offset + exp(-0.5 * z * z) / (width * sqrt(2.0 * kPi)));
}

// Inverse LTC transform of (v, z) is (a * v + b * z, z). At normal
// incidence the offset vanishes and no choice of tangent is needed.
float3 FuzzTransform(float3 wo, float r) {
  const float mu = saturate(wo.z);
  const float a = r * (2.58126 * mu + 0.813703 * r) /
      (1.0 + mu * (0.310327 * mu + 2.60994 * r));
  const float b = sqrt(1.0 - mu) * (r - 1.0) * r * r * r /
      (0.0000254053 + mu * (1.71228 - 1.71506 * r) + 1.34174 * r * r);
  const float2 shift = wo.xy * (b * rsqrt(max(dot(wo.xy, wo.xy), 1e-20)));
  return float3(shift, a);
}

float FuzzPdf(float3 wo, float3 wi, float r) {
  if (!(wi.z > 0.0)) return 0.0;
  const float3 t = FuzzTransform(wo, r);
  const float3 v = float3(t.z * wi.xy + wi.z * t.xy, wi.z);
  const float scale = t.z / dot(v, v);
  return (wi.z / kPi) * scale * scale;
}

// MaterialX's dielectric_bsdf. `compensate` applies to its reflection only
// (section 4.2).
public Lobe MakeGgxDielectricLobe(float eta, Spectrum tint, float alpha,
    uint scatter, bool thin_walled, float3 normal, bool compensate) {
  Lobe lobe = MakeLobe(kGgxDielectricLobe, normal);
  lobe.color = tint;
  lobe.alpha = max(alpha, kMinAlpha);
  lobe.eta = eta;
  lobe.scatter = scatter;
  lobe.thin_walled = thin_walled;
  lobe.smooth = alpha < kMinAlpha || eta == 1.0;
  lobe.compensate = compensate;
  return lobe;
}

public bool LobeIsDelta(Lobe lobe) {
  return lobe.type == kGgxDielectricLobe && lobe.smooth;
}

// Whether the lobe scatters into the shading frame's hemisphere of wi: a
// reflecting lobe into the upper one only, whatever its own normal, so that
// a tilted coat sends nothing through the surface.
public bool LobeScattersToward(Lobe lobe, float3 wi) {
  if (lobe.type == kGgxDielectricLobe) {
    return wi.z > 0.0 ? (lobe.scatter & kScatterReflect) != 0
                      : (lobe.scatter & kScatterTransmit) != 0;
  }
  return lobe.transmit ? wi.z < 0.0 : wi.z > 0.0;
}

// The lobe's frame and a direction in it.
public struct LobeFrame {
  public float3 tangent;
  public float3 bitangent;
  public float3 normal;
};

// --- Frames ------------------------------------------------------------------

// An orthonormal basis about a unit normal (Duff et al., "Building an
// Orthonormal Basis, Revisited", 2017). For the shading normal (0, 0, 1)
// it is the identity, exactly.
public LobeFrame MakeLobeFrame(float3 normal) {
  LobeFrame frame;
  const float sign = normal.z >= 0.0 ? 1.0 : -1.0;
  const float a = -1.0 / (sign + normal.z);
  const float b = normal.x * normal.y * a;
  frame.tangent = float3(1.0 + sign * normal.x * normal.x * a, sign * b,
      -sign * normal.x);
  frame.bitangent = float3(b, sign + normal.y * normal.y * a, -normal.y);
  frame.normal = normal;
  return frame;
}

public float3 ToLobe(LobeFrame frame, float3 w) {
  return float3(dot(w, frame.tangent), dot(w, frame.bitangent),
      dot(w, frame.normal));
}

public float3 FromLobe(LobeFrame frame, float3 w) {
  return w.x * frame.tangent + w.y * frame.bitangent + w.z * frame.normal;
}

// --- Shared terms --------------------------------------------------------------

// Schlick's Fresnel with exponent 5 and colour f90.
Spectrum SchlickFresnel(Spectrum f0, Spectrum f90, float cos_theta) {
  const float weight = pow(saturate(1.0 - cos_theta), 5.0);
  return f0 * (1.0 - weight) + f90 * weight;
}

#ifdef LOTUS_OPENPBR
// OpenPBR F82-tint. The normalized correction peaks at mu = 1/7.
Spectrum F82Fresnel(Spectrum f0, Spectrum tint, float mu) {
  const Spectrum white = SpectrumConstant(1.0);
  const Spectrum edge = SchlickFresnel(f0, white, 1.0 / 7.0);
  const float x = saturate(1.0 - mu) * (7.0 / 6.0);
  const float x3 = x * x * x;
  // Very dark tints can drive the polynomial below zero near the edge.
  return SpectrumSaturate(SchlickFresnel(f0, white, mu) -
      (white - tint) * edge * (7.0 * mu * x3 * x3));
}
#endif

// The unpolarized reflectance of a conductor of index n + i k at cos_theta
// (Pharr et al., Physically Based Rendering, 4th edition, section 9.3).
public float3 ConductorFresnel(float cos_theta, float3 n, float3 k) {
  const float c = saturate(cos_theta);
  const float cos2 = c * c;
  const float sin2 = 1.0 - cos2;
  const float3 n2 = n * n;
  const float3 k2 = k * k;
  const float3 t0 = n2 - k2 - sin2;
  const float3 a2b2 = sqrt(t0 * t0 + 4.0 * n2 * k2);
  const float3 t1 = a2b2 + cos2;
  const float3 a = sqrt(max(0.5 * (a2b2 + t0), 0.0));
  const float3 t2 = 2.0 * c * a;
  const float3 rs = (t1 - t2) / (t1 + t2);
  const float3 t3 = cos2 * a2b2 + sin2 * sin2;
  const float3 t4 = t2 * sin2;
  const float3 rp = rs * (t3 - t4) / (t3 + t4);
  return 0.5 * (rp + rs);
}

// Oren and Nayar's qualitative factor on Lambert's value:
// A + B max(s, 0) / max(cos_i, cos_o), s = wi . wo - cos_i cos_o.
float OrenNayarFactor(float sigma, float3 wo, float3 wi) {
  const float sigma2 = sigma * sigma;
  const float a = 1.0 - 0.5 * sigma2 / (sigma2 + 0.33);
  const float b = 0.45 * sigma2 / (sigma2 + 0.09);
  const float s = dot(wi, wo) - wi.z * wo.z;
  return a + (s > 0.0 ? b * s / max(wi.z, wo.z) : 0.0);
}

// The share of light the dielectric reflects about a microfacet at
// cos_theta from the outgoing direction. A thin wall sums the
// interreflections inside it, 2R / (1 + R).
public float DielectricReflectance(Lobe lobe, float cos_theta) {
  const float r = FresnelDielectric(cos_theta, lobe.eta);
  return lobe.thin_walled ? 2.0 * r / (1.0 + r) : r;
}

// The share it transmits there: the rest, or everything when the lobe has
// no Fresnel term of its own.
float DielectricTransmittance(Lobe lobe, float cos_theta) {
  return (lobe.scatter & kScatterNoFresnel) != 0
      ? 1.0 : 1.0 - DielectricReflectance(lobe, cos_theta);
}

// GGX reflection's D * G2 / (4 cos(theta_o)), the f * cos(theta_i) of a
// Fresnel of 1, with the height-correlated Smith term.
float GgxReflection(float3 wo, float3 wi, float3 h, float alpha) {
  const float g2 = 1.0 / (1.0 + GgxLambda(wo, alpha) + GgxLambda(wi, alpha));
  return GgxD(h, alpha) * g2 / (4.0 * wo.z);
}

// The density of visible-normal sampling followed by reflection.
float GgxReflectionPdf(float3 wo, float3 h, float alpha) {
  const float g1 = 1.0 / (1.0 + GgxLambda(wo, alpha));
  return GgxD(h, alpha) * g1 / (4.0 * wo.z);
}

// A solid interface's refraction toward wi.z < 0 about the generalized half
// vector (Walter et al., 2007): the visible-normal density with its
// Jacobian, and f * |cos(theta_i)| in radiance mode without the Fresnel
// share. Zero where no microfacet that faces wo refracts into wi.
struct Refraction {
  float value;
  float pdf;
  float cos_oh;
};

Refraction GgxRefraction(float3 wo, float3 wi, float alpha, float eta) {
  Refraction result;
  result.value = 0.0;
  result.pdf = 0.0;
  result.cos_oh = 0.0;
  float3 h = normalize(wo + eta * wi);
  if (h.z < 0.0) {
    h = -h;
  }
  const float cos_oh = dot(wo, h);
  const float cos_ih = dot(wi, h);
  if (!(cos_oh > 0.0) || !(cos_ih < 0.0)) {
    return result;
  }
  const float denominator = cos_ih + cos_oh / eta;
  const float jacobian = -cos_ih / (denominator * denominator);
  const float d = GgxD(h, alpha);
  const float lambda_o = GgxLambda(wo, alpha);
  const float g1 = 1.0 / (1.0 + lambda_o);
  const float g2 = 1.0 / (1.0 + lambda_o + GgxLambda(wi, alpha));
  result.pdf = (g1 * cos_oh * d / wo.z) * jacobian;
  result.value = (g2 * cos_oh * d / wo.z) * jacobian / (eta * eta);
  result.cos_oh = cos_oh;
  return result;
}

// --- Evaluation ----------------------------------------------------------------

// The sheen's f * cos(theta_i): D / (4 (cos_i + cos_o - cos_i cos_o)) with
// D = (2 + 1/r) sin(theta_h)^(1/r) / (2 pi).
Spectrum SheenValue(Lobe lobe, float3 wo, float3 wi) {
  if (!(wi.z > 0.0)) {
    return SpectrumConstant(0.0);
  }
  const float3 h = normalize(wo + wi);
  const float inverse = 1.0 / lobe.alpha;
  const float sin2 = max(1.0 - h.z * h.z, 0.0);
  const float d = (2.0 + inverse) * pow(sin2, 0.5 * inverse) / (2.0 * kPi);
  return lobe.color * lobe.compensation *
      (d * wi.z / (4.0 * (wi.z + wo.z - wi.z * wo.z)));
}

Spectrum DielectricValue(Lobe lobe, float3 wo, float3 wi) {
  if (lobe.smooth) {
    return SpectrumConstant(0.0);
  }
  if (wi.z > 0.0) {
    if ((lobe.scatter & kScatterReflect) == 0) {
      return SpectrumConstant(0.0);
    }
    const float3 h = normalize(wo + wi);
    return lobe.color * lobe.compensation *
        (DielectricReflectance(lobe, dot(wo, h)) *
         GgxReflection(wo, wi, h, lobe.alpha));
  }
  if (!(wi.z < 0.0) || (lobe.scatter & kScatterTransmit) == 0) {
    return SpectrumConstant(0.0);
  }
  if (lobe.thin_walled) {
    // The reflection mirrored through the tangent plane.
    const float3 mirrored = float3(wi.xy, -wi.z);
    const float3 h = normalize(wo + mirrored);
    return lobe.color * (DielectricTransmittance(lobe, dot(wo, h)) *
        GgxReflection(wo, mirrored, h, lobe.alpha));
  }
  const Refraction refraction = GgxRefraction(wo, wi, lobe.alpha, lobe.eta);
  if (!(refraction.value > 0.0)) {
    return SpectrumConstant(0.0);
  }
  return lobe.color * (DielectricTransmittance(lobe, refraction.cos_oh) *
      refraction.value);
}

// f * |cos(theta_i)| of the lobe's non-delta components, in its frame.
public Spectrum LobeValue(Lobe lobe, float3 wo, float3 wi) {
  if (!(wo.z > 0.0)) {
    return SpectrumConstant(0.0);
  }
  switch (lobe.type) {
  case kLambertLobe:
    if (!(wi.z > 0.0)) {
      return SpectrumConstant(0.0);
    }
    if (lobe.alpha > 0.0) {
      return lobe.color *
          (wi.z / kPi * OrenNayarFactor(lobe.alpha, wo, wi));
    }
    return lobe.color * (wi.z / kPi);
  case kEonLobe: {
    if (!(wi.z > 0.0)) return SpectrumConstant(0.0);
    const float s = dot(wo.xy, wi.xy);
    const float st = s > 0.0 ? s / max(wo.z, wi.z) : s;
    const float a = 1.0 / (1.0 + kFujiiC1 * lobe.alpha);
    return (lobe.color * (1.0 + lobe.alpha * st) +
        lobe.compensation * (lobe.alpha * EonDeficit(wi.z))) * (a * wi.z / kPi);
  }
  case kGgxConductorLobe: {
    if (!(wi.z > 0.0)) {
      return SpectrumConstant(0.0);
    }
    const float3 h = normalize(wo + wi);
    return SpectrumFromRgb(ConductorFresnel(dot(wo, h),
               SpectrumToRgb(lobe.color), SpectrumToRgb(lobe.f90))) *
        lobe.compensation * GgxReflection(wo, wi, h, lobe.alpha);
  }
#ifdef LOTUS_OPENPBR
  case kGgxF82Lobe:
#endif
  case kGgxSchlickLobe: {
    const float3 wr = lobe.transmit ? float3(wi.xy, -wi.z) : wi;
    if (!(wr.z > 0.0)) {
      return SpectrumConstant(0.0);
    }
    const float3 h = normalize(wo + wr);
#ifdef LOTUS_OPENPBR
    if (lobe.type == kGgxF82Lobe) {
      return F82Fresnel(lobe.color, lobe.f90, dot(wo, h)) *
          lobe.compensation * GgxReflection(wo, wr, h, lobe.alpha);
    }
#endif
    return SchlickFresnel(lobe.color, lobe.f90, dot(wo, h)) *
        lobe.compensation * GgxReflection(wo, wr, h, lobe.alpha);
  }
  case kFuzzLobe:
    return lobe.color * (FuzzAlbedo(wo.z, lobe.alpha) * FuzzPdf(wo, wi, lobe.alpha));
  case kSheenLobe:
    return SheenValue(lobe, wo, wi);
  default:
    return DielectricValue(lobe, wo, wi);
  }
}

float DielectricPdf(Lobe lobe, float3 wo, float3 wi) {
  if (lobe.smooth) {
    return 0.0;
  }
  const bool both = lobe.scatter == kScatterBoth;
  if (wi.z > 0.0) {
    if ((lobe.scatter & kScatterReflect) == 0) {
      return 0.0;
    }
    const float3 h = normalize(wo + wi);
    const float choice = both ? DielectricReflectance(lobe, dot(wo, h)) : 1.0;
    return choice * GgxReflectionPdf(wo, h, lobe.alpha);
  }
  if (!(wi.z < 0.0) || (lobe.scatter & kScatterTransmit) == 0) {
    return 0.0;
  }
  if (lobe.thin_walled) {
    const float3 mirrored = float3(wi.xy, -wi.z);
    const float3 h = normalize(wo + mirrored);
    const float choice =
        both ? 1.0 - DielectricReflectance(lobe, dot(wo, h)) : 1.0;
    return choice * GgxReflectionPdf(wo, h, lobe.alpha);
  }
  const Refraction refraction = GgxRefraction(wo, wi, lobe.alpha, lobe.eta);
  if (!(refraction.pdf > 0.0)) {
    return 0.0;
  }
  const float choice =
      both ? 1.0 - DielectricReflectance(lobe, refraction.cos_oh) : 1.0;
  return choice * refraction.pdf;
}

// The solid-angle density with which LobeSample returns wi as a non-delta
// direction, in the lobe's frame.
public float LobePdf(Lobe lobe, float3 wo, float3 wi) {
  if (!(wo.z > 0.0)) {
    return 0.0;
  }
  switch (lobe.type) {
  case kLambertLobe:
  case kEonLobe:
    return wi.z > 0.0 ? wi.z / kPi : 0.0;
  case kGgxConductorLobe:
    return wi.z > 0.0 ? GgxReflectionPdf(wo, normalize(wo + wi), lobe.alpha)
                      : 0.0;
#ifdef LOTUS_OPENPBR
  case kGgxF82Lobe:
#endif
  case kGgxSchlickLobe: {
    const float3 wr = lobe.transmit ? float3(wi.xy, -wi.z) : wi;
    return wr.z > 0.0 ? GgxReflectionPdf(wo, normalize(wo + wr), lobe.alpha)
                      : 0.0;
  }
  case kFuzzLobe:
    return FuzzPdf(wo, wi, lobe.alpha);
  case kSheenLobe:
    return wi.z > 0.0 ? 1.0 / (2.0 * kPi) : 0.0;
  default:
    return DielectricPdf(lobe, wo, wi);
  }
}

// --- Sampling ------------------------------------------------------------------

public struct LobeSampleResult {
  // In the lobe's frame.
  public float3 wi;
  public bool delta;
  // A delta direction's weight: its share of the lobe's delta albedo over
  // the probability of choosing it.
  public Spectrum delta_weight;
};

// A smooth dielectric: the mirror direction or the refracted one, chosen
// with u.z by the reflectance in RT mode.
bool SampleSmoothDielectric(Lobe lobe, float3 wo, float u,
    inout LobeSampleResult sample) {
  sample.delta = true;
  const float reflectance = DielectricReflectance(lobe, wo.z);
  bool reflect = lobe.scatter == kScatterReflect;
  if (lobe.scatter == kScatterBoth) {
    reflect = u < reflectance;
  }
  if (reflect) {
    sample.wi = float3(-wo.xy, wo.z);
    sample.delta_weight = lobe.color *
        (lobe.scatter == kScatterBoth ? 1.0 : reflectance);
    return reflectance > 0.0;
  }
  const float share = lobe.scatter == kScatterBoth ||
      (lobe.scatter & kScatterNoFresnel) != 0 ? 1.0 : 1.0 - reflectance;
  if (lobe.thin_walled) {
    sample.wi = -wo;
    sample.delta_weight = lobe.color * share;
    return share > 0.0;
  }
  const float sin2_t = (1.0 - wo.z * wo.z) / (lobe.eta * lobe.eta);
  if (sin2_t >= 1.0) {
    return false;
  }
  sample.wi = -wo / lobe.eta +
      float3(0.0, 0.0, wo.z / lobe.eta - sqrt(1.0 - sin2_t));
  // Radiance scales by 1 / eta^2 across the interface.
  sample.delta_weight = lobe.color * (share / (lobe.eta * lobe.eta));
  return share > 0.0;
}

bool SampleDielectric(Lobe lobe, float3 wo, float3 u,
    inout LobeSampleResult sample) {
  if (lobe.smooth) {
    return SampleSmoothDielectric(lobe, wo, u.z, sample);
  }
  const float3 h = SampleGgxVisibleNormal(wo, lobe.alpha, u.xy);
  const float cos_oh = dot(wo, h);
  if (!(cos_oh > 0.0)) {
    return false;
  }
  // Keep reflection independent of the refraction calculation. In
  // particular glTF's clearcoat only needs the reflected direction.
  if (lobe.scatter == kScatterReflect ||
      (lobe.scatter == kScatterBoth && u.z < DielectricReflectance(lobe, cos_oh))) {
    sample.wi = 2.0 * cos_oh * h - wo;
    return sample.wi.z > 0.0;
  }
  if (lobe.thin_walled) {
    const float3 reflected = 2.0 * cos_oh * h - wo;
    sample.wi = float3(reflected.xy, -reflected.z);
    return reflected.z > 0.0;
  }
  // Refraction about h; total internal reflection produces no direction.
  const float sin2_t = (1.0 - cos_oh * cos_oh) / (lobe.eta * lobe.eta);
  if (sin2_t >= 1.0) {
    return false;
  }
  sample.wi = -wo / lobe.eta + (cos_oh / lobe.eta - sqrt(1.0 - sin2_t)) * h;
  return sample.wi.z < 0.0;
}

// Draws a direction in the lobe's frame from u.xy, and from u.z where the
// lobe chooses between reflection and transmission. Returns false when no
// direction results.
public bool LobeSample(Lobe lobe, float3 wo, float3 u,
    out LobeSampleResult sample) {
  sample.wi = float3(0.0, 0.0, 1.0);
  sample.delta = false;
  sample.delta_weight = SpectrumConstant(0.0);
  if (!(wo.z > 0.0)) {
    return false;
  }
  switch (lobe.type) {
  case kLambertLobe:
  case kEonLobe:
    sample.wi = SampleCosineHemisphere(u.xy);
    return sample.wi.z > 0.0;
  case kGgxConductorLobe: {
    const float3 h = SampleGgxVisibleNormal(wo, lobe.alpha, u.xy);
    sample.wi = 2.0 * dot(wo, h) * h - wo;
    return sample.wi.z > 0.0;
  }
#ifdef LOTUS_OPENPBR
  case kGgxF82Lobe:
#endif
  case kGgxSchlickLobe: {
    const float3 h = SampleGgxVisibleNormal(wo, lobe.alpha, u.xy);
    sample.wi = 2.0 * dot(wo, h) * h - wo;
    if (!(sample.wi.z > 0.0)) {
      return false;
    }
    if (lobe.transmit) {
      sample.wi.z = -sample.wi.z;
    }
    return true;
  }
  case kFuzzLobe: {
    const float3 v = SampleCosineHemisphere(u.xy);
    const float3 t = FuzzTransform(wo, lobe.alpha);
    sample.wi = normalize(float3(v.xy - v.z * t.xy, t.z * v.z));
    return sample.wi.z > 0.0;
  }
  case kSheenLobe: {
    // Uniform over the hemisphere: the lobe peaks toward grazing
    // directions, where a cosine-weighted sampler is thinnest.
    const float sin_theta = sqrt(max(1.0 - u.x * u.x, 0.0));
    const float phi = 2.0 * kPi * u.y;
    sample.wi = float3(sin_theta * cos(phi), sin_theta * sin(phi), u.x);
    return sample.wi.z > 0.0;
  }
  default:
    return SampleDielectric(lobe, wo, u, sample);
  }
}

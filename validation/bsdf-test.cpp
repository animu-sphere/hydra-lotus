// SPDX-License-Identifier: Apache-2.0
// lotus-bsdf-test: the BSDF API's consistency tests (docs/design/BSDF_API.md
// section 7). bsdf-probe.slang exports BsdfEvaluate, BsdfPdf and BsdfSample
// from the real bsdf.slang, compiled to C++ by `slangc -target cpp`; this
// runs them on the CPU over section 7.2's grid of closures and outgoing
// directions and checks section 7.3's assertions:
//
//   1. pointwise consistency of the sampled density, support and, where the
//      closure documents it, the mixture-ratio weight;
//   2. the estimator: the mean weight in each bin of the sphere equals
//      BsdfEvaluate's integral over it;
//   3. the PDF's normalization against the non-delta success rate;
//   4. a chi-squared test of the sampled directions against BsdfPdf;
//   5. delta components' directions, Fresnel split and weights;
//   6. rough transmission's value and density against Walter et al.'s
//      formulas, written independently here.
//
// Every sequence is seeded per configuration, so the run is deterministic
// and its thresholds were fixed once.

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <string>
#include <thread>
#include <vector>

#include "bsdf-tables.hpp"

extern "C" {
void LotusProbeEvaluate(float* material, float* wo, float* wi, float* result);
std::int32_t LotusProbeSample(float* material, float* wo, float* u, float* result);
void LotusProbeGltfEvaluate(float* material, float* tables, float* wo,
    float* wi, std::int32_t stored, float* result);
std::int32_t LotusProbeGltfLobes(float* material, float* tables, float* wo);
std::int32_t LotusProbeGltfSample(float* material, float* tables, float* wo,
    float* u, float* result);
void LotusProbeStandardEvaluate(float* material, float* tables, float* wo,
    float* wi, std::int32_t stored, float* result);
std::int32_t LotusProbeStandardSample(float* material, float* tables,
    float* wo, float* u, float* result);
void LotusProbeStandardEmission(float coat, float* coat_color, float coat_ior,
    float mu, float* result);
}

namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr float kMinAlpha = 1.0e-3f;  // bsdf.slang's alpha floor

// Samples per configuration.
constexpr int kSamples = 50000;
// The sphere's bins: polar axis y, normal to the plane of incidence, so
// that every lobe peak lies on the equator y = 0 rather than at a pole.
// psi runs around y from +x; z = sqrt(1 - y^2) sin(psi), so the reflection
// and transmission hemispheres are psi in [0, pi) and [-pi, 0), and both
// boundaries are bin edges.
constexpr int kBandsY = 16;
constexpr int kBandsPsi = 32;
constexpr int kBins = kBandsY * kBandsPsi;
// Assertions 2 to 4 resolve lobes from this roughness up (section 7.3).
constexpr float kStatisticsRoughness = 0.1f;

struct Vec3 {
  double x = 0.0, y = 0.0, z = 0.0;
};
Vec3 operator+(Vec3 a, Vec3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
Vec3 operator-(Vec3 a, Vec3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
Vec3 operator*(double s, Vec3 a) { return {s * a.x, s * a.y, s * a.z}; }
double Dot(Vec3 a, Vec3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
Vec3 Normalize(Vec3 a) { return (1.0 / std::sqrt(Dot(a, a))) * a; }

// A closure's inputs and an outgoing direction: one point of section 7.2's
// grid.
struct Config {
  float roughness = 0.0f;
  float metallic = 0.0f;
  float transmission = 0.0f;
  float ior = 1.5f;
  float cos_o = 1.0f;
  bool specular_workflow = false;
  bool thin = false;
  bool entering = true;

  // Derived as bsdf.slang derives them.
  double share = 0.0;  // the transmitted share
  double alpha = 0.0;
  double eta = 1.0;    // eta_wi / eta_wo for transmission
  bool smooth = false; // the interface is a delta
  std::array<float, 16> material{};
  std::array<float, 3> wo{};

  std::string Name() const {
    char text[192];
    std::snprintf(text, sizeof(text),
        "roughness %.2f %s metallic %.1f transmission %.1f %s ior %.2f %s "
        "cos_o %.2f",
        roughness, specular_workflow ? "specular-workflow" : "metallic-workflow",
        metallic, transmission, thin ? "thin" : "solid", ior,
        entering ? "entering" : "leaving", cos_o);
    return text;
  }
};

constexpr std::array<float, 3> kBaseColor{0.8f, 0.5f, 0.2f};
constexpr std::array<float, 3> kSpecular{0.5f, 0.3f, 0.1f};
constexpr std::array<float, 3> kTransmissionColor{0.9f, 0.7f, 0.4f};

Config MakeConfig(float roughness, bool specular_workflow, float metallic,
    float transmission, float ior, bool thin, bool entering, float cos_o) {
  Config c;
  c.roughness = roughness;
  c.specular_workflow = specular_workflow;
  c.metallic = metallic;
  c.transmission = transmission;
  c.ior = ior;
  c.thin = thin;
  c.entering = entering;
  c.cos_o = cos_o;
  const double effective_metallic = specular_workflow ? 0.0 : metallic;
  c.share = (1.0 - effective_metallic) * transmission;
  c.alpha = std::max(roughness * roughness, kMinAlpha);
  c.eta = thin || entering ? ior : 1.0 / ior;
  c.smooth = roughness * roughness < kMinAlpha || ior == 1.0f;
  c.material = {kBaseColor[0], kBaseColor[1], kBaseColor[2], roughness,
      metallic, ior, specular_workflow ? 1.0f : 0.0f, kSpecular[0],
      kSpecular[1], kSpecular[2], transmission, kTransmissionColor[0],
      kTransmissionColor[1], kTransmissionColor[2], thin ? 1.0f : 0.0f,
      entering ? 1.0f : 0.0f};
  const float sin_o = std::sqrt(std::max(0.0f, 1.0f - cos_o * cos_o));
  c.wo = {sin_o, 0.0f, cos_o};
  return c;
}

// Section 7.2's grid, without points that differ only in an input the
// closure ignores: metallic in the specular workflow, the solid's side
// without transmission, the index without an interface or Fresnel term, and
// a metal's transmission.
std::vector<Config> Grid() {
  const float roughnesses[] = {0.0f, 0.02f, 0.1f, 0.3f, 0.6f, 1.0f};
  const float metallics[] = {0.0f, 0.5f, 1.0f};
  const float transmissions[] = {0.5f, 1.0f};
  const float iors[] = {1.0f, 1.33f, 1.5f, 2.4f};
  const float cosines[] = {1.0f, 0.7f, 0.3f, 0.05f};
  std::vector<Config> grid;
  for (float roughness : roughnesses) {
    for (float cos_o : cosines) {
      const auto interfaces = [&](bool specular_workflow, float metallic) {
        for (float transmission : transmissions) {
          for (float ior : iors) {
            grid.push_back(MakeConfig(roughness, specular_workflow, metallic,
                transmission, ior, false, true, cos_o));
            grid.push_back(MakeConfig(roughness, specular_workflow, metallic,
                transmission, ior, false, false, cos_o));
            grid.push_back(MakeConfig(roughness, specular_workflow, metallic,
                transmission, ior, true, true, cos_o));
          }
        }
      };
      for (float metallic : metallics) {
        for (float ior : iors) {
          grid.push_back(MakeConfig(roughness, false, metallic, 0.0f, ior,
              false, true, cos_o));
        }
        if (metallic < 1.0f) {
          interfaces(false, metallic);
        }
      }
      grid.push_back(MakeConfig(roughness, true, 0.0f, 0.0f, 1.5f, false, true,
          cos_o));
      interfaces(true, 0.0f);
    }
  }
  return grid;
}

// The probe's results in double.
struct Evaluation {
  std::array<double, 3> value{};
  double pdf = 0.0;
};

Evaluation Evaluate(const Config& c, Vec3 wi) {
  std::array<float, 16> material = c.material;
  std::array<float, 3> wo = c.wo;
  std::array<float, 3> direction{float(wi.x), float(wi.y), float(wi.z)};
  std::array<float, 4> result{};
  LotusProbeEvaluate(material.data(), wo.data(), direction.data(), result.data());
  return {{result[0], result[1], result[2]}, result[3]};
}

struct Sample {
  bool success = false;
  Vec3 wi;
  std::array<double, 3> weight{};
  double pdf = 0.0;
  bool delta = false;
  bool transmitted = false;
  // The sampled direction exactly as the probe returned it.
  std::array<float, 3> wi_float{};
};

Sample Draw(const Config& c, std::array<float, 3> u) {
  std::array<float, 16> material = c.material;
  std::array<float, 3> wo = c.wo;
  std::array<float, 9> result{};
  Sample s;
  s.success = LotusProbeSample(material.data(), wo.data(), u.data(), result.data()) != 0;
  s.wi_float = {result[0], result[1], result[2]};
  s.wi = {result[0], result[1], result[2]};
  s.weight = {result[3], result[4], result[5]};
  s.pdf = result[6];
  s.delta = result[7] != 0.0f;
  s.transmitted = result[8] != 0.0f;
  return s;
}

// SplitMix64: uniform floats in [0, 1).
struct Random {
  std::uint64_t state;
  explicit Random(std::uint64_t seed) : state(seed) {}
  std::uint64_t Next() {
    std::uint64_t z = (state += 0x9E3779B97F4A7C15ull);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
  }
  float Uniform() { return float(Next() >> 40) * 0x1.0p-24f; }
};

int BinOf(Vec3 w) {
  const double y = std::clamp(w.y, -1.0, 1.0);
  const double psi = std::atan2(w.z, w.x);
  const int iy = std::min(int((y + 1.0) * 0.5 * kBandsY), kBandsY - 1);
  const int ip = std::min(int((psi + kPi) / (2.0 * kPi) * kBandsPsi), kBandsPsi - 1);
  return iy * kBandsPsi + std::max(ip, 0);
}

Vec3 Direction(double y, double psi) {
  const double s = std::sqrt(std::max(0.0, 1.0 - y * y));
  return {s * std::cos(psi), y, s * std::sin(psi)};
}

// --- Independent reference formulas (assertions 5 and 6) -------------------

double FresnelExact(double cos_i, double eta) {
  cos_i = std::clamp(cos_i, 0.0, 1.0);
  const double sin2_t = (1.0 - cos_i * cos_i) / (eta * eta);
  if (sin2_t >= 1.0) return 1.0;
  const double cos_t = std::sqrt(1.0 - sin2_t);
  const double rs = (cos_i - eta * cos_t) / (cos_i + eta * cos_t);
  const double rp = (eta * cos_i - cos_t) / (eta * cos_i + cos_t);
  return 0.5 * (rs * rs + rp * rp);
}

double WallReflectance(const Config& c, double cos_i) {
  const double r = FresnelExact(cos_i, c.eta);
  return c.thin ? 2.0 * r / (1.0 + r) : r;
}

double GgxDistribution(Vec3 m, double alpha) {
  if (m.z <= 0.0) return 0.0;
  const double cos2 = m.z * m.z;
  const double tan2 = (1.0 - cos2) / cos2;
  const double a2 = alpha * alpha;
  const double t = a2 + tan2;
  return a2 / (kPi * cos2 * cos2 * t * t);
}

double SmithLambda(Vec3 w, double alpha) {
  const double cos2 = w.z * w.z;
  const double tan2 = std::max(0.0, 1.0 - cos2) / cos2;
  return 0.5 * (std::sqrt(1.0 + alpha * alpha * tan2) - 1.0);
}

// Rough transmission toward wi.z < 0: f * |cos(theta_i)| in radiance mode and
// the density of visible-normal sampling. A solid's BTDF is Walter et al.'s
// equation 21 with eta_o = eta_wo = 1 and eta_i = eta_wi = eta, which is the
// radiance BTDF; the Jacobian is their equation 17 for the sampled side. A
// thin wall's is the reflection mirrored through the tangent plane.
Evaluation ReferenceTransmission(const Config& c, Vec3 wo, Vec3 wi) {
  Evaluation e;
  const double alpha = c.alpha;
  const double lambda_o = SmithLambda(wo, alpha);
  if (c.thin) {
    const Vec3 r{wi.x, wi.y, -wi.z};
    const Vec3 h = Normalize(wo + r);
    const double share = c.share * (1.0 - WallReflectance(c, Dot(wo, h)));
    const double d = GgxDistribution(h, alpha);
    const double g2 = 1.0 / (1.0 + lambda_o + SmithLambda(r, alpha));
    const double g1 = 1.0 / (1.0 + lambda_o);
    const double f = share * d * g2 / (4.0 * wo.z * r.z);
    for (int k = 0; k < 3; ++k) e.value[k] = kTransmissionColor[k] * f * r.z;
    e.pdf = share * (g1 * Dot(wo, h) * d / wo.z) / (4.0 * Dot(wo, h));
    return e;
  }
  const double eta_i = c.eta;  // wi's side
  const double eta_o = 1.0;    // wo's side
  Vec3 h = Normalize(eta_i * wi + eta_o * wo);
  if (h.z < 0.0) h = -1.0 * h;
  const double ih = Dot(wi, h);
  const double oh = Dot(wo, h);
  if (!(oh > 0.0) || !(ih < 0.0)) return e;
  const double d = GgxDistribution(h, alpha);
  const double g2 = 1.0 / (1.0 + lambda_o + SmithLambda(wi, alpha));
  const double g1 = 1.0 / (1.0 + lambda_o);
  const double fresnel = WallReflectance(c, oh);
  const double denominator = eta_i * ih + eta_o * oh;
  const double btdf = std::abs(ih) * std::abs(oh) / (std::abs(wi.z) * wo.z) *
      eta_o * eta_o * (1.0 - fresnel) * g2 * d / (denominator * denominator);
  const double f = c.share * btdf;
  for (int k = 0; k < 3; ++k) e.value[k] = kTransmissionColor[k] * f * std::abs(wi.z);
  const double visible = g1 * oh * d / wo.z;
  const double jacobian = eta_i * eta_i * std::abs(ih) / (denominator * denominator);
  e.pdf = c.share * (1.0 - fresnel) * visible * jacobian;
  return e;
}

// --- Chi-squared --------------------------------------------------------------

// The regularized upper incomplete gamma function Q(a, x) (Press et al.,
// Numerical Recipes, section 6.2).
double GammaQ(double a, double x) {
  if (x <= 0.0) return 1.0;
  const double log_prefix = -x + a * std::log(x) - std::lgamma(a);
  if (x < a + 1.0) {
    double term = 1.0 / a, sum = term;
    for (int n = 1; n < 1000; ++n) {
      term *= x / (a + n);
      sum += term;
      if (std::abs(term) < std::abs(sum) * 1e-15) break;
    }
    return 1.0 - sum * std::exp(log_prefix);
  }
  double b = x + 1.0 - a, cc = 1.0 / 1e-300, d = 1.0 / b, h = d;
  for (int i = 1; i < 1000; ++i) {
    const double an = -i * (i - a);
    b += 2.0;
    d = an * d + b;
    if (std::abs(d) < 1e-300) d = 1e-300;
    cc = b + an / cc;
    if (std::abs(cc) < 1e-300) cc = 1e-300;
    d = 1.0 / d;
    const double delta = d * cc;
    h *= delta;
    if (std::abs(delta - 1.0) < 1e-15) break;
  }
  return std::exp(log_prefix) * h;
}

// --- Quadrature -------------------------------------------------------------

using Quad = std::array<double, 4>;  // BsdfEvaluate's RGB, then BsdfPdf

struct Cell {
  double y0, y1, p0, p1;
};

// A cell is refined until its integrals agree with its four children's to a
// bin's share of an absolute tolerance, in probability (and value) units,
// plus a relative one, which keeps a narrow lobe's peak from refining to
// the limit. Both are far below the samples' standard errors. Every bin is
// first split twice, to 4 x 4 cells: a bin's rule and its children's can
// agree by coincidence (a rough refraction lobe's bin did, 2.6% off).
constexpr double kBinTolerance = 1.0e-5;
constexpr double kRelativeTolerance = 3.0e-4;
constexpr int kMinDepth = 1;
constexpr int kMaxDepth = 8;

struct Integrator {
  const std::function<Evaluation(Vec3)>& evaluate;
  double alpha;               // the narrowest rough lobe's
  std::vector<double> peaks;  // lobe centres' psi, all at y = 0
  long long support_violations = 0;
  long long evaluations = 0;
  long long capped = 0;

  Quad Rule(const Cell& cell) {
    static constexpr double nodes[4] = {-0.8611363115940526, -0.3399810435848563,
        0.3399810435848563, 0.8611363115940526};
    static constexpr double weights[4] = {0.3478548451374538, 0.6521451548625461,
        0.6521451548625461, 0.3478548451374538};
    const double cy = 0.5 * (cell.y0 + cell.y1), hy = 0.5 * (cell.y1 - cell.y0);
    const double cp = 0.5 * (cell.p0 + cell.p1), hp = 0.5 * (cell.p1 - cell.p0);
    Quad sum{};
    for (int i = 0; i < 4; ++i) {
      for (int j = 0; j < 4; ++j) {
        const Evaluation e =
            evaluate(Direction(cy + hy * nodes[i], cp + hp * nodes[j]));
        ++evaluations;
        const double w = weights[i] * weights[j] * hy * hp;
        if (std::max({e.value[0], e.value[1], e.value[2]}) > 0.0 && !(e.pdf > 0.0)) {
          ++support_violations;
        }
        for (int k = 0; k < 3; ++k) sum[k] += w * e.value[k];
        sum[3] += w * e.pdf;
      }
    }
    return sum;
  }

  bool ContainsPeak(const Cell& cell) const {
    const double resolve = alpha / 8.0;
    if (cell.y1 - cell.y0 <= resolve && cell.p1 - cell.p0 <= resolve) return false;
    const double margin = 1e-9;
    if (!(cell.y0 - margin <= 0.0 && 0.0 <= cell.y1 + margin)) return false;
    for (double peak : peaks) {
      if (cell.p0 - margin <= peak && peak <= cell.p1 + margin) return true;
    }
    return false;
  }

  Quad Integrate(const Cell& cell, const Quad& estimate, int depth,
      double tolerance_density) {
    const double ym = 0.5 * (cell.y0 + cell.y1), pm = 0.5 * (cell.p0 + cell.p1);
    const Cell children[4] = {{cell.y0, ym, cell.p0, pm}, {cell.y0, ym, pm, cell.p1},
        {ym, cell.y1, cell.p0, pm}, {ym, cell.y1, pm, cell.p1}};
    Quad parts[4];
    Quad fine{};
    for (int i = 0; i < 4; ++i) {
      parts[i] = Rule(children[i]);
      for (int k = 0; k < 4; ++k) fine[k] += parts[i][k];
    }
    double error = 0.0;
    for (int k = 0; k < 4; ++k) error = std::max(error, std::abs(fine[k] - estimate[k]));
    const double area = (cell.y1 - cell.y0) * (cell.p1 - cell.p0);
    double magnitude = 0.0;
    for (int k = 0; k < 4; ++k) magnitude = std::max(magnitude, std::abs(fine[k]));
    const bool refine = depth < kMinDepth || ContainsPeak(cell) ||
        error > tolerance_density * area + kRelativeTolerance * magnitude;
    if (!refine) return fine;
    if (depth >= kMaxDepth) {
      ++capped;
      return fine;
    }
    Quad sum{};
    for (int i = 0; i < 4; ++i) {
      const Quad part = Integrate(children[i], parts[i], depth + 1, tolerance_density);
      for (int k = 0; k < 4; ++k) sum[k] += part[k];
    }
    return sum;
  }
};

// --- One configuration --------------------------------------------------------

struct Result {
  std::vector<std::string> failures;
  bool statistics = false;
  // Diagnostics for the summary.
  double max_pdf_error = 0.0;
  double max_ratio_error = 0.0;
  double normalization = 0.0;
  double success_rate = 0.0;
  double chi2_p = 1.0;
  double max_estimator_sigma = 0.0;
  double max_transmission_error = 0.0;
  // The albedo, the mean energy weight per channel, and its standard error.
  std::array<double, 3> albedo{}, albedo_se{};
  long long evaluations = 0;
  long long capped = 0;
};

bool MixtureRatio(const Config& c) {
  return c.share == 0.0 || (c.share == 1.0 && !c.smooth);
}

// What the statistics need to know of a closure under test: its functions
// at one outgoing direction, and where its lobes peak.
struct Target {
  std::string name;
  Vec3 wo;
  std::function<Evaluation(Vec3)> evaluate;
  std::function<Sample(std::array<float, 3>)> draw;
  bool statistics = false;     // assertions 2 to 4 apply
  bool mixture_ratio = false;  // every non-delta weight is the mixture ratio
  double alpha = 1.0;          // the narrowest rough lobe's, for quadrature
  std::vector<double> peaks;   // lobe centres' psi at y = 0
  // UsdPreviewSurface's closure: assertion 5 as BSDF_API.md states it.
  const Config* preview = nullptr;
  // A closure that is one rough transmitting interface: assertion 6.
  const Config* transmission_reference = nullptr;
  // A composed closure's delta directions (assertion 5), and the factor that
  // turns a transmitted sample's radiance weight into energy (eta^2 across a
  // solid's interface).
  std::vector<Vec3> delta_directions;
  double transmit_energy = 1.0;
};

void Fail(Result& r, const Target& t, const std::string& detail) {
  if (r.failures.size() < 4) r.failures.push_back(t.name + ": " + detail);
}

// --only's diagnosis: print the bins whose count is far from expected.
bool g_dump_bins = false;

Result Run(const Target& t, std::uint64_t seed, double chi2_significance) {
  Result r;
  r.statistics = t.statistics;
  const Vec3 wo = t.wo;
  const Config* preview = t.preview;
  Random random(seed);

  std::vector<long long> counts(kBins, 0);
  std::vector<std::array<double, 3>> sum(kBins), sum2(kBins);
  long long non_delta = 0, delta = 0, delta_reflected = 0;

  // Assertion 5's expected directions and split.
  const Vec3 mirror{-wo.x, -wo.y, wo.z};
  Vec3 refracted = -1.0 * wo;
  double reflectance = 0.0;
  double radiance_scale = 1.0;
  if (preview) {
    const Config& c = *preview;
    reflectance = WallReflectance(c, wo.z);
    if (!c.thin) {
      const double sin2_t = (1.0 - wo.z * wo.z) / (c.eta * c.eta);
      if (sin2_t < 1.0) {
        refracted = Normalize(-1.0 / c.eta * wo +
            (wo.z / c.eta - std::sqrt(1.0 - sin2_t)) * Vec3{0.0, 0.0, 1.0});
      }
    }
    radiance_scale = c.thin ? 1.0 : 1.0 / (c.eta * c.eta);
  }
  // The albedo: the mean energy weight, failures and delta samples included.
  std::array<double, 3> energy{}, energy2{};

  for (int n = 0; n < kSamples; ++n) {
    const std::array<float, 3> u{random.Uniform(), random.Uniform(), random.Uniform()};
    const Sample s = t.draw(u);
    if (!s.success) continue;
    const double wmax = std::max({s.weight[0], s.weight[1], s.weight[2]});
    const double wmin = std::min({s.weight[0], s.weight[1], s.weight[2]});
    if (!std::isfinite(wmax) || wmin < 0.0) {
      Fail(r, t, "1: weight not finite and non-negative");
      continue;
    }
    for (int k = 0; k < 3; ++k) {
      const double e = s.weight[k] * (s.transmitted ? t.transmit_energy : 1.0);
      energy[k] += e;
      energy2[k] += e * e;
    }
    if (s.transmitted != (s.wi.z < 0.0)) {
      Fail(r, t, "1: transmitted flag disagrees with wi.z");
    }
    if (s.delta) {
      ++delta;
      if (s.pdf != 0.0) Fail(r, t, "1: delta sample with nonzero pdf");
      if (!preview) {
        // Assertion 5: a delta direction of one of the closure's lobes.
        bool found = false;
        for (const Vec3& expected : t.delta_directions) {
          const Vec3 d = s.wi - expected;
          found = found || std::sqrt(Dot(d, d)) <= 1e-5;
        }
        if (!found) Fail(r, t, "5: delta direction is none of the lobes'");
        continue;
      }
      const Config& c = *preview;
      if (!c.smooth || c.share == 0.0) {
        Fail(r, t, "5: delta sample from a closure without a delta component");
        continue;
      }
      // Assertion 5: the mirror or straight-through direction and its weight.
      const bool reflected = s.wi.z > 0.0;
      delta_reflected += reflected ? 1 : 0;
      const Vec3 expected = reflected ? mirror : refracted;
      const Vec3 d = s.wi - expected;
      if (std::sqrt(Dot(d, d)) > 1e-5) Fail(r, t, "5: delta direction is wrong");
      for (int k = 0; k < 3; ++k) {
        const double w = reflected ? 1.0 : kTransmissionColor[k] * radiance_scale;
        if (std::abs(s.weight[k] - w) > 1e-5 * std::max(1.0, w)) {
          Fail(r, t, "5: delta weight is wrong");
          break;
        }
      }
      continue;
    }
    ++non_delta;
    const Evaluation e = t.evaluate(s.wi);
    if (!(s.pdf > 0.0) || !(e.pdf > 0.0)) {
      Fail(r, t, "1: non-delta sample where BsdfPdf is zero");
      continue;
    }
    const double pdf_error = std::abs(s.pdf - e.pdf) / e.pdf;
    r.max_pdf_error = std::max(r.max_pdf_error, pdf_error);
    if (pdf_error > 1e-5) Fail(r, t, "1: sample pdf differs from BsdfPdf");
    if (t.mixture_ratio) {
      const double scale = std::max({e.value[0], e.value[1], e.value[2]}) / e.pdf;
      for (int k = 0; k < 3; ++k) {
        const double error = std::abs(s.weight[k] - e.value[k] / e.pdf) /
            std::max(scale, 1e-6);
        r.max_ratio_error = std::max(r.max_ratio_error, error);
        if (error > 1e-3) {
          Fail(r, t, "1: weight differs from the mixture ratio");
          break;
        }
      }
    }
    // Assertion 6: rough refraction and wall transmission.
    if (t.transmission_reference && s.transmitted && r.statistics) {
      const Evaluation ref = ReferenceTransmission(*t.transmission_reference, wo, s.wi);
      const double pdf_ref_error = std::abs(e.pdf - ref.pdf) / ref.pdf;
      double value_error = 0.0;
      for (int k = 0; k < 3; ++k) {
        value_error = std::max(value_error,
            std::abs(e.value[k] - ref.value[k]) / ref.value[k]);
      }
      const double error = std::max(pdf_ref_error, value_error);
      r.max_transmission_error = std::max(r.max_transmission_error, error);
      if (!(error <= 1e-2)) Fail(r, t, "6: transmission differs from Walter et al.");
    }
    const int bin = BinOf(s.wi);
    ++counts[bin];
    for (int k = 0; k < 3; ++k) {
      sum[bin][k] += s.weight[k];
      sum2[bin][k] += s.weight[k] * s.weight[k];
    }
  }

  const double samples = double(kSamples);
  for (int k = 0; k < 3; ++k) {
    r.albedo[k] = energy[k] / samples;
    r.albedo_se[k] = std::sqrt(
        std::max(0.0, energy2[k] / samples - r.albedo[k] * r.albedo[k]) / samples);
  }

  // Assertion 5: the delta split's probabilities.
  if (preview && preview->smooth && preview->share > 0.0) {
    const Config& c = *preview;
    const double n = double(kSamples);
    const double p_delta = c.share;
    const double tolerance = 5.0 * std::sqrt(p_delta * (1.0 - p_delta) / n) + 1e-4;
    // Failed interface samples (none for a smooth interface) would count
    // against the share; there are none.
    if (std::abs(delta / n - p_delta) > tolerance) {
      Fail(r, t, "5: delta selection probability differs from the share");
    }
    if (delta > 0) {
      const double p = reflectance;
      const double se = std::sqrt(std::max(p * (1.0 - p), 1.0 / delta) / delta);
      if (std::abs(double(delta_reflected) / delta - p) > 5.0 * se + 1e-4) {
        Fail(r, t, "5: delta reflection probability differs from Fresnel");
      }
    }
  }

  if (!r.statistics) return r;

  // Quadrature of BsdfEvaluate and BsdfPdf over each bin.
  Integrator integrator{t.evaluate, t.alpha, t.peaks};
  const double band_y = 2.0 / kBandsY, band_psi = 2.0 * kPi / kBandsPsi;
  const double tolerance_density = kBinTolerance / (band_y * band_psi);
  std::vector<Quad> integral(kBins);
  double total_pdf = 0.0;
  for (int iy = 0; iy < kBandsY; ++iy) {
    for (int ip = 0; ip < kBandsPsi; ++ip) {
      const Cell cell{-1.0 + iy * band_y, -1.0 + (iy + 1) * band_y,
          -kPi + ip * band_psi, -kPi + (ip + 1) * band_psi};
      const Quad q = integrator.Integrate(cell, integrator.Rule(cell), 0,
          tolerance_density);
      integral[iy * kBandsPsi + ip] = q;
      total_pdf += q[3];
    }
  }
  r.evaluations = integrator.evaluations;
  r.capped = integrator.capped;
  if (integrator.support_violations > 0) {
    Fail(r, t, "1: BsdfEvaluate positive where BsdfPdf is zero");
  }

  // Assertion 3: normalization.
  const double n = double(kSamples);
  const double rate = non_delta / n;
  r.normalization = total_pdf;
  r.success_rate = rate;
  const double rate_se = std::sqrt(std::max(rate * (1.0 - rate), 1.0 / n) / n);
  // Besides the quadrature, float rounding limits the integral: at alpha
  // 0.01, GGX's h.z^2 (alpha^2 - 1) + 1 loses digits near the peak, which
  // moves the integral by about 1e-4 (a float and a double evaluation of a
  // pure metal's lobe differ by 9e-5).
  const double precision = 5e-4;
  if (std::abs(total_pdf - rate) > 5.0 * rate_se + precision ||
      total_pdf > 1.0 + precision) {
    char text[128];
    std::snprintf(text, sizeof(text),
        "3: integral of BsdfPdf %.6f, non-delta success rate %.6f", total_pdf, rate);
    Fail(r, t, text);
  }

  // Cells for assertions 2 and 4: each bin with an expected count of at least
  // 5, the others pooled into one, and the delta-or-failed outcome.
  struct Pooled {
    double expected = 0.0;
    long long observed = 0;
    Quad integral{};
    std::array<double, 3> sum{}, sum2{};
  };
  std::vector<Pooled> cells;
  Pooled low;
  for (int b = 0; b < kBins; ++b) {
    Pooled p;
    p.expected = n * integral[b][3];
    p.observed = counts[b];
    p.integral = integral[b];
    p.sum = sum[b];
    p.sum2 = sum2[b];
    if (g_dump_bins) {
      const int iy = b / kBandsPsi, ip = b % kBandsPsi;
      std::printf("bin y %d psi %d (y %.3f..%.3f, psi %.3f..%.3f): observed %lld expected %.1f\n",
          iy, ip, -1.0 + iy * band_y, -1.0 + (iy + 1) * band_y, -kPi + ip * band_psi,
          -kPi + (ip + 1) * band_psi, p.observed, p.expected);
    }
    // The quadrature resolves a bin's probability to kBinTolerance, so a
    // support that only clips a bin's corner, as a refraction's edge does,
    // can integrate to zero and still receive that share of the samples.
    if (p.expected == 0.0 && p.observed > n * kBinTolerance + 3.0) {
      Fail(r, t, "4: samples in a bin where BsdfPdf integrates to zero");
    }
    Pooled& target = p.expected >= 5.0 ? cells.emplace_back() : low;
    target.expected += p.expected;
    target.observed += p.observed;
    for (int k = 0; k < 4; ++k) target.integral[k] += p.integral[k];
    for (int k = 0; k < 3; ++k) {
      target.sum[k] += p.sum[k];
      target.sum2[k] += p.sum2[k];
    }
  }
  if (low.expected > 0.0 || low.observed > 0) cells.push_back(low);

  // Assertion 2: the estimator per cell and channel.
  for (const Pooled& p : cells) {
    for (int k = 0; k < 3; ++k) {
      const double mean = p.sum[k] / n;
      // The sample variance, or, where a cell holds few samples, the
      // variance its integrals predict for a weight constant over it.
      const double sampled = std::max(0.0, p.sum2[k] / n - mean * mean) / n;
      const double predicted = p.integral[3] > 0.0
          ? p.integral[k] * p.integral[k] / (p.integral[3] * n)
          : 0.0;
      const double se = std::sqrt(std::max(sampled, predicted));
      const double difference = std::abs(mean - p.integral[k]);
      const double allowed = 6.0 * se + 1e-5 + 1e-3 * std::abs(p.integral[k]);
      if (se > 0.0) {
        r.max_estimator_sigma = std::max(r.max_estimator_sigma, difference / se);
      }
      if (difference > allowed) {
        char text[160];
        std::snprintf(text, sizeof(text),
            "2: mean weight %.6g differs from the integral %.6g (se %.3g)", mean,
            p.integral[k], se);
        Fail(r, t, text);
        break;
      }
    }
  }

  // Assertion 4: chi-squared of where the non-delta samples fall, given how
  // many there are: the expected counts are BsdfPdf's integrals scaled to
  // the observed total. How many there are is assertion 3's, which allows
  // for the integral's precision; a delta-or-failed cell here would turn a
  // 1e-4 rounding of the integral into a significant count.
  double chi2 = 0.0;
  int dof = -1;
  std::vector<std::pair<double, long long>> terms;
  for (const Pooled& p : cells) {
    terms.push_back({total_pdf > 0.0 ? p.expected * non_delta / (n * total_pdf) : 0.0,
        p.observed});
  }
  // Fold a remaining low-expectation term into the smallest other term.
  std::sort(terms.begin(), terms.end());
  while (terms.size() > 1 && terms.front().first < 5.0) {
    terms[1].first += terms[0].first;
    terms[1].second += terms[0].second;
    terms.erase(terms.begin());
    std::sort(terms.begin(), terms.end());
  }
  for (const auto& [expected, observed] : terms) {
    if (expected <= 0.0) continue;
    const double d = observed - expected;
    chi2 += d * d / expected;
    ++dof;
  }
  if (dof > 0) {
    r.chi2_p = GammaQ(0.5 * dof, 0.5 * chi2);
    if (r.chi2_p < chi2_significance) {
      char text[128];
      std::snprintf(text, sizeof(text), "4: chi-squared %.1f, %d dof, p = %.3g", chi2,
          dof, r.chi2_p);
      Fail(r, t, text);
    }
  }
  return r;
}

// UsdPreviewSurface's closure as a Target, with BSDF_API.md section 7.3's
// expectations.
Target MakePreviewTarget(const Config& c) {
  Target t;
  t.name = c.Name();
  t.wo = {c.wo[0], c.wo[1], c.wo[2]};
  t.evaluate = [&c](Vec3 wi) { return Evaluate(c, wi); };
  t.draw = [&c](std::array<float, 3> u) { return Draw(c, u); };
  t.statistics = c.roughness >= kStatisticsRoughness;
  t.mixture_ratio = MixtureRatio(c);
  t.alpha = c.alpha;
  t.preview = &c;
  if (c.share == 1.0) t.transmission_reference = &c;
  const Vec3 wo = t.wo;
  t.peaks.push_back(std::atan2(wo.z, -wo.x));
  if (c.share > 0.0 && !c.smooth) {
    if (c.thin) {
      t.peaks.push_back(std::atan2(-wo.z, -wo.x));
    } else {
      const double sin2_t = (1.0 - wo.z * wo.z) / (c.eta * c.eta);
      if (sin2_t < 1.0) {
        const Vec3 refracted = Normalize(-1.0 / c.eta * wo +
            (wo.z / c.eta - std::sqrt(1.0 - sin2_t)) * Vec3{0.0, 0.0, 1.0});
        t.peaks.push_back(std::atan2(refracted.z, refracted.x));
      }
    }
  }
  return t;
}

// --- Composed closures (docs/design/LAYERED_BSDF.md section 7) ---------------

// Assertion 6 of section 7: the tables against fresh quadratures of their
// lobes, at their nodes, where a difference means the data no longer
// matches the lobes, and at the centres of their cells, where interpolation
// is least accurate. The interpolation tolerances are section 5.6's 1e-3
// where the tables reach it, and the measured maxima over every centre where
// they do not (the report records them): the thin wall's at an index of
// 1.01, and the leaving sheet's at small alpha just inside the critical
// angle.
//
// A deterministic subset keeps the fast tier fast: about 64 nodes and 200
// centres per part, the nodes integrated as the generator integrates them,
// so that unchanged data reproduces, and the centres to a looser quadrature
// tolerance, still far below the interpolation tolerances.
// `lotus-bsdf-tables --check` compares every point.
constexpr double kNodeTolerance = 1.0e-4;
constexpr double kInterpolationTolerance[lotus::kAlbedoParts] = {1.0e-3, 1.0e-3,
    1.0e-3, 1.2e-2, 1.2e-3, 1.0e-3};
constexpr std::array<int, lotus::kAlbedoTables> kNodeStrides = {17, 17, 383, 17};
constexpr std::array<int, lotus::kAlbedoTables> kCentreStrides = {5, 5, 109, 5};
constexpr double kCentreQuadrature = 1.0e-4;

// The committed albedo tables, as the probe binds them. The literals are
// doubles; the probe reads floats.
const double kAlbedoData[] = {
#include "bsdf-albedo-tables.inc"
};

float* AlbedoData() {
  static std::vector<float> data = [] {
    std::vector<float> values;
    for (double v : kAlbedoData) values.push_back(float(v));
    return values;
  }();
  return data.data();
}

using lotus::Normal;
using lotus::Rgb;

constexpr Rgb kWhite{1.0f, 1.0f, 1.0f};
constexpr Rgb kTint{0.8f, 0.5f, 0.2f};
constexpr Rgb kTransmissionTint{0.9f, 0.7f, 0.4f};

Vec3 ToVec(Normal n) { return {n[0], n[1], n[2]}; }

// A normal tilted in the plane of incidence, toward wo for a positive angle.
Normal Tilted(double degrees) {
  const double t = degrees * kPi / 180.0;
  return {float(std::sin(t)), 0.0f, float(std::cos(t))};
}

// What the test needs to know of a lobe besides its program.
struct LobeInfo {
  int type = lotus::kOpLambert;
  double alpha = 1.0;
  double eta = 1.0;
  int scatter = lotus::kScatterReflect;
  bool thin = false;
  bool smooth = false;
  Vec3 n{0.0, 0.0, 1.0};
};

// A composed closure under construction: its program and its lobes, in
// order.
struct Piece {
  lotus::Program program;
  std::vector<LobeInfo> lobes;
};

Piece Lambert(Rgb color, Normal n = lotus::kShadingNormal) {
  Piece p;
  p.program.Lambert(color, n);
  p.lobes.push_back({lotus::kOpLambert, 1.0, 1.0, 0, false, false, ToVec(n)});
  return p;
}

Piece Schlick(Rgb f0, Rgb f90, float roughness, bool compensate,
    Normal n = lotus::kShadingNormal) {
  Piece p;
  const float alpha = roughness * roughness;
  p.program.Schlick(f0, f90, alpha, compensate, n);
  p.lobes.push_back({lotus::kOpSchlick,
      std::max(double(alpha), double(kMinAlpha)), 1.0, lotus::kScatterReflect,
      false, false, ToVec(n)});
  return p;
}

Piece Dielectric(float eta, Rgb tint, float roughness, int scatter, bool thin,
    bool compensate, Normal n = lotus::kShadingNormal) {
  Piece p;
  const float alpha = roughness * roughness;
  p.program.Dielectric(eta, tint, alpha, scatter, thin, compensate, n);
  p.lobes.push_back({lotus::kOpDielectric,
      std::max(double(alpha), double(kMinAlpha)), eta, scatter, thin,
      alpha < kMinAlpha || eta == 1.0f, ToVec(n)});
  return p;
}

// A GgxSchlick lobe mirrored through the tangent plane: for the test, a
// thin wall that only transmits.
Piece Transmit(Rgb f0, Rgb f90, float roughness, bool compensate) {
  Piece p;
  const float alpha = roughness * roughness;
  p.program.Transmit(f0, f90, alpha, compensate);
  p.lobes.push_back({lotus::kOpTransmit,
      std::max(double(alpha), double(kMinAlpha)), 1.0, lotus::kScatterTransmit,
      true, false, ToVec(lotus::kShadingNormal)});
  return p;
}

// The sheen, by its own roughness: wide, without a peak to resolve.
Piece Sheen(Rgb color, float roughness, Normal n = lotus::kShadingNormal) {
  Piece p;
  p.program.Sheen(color, roughness, n);
  p.lobes.push_back({lotus::kOpSheen, 1.0, 1.0, lotus::kScatterReflect, false,
      false, ToVec(n)});
  return p;
}

Piece Eon(Rgb color, float roughness) {
  Piece p;
  p.program.Eon(color, roughness);
  p.lobes.push_back({lotus::kOpLambert, 1.0, 1.0, 0, false, false,
      ToVec(lotus::kShadingNormal)});
  return p;
}

Piece Fuzz(Rgb color, float roughness) {
  Piece p;
  p.program.Fuzz(color, roughness);
  p.lobes.push_back({lotus::kOpFuzz, 1.0, 1.0, lotus::kScatterReflect, false,
      false, ToVec(lotus::kShadingNormal)});
  return p;
}

Piece Join(const Piece& a, const Piece& b) {
  Piece p = a;
  p.program.code.insert(p.program.code.end(), b.program.code.begin(),
      b.program.code.end());
  p.lobes.insert(p.lobes.end(), b.lobes.begin(), b.lobes.end());
  return p;
}

Piece Mix(const Piece& bg, const Piece& fg, float m) {
  Piece p = Join(bg, fg);
  p.program.Mix(m);
  return p;
}

Piece LayerOf(const Piece& top, const Piece& base) {
  Piece p = Join(top, base);
  p.program.Layer();
  return p;
}

Piece LayerScalarOf(const Piece& top, const Piece& base) {
  Piece p = Join(top, base);
  p.program.LayerScalar();
  return p;
}

Piece Attenuated(Piece p, Rgb transmittance, Normal n, float eta) {
  p.program.Attenuate(transmittance, n, eta);
  return p;
}

// The largest energy an uncompensated or transmitting configuration loses,
// by the roughness of its rough lobe, fixed from the deterministic run (the
// report records the measured values). Single scattering loses most at
// normal incidence on the roughest surfaces.
double LossBound(float roughness) {
  if (roughness < 0.05f) return 0.003;  // measured 0.0011
  if (roughness < 0.2f) return 0.03;    // 0.024
  if (roughness < 0.45f) return 0.16;   // 0.133
  if (roughness < 0.8f) return 0.37;    // 0.306
  return 0.84;                          // 0.697
}

// What a configuration's albedo must satisfy (section 7, assertions 2, 3).
enum class Energy {
  kBound,    // at most 1 + kBoundTolerance
  kFurnace,  // 1 within the tolerance
  kLoss,     // at most 1 + kBoundTolerance, at least 1 - the tolerance
};

// Section 7's albedo tolerances, fixed once from the deterministic run (the
// report records the measured values): a layer's furnace deviation is the
// table error of its top's albedo, and a compensated lobe's is E1's table
// error over E1.
constexpr double kExactFurnace = 1.0e-5;
constexpr double kLayerFurnace = 1.5e-3;
constexpr double kCompensatedFurnace = 5.0e-3;
constexpr double kBoundTolerance = 5.0e-3;
// The largest share a coat tilted by up to 45 degrees reflects below the
// shading normal, where it has no value (measured 0.052 at normal
// incidence).
constexpr double kTiltedCoatLoss = 0.07;

struct Composed {
  std::string family;
  std::string label;
  Piece piece;
  float cos_o = 1.0f;
  Energy energy = Energy::kBound;
  double tolerance = kBoundTolerance;
  // Assertion 4 applies: every lobe uncompensated, about one normal.
  bool reciprocal = false;
  // The roughness a loss bound is stated for.
  float roughness = 0.0f;
  // Assertion 5 applies: the closure is layer(top, base).
  bool layered = false;
  Piece top, base;
  // A single rough transmitting interface: BSDF API assertion 6.
  bool has_reference = false;
  Config reference;

  std::vector<float> code;
  std::string Name() const {
    char text[64];
    std::snprintf(text, sizeof(text), " cos_o %.2f", cos_o);
    return family + " " + label + text;
  }
};

std::array<float, 3> WoOf(float cos_o) {
  const float sin_o = std::sqrt(std::max(0.0f, 1.0f - cos_o * cos_o));
  return {sin_o, 0.0f, cos_o};
}

Evaluation EvaluateCode(const std::vector<float>& code, std::array<float, 3> wo,
    Vec3 wi) {
  std::array<float, 3> direction{float(wi.x), float(wi.y), float(wi.z)};
  std::array<float, 4> result{};
  LotusProbeComposedEvaluate(const_cast<float*>(code.data()), AlbedoData(),
      wo.data(), direction.data(), result.data());
  return {{result[0], result[1], result[2]}, result[3]};
}

Sample DrawCode(const std::vector<float>& code, std::array<float, 3> wo,
    std::array<float, 3> u) {
  std::array<float, 9> result{};
  Sample s;
  s.success = LotusProbeComposedSample(const_cast<float*>(code.data()),
      AlbedoData(), wo.data(), u.data(), result.data()) != 0;
  s.wi_float = {result[0], result[1], result[2]};
  s.wi = {result[0], result[1], result[2]};
  s.weight = {result[3], result[4], result[5]};
  s.pdf = result[6];
  s.delta = result[7] != 0.0f;
  s.transmitted = result[8] != 0.0f;
  return s;
}

std::array<double, 3> AlbedoOf(const std::vector<float>& code,
    std::array<float, 3> wo) {
  std::array<float, 3> result{};
  LotusProbeComposedAlbedo(const_cast<float*>(code.data()), AlbedoData(),
      wo.data(), result.data());
  return {result[0], result[1], result[2]};
}

int CheckGlossyDiffuse() {
  // For eta 1.5, F0 = .04. Quarter strength gives .01 (eta 11/9),
  // quadruple strength gives .16 (eta 7/3). Preserve the side of incidence.
  struct Case {
    float eta, strength, expected, weight;
  };
  for (const Case c : {Case{1.5f, 0.25f, 11.f / 9, 0.4f},
           Case{1.5f, 4, 7.f / 3, 0}, Case{1.5f, 0, 1, 0.4f},
           Case{2.f / 3, 0.25f, 9.f / 11, 1}, Case{1.5f, 10, 3, 1}}) {
    lotus::Program slab;
    slab.GlossyDiffuse(kTint, c.weight, 0.8f, kTint, c.strength, 0.5f, c.eta);
    Piece ref = Eon(kTint, 0.8f);
    ref.program.Scale({c.weight, c.weight, c.weight});
    if (c.expected != 1) {
      const Piece gloss = Dielectric(c.expected, kTint, 0.5f,
          lotus::kScatterReflect, false, true);
      ref = c.weight == 0 ? gloss : LayerOf(gloss, ref);
    }
    for (float mu : {0.4f, 1.0f}) {
      const auto wo = WoOf(mu);
      const Vec3 wi{-0.8, 0, 0.6};
      const auto f = EvaluateCode(slab.Code(), wo, wi);
      const auto g = EvaluateCode(ref.program.Code(), wo, wi);
      for (int k = 0; k < 3; ++k) {
        if (!(std::abs(f.value[k] - g.value[k]) < 1e-5 &&
                std::abs(f.pdf - g.pdf) < 1e-5)) {
          std::fprintf(stderr, "glossy-diffuse: eta %g strength %g mu %g "
              "channel %d value %g vs %g pdf %g vs %g\n", c.eta, c.strength,
              mu, k, f.value[k], g.value[k], f.pdf, g.pdf);
          return 1;
        }
      }
    }
  }
  return 0;
}

float CoatedRoughness(double base, double coat, double weight) {
  const double covered = std::pow(std::pow(base, 4) + 2 * std::pow(coat, 4), 0.25);
  return float((1 - weight) * base + weight * std::min(1.0, covered));
}

// Integrate from the inside, including the interval of total reflection.
double InternalCoatAverage(double eta) {
  const double critical = std::sqrt(std::max(0.0, 1 - 1 / (eta * eta)));
  const double step = (1 - critical) / 65536;
  double result = critical * critical;
  for (int i = 0; i < 65536; ++i) {
    const double mu = critical + (i + 0.5) * step;
    result += 2 * mu * FresnelExact(mu, 1 / eta) * step;
  }
  return result;
}

int CheckOpenPbrAbsorption() {
  constexpr Rgb color{0.f, 0.25f, 1.f};
  for (float depth : {0.f, 2.f}) {
    lotus::Program slab;
    slab.GlossyDiffuse(kWhite, 1, 0, kWhite, 1, 0, 1,
        lotus::kShadingNormal, {}, 1, 0, 1, color, depth);
    const Sample pass = DrawCode(slab.Code(), WoOf(1), {0.2f, 0.3f, 0.4f});
    if (!pass.success || !pass.transmitted || !pass.delta) {
      std::fprintf(stderr, "OpenPBR matched glass did not transmit\n");
      return 1;
    }
    for (int k = 0; k < 3; ++k) {
      if (!(std::abs(pass.weight[k] - (depth > 0 ? 1 : color[k])) < 1e-6)) {
        std::fprintf(stderr, "OpenPBR surface tint depth %g channel %d\n", depth, k);
        return 1;
      }
    }
  }
  return 0;
}

// Signed solid ID, absolute index, reference colour and depth, then
// outgoing segment length and the local sampling inputs.
struct GlassHit {
  int id;
  float ior;
  Rgb color = kWhite;
  float depth = 0;
  float distance = 2;
  float cosine = 1;
  float choice = 0.9f;
};

struct GlassSegment {
  Rgb attenuation;
  float z;
};

int CheckGlassPath(const char* name, const std::vector<GlassHit>& hits,
    const std::vector<GlassSegment>& expected) {
  std::vector<float> input;
  for (const auto& h : hits) {
    input.insert(input.end(), {h.color[0], h.color[1], h.color[2], h.depth,
        h.ior, float(h.id), h.cosine, h.choice, h.distance});
  }
  std::vector<float> result(4 * hits.size());
  const int completed = LotusProbeOpenPbrPath(input.data(), int(hits.size()),
      AlbedoData(), result.data());
  if (completed != int(expected.size())) {
    std::fprintf(stderr, "OpenPBR %s completed %d segments, expected %zu\n",
        name, completed, expected.size());
    return 1;
  }
  for (size_t i = 0; i < expected.size(); ++i) {
    for (int k = 0; k < 4; ++k) {
      const float target = k == 3 ? expected[i].z : expected[i].attenuation[k];
      const float actual = result[4 * i + k];
      if (!(std::abs(actual - target) < 2e-6f)) {
        std::fprintf(stderr, "OpenPBR %s segment %zu component %d: %g vs %g\n",
            name, i, k, actual, target);
        return 1;
      }
    }
  }
  return 0;
}

int CheckOpenPbrMedia() {
  constexpr Rgb outer{0, 0.25f, 1};
  constexpr Rgb inner{1, 0.5f, 0.75f};
  const GlassHit a{1, 1.5f, outer, 2};
  const GlassHit b{2, 2, inner, 2};
  const GlassSegment air{kWhite, -1};
  int failed = 0;
  failed += CheckGlassPath("distances", {
      {1, 1.5f, outer, 2, 0}, {-1, 1.5f, outer, 2, 1, 1, 0},
      {-1, 1.5f, outer, 2, 2, 1, 0}, {-1, 1.5f, outer, 2, 4, 1, 0},
      {-1, 1.5f}, {1, 1.5f, outer, 2, 2, 1, 0}},
      {air, {{0, 0.5f, 1}, 1}, {outer, 1}, {{0, 0.0625f, 1}, 1},
       air, {kWhite, 1}});
  // sin(theta) = 0.6 on both crossings. The middle hit at cos = 0.5
  // is beyond the critical angle. Exit inputs differ from entry on purpose.
  failed += CheckGlassPath("nested", {a, {2, 2, inner, 2, 2, 0.8f},
      {-2, 1, kWhite, 0, 2, 0.5f}, {-2, 1, kWhite, 0, 2, 0.8f}, {-1, 1}},
      {{outer, -1}, {inner, -std::sqrt(1.f - 0.45f * 0.45f)},
       {inner, 0.5f}, {outer, -0.6f}, air});
  failed += CheckGlassPath("matched surface tint", {a, {2, 1.5f, inner},
      {-2, 1.5f, inner}, {-1, 1.5f}}, {{outer, -1}, air, {outer, -1}, air});
  failed += CheckGlassPath("unmatched exit", {{-1, 1.5f}}, {});
  failed += CheckGlassPath("invalid index", {{1, 0}}, {});
  failed += CheckGlassPath("duplicate", {a, a}, {{outer, -1}});
  failed += CheckGlassPath("out of order", {a, b, {-1, 1.5f}},
      {{outer, -1}, {inner, -1}});
  failed += CheckGlassPath("capacity", {a, b, {3, 1.5f}, {4, 2, inner, 2},
      {5, 1.5f, outer, 2, 2, 1, 0}, {5, 1.5f}},
      {{outer, -1}, {inner, -1}, air, {inner, -1}, {inner, 1}});
  failed += CheckGlassPath("unwind", {a, b, {3, 1.5f}, {4, 2, inner, 2},
      {-4, 2}, {-3, 1.5f}, {-2, 2}, {-1, 1.5f}},
      {{outer, -1}, {inner, -1}, air, {inner, -1},
       air, {inner, -1}, {outer, -1}, air});
  return failed;
}

int CheckOpenPbrTransmission() {
  for (float t : {0.4f, 1.f}) {
    for (float m : {0.f, 0.3f, 1.f}) {
      lotus::Program slab;
      slab.GlossyDiffuse(kTint, 0.8f, 0.5f, kTint, 0.25f, 0.6f, 1.5f,
          lotus::kShadingNormal, {}, 1, m, t, kTransmissionTint);
      // Half the signed Fresnel amplitude gives eta = 11/9.
      const Piece glass = Dielectric(11.f / 9, kTransmissionTint, 0.6f,
          lotus::kScatterTransmit, false, false);
      for (float mu : {0.5f, 1.f}) {
        const auto wo = WoOf(mu);
        const Vec3 wi{-0.6, 0, -0.8};
        const auto f = EvaluateCode(slab.Code(), wo, wi);
        const auto g = EvaluateCode(glass.program.Code(), wo, wi);
        for (int k = 0; k < 3; ++k) {
          const double expected = t * (1 - m) * g.value[k];
          if (!(std::abs(f.value[k] - expected) < 2e-5 * (1 + expected))) {
            std::fprintf(stderr, "OpenPBR transmission %g metal %g mu %g "
                "channel %d: %g vs %g\n", t, m, mu, k, f.value[k], expected);
            return 1;
          }
        }
      }
    }
  }
  return 0;
}

int CheckOpenPbrMetal() {
  constexpr Rgb f0{0.4f, 0.25f, 0.1f};
  const Piece reference = Schlick(f0, kWhite, 0.6f, true);
  for (float mu : {1.f, 0.4f, 1.f / 7, 0.05f}) {
    const auto wo = WoOf(mu);
    const Vec3 wi{-wo[0], 0, mu};
    const auto ref = EvaluateCode(reference.program.Code(), wo, wi);
    for (float m : {0.f, 0.35f, 1.f}) {
      lotus::Program slab;
      slab.GlossyDiffuse(kTint, 0.5f, 0, kTint, 0.7f, 0.6f, 1,
          lotus::kShadingNormal, {}, 1, m);
      const auto f = EvaluateCode(slab.Code(), wo, wi);
      for (int k = 0; k < 3; ++k) {
        // Matched dielectric leaves just Lambert. Divide out the
        // compensated GGX factor using the untinted reference.
        const auto schlick = [&](double x) {
          return f0[k] + (1 - f0[k]) * std::pow(1 - x, 5);
        };
        const double dip = 7 * mu * std::pow((1 - mu) * 7.0 / 6, 6) *
            (1 - kTint[k]) * schlick(1.0 / 7);
        const double metal = 0.7 * ref.value[k] *
            std::max(0.0, 1 - dip / schlick(mu));
        const double expected = (1 - m) * f0[k] * mu / kPi + m * metal;
        if (!(std::abs(f.value[k] - expected) < 2e-5 * (1 + expected) &&
                (m != 1 || std::abs(f.pdf - ref.pdf) < 1e-5))) {
          std::fprintf(stderr, "OpenPBR metal %g mu %g channel %d: %g vs %g\n",
              m, mu, k, f.value[k], expected);
          return 1;
        }
      }
    }
  }
  return 0;
}

int CheckOpenPbrCoat() {
  // Index match isolates absorption. At normal incidence a round trip
  // must recover coat_color, including zero and unit transmittance.
  lotus::Program matched;
  constexpr Rgb color{0, 0.25f, 1};
  matched.GlossyDiffuse(kWhite, 1, 0, kWhite, 1, 0.5f, 1,
      lotus::kShadingNormal, {1, color, 0, 1}, 1);
  const auto normal = EvaluateCode(matched.Code(), WoOf(1), Vec3{0, 0, 1});
  for (int k = 0; k < 3; ++k) {
    if (!(std::abs(normal.value[k] * kPi - color[k]) < 1e-6)) {
      std::fprintf(stderr, "OpenPBR coat normal incidence channel %d\n", k);
      return 1;
    }
  }

  // At mu = 0.4 the exterior angle would cause TIR for eta = 1.5/2.
  // Refraction through the smooth coat keeps the base below critical.
  // A matched coat in a denser ambient must retain genuine TIR.
  for (float ambient : {1.0f, 2.0f}) {
    lotus::Program mirror;
    mirror.GlossyDiffuse(kWhite, 0, 0, kWhite, 1, 0, 1.5f,
        lotus::kShadingNormal, {1, kWhite, 0, 2, lotus::kShadingNormal, 0},
        ambient);
    for (float mu : {0.4f, 0.65f, 0.7f, 1.0f}) {
      const double outer = FresnelExact(mu, 2 / ambient);
      const double inner = FresnelExact(mu, ambient == 1 ? 4.0 / 3 : 0.75);
      const double expected = outer + (1 - outer) * inner;
      const auto actual = AlbedoOf(mirror.Code(), WoOf(mu));
      if (!(std::abs(actual[0] - expected) < 1e-6)) {
        std::fprintf(stderr, "OpenPBR coat TIR ambient %g mu %g: %g vs %g\n",
            ambient, mu, actual[0], expected);
        return 1;
      }
    }
  }

  // A smooth coat over Lambert leaves only the darkened diffuse term
  // away from the mirror direction. Include a denser ambient medium.
  for (float eta : {0.75f, 1.5f}) {
    lotus::Program lambert;
    lambert.GlossyDiffuse(color, 0.8f, 0, kWhite, 0, 0, 1.5f,
        lotus::kShadingNormal, {1, kWhite, 0, eta});
    const auto f = EvaluateCode(lambert.Code(), WoOf(1), Vec3{-0.8, 0, 0.6});
    const double internal = InternalCoatAverage(eta);
    for (int k = 0; k < 3; ++k) {
      const double rho = 0.8 * color[k];
      const double expected = 0.6 / kPi * (1 - FresnelExact(1, eta)) *
          rho * (1 - internal) / (1 - rho * internal);
      if (!(std::abs(f.value[k] - expected) < 1e-6)) {
        std::fprintf(stderr, "OpenPBR darkening eta %g channel %d: %g vs %g\n",
            eta, k, f.value[k], expected);
        return 1;
      }
    }
  }

  // Compare the compact closure with an explicit mix of bare and coated
  // slabs. Both branches share the effective base IOR and roughness.
  struct Case {
    float weight, ambient, coat, expected_eta;
    float roughness = 0.35f;
    float darkening = 1;
  };
  constexpr float covered = 4.f / 3;
  constexpr float partial = 17.f / 12;
  for (const Case c : {Case{0, 1, 2, 1.5f}, Case{0.5f, 1, 2, partial},
           Case{1, 1, 1.5f, 1}, Case{1, 1, 2, covered},
           Case{1, 1, 2, covered, 0}, Case{0.5f, 1, 2, partial, 1, 0.4f},
           Case{1, 1, 2, covered, 0.35f, 0},
           Case{0.5f, 1.25f, 1.25f, 1.2f}, Case{0.5f, 1.25f, 1.5f, 1.1f}}) {
    const Normal n = Tilted(12);
    lotus::Program slab;
    slab.GlossyDiffuse(kTint, 1, 0.8f, kWhite, 1, 0.5f, 1.5f,
        lotus::kShadingNormal, {c.weight, kTint, c.roughness, c.coat, n,
            c.darkening}, c.ambient);
    Piece bare = Eon(kTint, 0.8f);
    const auto diffuse = AlbedoOf(bare.program.Code(), WoOf(1));
    const double eta = double(c.coat) / c.ambient;
    const double average = InternalCoatAverage(eta);
    const double f0 = FresnelExact(1, c.expected_eta);
    if (c.expected_eta != 1) {
      const float r = c.coat == c.ambient ? 0.5f :
          CoatedRoughness(0.5, c.roughness, c.weight);
      bare = LayerOf(Dielectric(c.expected_eta, kWhite, r,
          lotus::kScatterReflect, false, true), bare);
    }
    Piece top;
    if (c.coat != c.ambient) {
      top = Dielectric(c.coat / c.ambient, kWhite, c.roughness,
          lotus::kScatterReflect, false, true, n);
    }
    for (float mu : {0.4f, 1.0f}) {
      const auto wo = WoOf(mu);
      const Vec3 wi{-0.8, 0, 0.6};
      const auto distance = [&](double x, double z) {
        const double cosine = x * n[0] + z * n[2];
        const double ratio = double(c.ambient) / c.coat;
        return 1 / std::sqrt(1 - ratio * ratio * (1 - cosine * cosine));
      };
      const double outgoing = distance(wo[0], wo[2]);
      const double path = outgoing + distance(wi.x, wi.z);
      const double smooth = FresnelExact(wo[0] * n[0] + wo[2] * n[2], eta);
      const double internal = average + (smooth - average) * 0.5 * f0;
      Rgb tint{}, dark{};
      for (int k = 0; k < 3; ++k) {
        const double rho = f0 + (1 - f0) * diffuse[k];
        const double delta = (1 - internal) / (1 - rho * internal);
        dark[k] = float(1 + c.darkening * (delta - 1));
        tint[k] = dark[k] * float(std::pow(kTint[k], path / 2));
      }
      Piece coated = bare;
      coated.program.Scale(tint);
      if (c.coat != c.ambient) {
        coated = LayerOf(top, coated);
      }
      const auto ref = Mix(bare, coated, c.weight).program.Code();
      const auto f = EvaluateCode(slab.Code(), wo, wi);
      const auto g = EvaluateCode(ref, wo, wi);
      // The selection floor applies per lobe. Combine the two base
      // contributions before computing the reference sampling density.
      const float a = c.coat == c.ambient ? 0.0f :
          float(AlbedoOf(top.program.Code(), wo)[0]);
      Rgb scale{};
      for (int k = 0; k < 3; ++k) {
        scale[k] = 1 - c.weight +
            c.weight * dark[k] * float(std::pow(kTint[k], outgoing)) * (1 - a);
      }
      Piece compact = bare;
      compact.program.Scale(scale);
      if (c.coat != c.ambient) {
        compact = Join(compact, top);
        compact.program.Scale({c.weight, c.weight, c.weight}).Add();
      }
      const auto pdf = EvaluateCode(compact.program.Code(), wo, wi).pdf;
      for (int k = 0; k < 3; ++k) {
        if (!(std::abs(f.value[k] - g.value[k]) < 1e-5 &&
                std::abs(f.pdf - pdf) < 1e-5)) {
          std::fprintf(stderr, "OpenPBR coat %g ambient %g weight %g mu %g "
              "channel %d value %g vs %g pdf %g vs %g\n", c.coat, c.ambient,
              c.weight, mu, k, f.value[k], g.value[k], f.pdf, pdf);
          return 1;
        }
      }
    }
  }
  return 0;
}

int CheckEon() {
  // Double-precision Fujii integrals at mu = 0.6, opposite azimuths.
  constexpr double albedo[] = {0.770514236, 0.456450084, 0.173574382};
  constexpr double value[] = {0.060623888, 0.033308824, 0.011681265};
  const auto code = Eon(kTint, 1.0f).program.Code();
  const auto wo = WoOf(0.6f);
  const auto e = AlbedoOf(code, wo);
  const Vec3 wi{-0.8, 0, 0.6};
  const auto f = EvaluateCode(code, wo, wi);
  const auto flat = EvaluateCode(Eon(kTint, 0.0f).program.Code(), wo, wi);
  const auto ref = EvaluateCode(Lambert(kTint).program.Code(), wo, wi);
  for (int k = 0; k < 3; ++k) {
    if (!(std::abs(e[k] - albedo[k]) < 1e-6 &&
            std::abs(f.value[k] - value[k]) < 1e-6 &&
            flat.value[k] == ref.value[k] && flat.pdf == ref.pdf)) {
      std::fprintf(stderr, "eon: channel %d albedo %g value %g flat %g Lambert %g\n",
          k, e[k], f.value[k], flat.value[k], ref.value[k]);
      return 1;
    }
  }
  return 0;
}

// Reference values from the Zeltner fit evaluated in double precision.
// A coloured, half-weight layer must dim every substrate channel equally.
int CheckFuzz() {
  struct Case {
    float roughness, mu;
    double albedo;
  };
  for (const Case c : {Case{0.0f, 0.001f, 0.000061954475},
           Case{0.6f, 0.6f, 0.170756962}, Case{1.0f, 1.0f, 0.344619027}}) {
    const auto wo = WoOf(c.mu);
    Piece top = Fuzz(kTint, c.roughness);
    top.program.Scale({0.5f, 0.5f, 0.5f});
    const auto code = top.program.Code();
    const auto e = AlbedoOf(code, wo);
    const Sample s = DrawCode(code, wo, {0.25f, 0.45f, 0.7f});
    const auto coated = LayerOf(top, Lambert(kWhite)).program.Code();
    const auto whole = EvaluateCode(coated, wo, {0, 0, 1});
    const auto reflected = EvaluateCode(code, wo, {0, 0, 1});
    for (int k = 0; k < 3; ++k) {
      const double under = whole.value[k] - reflected.value[k];
      if (!(s.success && s.pdf > 0 && std::isfinite(s.pdf) && s.wi.z > 0 &&
              std::abs(e[k] - 0.5 * c.albedo) < 1e-6 &&
              std::abs(s.weight[k] - 0.5 * c.albedo * kTint[k]) < 1e-6 &&
              std::abs(under - (1.0 - 0.5 * c.albedo) / kPi) < 1e-6)) {
        std::fprintf(stderr, "fuzz: roughness %g mu %g channel %d, albedo %g "
            "weight %g substrate %g\n", c.roughness, c.mu, k, e[k], s.weight[k], under);
        return 1;
      }
    }
  }
  return 0;
}

// Refraction of wo about n with relative index eta; false under total
// internal reflection.
bool Refract(Vec3 wo, Vec3 n, double eta, Vec3& out) {
  const double c = Dot(wo, n);
  const double sin2_t = (1.0 - c * c) / (eta * eta);
  if (sin2_t >= 1.0) return false;
  out = Normalize(-1.0 / eta * wo + (c / eta - std::sqrt(1.0 - sin2_t)) * n);
  return true;
}

double Psi(Vec3 w) { return std::atan2(w.z, w.x); }

Target MakeComposedTarget(const Composed& c) {
  Target t;
  t.name = c.Name();
  const std::array<float, 3> wo = WoOf(c.cos_o);
  t.wo = {wo[0], wo[1], wo[2]};
  const std::vector<float>* code = &c.code;
  t.evaluate = [code, wo](Vec3 wi) { return EvaluateCode(*code, wo, wi); };
  t.draw = [code, wo](std::array<float, 3> u) { return DrawCode(*code, wo, u); };
  t.mixture_ratio = true;
  t.statistics = true;
  t.alpha = 1.0;
  for (const LobeInfo& lobe : c.piece.lobes) {
    const Vec3 n = lobe.n;
    if (lobe.type == lotus::kOpLambert || lobe.type == lotus::kOpSheen ||
        lobe.type == lotus::kOpFuzz ||
        Dot(t.wo, n) <= 0.0) {
      continue;
    }
    const Vec3 mirror = 2.0 * Dot(t.wo, n) * n - t.wo;
    const bool reflects = (lobe.scatter & lotus::kScatterReflect) != 0;
    const bool transmits = (lobe.scatter & lotus::kScatterTransmit) != 0;
    Vec3 through{};
    bool has_through = false;
    if (transmits) {
      if (lobe.thin) {
        through = mirror - 2.0 * Dot(mirror, n) * n;
        has_through = true;
      } else {
        has_through = Refract(t.wo, n, lobe.eta, through);
        t.transmit_energy = lobe.eta * lobe.eta;
      }
    }
    if (lobe.smooth) {
      if (reflects) t.delta_directions.push_back(mirror);
      if (has_through) t.delta_directions.push_back(through);
      continue;
    }
    t.alpha = std::min(t.alpha, lobe.alpha);
    if (lobe.alpha < 0.01) t.statistics = false;
    t.peaks.push_back(Psi(mirror));
    if (has_through) t.peaks.push_back(Psi(through));
  }
  if (c.has_reference) t.transmission_reference = &c.reference;
  return t;
}

// Section 7's configurations, each at every outgoing cosine.
std::vector<Composed> ComposedGrid() {
  const float cosines[] = {1.0f, 0.7f, 0.3f, 0.05f};
  const float roughnesses[] = {0.0f, 0.1f, 0.3f, 0.6f, 1.0f};
  std::vector<Composed> base;
  float loss_roughness = 0.0f;
  const auto add = [&](std::string family, std::string label, Piece piece,
                       Energy energy, double tolerance, bool reciprocal) {
    Composed c;
    c.family = std::move(family);
    c.label = std::move(label);
    c.piece = std::move(piece);
    c.energy = energy;
    c.tolerance = tolerance;
    c.reciprocal = reciprocal;
    c.roughness = loss_roughness;
    base.push_back(std::move(c));
    return base.size() - 1;
  };
  const auto layered = [&](std::string family, std::string label,
                           const Piece& top, const Piece& under, Energy energy,
                           double tolerance) {
    const std::size_t i = add(std::move(family), std::move(label),
        LayerOf(top, under), energy, tolerance, false);
    base[i].layered = true;
    base[i].top = top;
    base[i].base = under;
  };
  char text[160];

  // Each primitive lobe alone.
  add("lambert", "white", Lambert(kWhite), Energy::kFurnace, kExactFurnace, true);
  add("lambert", "tinted", Lambert(kTint), Energy::kBound, kBoundTolerance, true);
  for (float r : roughnesses) {
    loss_roughness = r;
    std::snprintf(text, sizeof(text), "roughness %.1f", r);
    const std::string rough = text;
    add("schlick", rough + " white compensated",
        Schlick(kWhite, kWhite, r, true), Energy::kFurnace,
        kCompensatedFurnace, false);
    add("schlick-uncompensated", rough + " white",
        Schlick(kWhite, kWhite, r, false), Energy::kLoss, LossBound(r), true);
    add("schlick", rough + " tinted metal compensated",
        Schlick(kTint, kWhite, r, true), Energy::kBound, kBoundTolerance, false);
    add("schlick", rough + " f0 0.04",
        Schlick({0.04f, 0.04f, 0.04f}, kWhite, r, false), Energy::kBound,
        kBoundTolerance, true);
    for (float eta : {1.5f, 1.0f / 1.5f}) {
      std::snprintf(text, sizeof(text), "%s eta %.3f", rough.c_str(), eta);
      add("dielectric-r", std::string(text) + " compensated",
          Dielectric(eta, kWhite, r, lotus::kScatterReflect, false, true),
          Energy::kBound, kBoundTolerance, false);
      add("dielectric-r", text,
          Dielectric(eta, kWhite, r, lotus::kScatterReflect, false, false),
          Energy::kBound, kBoundTolerance, true);
    }
    for (float ior : {1.33f, 1.5f, 2.4f}) {
      for (bool entering : {true, false}) {
        const float eta = entering ? ior : 1.0f / ior;
        std::snprintf(text, sizeof(text), "%s eta %.3f", rough.c_str(), eta);
        add("dielectric-rt", std::string(text) + " white",
            Dielectric(eta, kWhite, r, lotus::kScatterBoth, false, false),
            Energy::kLoss, LossBound(r), true);
        const std::size_t tinted = add("dielectric-rt",
            std::string(text) + " tinted",
            Dielectric(eta, kTransmissionTint, r, lotus::kScatterBoth, false,
                false),
            Energy::kBound, kBoundTolerance, false);
        if (r * r >= kMinAlpha) {
          base[tinted].has_reference = true;
          base[tinted].reference =
              MakeConfig(r, false, 0.0f, 1.0f, ior, false, entering, 1.0f);
        }
      }
    }
    add("dielectric-rt", rough + " thin eta 1.5 white",
        Dielectric(1.5f, kWhite, r, lotus::kScatterBoth, true, false),
        Energy::kLoss, LossBound(r), true);
    add("dielectric-t", rough + " eta 1.5",
        Dielectric(1.5f, kWhite, r, lotus::kScatterTransmit, false, false),
        Energy::kBound, kBoundTolerance, false);
  }

  // mix(Lambert, GgxSchlick).
  for (float m : {0.0f, 0.3f, 1.0f}) {
    for (float r : {0.1f, 0.3f, 1.0f}) {
      std::snprintf(text, sizeof(text), "m %.1f roughness %.1f", m, r);
      add("mix", std::string(text) + " white compensated",
          Mix(Lambert(kWhite), Schlick(kWhite, kWhite, r, true), m),
          Energy::kFurnace, kCompensatedFurnace, false);
      add("mix", std::string(text) + " tinted",
          Mix(Lambert(kTint), Schlick({0.04f, 0.04f, 0.04f}, kWhite, r, false),
              m),
          Energy::kBound, kBoundTolerance, true);
    }
  }

  // layer(GgxDielectric R, Lambert).
  for (float r : roughnesses) {
    for (float eta : {1.0f, 1.5f, 2.4f}) {
      for (bool compensate : {false, true}) {
        std::snprintf(text, sizeof(text), "coat roughness %.1f eta %.1f%s", r,
            eta, compensate ? " compensated" : "");
        layered("coat-lambert", text,
            Dielectric(eta, kWhite, r, lotus::kScatterReflect, false,
                compensate),
            Lambert(kWhite), Energy::kFurnace, kLayerFurnace);
      }
    }
  }

  // layer(GgxDielectric R, GgxSchlick).
  for (float coat : {0.0f, 0.3f, 1.0f}) {
    for (float r : {0.3f, 1.0f}) {
      std::snprintf(text, sizeof(text), "coat roughness %.1f metal %.1f", coat,
          r);
      const Piece top =
          Dielectric(1.5f, kWhite, coat, lotus::kScatterReflect, false, true);
      layered("coat-metal", std::string(text) + " white", top,
          Schlick(kWhite, kWhite, r, true), Energy::kFurnace,
          kLayerFurnace + kCompensatedFurnace);
      layered("coat-metal", std::string(text) + " tinted", top,
          Schlick(kTint, kWhite, r, true), Energy::kBound, kBoundTolerance);
    }
  }

  // A coat with its own normal. A reflecting lobe scatters into the
  // shading frame's upper hemisphere only, so a tilted coat loses what it
  // would send below it: nothing passes through the surface.
  for (double tilt : {0.0, 15.0, 45.0, -45.0}) {
    for (float coat : {0.0f, 0.3f}) {
      std::snprintf(text, sizeof(text), "tilt %.0f coat roughness %.1f", tilt,
          coat);
      const Piece top = Dielectric(1.5f, kWhite, coat, lotus::kScatterReflect,
          false, true, Tilted(tilt));
      if (tilt == 0.0) {
        layered("coat-normal", text, top, Lambert(kWhite), Energy::kFurnace,
            kLayerFurnace);
      } else {
        layered("coat-tilted", text, top, Lambert(kWhite), Energy::kLoss,
            kTiltedCoatLoss);
      }
    }
  }

  for (float r : {0.f, 0.3f, 0.6f, 1.f}) {
    for (float eta : {1.f, 1.5f}) {
      std::snprintf(text, sizeof(text), "roughness %.2f eta %.2f", r, eta);
      Piece glass = Dielectric(eta, kTransmissionTint, r,
          lotus::kScatterTransmit, false, false);
      if (eta != 1) {
        glass = Join(Dielectric(eta, kWhite, r, lotus::kScatterReflect,
            false, true), glass);
      }
      glass.program = lotus::Program{};
      glass.program.GlossyDiffuse(kWhite, 1, 0, kWhite, 1, r, eta,
          lotus::kShadingNormal, {}, 1, 0, 1, kTransmissionTint);
      add("openpbr-glass", text, glass, Energy::kBound, kBoundTolerance, false);
    }
  }

  // OpenPBR diffuse base and outer layer. Only the LTC depends on
  // outgoing angle in a non-reciprocal way.
  for (float r : {0.3f, 0.6f, 1.0f}) {
    std::snprintf(text, sizeof(text), "roughness %.2f", r);
    add("eon", text, Eon(kWhite, r), Energy::kFurnace, 1.0e-4, true);
    add("eon-tint", text, Eon(kTint, r), Energy::kBound, kBoundTolerance, true);
    add("fuzz", text, Fuzz(kTint, r), Energy::kBound, kBoundTolerance, false);
    const Piece coat = Dielectric(1.5f, kWhite, 0.3f, lotus::kScatterReflect,
        false, true);
    layered("fuzz-layer", text, Fuzz(kWhite, r), LayerOf(coat, Lambert(kWhite)),
        Energy::kFurnace, kLayerFurnace);
    Piece slab = LayerOf(coat, Eon(kWhite, r));
    slab.program = lotus::Program{};
    slab.program.GlossyDiffuse(kWhite, 1, r, kWhite, 1, 0.3f, 1.5f);
    add("glossy-diffuse", text, slab, Energy::kFurnace, kLayerFurnace, false);
    layered("fuzz-eon", text, Fuzz(kWhite, r), slab,
        Energy::kFurnace, kLayerFurnace);
    Piece metal = Schlick(kTint, kWhite, r, true);
    metal.program = lotus::Program{};
    metal.program.GlossyDiffuse(kTint, 1, 0, kTint, 0.8f, r, 1.5f,
        lotus::kShadingNormal, {}, 1, 1);
    add("openpbr-metal", text, metal, Energy::kBound, kBoundTolerance, false);
    // Half coverage gives a base ratio of (1.8 + 1.8/1.5)/2 = 1.5.
    const Piece rough_base = LayerOf(Dielectric(1.5f, kWhite,
        CoatedRoughness(0.3, r, 0.5), lotus::kScatterReflect, false, true),
        Eon(kWhite, r));
    Piece coated = LayerOf(Dielectric(1.5f, kWhite, r, lotus::kScatterReflect,
        false, true), rough_base);
    coated.program = lotus::Program{};
    coated.program.GlossyDiffuse(kWhite, 1, r, kWhite, 1, 0.3f, 1.8f,
        lotus::kShadingNormal, {0.5f, kWhite, r, 1.5f});
    layered("fuzz-coat-eon", text, Fuzz(kWhite, r), coated,
        Energy::kFurnace, kLayerFurnace);
    coated.program = lotus::Program{};
    coated.program.GlossyDiffuse(kWhite, 1, r, kWhite, 1, 0.3f, 1.8f,
        lotus::kShadingNormal, {0.5f, kTint, r, 1.5f});
    add("absorbing-coat", text, coated, Energy::kBound, kBoundTolerance, false);
    coated.program = lotus::Program{};
    coated.program.GlossyDiffuse(kTint, 0.8f, r, kTint, 1, 0.3f, 1.8f,
        lotus::kShadingNormal, {0.5f, kTint, r, 1.5f});
    add("darkened-coat", text, coated, Energy::kBound, kBoundTolerance, false);
    Piece mixed = Mix(coated, Schlick(kWhite, kWhite,
        CoatedRoughness(0.3, r, 0.5), true), 0.4f);
    mixed.program = lotus::Program{};
    mixed.program.GlossyDiffuse(kWhite, 1, r, kWhite, 1, 0.3f, 1.8f,
        lotus::kShadingNormal, {0.5f, kWhite, r, 1.5f}, 1, 0.4f);
    layered("fuzz-coat-metal", text, Fuzz(kWhite, r), mixed,
        Energy::kFurnace, kLayerFurnace);
    Piece transmitting = Join(coated, Dielectric(1.5f, kTransmissionTint,
        CoatedRoughness(0.3, r, 0.5), lotus::kScatterTransmit, false, false));
    transmitting = Join(transmitting, Schlick(kTint, kWhite,
        CoatedRoughness(0.3, r, 0.5), true));
    transmitting.program = lotus::Program{};
    transmitting.program.GlossyDiffuse(kTint, 1, r, kWhite, 1, 0.3f, 1.8f,
        lotus::kShadingNormal, {0.5f, kTint, r, 1.5f}, 1, 0.4f, 0.5f,
        kTransmissionTint);
    layered("fuzz-coat-glass", text, Fuzz(kWhite, r), transmitting,
        Energy::kBound, kBoundTolerance);
  }

  // The sheen alone, and over a white base. Its roughness is the lobe's
  // own. At 0.02 its albedo exceeds 1 toward grazing outgoing directions,
  // where the closure normalizes it.
  for (float r : {0.02f, 0.1f, 0.3f, 0.6f, 1.0f}) {
    std::snprintf(text, sizeof(text), "roughness %.2f", r);
    add("sheen", std::string(text) + " white", Sheen(kWhite, r), Energy::kBound,
        kBoundTolerance, r >= 0.25f);
    add("sheen", std::string(text) + " tinted", Sheen(kTint, r), Energy::kBound,
        kBoundTolerance, false);
    layered("sheen-layer", text, Sheen(kWhite, r), Lambert(kWhite),
        Energy::kFurnace, kLayerFurnace);
  }

  // GgxSchlick mirrored through the tangent plane: a thin surface's
  // transmission, which passes everything when white and compensated.
  for (float r : roughnesses) {
    loss_roughness = r;
    std::snprintf(text, sizeof(text), "roughness %.1f", r);
    add("transmit", std::string(text) + " white compensated",
        Transmit(kWhite, kWhite, r, true), Energy::kFurnace,
        kCompensatedFurnace, false);
    add("transmit-uncompensated", std::string(text) + " white",
        Transmit(kWhite, kWhite, r, false), Energy::kLoss, LossBound(r), true);
  }

  // A coloured top that dims its base by its largest channel, over a mix
  // of diffuse and transmitted light: the glTF PBR dielectric's shape.
  for (float r : {0.1f, 0.6f}) {
    for (float m : {0.0f, 0.5f, 1.0f}) {
      std::snprintf(text, sizeof(text), "roughness %.1f transmission %.1f", r,
          m);
      const Piece under =
          Mix(Lambert(kWhite), Transmit(kWhite, kWhite, r, true), m);
      add("scalar-layer", std::string(text) + " white",
          LayerScalarOf(Schlick({0.04f, 0.04f, 0.04f}, kWhite, r, true), under),
          Energy::kFurnace, kLayerFurnace + kCompensatedFurnace, false);
      add("scalar-layer", std::string(text) + " coloured",
          LayerScalarOf(Schlick({1.0f, 0.2f, 0.04f}, kWhite, r, true), under),
          Energy::kBound, kBoundTolerance, false);
    }
  }

  // A coat with absorption.
  for (float coat : {0.0f, 0.3f}) {
    const Piece top =
        Dielectric(1.5f, kWhite, coat, lotus::kScatterReflect, false, true);
    std::snprintf(text, sizeof(text), "coat roughness %.1f", coat);
    layered("coat-absorption", std::string(text) + " white", top,
        Attenuated(Lambert(kWhite), kWhite, lotus::kShadingNormal, 1.5f),
        Energy::kFurnace, kLayerFurnace);
    layered("coat-absorption", std::string(text) + " tinted", top,
        Attenuated(Lambert(kWhite), {0.6f, 0.8f, 0.9f}, lotus::kShadingNormal,
            1.5f),
        Energy::kBound, kBoundTolerance);
  }

  // layer(coat, mix(layer(GgxDielectric R, Lambert), GgxSchlick)): the
  // shape glTF PBR and Standard Surface share.
  for (float metallic : {0.0f, 0.5f, 1.0f}) {
    for (float r : {0.3f, 1.0f}) {
      for (float coat : {0.0f, 0.3f}) {
        std::snprintf(text, sizeof(text),
            "metallic %.1f roughness %.1f coat %.1f", metallic, r, coat);
        const std::string label = text;
        const Piece top =
            Dielectric(1.5f, kWhite, coat, lotus::kScatterReflect, false, true);
        const auto shape = [&](Rgb color, Energy energy, double tolerance,
                               const char* suffix) {
          const Piece specular =
              Dielectric(1.5f, kWhite, r, lotus::kScatterReflect, false, true);
          const Piece under = Mix(LayerOf(specular, Lambert(color)),
              Schlick(color, kWhite, r, true), metallic);
          layered("gltf-shape", label + suffix, top, under, energy, tolerance);
        };
        shape(kWhite, Energy::kFurnace,
            2.0 * kLayerFurnace + kCompensatedFurnace, " white");
        shape(kTint, Energy::kBound, kBoundTolerance, " tinted");
      }
    }
  }

  // GgxDielectric RT under a coat.
  for (float coat : {0.0f, 0.3f}) {
    for (float r : {0.0f, 0.3f}) {
      loss_roughness = r;
      for (bool thin : {false, true}) {
        for (float eta : {1.5f, 1.0f / 1.5f}) {
          if (thin && eta < 1.0f) continue;
          std::snprintf(text, sizeof(text),
              "coat %.1f roughness %.1f %s eta %.3f", coat, r,
              thin ? "thin" : "solid", eta);
          layered("coat-transmission", text,
              Dielectric(1.5f, kWhite, coat, lotus::kScatterReflect, false,
                  true),
              Dielectric(eta, kWhite, r, lotus::kScatterBoth, thin, false),
              Energy::kLoss, LossBound(r));
        }
      }
    }
  }

  std::vector<Composed> grid;
  for (const Composed& c : base) {
    for (float cos_o : cosines) {
      Composed at = c;
      at.cos_o = cos_o;
      at.code = at.piece.program.Code();
      grid.push_back(std::move(at));
    }
  }
  return grid;
}

// Assertions 2 and 3 on a configuration's albedo. Returns the worst
// deviation from 1 (furnace), loss (loss) or excess over 1 (bound).
double CheckEnergy(const Composed& c, Result& r, const Target& t) {
  double worst = 0.0;
  for (int k = 0; k < 3; ++k) {
    const double a = r.albedo[k];
    const double noise = 5.0 * r.albedo_se[k];
    char text[160];
    if (c.energy == Energy::kFurnace) {
      worst = std::max(worst, std::abs(a - 1.0));
      if (std::abs(a - 1.0) > c.tolerance + noise) {
        std::snprintf(text, sizeof(text), "furnace: albedo %.6f (se %.2g)", a,
            r.albedo_se[k]);
        Fail(r, t, text);
        break;
      }
      continue;
    }
    worst = std::max(worst, c.energy == Energy::kLoss ? 1.0 - a : a - 1.0);
    if (a > 1.0 + kBoundTolerance + noise) {
      std::snprintf(text, sizeof(text), "energy bound: albedo %.6f (se %.2g)",
          a, r.albedo_se[k]);
      Fail(r, t, text);
      break;
    }
    if (c.energy == Energy::kLoss && 1.0 - a > c.tolerance + noise) {
      std::snprintf(text, sizeof(text), "loss %.6f above its bound %.3g",
          1.0 - a, c.tolerance);
      Fail(r, t, text);
      break;
    }
  }
  return worst;
}

Vec3 UniformSphere(Random& random) {
  const double z = 1.0 - 2.0 * random.Uniform();
  const double phi = 2.0 * kPi * random.Uniform();
  const double s = std::sqrt(std::max(0.0, 1.0 - z * z));
  return {s * std::cos(phi), s * std::sin(phi), z};
}

double MaxOf(const std::array<double, 3>& v) {
  return std::max({v[0], v[1], v[2]});
}

// The program with every dielectric's index inverted: the closure seen from
// the other side of its interface.
std::vector<float> Reversed(std::vector<float> code) {
  static constexpr std::size_t kLength[] = {1, 7, 12, 12, 2, 1, 4, 8, 1, 8, 12,
      1, 8, 12};
  for (std::size_t at = 0; at < code.size();) {
    const int op = int(code[at]);
    if (op <= 0 || op > 13) break;
    if (op == lotus::kOpDielectric) code[at + 1] = 1.0f / code[at + 1];
    at += kLength[op];
  }
  return code;
}

// Assertion 4: reciprocity of the reciprocal parts (section 4.3). f is the
// value over the cosine about the lobes' common normal, the shading normal.
// Across a solid's interface the reverse closure is seen from the other
// side, with every index inverted, in the frame flipped through the tangent
// plane, and f(wo, wi) / eta_o^2 = f(wi, wo) / eta_i^2 with eta_o = 1 and
// eta_i = eta (Veach, 1997, section 5.2).
double CheckReciprocity(const Composed& c, Result& r, const Target& t,
    std::uint64_t seed) {
  if (!c.reciprocal) return 0.0;
  const std::array<float, 3> wo_f = WoOf(c.cos_o);
  const Vec3 wo{wo_f[0], wo_f[1], wo_f[2]};
  bool solid = false;
  double eta = 1.0;
  for (const LobeInfo& lobe : c.piece.lobes) {
    if (lobe.type == lotus::kOpDielectric && !lobe.thin &&
        (lobe.scatter & lotus::kScatterTransmit) != 0) {
      solid = true;
      eta = lobe.eta;
    }
  }
  const std::vector<float> reverse = solid ? Reversed(c.code) : c.code;
  Random random(seed);
  double worst = 0.0;
  for (int i = 0; i < 64; ++i) {
    const Vec3 wi = UniformSphere(random);
    if (std::abs(wi.z) < 1e-3) continue;
    const double f1 = MaxOf(EvaluateCode(c.code, wo_f, wi).value) / std::abs(wi.z);
    double f2 = 0.0;
    if (wi.z > 0.0) {
      const std::array<float, 3> wi_f{float(wi.x), float(wi.y), float(wi.z)};
      f2 = MaxOf(EvaluateCode(c.code, wi_f, wo).value) / wo.z;
    } else {
      const std::array<float, 3> wo_r{float(wi.x), float(wi.y), float(-wi.z)};
      const Vec3 wi_r{wo.x, wo.y, -wo.z};
      f2 = MaxOf(EvaluateCode(reverse, wo_r, wi_r).value) / wo.z;
      if (solid) f2 /= eta * eta;
    }
    const double scale = std::max(f1, f2);
    if (scale < 1e-6) continue;
    const double error = std::abs(f1 - f2) / scale;
    worst = std::max(worst, error);
    // Float rounding limits a rough refraction's value to about 1e-2, as
    // BSDF API assertion 6 measures it.
    if (error > (wi.z > 0.0 ? 1e-4 : 1e-2)) {
      char text[192];
      std::snprintf(text, sizeof(text),
          "4: reciprocity f(wo, wi) %.6g, f(wi, wo) %.6g at wi (%.3f %.3f %.3f)",
          f1, f2, wi.x, wi.y, wi.z);
      Fail(r, t, text);
      break;
    }
  }
  return worst;
}

// Assertion 5: a layer's value is section 4.1's formula, the top's value
// plus the base's scaled by 1 - E_top(wo), at random direction pairs.
double CheckStructure(const Composed& c, Result& r, const Target& t,
    std::uint64_t seed) {
  if (!c.layered) return 0.0;
  const std::array<float, 3> wo = WoOf(c.cos_o);
  const std::vector<float> top = c.top.program.Code();
  const std::vector<float> base = c.base.program.Code();
  const std::array<double, 3> e_top = AlbedoOf(top, wo);
  Random random(seed);
  double worst = 0.0;
  for (int i = 0; i < 64; ++i) {
    const Vec3 wi = UniformSphere(random);
    const Evaluation whole = EvaluateCode(c.code, wo, wi);
    const Evaluation f_top = EvaluateCode(top, wo, wi);
    const Evaluation f_base = EvaluateCode(base, wo, wi);
    for (int k = 0; k < 3; ++k) {
      const double expected = f_top.value[k] +
          std::clamp(1.0 - e_top[k], 0.0, 1.0) * f_base.value[k];
      const double error = std::abs(whole.value[k] - expected) /
          std::max(std::abs(expected), 1e-3);
      worst = std::max(worst, error);
      if (error > 1e-4) {
        char text[192];
        std::snprintf(text, sizeof(text),
            "5: layer value %.6g, formula %.6g at wi (%.3f %.3f %.3f)",
            whole.value[k], expected, wi.x, wi.y, wi.z);
        Fail(r, t, text);
        return worst;
      }
    }
  }
  return worst;
}

// --- glTF PBR (docs/design/GLTF_PBR.md section 8.1, ---------------------------
// GLTF_PBR_EXTENSIONS.md section 7.2)
//
// The closure the scene pass builds for MaterialX's glTF PBR surface, through
// the shader's own builder and the BSDF API's dispatch: BSDF API section
// 7.3's assertions, a white furnace and the energy bound, the value against
// an independent evaluation of the node definition, the closure a stored
// reservoir surface rebuilds, and, with the extensions at their defaults,
// the core's closure bit for bit.

constexpr std::size_t kGltfFloats = 20;

struct Gltf {
  std::string colour;
  // The extensions' variant, empty for the core's grid.
  std::string variant;
  Rgb base{};
  float metallic = 0.0f;
  float roughness = 0.0f;
  float cos_o = 1.0f;
  double ior = 1.5;
  float specular = 1.0f;
  Rgb specular_color = kWhite;
  float transmission = 0.0f;
  float clearcoat = 0.0f;
  float clearcoat_roughness = 0.0f;
  double coat_tilt = 0.0;  // degrees, in the plane of incidence
  Rgb sheen_color{0.0f, 0.0f, 0.0f};
  float sheen_roughness = 0.0f;
  // The probe's ProbeGltfTerms order.
  std::array<float, kGltfFloats> material{};

  // The dielectric's reflectance at normal incidence, as the host computes
  // it from the index.
  double DielectricF0() const {
    const double root = (1.0 - ior) / (1.0 + ior);
    return root * root;
  }

  void Pack() {
    const Normal n = Tilted(coat_tilt);
    material = {base[0], base[1], base[2], roughness, metallic,
        float(DielectricF0()), specular, specular_color[0], specular_color[1],
        specular_color[2], transmission, clearcoat, clearcoat_roughness, n[0],
        n[1], n[2], sheen_color[0], sheen_color[1], sheen_color[2],
        sheen_roughness};
  }

  bool Core() const { return variant.empty(); }

  // A white furnace is promised: nothing coloured, and the coat untilted.
  bool Furnace() const {
    const bool grey_sheen =
        sheen_color[0] == sheen_color[1] && sheen_color[1] == sheen_color[2];
    const bool white_specular = specular_color[0] == 1.0f &&
        specular_color[1] == 1.0f && specular_color[2] == 1.0f;
    return colour == "white" && grey_sheen && white_specular &&
        coat_tilt == 0.0;
  }

  std::string Name() const {
    char text[192];
    std::snprintf(text, sizeof(text),
        "gltf-pbr %s%s%s metallic %.1f roughness %.1f cos_o %.2f",
        colour.c_str(), variant.empty() ? "" : " ", variant.c_str(), metallic,
        roughness, cos_o);
    return text;
  }
};

std::vector<Gltf> GltfGrid() {
  struct Colour {
    const char* name;
    Rgb value;
  };
  const Colour colours[] = {{"white", kWhite}, {"grey", {0.5f, 0.5f, 0.5f}},
      {"saturated", {0.9f, 0.3f, 0.05f}}};
  std::vector<Gltf> grid;
  // The core: every extension at its default.
  for (const Colour& colour : colours) {
    for (float metallic : {0.0f, 0.5f, 1.0f}) {
      for (float roughness : {0.0f, 0.1f, 0.3f, 0.6f, 1.0f}) {
        for (float cos_o : {1.0f, 0.7f, 0.3f, 0.05f}) {
          Gltf c;
          c.colour = colour.name;
          c.base = colour.value;
          c.metallic = metallic;
          c.roughness = roughness;
          c.cos_o = cos_o;
          c.Pack();
          grid.push_back(c);
        }
      }
    }
  }
  // Each extension alone, and all together.
  const Rgb saturated{0.9f, 0.3f, 0.05f};
  std::vector<Gltf> variants;
  const auto variant = [&](const char* name) -> Gltf& {
    Gltf c;
    c.variant = name;
    variants.push_back(c);
    return variants.back();
  };
  variant("ior 1").ior = 1.0;
  variant("ior 1.33").ior = 1.33;
  variant("ior 2.4").ior = 2.4;
  variant("specular 0").specular = 0.0f;
  variant("specular 0.5").specular = 0.5f;
  variant("specular colour").specular_color = {1.0f, 0.3f, 0.1f};
  {
    // A product above 1, which the definition clamps.
    Gltf& c = variant("specular colour clamped");
    c.ior = 2.4;
    c.specular_color = {8.0f, 1.0f, 0.25f};
  }
  variant("transmission 0.5").transmission = 0.5f;
  variant("transmission 1").transmission = 1.0f;
  variant("clearcoat 1").clearcoat = 1.0f;
  {
    Gltf& c = variant("clearcoat 0.5 rough 0.3");
    c.clearcoat = 0.5f;
    c.clearcoat_roughness = 0.3f;
  }
  {
    Gltf& c = variant("clearcoat 1 rough 1");
    c.clearcoat = 1.0f;
    c.clearcoat_roughness = 1.0f;
  }
  for (double tilt : {15.0, 45.0}) {
    char name[48];
    std::snprintf(name, sizeof(name), "clearcoat tilt %.0f", tilt);
    Gltf& c = variant(name);
    c.clearcoat = 1.0f;
    c.clearcoat_roughness = 0.3f;
    c.coat_tilt = tilt;
  }
  {
    Gltf& c = variant("sheen white");
    c.sheen_color = kWhite;
    c.sheen_roughness = 0.7f;
  }
  {
    Gltf& c = variant("sheen saturated");
    c.sheen_color = saturated;
    c.sheen_roughness = 0.3f;
  }
  {
    Gltf& c = variant("sheen half rough");
    c.sheen_color = {0.5f, 0.5f, 0.5f};
    c.sheen_roughness = 1.0f;
  }
  {
    Gltf& c = variant("all");
    c.ior = 1.8;
    c.specular = 0.8f;
    c.specular_color = {1.0f, 0.8f, 0.6f};
    c.transmission = 0.4f;
    c.clearcoat = 0.7f;
    c.clearcoat_roughness = 0.2f;
    c.coat_tilt = 10.0;
    c.sheen_color = {0.3f, 0.5f, 0.8f};
    c.sheen_roughness = 0.6f;
  }
  const Colour extension_colours[] = {{"white", kWhite},
      {"saturated", saturated}};
  for (const Gltf& v : variants) {
    for (const Colour& colour : extension_colours) {
      for (float metallic : {0.0f, 0.5f}) {
        for (float roughness : {0.1f, 0.6f}) {
          for (float cos_o : {1.0f, 0.3f, 0.05f}) {
            Gltf c = v;
            c.colour = colour.name;
            c.base = colour.value;
            c.metallic = metallic;
            c.roughness = roughness;
            c.cos_o = cos_o;
            c.Pack();
            grid.push_back(c);
          }
        }
      }
    }
  }
  return grid;
}

Evaluation EvaluateGltf(const Gltf& c, Vec3 wi, bool stored = false) {
  std::array<float, kGltfFloats> material = c.material;
  std::array<float, 3> wo = WoOf(c.cos_o);
  std::array<float, 3> direction{float(wi.x), float(wi.y), float(wi.z)};
  std::array<float, 4> result{};
  LotusProbeGltfEvaluate(material.data(), AlbedoData(), wo.data(),
      direction.data(), stored ? 1 : 0, result.data());
  return {{result[0], result[1], result[2]}, result[3]};
}

Sample DrawGltf(const Gltf& c, std::array<float, 3> u) {
  std::array<float, kGltfFloats> material = c.material;
  std::array<float, 3> wo = WoOf(c.cos_o);
  std::array<float, 9> result{};
  Sample s;
  s.success = LotusProbeGltfSample(material.data(), AlbedoData(), wo.data(),
      u.data(), result.data()) != 0;
  s.wi_float = {result[0], result[1], result[2]};
  s.wi = {result[0], result[1], result[2]};
  s.weight = {result[3], result[4], result[5]};
  s.pdf = result[6];
  s.delta = result[7] != 0.0f;
  s.transmitted = result[8] != 0.0f;
  return s;
}

double GltfAlpha(const Gltf& c) {
  return std::max(double(c.roughness) * c.roughness, double(kMinAlpha));
}

double GltfCoatAlpha(const Gltf& c) {
  return std::max(double(c.clearcoat_roughness) * c.clearcoat_roughness,
      double(kMinAlpha));
}

Target MakeGltfTarget(const Gltf& c) {
  Target t;
  t.name = c.Name();
  const std::array<float, 3> wo = WoOf(c.cos_o);
  t.wo = {wo[0], wo[1], wo[2]};
  t.evaluate = [&c](Vec3 wi) { return EvaluateGltf(c, wi); };
  t.draw = [&c](std::array<float, 3> u) { return DrawGltf(c, u); };
  t.mixture_ratio = true;
  t.alpha = GltfAlpha(c);
  const Vec3 mirror{-t.wo.x, -t.wo.y, t.wo.z};
  t.peaks.push_back(Psi(mirror));
  if (c.transmission > 0.0f) {
    t.peaks.push_back(Psi({mirror.x, mirror.y, -mirror.z}));
  }
  const Vec3 n = ToVec(Tilted(c.coat_tilt));
  if (c.clearcoat > 0.0f && Dot(t.wo, n) > 0.0) {
    t.alpha = std::min(t.alpha, GltfCoatAlpha(c));
    t.peaks.push_back(Psi(2.0 * Dot(t.wo, n) * n - t.wo));
  }
  t.statistics = t.alpha >= 0.01;
  return t;
}

// The furnace's tolerance: the compensated lobes' and each layer's table
// error.
constexpr double kGltfFurnace = 2.0 * kLayerFurnace + kCompensatedFurnace;

// The white furnace and the energy bound. A white base colour reflects or
// transmits everything at every metallic, transmission and specular weight,
// under any untilted coat and any grey sheen: every compensated lobe returns
// what it receives, and every layer passes on what its top does not reflect.
double CheckGltfEnergy(const Gltf& c, Result& r, const Target& t) {
  const bool furnace = c.Furnace();
  double worst = 0.0;
  for (int k = 0; k < 3; ++k) {
    const double a = r.albedo[k];
    const double noise = 5.0 * r.albedo_se[k];
    char text[160];
    if (furnace) {
      worst = std::max(worst, std::abs(a - 1.0));
      if (std::abs(a - 1.0) >
          (c.Core() ? kCompensatedFurnace : kGltfFurnace) + noise) {
        std::snprintf(text, sizeof(text), "furnace: albedo %.6f (se %.2g)", a,
            r.albedo_se[k]);
        Fail(r, t, text);
        break;
      }
    } else {
      worst = std::max(worst, a - 1.0);
      if (a > 1.0 + kBoundTolerance + noise) {
        std::snprintf(text, sizeof(text),
            "energy bound: albedo %.6f (se %.2g)", a, r.albedo_se[k]);
        Fail(r, t, text);
        break;
      }
    }
  }
  return worst;
}

// The unpolarized reflectance of a dielectric interface of relative index
// eta at the cosine c (Pharr et al., Physically Based Rendering, 4th
// edition, section 9.3).
double DielectricFresnel(double c, double eta) {
  c = std::clamp(c, 0.0, 1.0);
  const double sin2_t = (1.0 - c * c) / (eta * eta);
  if (sin2_t >= 1.0) return 1.0;
  const double ct = std::sqrt(1.0 - sin2_t);
  const double parallel = (eta * c - ct) / (eta * c + ct);
  const double perpendicular = (c - eta * ct) / (c + eta * ct);
  return 0.5 * (parallel * parallel + perpendicular * perpendicular);
}

// A GGX lobe of one alpha seen from one direction, in the frame about its
// normal, with its directional albedos by this file's own quadrature over
// the square of visible-normal sampling, not Lotus's tables: for a Fresnel
// of 1 (e1), of (1 - cos)^5 (e5) and of a dielectric (ed) of relative index
// `index` from wo's side, 1.5 unless stated, as an interface or a thin wall.
struct GgxOracle {
  double alpha = 1.0;
  Vec3 wo;
  double index = 1.5;
  bool thin = false;
  double e1 = 0.0;
  double e5 = 0.0;
  double ed = 0.0;

  using Triple = std::array<double, 3>;

  // A visible normal for wo (Dupuy and Benyoub, 2023) and the reflected
  // direction's weight G2 / G1, alone and times each Fresnel term; 0 below
  // the horizon.
  Triple Weight(double ux, double uy) const {
    const Vec3 o = Normalize({alpha * wo.x, alpha * wo.y, wo.z});
    const double phi = 2.0 * kPi * ux;
    const double z = (1.0 - uy) * (1.0 + o.z) - o.z;
    const double s = std::sqrt(std::clamp(1.0 - z * z, 0.0, 1.0));
    const Vec3 cap{s * std::cos(phi) + o.x, s * std::sin(phi) + o.y, z + o.z};
    const Vec3 h = Normalize({alpha * cap.x, alpha * cap.y, cap.z});
    const double c = Dot(wo, h);
    const Vec3 wi = 2.0 * c * h - wo;
    if (!(wi.z > 0.0) || !(c > 0.0)) return {0.0, 0.0, 0.0};
    const double lambda_o = SmithLambda(wo, alpha);
    const double weight =
        (1.0 + lambda_o) / (1.0 + lambda_o + SmithLambda(wi, alpha));
    const double reflectance = DielectricFresnel(c, index);
    return {weight, weight * std::pow(1.0 - c, 5.0),
        weight * (thin ? 2.0 * reflectance / (1.0 + reflectance)
                       : reflectance)};
  }

  Triple Rule(double x0, double x1, double y0, double y1) const {
    static constexpr double kNodes[4] = {-0.8611363115940526,
        -0.3399810435848563, 0.3399810435848563, 0.8611363115940526};
    static constexpr double kWeights[4] = {0.3478548451374538,
        0.6521451548625461, 0.6521451548625461, 0.3478548451374538};
    const double cx = 0.5 * (x0 + x1), hx = 0.5 * (x1 - x0);
    const double cy = 0.5 * (y0 + y1), hy = 0.5 * (y1 - y0);
    Triple sum{};
    for (int a = 0; a < 4; ++a) {
      for (int b = 0; b < 4; ++b) {
        const Triple w = Weight(cx + hx * kNodes[a], cy + hy * kNodes[b]);
        for (int k = 0; k < 3; ++k) sum[k] += kWeights[a] * kWeights[b] * w[k];
      }
    }
    for (double& v : sum) v *= hx * hy;
    return sum;
  }

  Triple Adaptive(double x0, double x1, double y0, double y1, Triple estimate,
      int depth) const {
    const double xm = 0.5 * (x0 + x1), ym = 0.5 * (y0 + y1);
    const Triple parts[4] = {Rule(x0, xm, y0, ym), Rule(xm, x1, y0, ym),
        Rule(x0, xm, ym, y1), Rule(xm, x1, ym, y1)};
    Triple fine{};
    bool converged = depth >= 1;
    const double tolerance = 1.0e-5 * (x1 - x0) * (y1 - y0);
    for (int k = 0; k < 3; ++k) {
      for (const Triple& part : parts) fine[k] += part[k];
      converged = converged && std::abs(fine[k] - estimate[k]) <= tolerance;
    }
    if (converged || depth >= 8) return fine;
    const double xs[3] = {x0, xm, x1}, ys[3] = {y0, ym, y1};
    Triple sum{};
    for (int j = 0; j < 2; ++j) {
      for (int i = 0; i < 2; ++i) {
        const Triple part = Adaptive(xs[i], xs[i + 1], ys[j], ys[j + 1],
            parts[2 * j + i], depth + 1);
        for (int k = 0; k < 3; ++k) sum[k] += part[k];
      }
    }
    return sum;
  }

  GgxOracle(double alpha_in, Vec3 wo_in, double index_in = 1.5,
      bool thin_in = false)
      : alpha(alpha_in), wo(wo_in), index(index_in), thin(thin_in) {
    if (!(wo.z > 0.0)) return;
    constexpr int kPanels = 4;
    const double h = 1.0 / kPanels;
    for (int i = 0; i < kPanels; ++i) {
      for (int j = 0; j < kPanels; ++j) {
        const double x0 = i * h, x1 = (i + 1) * h;
        const double y0 = j * h, y1 = (j + 1) * h;
        const Triple part = Adaptive(x0, x1, y0, y1, Rule(x0, x1, y0, y1), 0);
        e1 += part[0];
        e5 += part[1];
        ed += part[2];
      }
    }
  }

  // GGX reflection's D G2 / (4 cos_o), the f * cos(theta_i) of a Fresnel of
  // 1, and the cosine between wo and the half vector.
  double Reflection(Vec3 wi, double& cos_oh) const {
    cos_oh = 0.0;
    if (!(wi.z > 0.0) || !(wo.z > 0.0)) return 0.0;
    const Vec3 h = Normalize(wo + wi);
    cos_oh = Dot(wo, h);
    const double g2 =
        1.0 / (1.0 + SmithLambda(wo, alpha) + SmithLambda(wi, alpha));
    return GgxDistribution(h, alpha) * g2 / (4.0 * wo.z);
  }

  // With Schlick's Fresnel from f0 to f90.
  double Specular(double f0, double f90, Vec3 wi) const {
    double c = 0.0;
    const double reflection = Reflection(wi, c);
    return (f0 + (f90 - f0) * std::pow(std::clamp(1.0 - c, 0.0, 1.0), 5.0)) *
        reflection;
  }

  double Compensation(double f0) const { return 1.0 + f0 * (1.0 - e1) / e1; }

  // The directional albedo of the compensated Schlick lobe.
  double Albedo(double f0, double f90) const {
    return Compensation(f0) * (f0 * e1 + (f90 - f0) * e5);
  }
};

// The sheen's albedo for a white colour, by the midpoint rule over the
// hemisphere in (cos theta, phi).
double SheenValue(double roughness, Vec3 wo, Vec3 wi) {
  if (!(wi.z > 0.0) || !(wo.z > 0.0)) return 0.0;
  const Vec3 h = Normalize(wo + wi);
  const double inverse = 1.0 / roughness;
  const double sin2 = std::max(1.0 - h.z * h.z, 0.0);
  const double d =
      (2.0 + inverse) * std::pow(sin2, 0.5 * inverse) / (2.0 * kPi);
  return d * wi.z / (4.0 * (wi.z + wo.z - wi.z * wo.z));
}

double SheenAlbedo(double roughness, Vec3 wo) {
  constexpr int kCosines = 384;
  constexpr int kAzimuths = 384;
  double sum = 0.0;
  for (int i = 0; i < kCosines; ++i) {
    const double z = (i + 0.5) / kCosines;
    const double s = std::sqrt(1.0 - z * z);
    for (int j = 0; j < kAzimuths; ++j) {
      const double phi = 2.0 * kPi * (j + 0.5) / kAzimuths;
      sum += SheenValue(roughness, wo, {s * std::cos(phi), s * std::sin(phi), z});
    }
  }
  return sum * 2.0 * kPi / (double(kCosines) * kAzimuths);
}

// The node definition's closure, written from ND_gltf_pbr_surfaceshader
// 2.0.1's graph with iridescence and anisotropy at their defaults and the
// MaterialX specification's lobes, in double precision and sharing no code
// with the shaders:
//
//   layer(dielectric_bsdf(R, weight = clearcoat, 1.5),
//     layer(sheen_bsdf(max(sheen), sheen / max(sheen), sheen_roughness^2),
//       mix(layer(generalized_schlick(f0, f90),
//                 mix(oren_nayar_diffuse(base), transmission, transmission)),
//           generalized_schlick(base, 1), metallic)))
//
// with GGX, the height-correlated Smith term, Schlick's and the dielectric's
// Fresnel, multiple scattering compensation 1 + F0 (1 - E1) / E1, and each
// layer's 1 - E_top, in the readings the contract states: transmission is
// the reflection lobe mirrored through the tangent plane with a Fresnel of
// 1 (section 6.2), the dielectric's coloured top dims its base by its
// largest channel (section 6.3), the coat's alpha has Lotus's floor, a
// reflecting lobe sends nothing below the shading normal, and the sheen is
// normalized where its albedo exceeds 1.
struct GltfOracle {
  const Gltf& c;
  Vec3 wo;
  GgxOracle base;
  // The coat's frame: its normal, and the tangent in the plane of
  // incidence.
  Vec3 coat_normal;
  Vec3 coat_tangent;
  GgxOracle coat;
  double coat_scale = 0.0;
  double coat_dim = 0.0;
  double sheen_roughness = 1.0;
  double sheen_scale = 0.0;  // the normalization; 0 without a sheen
  double sheen_dim = 0.0;

  Vec3 ToCoat(Vec3 w) const {
    return {Dot(w, coat_tangent), w.y, Dot(w, coat_normal)};
  }

  static Vec3 CoatTangent(double degrees) {
    const double t = degrees * kPi / 180.0;
    return {std::cos(t), 0.0, -std::sin(t)};
  }

  GltfOracle(const Gltf& c_in, Vec3 wo_in)
      : c(c_in), wo(wo_in), base(GltfAlpha(c_in), wo_in),
        coat_normal(ToVec(Tilted(c_in.coat_tilt))),
        coat_tangent(CoatTangent(c_in.coat_tilt)),
        coat(GltfCoatAlpha(c_in),
            c_in.clearcoat > 0.0f ? ToCoat(wo_in) : Vec3{0.0, 0.0, -1.0}) {
    if (c.clearcoat > 0.0f && coat.wo.z > 0.0) {
      coat_scale = c.clearcoat * coat.Compensation(0.04);
      coat_dim = std::clamp(coat_scale * coat.ed, 0.0, 1.0);
    }
    const double sheen =
        std::max({c.sheen_color[0], c.sheen_color[1], c.sheen_color[2]});
    if (sheen > 0.0) {
      sheen_roughness =
          std::max(double(c.sheen_roughness) * c.sheen_roughness, 0.005);
      const double e = SheenAlbedo(sheen_roughness, wo);
      sheen_scale = e > 1.0 ? 1.0 / e : 1.0;
      sheen_dim = std::clamp(sheen * std::min(e, 1.0), 0.0, 1.0);
    }
  }

  // The dielectric reflection's f0 in channel k.
  double F0(int k) const {
    return std::min(c.specular_color[k] * c.DielectricF0(), 1.0) * c.specular;
  }

  double Value(int k, Vec3 wi) const {
    const double albedo = c.base[k];
    const bool up = wi.z > 0.0;
    const Vec3 mirrored{wi.x, wi.y, -wi.z};
    const double diffuse = up ? albedo * wi.z / kPi : 0.0;
    const double transmitted = up ? 0.0
        : albedo * base.Compensation(1.0) * base.Specular(1.0, 1.0, mirrored);
    double top = 0.0;
    for (int j = 0; j < 3; ++j) {
      top = std::max(top, base.Albedo(F0(j), c.specular));
    }
    const double dielectric =
        base.Compensation(F0(k)) * base.Specular(F0(k), c.specular, wi) +
        std::clamp(1.0 - top, 0.0, 1.0) *
            ((1.0 - c.transmission) * diffuse + c.transmission * transmitted);
    const double metal =
        base.Compensation(albedo) * base.Specular(albedo, 1.0, wi);
    double value = (1.0 - c.metallic) * dielectric + c.metallic * metal;
    value = (1.0 - sheen_dim) * value;
    if (sheen_scale > 0.0) {
      value += c.sheen_color[k] * sheen_scale *
          SheenValue(sheen_roughness, wo, wi);
    }
    value = (1.0 - coat_dim) * value;
    if (coat_scale > 0.0 && up) {
      double cos_oh = 0.0;
      const double reflection = coat.Reflection(ToCoat(wi), cos_oh);
      value += coat_scale * DielectricFresnel(cos_oh, 1.5) * reflection;
    }
    return value;
  }
};

// The oracle comparison's tolerance: the tables' interpolation error in
// the compensations and the layers' factors, relative to the value, and
// float rounding where the value is small.
constexpr double kOracleRelative = 5.0e-3;
constexpr double kOracleAbsolute = 2.0e-5;

// Whether single precision resolves a near-mirror lobe's value at wi: near
// its peak it does not resolve the half vector the distribution depends on.
bool GltfResolved(const Gltf& c, const GltfOracle& oracle, Vec3 wi) {
  const Vec3 up{wi.x, wi.y, std::abs(wi.z)};
  if (oracle.base.alpha < 0.01 &&
      GgxDistribution(Normalize(oracle.wo + up), oracle.base.alpha) > 10.0) {
    return false;
  }
  if (c.clearcoat > 0.0f && oracle.coat.alpha < 0.01 && oracle.coat.wo.z > 0.0) {
    const Vec3 local = oracle.ToCoat(wi);
    if (local.z > 0.0 && GgxDistribution(Normalize(oracle.coat.wo + local),
                             oracle.coat.alpha) > 10.0) {
      return false;
    }
  }
  return true;
}

// Returns the worst relative deviation from the oracle. Directions are
// uniform over the sphere and, where the lobes are wide enough for float
// arithmetic to resolve their peak, the closure's own samples.
double CheckGltfOracle(const Gltf& c, Result& r, const Target& t,
    std::uint64_t seed) {
  const GltfOracle oracle(c, t.wo);
  Random random(seed);
  double worst = 0.0;
  for (int i = 0; i < 96; ++i) {
    Vec3 wi = UniformSphere(random);
    if (i % 2 == 1 && t.alpha >= 0.01) {
      const Sample s = DrawGltf(c,
          {random.Uniform(), random.Uniform(), random.Uniform()});
      if (!s.success) continue;
      wi = s.wi;
    }
    if (!GltfResolved(c, oracle, wi)) continue;
    const Evaluation actual = EvaluateGltf(c, wi);
    for (int k = 0; k < 3; ++k) {
      const double expected = oracle.Value(k, wi);
      const double error = std::abs(actual.value[k] - expected);
      const double allowed =
          kOracleRelative * std::abs(expected) + kOracleAbsolute;
      worst = std::max(worst,
          error / std::max(std::abs(expected), kOracleAbsolute / kOracleRelative));
      if (error > allowed) {
        char text[224];
        std::snprintf(text, sizeof(text),
            "oracle: value %.6g, definition %.6g at wi (%.4f %.4f %.4f)",
            actual.value[k], expected, wi.x, wi.y, wi.z);
        Fail(r, t, text);
        return worst;
      }
    }
  }
  return worst;
}

// A stored surface's closure: rebuilt from the terms as the surface packs
// them, it has the original's value and density. The coat's normal is
// stored by two of its components, so a near-mirror coat's value is
// compared away from its peak.
double CheckGltfStored(const Gltf& c, Result& r, const Target& t,
    std::uint64_t seed) {
  const GltfOracle oracle(c, t.wo);
  Random random(seed);
  double worst = 0.0;
  for (int i = 0; i < 64; ++i) {
    Vec3 wi = UniformSphere(random);
    if (i % 2 == 1) {
      const Sample s = DrawGltf(c,
          {random.Uniform(), random.Uniform(), random.Uniform()});
      if (!s.success) continue;
      wi = s.wi;
    }
    if (c.coat_tilt != 0.0 && !GltfResolved(c, oracle, wi)) continue;
    const Evaluation built = EvaluateGltf(c, wi);
    const Evaluation stored = EvaluateGltf(c, wi, true);
    double error = std::abs(stored.pdf - built.pdf) /
        std::max(std::abs(built.pdf), 1.0e-6);
    for (int k = 0; k < 3; ++k) {
      error = std::max(error, std::abs(stored.value[k] - built.value[k]) /
          std::max(std::abs(built.value[k]), 1.0e-6));
    }
    worst = std::max(worst, error);
    if (error > (c.coat_tilt != 0.0 ? 1.0e-4 : 1.0e-5)) {
      char text[224];
      std::snprintf(text, sizeof(text),
          "stored: value %.6g pdf %.6g, built %.6g %.6g at wi (%.4f %.4f %.4f)",
          stored.value[0], stored.pdf, built.value[0], built.pdf, wi.x, wi.y,
          wi.z);
      Fail(r, t, text);
      return worst;
    }
  }
  return worst;
}

// With every extension at its default the closure is the core's: at most
// its three lobes, and bit for bit the value and density of
//
//   mix(layer(generalized_schlick(0.04, 1), oren_nayar_diffuse(base)),
//       generalized_schlick(base, 1), metallic)
//
// built from the composed closure's own operations.
void CheckGltfDefaults(const Gltf& c, Result& r, const Target& t,
    std::uint64_t seed) {
  if (!c.Core()) return;
  std::array<float, kGltfFloats> material = c.material;
  std::array<float, 3> wo = WoOf(c.cos_o);
  const int lobes =
      LotusProbeGltfLobes(material.data(), AlbedoData(), wo.data());
  if (lobes > 3) {
    char text[96];
    std::snprintf(text, sizeof(text), "defaults: %d lobes", lobes);
    Fail(r, t, text);
    return;
  }
  const float alpha = c.roughness * c.roughness;
  lotus::Program core;
  core.Schlick({0.04f, 0.04f, 0.04f}, kWhite, alpha, true)
      .Lambert(c.base)
      .Layer()
      .Schlick(c.base, kWhite, alpha, true)
      .Mix(c.metallic);
  const std::vector<float> code = core.Code();
  Random random(seed);
  for (int i = 0; i < 64; ++i) {
    Vec3 wi = UniformSphere(random);
    if (i % 2 == 1) {
      const Sample s = DrawGltf(c,
          {random.Uniform(), random.Uniform(), random.Uniform()});
      if (!s.success) continue;
      wi = s.wi;
    }
    const Evaluation actual = EvaluateGltf(c, wi);
    const Evaluation expected = EvaluateCode(code, wo, wi);
    // The probe returns floats: equal doubles are equal floats.
    if (actual.value[0] != expected.value[0] ||
        actual.value[1] != expected.value[1] ||
        actual.value[2] != expected.value[2] || actual.pdf != expected.pdf) {
      char text[224];
      std::snprintf(text, sizeof(text),
          "defaults: value %.9g pdf %.9g, core %.9g %.9g at wi (%.4f %.4f %.4f)",
          actual.value[0], actual.pdf, expected.value[0], expected.pdf, wi.x,
          wi.y, wi.z);
      Fail(r, t, text);
      return;
    }
  }
}

// --- Standard Surface (docs/design/STANDARD_SURFACE.md section 7) ------------
//
// The lobes the model adds, alone, as composed configurations; then the
// closure the scene pass builds for MaterialX's Standard Surface, through the
// shader's own builder and the BSDF API's dispatch: BSDF API section 7.3's
// assertions, a white furnace and the energy bound, the value against an
// independent evaluation of the node definition, and the closure a stored
// reservoir surface rebuilds.

// Gulbrandsen's artist-friendly complex index for a reflectance r at normal
// incidence and an edge colour g, as MaterialX's artistic_ior has it.
void ArtisticIor(double reflectivity, double edge, double& n, double& k) {
  const double r = std::clamp(reflectivity, 0.0, 0.99);
  const double root = std::sqrt(r);
  const double n_min = (1.0 - r) / (1.0 + r);
  const double n_max = (1.0 + root) / (1.0 - root);
  n = edge * n_min + (1.0 - edge) * n_max;
  k = std::sqrt(std::max(
      ((n + 1.0) * (n + 1.0) * r - (n - 1.0) * (n - 1.0)) / (1.0 - r), 0.0));
}

// The unpolarized reflectance of a conductor of index n + i k at the cosine
// c (Pharr et al., Physically Based Rendering, 4th edition, section 9.3).
double ConductorFresnel(double c, double n, double k) {
  c = std::clamp(c, 0.0, 1.0);
  const double c2 = c * c, s2 = 1.0 - c2;
  const double n2 = n * n, k2 = k * k;
  const double t0 = n2 - k2 - s2;
  const double a2b2 = std::sqrt(t0 * t0 + 4.0 * n2 * k2);
  const double t1 = a2b2 + c2;
  const double a = std::sqrt(std::max(0.5 * (a2b2 + t0), 0.0));
  const double t2 = 2.0 * a * c;
  const double rs = (t1 - t2) / (t1 + t2);
  const double t3 = c2 * a2b2 + s2 * s2;
  const double t4 = t2 * s2;
  const double rp = rs * (t3 - t4) / (t3 + t4);
  return 0.5 * (rp + rs);
}

Piece OrenNayar(Rgb color, float roughness) {
  Piece p;
  p.program.OrenNayar(color, roughness);
  p.lobes.push_back({lotus::kOpLambert, 1.0, 1.0, 0, false, false,
      ToVec(lotus::kShadingNormal)});
  return p;
}

Piece Conductor(Rgb reflectivity, Rgb edge, float roughness, bool compensate) {
  Rgb n{}, k{};
  for (int c = 0; c < 3; ++c) {
    double nc = 0.0, kc = 0.0;
    ArtisticIor(reflectivity[c], edge[c], nc, kc);
    n[c] = float(nc);
    k[c] = float(kc);
  }
  Piece p;
  const float alpha = roughness * roughness;
  p.program.Conductor(n, k, alpha, compensate);
  p.lobes.push_back({lotus::kOpConductor,
      std::max(double(alpha), double(kMinAlpha)), 1.0, lotus::kScatterReflect,
      false, false, ToVec(lotus::kShadingNormal)});
  return p;
}

// The loss of a refraction without a Fresnel term, by roughness, fixed from
// the deterministic run (the report records the measured values): single
// scattering's, and on leaving a solid what total internal reflection at a
// microfacet keeps.
double RefractionLossBound(float roughness, bool leaving) {
  if (leaving) return 1.0;
  if (roughness < 0.05f) return 0.01;
  return LossBound(roughness);
}

// The lobes Standard Surface adds, alone, each at every outgoing cosine.
std::vector<Composed> LobeGrid() {
  const float cosines[] = {1.0f, 0.7f, 0.3f, 0.05f};
  std::vector<Composed> base;
  const auto add = [&](std::string family, std::string label, Piece piece,
                       Energy energy, double tolerance, bool reciprocal,
                       float roughness) {
    Composed c;
    c.family = std::move(family);
    c.label = std::move(label);
    c.piece = std::move(piece);
    c.energy = energy;
    c.tolerance = tolerance;
    c.reciprocal = reciprocal;
    c.roughness = roughness;
    base.push_back(std::move(c));
  };
  char text[160];
  for (float sigma : {0.3f, 0.6f, 1.0f}) {
    std::snprintf(text, sizeof(text), "roughness %.1f", sigma);
    add("oren-nayar", std::string(text) + " white", OrenNayar(kWhite, sigma),
        Energy::kBound, kBoundTolerance, true, sigma);
  }
  struct Metal {
    const char* name;
    Rgb reflectivity, edge;
  };
  const Metal metals[] = {{"white", kWhite, kWhite},
      {"copper white edge", {0.95f, 0.64f, 0.54f}, kWhite},
      {"grey tinted edge", {0.5f, 0.5f, 0.5f}, {1.0f, 0.4f, 0.1f}}};
  for (const Metal& metal : metals) {
    for (float r : {0.1f, 0.6f}) {
      std::snprintf(text, sizeof(text), "%s roughness %.1f", metal.name, r);
      add("conductor", std::string(text) + " compensated",
          Conductor(metal.reflectivity, metal.edge, r, true), Energy::kBound,
          kBoundTolerance, false, r);
      add("conductor-uncompensated", text,
          Conductor(metal.reflectivity, metal.edge, r, false), Energy::kBound,
          kBoundTolerance, true, r);
    }
  }
  for (float r : {0.0f, 0.1f, 0.3f, 1.0f}) {
    for (float eta : {1.5f, 1.0f / 1.5f, 2.4f}) {
      std::snprintf(text, sizeof(text), "roughness %.1f eta %.3f", r, eta);
      add("refraction", text,
          Dielectric(eta, kWhite, r, lotus::kScatterRefract, false, false),
          Energy::kLoss, RefractionLossBound(r, eta < 1.0f),
          r * r >= kMinAlpha, r);
    }
    std::snprintf(text, sizeof(text), "roughness %.1f thin", r);
    add("refraction", text,
        Dielectric(1.5f, kWhite, r, lotus::kScatterRefract, true, false),
        Energy::kLoss, LossBound(r), r * r >= kMinAlpha, r);
  }
  std::vector<Composed> grid;
  for (const Composed& c : base) {
    for (float cos_o : cosines) {
      Composed at = c;
      at.cos_o = cos_o;
      at.code = at.piece.program.Code();
      grid.push_back(std::move(at));
    }
  }
  return grid;
}

// Oren-Nayar at roughness 0 is the Lambert lobe, bit for bit.
int CheckOrenNayarZero() {
  const std::vector<float> rough = OrenNayar(kTint, 0.0f).program.Code();
  const std::vector<float> flat = Lambert(kTint).program.Code();
  Random random(0x0A7E5ull);
  for (int i = 0; i < 256; ++i) {
    const Vec3 wi = UniformSphere(random);
    const std::array<float, 3> wo = WoOf(float(0.05 + 0.95 * random.Uniform()));
    const Evaluation a = EvaluateCode(rough, wo, wi);
    const Evaluation b = EvaluateCode(flat, wo, wi);
    if (a.value[0] != b.value[0] || a.value[1] != b.value[1] ||
        a.value[2] != b.value[2] || a.pdf != b.pdf) {
      std::printf("FAIL oren-nayar: roughness 0 is not Lambert at wi "
          "(%.4f %.4f %.4f)\n", wi.x, wi.y, wi.z);
      return 1;
    }
  }
  return 0;
}

constexpr std::size_t kStandardFloats = 35;

struct Standard {
  std::string colour;
  std::string variant;
  float base = 1.0f;
  Rgb base_color = kWhite;
  float diffuse_roughness = 0.0f;
  float metalness = 0.0f;
  float specular = 1.0f;
  Rgb specular_color = kWhite;
  float roughness = 0.2f;
  double ior = 1.5;
  float transmission = 0.0f;
  Rgb transmission_color = kWhite;
  float extra_roughness = 0.0f;
  bool thin = false;
  bool entering = true;
  float sheen = 0.0f;
  Rgb sheen_color = kWhite;
  float sheen_roughness = 0.3f;
  float coat = 0.0f;
  Rgb coat_color = kWhite;
  float coat_roughness = 0.1f;
  double coat_ior = 1.5;
  double coat_tilt = 0.0;  // degrees, in the plane of incidence
  float affect_color = 0.0f;
  float affect_roughness = 0.0f;
  float cos_o = 1.0f;
  // The variant fixes the roughness; the grid does not vary it.
  bool fixed_roughness = false;
  std::array<float, kStandardFloats> material{};

  void Pack() {
    const Normal n = Tilted(coat_tilt);
    material = {base, base_color[0], base_color[1], base_color[2],
        diffuse_roughness, metalness, specular, specular_color[0],
        specular_color[1], specular_color[2], roughness, float(ior),
        transmission, transmission_color[0], transmission_color[1],
        transmission_color[2], extra_roughness, thin ? 1.0f : 0.0f,
        entering ? 1.0f : 0.0f, sheen, sheen_color[0], sheen_color[1],
        sheen_color[2], sheen_roughness, coat, coat_color[0], coat_color[1],
        coat_color[2], coat_roughness, float(coat_ior), n[0], n[1], n[2],
        affect_color, affect_roughness};
  }

  // Section 3's derived inputs.
  double Roughen() const {
    return double(affect_roughness) * coat * coat_roughness;
  }
  double MainRoughness() const {
    return roughness + (1.0 - roughness) * Roughen();
  }
  bool Smooth() const { return MainRoughness() * MainRoughness() < kMinAlpha; }
  double Alpha() const {
    return std::max(MainRoughness() * MainRoughness(), double(kMinAlpha));
  }
  double AlphaT() const {
    const double r =
        std::clamp(double(roughness) + double(extra_roughness), 0.0, 1.0);
    const double mixed = r + (1.0 - r) * Roughen();
    return mixed * mixed;
  }
  double CoatAlpha() const {
    return std::max(double(coat_roughness) * coat_roughness, double(kMinAlpha));
  }
  double Eta() const { return thin || entering ? ior : 1.0 / ior; }
  bool Transmits() const { return transmission > 0.0f && metalness < 1.0f; }
  // The refraction is a delta: below the alpha floor, or index-matched.
  bool DeltaThrough() const {
    return AlphaT() < kMinAlpha || (!thin && ior == 1.0);
  }

  bool Grey(const Rgb& c) const { return c[0] == c[1] && c[1] == c[2]; }
  bool White(const Rgb& c) const {
    return c[0] == 1.0f && c[1] == 1.0f && c[2] == 1.0f;
  }

  // Nothing absorbs: a white base at full weight, white tints, the coat
  // untilted. The metal's share is held to the definition's 0.99.
  bool Lossless() const {
    return colour == "white" && base == 1.0f && White(specular_color) &&
        White(coat_color) && White(transmission_color) &&
        (sheen == 0.0f || White(sheen_color)) && coat_tilt == 0.0 &&
        diffuse_roughness == 0.0f;
  }
  // The share that refracts through a rough solid's interface loses energy:
  // single scattering's and, on leaving, total internal reflection's.
  bool RoughSolidRefraction() const {
    return Transmits() && !thin && !DeltaThrough();
  }
  // A specular weight below 1 on leaving: beyond the critical angle the
  // rest has no direction (section 6.3).
  bool PartialInside() const {
    return Transmits() && !thin && !entering && specular < 1.0f;
  }
  bool Furnace() const {
    return Lossless() && !RoughSolidRefraction() && !PartialInside();
  }

  std::string Name() const {
    char text[224];
    std::snprintf(text, sizeof(text),
        "standard-surface %s%s%s metalness %.1f roughness %.1f cos_o %.2f",
        colour.c_str(), variant.empty() ? "" : " ", variant.c_str(), metalness,
        roughness, cos_o);
    return text;
  }
};

std::vector<Standard> StandardGrid() {
  struct Colour {
    const char* name;
    Rgb value;
  };
  const Rgb saturated{0.9f, 0.3f, 0.05f};
  const Colour colours[] = {{"white", kWhite}, {"grey", {0.5f, 0.5f, 0.5f}},
      {"saturated", saturated}};
  std::vector<Standard> grid;
  // The base: every other input at the definition's default.
  for (const Colour& colour : colours) {
    for (float metalness : {0.0f, 0.5f, 1.0f}) {
      for (float roughness : {0.0f, 0.1f, 0.3f, 0.6f, 1.0f}) {
        for (float cos_o : {1.0f, 0.3f, 0.05f}) {
          Standard c;
          c.colour = colour.name;
          c.base_color = colour.value;
          c.metalness = metalness;
          c.roughness = roughness;
          c.cos_o = cos_o;
          c.Pack();
          grid.push_back(c);
        }
      }
    }
  }
  std::vector<Standard> variants;
  const auto variant = [&](const char* name) -> Standard& {
    Standard c;
    c.variant = name;
    variants.push_back(c);
    return variants.back();
  };
  variant("base 0.5").base = 0.5f;
  variant("diffuse roughness 1").diffuse_roughness = 1.0f;
  variant("specular 0").specular = 0.0f;
  {
    Standard& c = variant("specular 0.5 tinted");
    c.specular = 0.5f;
    c.specular_color = {1.0f, 0.3f, 0.1f};
  }
  variant("ior 1").ior = 1.0;
  variant("ior 1.33").ior = 1.33;
  variant("ior 2.4").ior = 2.4;
  {
    Standard& c = variant("metal tinted edge");
    c.metalness = 1.0f;
    c.specular_color = {1.0f, 0.4f, 0.1f};
  }
  for (bool entering : {true, false}) {
    Standard& c = variant(entering ? "glass entering" : "glass leaving");
    c.transmission = 1.0f;
    c.entering = entering;
  }
  for (bool entering : {true, false}) {
    Standard& c =
        variant(entering ? "smooth glass entering" : "smooth glass leaving");
    c.transmission = 1.0f;
    c.entering = entering;
    c.roughness = 0.0f;
    c.fixed_roughness = true;
  }
  {
    Standard& c = variant("smooth thin wall");
    c.transmission = 1.0f;
    c.thin = true;
    c.roughness = 0.0f;
    c.fixed_roughness = true;
  }
  {
    Standard& c = variant("glass half tinted");
    c.transmission = 0.5f;
    c.transmission_color = {0.9f, 0.7f, 0.4f};
  }
  {
    Standard& c = variant("thin wall");
    c.transmission = 1.0f;
    c.thin = true;
  }
  {
    Standard& c = variant("glass extra roughness 0.3");
    c.transmission = 1.0f;
    c.extra_roughness = 0.3f;
  }
  {
    Standard& c = variant("thin wall extra roughness -0.2");
    c.transmission = 1.0f;
    c.thin = true;
    c.extra_roughness = -0.2f;
  }
  {
    Standard& c = variant("glass specular 0.5");
    c.transmission = 1.0f;
    c.specular = 0.5f;
  }
  {
    Standard& c = variant("glass index 1");
    c.transmission = 1.0f;
    c.ior = 1.0;
  }
  variant("sheen 1").sheen = 1.0f;
  {
    Standard& c = variant("sheen 0.5 coloured roughness 0.1");
    c.sheen = 0.5f;
    c.sheen_color = saturated;
    c.sheen_roughness = 0.1f;
  }
  {
    Standard& c = variant("sheen 1 roughness 1");
    c.sheen = 1.0f;
    c.sheen_roughness = 1.0f;
  }
  variant("coat 1").coat = 1.0f;
  {
    Standard& c = variant("coat 0.5 roughness 0.3 index 1.8 tinted");
    c.coat = 0.5f;
    c.coat_roughness = 0.3f;
    c.coat_ior = 1.8;
    c.coat_color = {0.9f, 0.5f, 0.2f};
  }
  {
    Standard& c = variant("coat 1 roughness 1 index 1.3");
    c.coat = 1.0f;
    c.coat_roughness = 1.0f;
    c.coat_ior = 1.3;
  }
  {
    Standard& c = variant("coat 1 smooth over metal");
    c.coat = 1.0f;
    c.coat_roughness = 0.0f;
    c.metalness = 1.0f;
  }
  for (double tilt : {15.0, 45.0}) {
    char name[48];
    std::snprintf(name, sizeof(name), "coat tilt %.0f", tilt);
    Standard& c = variant(name);
    c.coat = 1.0f;
    c.coat_roughness = 0.3f;
    c.coat_tilt = tilt;
  }
  {
    Standard& c = variant("coat effects");
    c.coat = 1.0f;
    c.coat_roughness = 0.5f;
    c.affect_color = 1.0f;
    c.affect_roughness = 1.0f;
  }
  {
    Standard& c = variant("all");
    c.base = 0.9f;
    c.diffuse_roughness = 0.4f;
    c.metalness = 0.3f;
    c.specular = 0.8f;
    c.specular_color = {1.0f, 0.8f, 0.6f};
    c.ior = 1.8;
    c.transmission = 0.4f;
    c.transmission_color = {0.8f, 0.9f, 1.0f};
    c.extra_roughness = 0.1f;
    c.sheen = 0.6f;
    c.sheen_color = {0.3f, 0.5f, 0.8f};
    c.sheen_roughness = 0.5f;
    c.coat = 0.7f;
    c.coat_color = {1.0f, 0.9f, 0.7f};
    c.coat_roughness = 0.2f;
    c.coat_ior = 1.6;
    c.coat_tilt = 10.0;
    c.affect_color = 0.5f;
    c.affect_roughness = 0.5f;
  }
  const Colour variant_colours[] = {{"white", kWhite}, {"saturated", saturated}};
  for (const Standard& v : variants) {
    for (const Colour& colour : variant_colours) {
      for (float roughness : {0.1f, 0.6f}) {
        if (v.fixed_roughness && roughness != 0.1f) continue;
        for (float cos_o : {1.0f, 0.3f, 0.05f}) {
          Standard c = v;
          c.colour = colour.name;
          c.base_color = colour.value;
          if (!v.fixed_roughness) c.roughness = roughness;
          c.cos_o = cos_o;
          c.Pack();
          grid.push_back(c);
        }
      }
    }
  }
  return grid;
}

enum class StandardLayout { Fixed, Stored, Compact };

Evaluation EvaluateStandard(const Standard& c, Vec3 wi,
    StandardLayout layout = StandardLayout::Fixed) {
  std::array<float, kStandardFloats> material = c.material;
  std::array<float, 3> wo = WoOf(c.cos_o);
  std::array<float, 3> direction{float(wi.x), float(wi.y), float(wi.z)};
  std::array<float, 4> result{};
  LotusProbeStandardEvaluate(material.data(), AlbedoData(), wo.data(),
      direction.data(), static_cast<int>(layout), result.data());
  return {{result[0], result[1], result[2]}, result[3]};
}

Sample DrawStandard(const Standard& c, std::array<float, 3> u) {
  std::array<float, kStandardFloats> material = c.material;
  std::array<float, 3> wo = WoOf(c.cos_o);
  std::array<float, 9> result{};
  Sample s;
  s.success = LotusProbeStandardSample(material.data(), AlbedoData(),
      wo.data(), u.data(), result.data()) != 0;
  s.wi_float = {result[0], result[1], result[2]};
  s.wi = {result[0], result[1], result[2]};
  s.weight = {result[3], result[4], result[5]};
  s.pdf = result[6];
  s.delta = result[7] != 0.0f;
  s.transmitted = result[8] != 0.0f;
  return s;
}

Target MakeStandardTarget(const Standard& c) {
  Target t;
  t.name = c.Name();
  const std::array<float, 3> wo = WoOf(c.cos_o);
  t.wo = {wo[0], wo[1], wo[2]};
  t.evaluate = [&c](Vec3 wi) { return EvaluateStandard(c, wi); };
  t.draw = [&c](std::array<float, 3> u) { return DrawStandard(c, u); };
  t.mixture_ratio = true;
  t.alpha = c.Alpha();
  const Vec3 normal{0.0, 0.0, 1.0};
  const Vec3 mirror{-t.wo.x, -t.wo.y, t.wo.z};
  t.peaks.push_back(Psi(mirror));
  if (c.Transmits()) {
    Vec3 through{mirror.x, mirror.y, -mirror.z};
    bool has_through = true;
    if (!c.thin) {
      has_through = Refract(t.wo, normal, c.Eta(), through);
      t.transmit_energy = c.Eta() * c.Eta();
    }
    if (c.DeltaThrough()) {
      if (c.thin) through = -1.0 * t.wo;
      if (has_through) t.delta_directions.push_back(through);
    } else {
      t.alpha = std::min(t.alpha, c.AlphaT());
      if (has_through) t.peaks.push_back(Psi(through));
    }
  }
  const Vec3 n = ToVec(Tilted(c.coat_tilt));
  if (c.coat > 0.0f && Dot(t.wo, n) > 0.0) {
    t.alpha = std::min(t.alpha, c.CoatAlpha());
    t.peaks.push_back(Psi(2.0 * Dot(t.wo, n) * n - t.wo));
  }
  t.statistics = t.alpha >= 0.01;
  return t;
}

// The furnace's tolerance: the compensated lobes' and each of three layers'
// table error. The metal's share may fall short by the definition's clamp
// of its reflectivity at 0.99 and by its Fresnel term's dip before grazing.
constexpr double kStandardFurnace = 3.0 * kLayerFurnace + kCompensatedFurnace;
constexpr double kStandardMetalShortfall = 0.02;

// The white furnace and the energy bound. Returns the deviation from 1 of a
// furnace configuration, and otherwise the loss.
double CheckStandardEnergy(const Standard& c, Result& r, const Target& t) {
  const bool furnace = c.Furnace();
  double worst = 0.0;
  for (int k = 0; k < 3; ++k) {
    const double a = r.albedo[k];
    const double noise = 5.0 * r.albedo_se[k];
    char text[160];
    if (a > 1.0 + (furnace ? kStandardFurnace : kBoundTolerance) + noise) {
      std::snprintf(text, sizeof(text), "energy bound: albedo %.6f (se %.2g)",
          a, r.albedo_se[k]);
      Fail(r, t, text);
      break;
    }
    if (!furnace) {
      worst = std::max(worst, 1.0 - a);
      continue;
    }
    worst = std::max(worst, std::abs(a - 1.0));
    const double shortfall = kStandardMetalShortfall * c.metalness;
    if (1.0 - a > kStandardFurnace + shortfall + noise) {
      std::snprintf(text, sizeof(text), "furnace: albedo %.6f (se %.2g)", a,
          r.albedo_se[k]);
      Fail(r, t, text);
      break;
    }
  }
  return worst;
}

// The node definition's closure, written from
// ND_standard_surface_surfaceshader 1.0.1's graph with anisotropy, subsurface
// and thin film at their defaults and the MaterialX specification's lobes,
// in double precision and sharing no code with the shaders:
//
//   layer(dielectric_bsdf(R, coat, coat_IOR),
//     mix(layer(dielectric_bsdf(R, specular, specular_IOR),
//               mix(layer(sheen_bsdf, oren_nayar_diffuse),
//                   dielectric_bsdf(T), transmission)),
//         conductor_bsdf(artistic_ior), metalness) * mix(1, coat_color, coat))
//
// with GGX, the height-correlated Smith term, the dielectric's and the
// conductor's Fresnel terms, multiple scattering compensation
// 1 + F0 (1 - E1) / E1 and each layer's 1 - E_top, in the readings the
// contract states: the refraction has no Fresnel term of its own and takes
// what the reflection's albedo leaves (section 6.3), a smooth interface's
// albedo is its Fresnel reflectance, the reflecting lobes' alpha has Lotus's
// floor, a rough thin wall's transmission is the compensated mirrored lobe,
// a reflecting lobe sends nothing below the shading normal, and the sheen is
// normalized where its albedo exceeds 1.
struct StandardOracle {
  const Standard& c;
  Vec3 wo;
  GgxOracle base;
  Vec3 coat_normal;
  Vec3 coat_tangent;
  GgxOracle coat;
  // A rough thin wall's transmission lobe.
  GgxOracle through;
  double specular_scale = 0.0;  // the weight times the compensation
  double specular_dim = 0.0;
  double coat_scale = 0.0;
  double coat_dim = 0.0;
  double sheen_roughness = 1.0;
  double sheen_scale = 0.0;
  double sheen_dim = 0.0;
  std::array<double, 3> n{}, k{}, diffuse{};

  Vec3 ToCoat(Vec3 w) const {
    return {Dot(w, coat_tangent), w.y, Dot(w, coat_normal)};
  }

  double Interface(double cosine) const {
    const double r = DielectricFresnel(cosine, c.Eta());
    return c.thin ? 2.0 * r / (1.0 + r) : r;
  }

  static Vec3 Below() { return {0.0, 0.0, -1.0}; }

  StandardOracle(const Standard& c_in, Vec3 wo_in)
      : c(c_in), wo(wo_in), base(c_in.Alpha(), wo_in, c_in.Eta(), c_in.thin),
        coat_normal(ToVec(Tilted(c_in.coat_tilt))),
        coat_tangent(GltfOracle::CoatTangent(c_in.coat_tilt)),
        coat(c_in.CoatAlpha(), c_in.coat > 0.0f ? ToCoat(wo_in) : Below(),
            c_in.coat_ior, false),
        through(std::max(c_in.AlphaT(), double(kMinAlpha)),
            c_in.thin && c_in.Transmits() && !c_in.DeltaThrough() ? wo_in
                                                                  : Below()) {
    if (c.specular > 0.0f && c.ior != 1.0) {
      if (c.Smooth()) {
        specular_scale = c.specular;
        specular_dim = std::clamp(c.specular * Interface(wo.z), 0.0, 1.0);
      } else {
        specular_scale = c.specular * base.Compensation(Interface(1.0));
        specular_dim = std::clamp(specular_scale * base.ed, 0.0, 1.0);
      }
    }
    if (c.coat > 0.0f && c.coat_ior != 1.0 && coat.wo.z > 0.0) {
      coat_scale =
          c.coat * coat.Compensation(DielectricFresnel(1.0, c.coat_ior));
      coat_dim = std::clamp(coat_scale * coat.ed, 0.0, 1.0);
    }
    if (c.sheen > 0.0f) {
      sheen_roughness = std::max(double(c.sheen_roughness), 0.005);
      const double e = SheenAlbedo(sheen_roughness, wo);
      sheen_scale = c.sheen * (e > 1.0 ? 1.0 / e : 1.0);
      sheen_dim = std::clamp(c.sheen * std::min(e, 1.0), 0.0, 1.0);
    }
    const double gamma =
        1.0 + std::clamp(double(c.coat), 0.0, 1.0) * c.affect_color;
    for (int j = 0; j < 3; ++j) {
      ArtisticIor(double(c.base) * c.base_color[j],
          std::clamp(double(c.specular) * c.specular_color[j], 0.0, 1.0), n[j],
          k[j]);
      diffuse[j] = c.base * std::pow(double(c.base_color[j]), gamma);
    }
  }

  // Walter et al.'s rough refraction without its Fresnel term, in radiance
  // mode: f * |cos(theta_i)| toward wi.z < 0.
  double Refraction(Vec3 wi) const {
    const double alpha = c.AlphaT();
    const double eta = c.Eta();
    Vec3 h = Normalize(wo + eta * wi);
    if (h.z < 0.0) h = -1.0 * h;
    const double cos_oh = Dot(wo, h), cos_ih = Dot(wi, h);
    if (!(cos_oh > 0.0) || !(cos_ih < 0.0)) return 0.0;
    const double denominator = cos_ih + cos_oh / eta;
    const double g2 =
        1.0 / (1.0 + SmithLambda(wo, alpha) + SmithLambda(wi, alpha));
    return GgxDistribution(h, alpha) * g2 * cos_oh * -cos_ih /
        (wo.z * denominator * denominator) / (eta * eta);
  }

  double Value(int j, Vec3 wi) const {
    const bool up = wi.z > 0.0;
    double cos_oh = 0.0;
    const double reflection = base.Reflection(wi, cos_oh);
    const double r0 =
        ((n[j] - 1.0) * (n[j] - 1.0) + k[j] * k[j]) /
        ((n[j] + 1.0) * (n[j] + 1.0) + k[j] * k[j]);
    const double metal = base.Compensation(r0) *
        ConductorFresnel(cos_oh, n[j], k[j]) * reflection;
    const double specular =
        specular_scale * c.specular_color[j] * Interface(cos_oh) * reflection;

    double diffuse_value = 0.0;
    double sheen_value = 0.0;
    if (up) {
      const double sigma2 = double(c.diffuse_roughness) * c.diffuse_roughness;
      const double a = 1.0 - 0.5 * sigma2 / (sigma2 + 0.33);
      const double b = 0.45 * sigma2 / (sigma2 + 0.09);
      const double s = Dot(wi, wo) - wi.z * wo.z;
      diffuse_value = diffuse[j] * wi.z / kPi *
          (a + (s > 0.0 ? b * s / std::max(wi.z, wo.z) : 0.0));
      if (sheen_scale > 0.0) {
        sheen_value = c.sheen_color[j] * sheen_scale *
            SheenValue(sheen_roughness, wo, wi);
      }
    }
    double transmitted = 0.0;
    if (!up && c.transmission > 0.0f && !c.DeltaThrough()) {
      if (c.thin) {
        transmitted = c.transmission_color[j] * through.Compensation(1.0) *
            through.Specular(1.0, 1.0, {wi.x, wi.y, -wi.z});
      } else {
        transmitted = c.transmission_color[j] * Refraction(wi);
      }
    }
    const double inner =
        (1.0 - c.transmission) *
            ((1.0 - sheen_dim) * diffuse_value + sheen_value) +
        c.transmission * transmitted;
    double value = c.metalness * metal +
        (1.0 - c.metalness) * (specular + (1.0 - specular_dim) * inner);
    value *= (1.0 - c.coat + c.coat * c.coat_color[j]) * (1.0 - coat_dim);
    if (coat_scale > 0.0 && up) {
      double coat_oh = 0.0;
      const double coat_reflection = coat.Reflection(ToCoat(wi), coat_oh);
      value += coat_scale * DielectricFresnel(coat_oh, c.coat_ior) *
          coat_reflection;
    }
    return value;
  }
};

// The oracle comparison's tolerances. From inside a solid the reflection's
// albedo is read from the table's leaving sheet, whose error reaches 1.2e-2
// just inside the critical angle, and single precision limits a rough
// refraction's value to about 1e-2 (BSDF API assertion 6).
constexpr double kStandardLeavingRelative = 3.0e-2;
constexpr double kStandardRefractionRelative = 2.0e-2;

// Whether single precision resolves the near-mirror lobes' values at wi.
bool StandardResolved(const Standard& c, const StandardOracle& oracle,
    Vec3 wi) {
  const Vec3 up{wi.x, wi.y, std::abs(wi.z)};
  if (oracle.base.alpha < 0.01 &&
      GgxDistribution(Normalize(oracle.wo + up), oracle.base.alpha) > 10.0) {
    return false;
  }
  if (c.coat > 0.0f && oracle.coat.alpha < 0.01 && oracle.coat.wo.z > 0.0) {
    const Vec3 local = oracle.ToCoat(wi);
    if (local.z > 0.0 && GgxDistribution(Normalize(oracle.coat.wo + local),
                             oracle.coat.alpha) > 10.0) {
      return false;
    }
  }
  return true;
}

// Returns the worst relative deviation from the oracle.
double CheckStandardOracle(const Standard& c, Result& r, const Target& t,
    std::uint64_t seed) {
  const StandardOracle oracle(c, t.wo);
  Random random(seed);
  double worst = 0.0;
  for (int i = 0; i < 96; ++i) {
    Vec3 wi = UniformSphere(random);
    if (i % 2 == 1 && t.alpha >= 0.01) {
      const Sample s = DrawStandard(c,
          {random.Uniform(), random.Uniform(), random.Uniform()});
      if (!s.success || s.delta) continue;
      wi = s.wi;
    }
    if (!StandardResolved(c, oracle, wi)) continue;
    double relative = kOracleRelative;
    if (!c.thin && !c.entering) relative = kStandardLeavingRelative;
    if (wi.z < 0.0 && !c.thin) {
      relative = std::max(relative, kStandardRefractionRelative);
    }
    const Evaluation actual = EvaluateStandard(c, wi);
    for (int j = 0; j < 3; ++j) {
      const double expected = oracle.Value(j, wi);
      const double error = std::abs(actual.value[j] - expected);
      const double allowed = relative * std::abs(expected) + kOracleAbsolute;
      worst = std::max(worst,
          error / std::max(std::abs(expected), kOracleAbsolute / relative));
      if (error > allowed) {
        char text[224];
        std::snprintf(text, sizeof(text),
            "oracle: value %.6g, definition %.6g at wi (%.4f %.4f %.4f)",
            actual.value[j], expected, wi.x, wi.y, wi.z);
        Fail(r, t, text);
        return worst;
      }
    }
  }
  return worst;
}

// A stored surface's closure: rebuilt from the terms as the surface packs
// them, it has the original's value and density on the reflection side.
double CheckStandardStored(const Standard& c, Result& r, const Target& t,
    std::uint64_t seed) {
  const StandardOracle oracle(c, t.wo);
  Random random(seed);
  double worst = 0.0;
  for (int i = 0; i < 64; ++i) {
    Vec3 wi = UniformSphere(random);
    if (i % 2 == 1) {
      const Sample s = DrawStandard(c,
          {random.Uniform(), random.Uniform(), random.Uniform()});
      if (!s.success || s.delta) continue;
      wi = s.wi;
    }
    const Evaluation built = EvaluateStandard(c, wi);
    const Evaluation compact = EvaluateStandard(c, wi, StandardLayout::Compact);
    if (compact.pdf != built.pdf || compact.value[0] != built.value[0] ||
        compact.value[1] != built.value[1] || compact.value[2] != built.value[2]) {
      Fail(r, t, "fixed and compact Standard Surface closures differ");
      return 1.0;
    }
    if (!(wi.z > 0.0)) continue;
    if (c.coat_tilt != 0.0 && !StandardResolved(c, oracle, wi)) continue;
    const Evaluation stored = EvaluateStandard(c, wi, StandardLayout::Stored);
    double error = std::abs(stored.pdf - built.pdf) /
        std::max(std::abs(built.pdf), 1.0e-6);
    for (int j = 0; j < 3; ++j) {
      error = std::max(error, std::abs(stored.value[j] - built.value[j]) /
          std::max(std::abs(built.value[j]), 1.0e-6));
    }
    worst = std::max(worst, error);
    if (error > (c.coat_tilt != 0.0 ? 1.0e-4 : 1.0e-5)) {
      char text[224];
      std::snprintf(text, sizeof(text),
          "stored: value %.6g pdf %.6g, built %.6g %.6g at wi (%.4f %.4f %.4f)",
          stored.value[0], stored.pdf, built.value[0], built.pdf, wi.x, wi.y,
          wi.z);
      Fail(r, t, text);
      return worst;
    }
  }
  return worst;
}

// Emission under a coat (section 6.5) against the definition's
// mix(1, coat_color (1 - F0) (1 - (1 - mu)^5), coat), and the conductor's
// reflectance at normal incidence against the artistic index's reflectivity.
int CheckStandardFormulas() {
  int failed = 0;
  const Rgb color{0.9f, 0.5f, 0.2f};
  for (float coat : {0.0f, 0.4f, 1.0f}) {
    for (float ior : {1.0f, 1.5f, 2.2f}) {
      for (float mu : {1.0f, 0.6f, 0.2f, 0.0f}) {
        std::array<float, 3> tint = color;
        std::array<float, 3> result{};
        LotusProbeStandardEmission(coat, tint.data(), ior, mu, result.data());
        const double root = (1.0 - ior) / (1.0 + ior);
        const double through =
            (1.0 - root * root) * (1.0 - std::pow(1.0 - double(mu), 5.0));
        for (int j = 0; j < 3; ++j) {
          const double expected = 1.0 - coat + coat * color[j] * through;
          if (std::abs(result[j] - expected) > 1.0e-5) {
            std::printf("FAIL standard-surface emission: %.6f, definition "
                "%.6f at coat %.1f index %.1f mu %.1f\n", result[j], expected,
                coat, ior, mu);
            ++failed;
          }
        }
      }
    }
  }
  for (double reflectivity : {0.0, 0.04, 0.5, 0.9, 1.0}) {
    for (double edge : {0.0, 0.3, 1.0}) {
      double n = 0.0, k = 0.0;
      ArtisticIor(reflectivity, edge, n, k);
      const double expected = std::min(reflectivity, 0.99);
      // An edge colour of 0 at a reflectivity of 0 is index 1 without
      // extinction: nothing reflects.
      if (std::abs(ConductorFresnel(1.0, n, k) - expected) > 1.0e-9) {
        std::printf("FAIL conductor: reflectance %.9f at normal incidence, "
            "reflectivity %.9f\n", ConductorFresnel(1.0, n, k), expected);
        ++failed;
      }
    }
  }
  return failed;
}

}  // namespace

int main(int argc, char** argv) {
  const std::vector<Config> full = Grid();
  const std::vector<Composed> composed_full = ComposedGrid();
  const std::vector<Gltf> gltf_full = GltfGrid();
  const std::vector<Composed> lobes_full = LobeGrid();
  const std::vector<Standard> standard_full = StandardGrid();
  // Targets refer to their configurations, which stay in place from here.
  const auto all = [](std::size_t count) {
    std::vector<std::size_t> indices(count);
    for (std::size_t i = 0; i < count; ++i) indices[i] = i;
    return indices;
  };
  std::vector<std::size_t> indices = all(full.size());
  std::vector<std::size_t> composed = all(composed_full.size());
  std::vector<std::size_t> gltf = all(gltf_full.size());
  std::vector<std::size_t> lobes = all(lobes_full.size());
  std::vector<std::size_t> standard = all(standard_full.size());
  bool tables = true;
  const std::string mode = argc >= 2 ? argv[1] : "";
  // --only <index>: one preview configuration with its bins, for diagnosis.
  // --composed <family>: the composed configurations of one family.
  // --gltf: the glTF PBR configurations.
  // --standard [variant]: Standard Surface's lobes and configurations, or
  // the configurations of one variant.
  // --tables: the tables alone.
  if (!mode.empty()) {
    if (mode != "--only") indices.clear();
    if (mode != "--composed") composed.clear();
    if (mode != "--gltf") gltf.clear();
    if (mode != "--standard") {
      lobes.clear();
      standard.clear();
    }
    tables = mode == "--tables";
  }
  if (argc == 3 && mode == "--only") {
    indices = {std::stoul(argv[2])};
    g_dump_bins = true;
  }
  if (argc == 3 && mode == "--composed") {
    composed.clear();
    for (std::size_t i = 0; i < composed_full.size(); ++i) {
      if (composed_full[i].family == argv[2]) composed.push_back(i);
    }
    lobes.clear();
    for (std::size_t i = 0; i < lobes_full.size(); ++i) {
      if (lobes_full[i].family == argv[2]) lobes.push_back(i);
    }
  }
  if (argc == 4 && mode == "--standard") g_dump_bins = true;
  if (argc >= 3 && mode == "--standard") {
    lobes.clear();
    standard.clear();
    for (std::size_t i = 0; i < standard_full.size(); ++i) {
      if (standard_full[i].variant == argv[2]) standard.push_back(i);
    }
  }
  // The significance is section 7.3's, corrected for every configuration
  // with statistics in the full run, so a partial run tests the same.
  int statistics_configs = 0;
  for (const Config& c : full) {
    statistics_configs += c.roughness >= kStatisticsRoughness ? 1 : 0;
  }
  for (const Composed& c : composed_full) {
    statistics_configs += MakeComposedTarget(c).statistics ? 1 : 0;
  }
  for (const Gltf& c : gltf_full) {
    statistics_configs += MakeGltfTarget(c).statistics ? 1 : 0;
  }
  for (const Composed& c : lobes_full) {
    statistics_configs += MakeComposedTarget(c).statistics ? 1 : 0;
  }
  for (const Standard& c : standard_full) {
    statistics_configs += MakeStandardTarget(c).statistics ? 1 : 0;
  }
  const double chi2_significance = 0.01 / statistics_configs;
  // Each configuration's sequence is seeded by its index over the grids in
  // this order, so adding a grid leaves the earlier ones' sequences alone.
  std::vector<Target> targets;
  std::vector<std::uint64_t> seeds;
  std::size_t offset = 0;
  const auto seed_of = [&](std::size_t i) {
    return 0x10705B5DFull * (offset + i + 1);
  };
  for (std::size_t i : indices) {
    targets.push_back(MakePreviewTarget(full.at(i)));
    seeds.push_back(seed_of(i));
  }
  offset += full.size();
  const std::size_t first_composed = targets.size();
  for (std::size_t i : composed) {
    targets.push_back(MakeComposedTarget(composed_full[i]));
    seeds.push_back(seed_of(i));
  }
  offset += composed_full.size();
  const std::size_t first_gltf = targets.size();
  for (std::size_t i : gltf) {
    targets.push_back(MakeGltfTarget(gltf_full[i]));
    seeds.push_back(seed_of(i));
  }
  offset += gltf_full.size();
  const std::size_t first_lobes = targets.size();
  for (std::size_t i : lobes) {
    targets.push_back(MakeComposedTarget(lobes_full[i]));
    seeds.push_back(seed_of(i));
  }
  offset += lobes_full.size();
  const std::size_t first_standard = targets.size();
  for (std::size_t i : standard) {
    targets.push_back(MakeStandardTarget(standard_full[i]));
    seeds.push_back(seed_of(i));
  }
  if (targets.size() == 1) {
    std::printf("%s\n", targets[0].name.c_str());
  }
  // The composed configuration a target is, in either of its grids.
  const auto composed_at = [&](std::size_t i) -> const Composed* {
    if (i >= first_composed && i < first_gltf) {
      return &composed_full[composed[i - first_composed]];
    }
    if (i >= first_lobes && i < first_standard) {
      return &lobes_full[lobes[i - first_lobes]];
    }
    return nullptr;
  };

  std::vector<Result> results(targets.size());
  struct Measures {
    double energy = 0.0, reciprocity = 0.0, structure = 0.0;
  };
  std::vector<Measures> measures(targets.size());
  std::atomic<std::size_t> next{0};
  const unsigned threads = std::max(1u, std::thread::hardware_concurrency());
  std::vector<std::thread> pool;
  for (unsigned th = 0; th < threads; ++th) {
    pool.emplace_back([&] {
      for (std::size_t i; (i = next.fetch_add(1)) < targets.size();) {
        Result r = Run(targets[i], seeds[i], chi2_significance);
        if (i >= first_standard) {
          const Standard& c = standard_full[standard[i - first_standard]];
          measures[i].energy = CheckStandardEnergy(c, r, targets[i]);
          measures[i].structure =
              CheckStandardOracle(c, r, targets[i], seeds[i] + 1);
          measures[i].reciprocity =
              CheckStandardStored(c, r, targets[i], seeds[i] + 2);
        } else if (const Composed* lobe = composed_at(i)) {
          measures[i].energy = CheckEnergy(*lobe, r, targets[i]);
          measures[i].reciprocity =
              CheckReciprocity(*lobe, r, targets[i], seeds[i] + 1);
          measures[i].structure =
              CheckStructure(*lobe, r, targets[i], seeds[i] + 2);
        } else if (i >= first_gltf) {
          const Gltf& c = gltf_full[gltf[i - first_gltf]];
          measures[i].energy = CheckGltfEnergy(c, r, targets[i]);
          measures[i].structure =
              CheckGltfOracle(c, r, targets[i], seeds[i] + 1);
          measures[i].reciprocity =
              CheckGltfStored(c, r, targets[i], seeds[i] + 2);
          CheckGltfDefaults(c, r, targets[i], seeds[i] + 3);
        }
        results[i] = std::move(r);
      }
    });
  }
  for (std::thread& thread : pool) thread.join();

  int failed = 0;
  double max_pdf_error = 0.0, max_ratio_error = 0.0, min_p = 1.0, max_sigma = 0.0;
  double max_transmission = 0.0, max_normalization = 0.0;
  long long evaluations = 0, capped = 0;
  int with_statistics = 0;
  for (const Result& r : results) {
    if (targets.size() == 1) {
      std::printf("%s: evaluations %lld, capped %lld\n", targets[0].name.c_str(),
          r.evaluations, r.capped);
    }
    for (const std::string& failure : r.failures) std::printf("FAIL %s\n", failure.c_str());
    failed += r.failures.empty() ? 0 : 1;
    max_pdf_error = std::max(max_pdf_error, r.max_pdf_error);
    max_ratio_error = std::max(max_ratio_error, r.max_ratio_error);
    max_transmission = std::max(max_transmission, r.max_transmission_error);
    if (r.statistics) {
      ++with_statistics;
      min_p = std::min(min_p, r.chi2_p);
      max_sigma = std::max(max_sigma, r.max_estimator_sigma);
      max_normalization =
          std::max(max_normalization, std::abs(r.normalization - r.success_rate));
    }
    evaluations += r.evaluations;
    capped += r.capped;
  }
  std::printf("lotus-bsdf-test: %zu configurations (%zu preview, %zu composed, "
      "%zu glTF PBR, %zu Standard Surface; %d with statistics), %d samples "
      "each\n",
      targets.size(), first_composed,
      first_gltf - first_composed + first_standard - first_lobes,
      first_lobes - first_gltf, targets.size() - first_standard,
      with_statistics, kSamples);
  std::printf("  1 pointwise: max relative pdf error %.3g, max mixture-ratio error %.3g\n",
      max_pdf_error, max_ratio_error);
  std::printf("  2 estimator: max |mean - integral| / se %.2f\n", max_sigma);
  std::printf("  3 normalization: max |integral - success rate| %.3g\n", max_normalization);
  std::printf("  4 chi-squared: min p %.3g (threshold %.3g)\n", min_p, chi2_significance);
  std::printf("  6 transmission: max relative error %.3g\n", max_transmission);
  std::printf("  quadrature: %lld evaluations, %lld cells at the depth limit\n",
      evaluations, capped);

  // Section 7's composed measures per family.
  struct Family {
    std::string name;
    double energy = 0.0, reciprocity = 0.0, structure = 0.0;
    int count = 0;
    Energy kind = Energy::kBound;
  };
  std::vector<Family> families;
  for (std::size_t i = 0; i < targets.size(); ++i) {
    const Composed* c = composed_at(i);
    if (c == nullptr) continue;
    auto it = std::find_if(families.begin(), families.end(),
        [&](const Family& f) { return f.name == c->family; });
    if (it == families.end()) {
      families.push_back({c->family});
      it = families.end() - 1;
    }
    ++it->count;
    if (c->energy != Energy::kBound) it->kind = c->energy;
    it->energy = std::max(it->energy, measures[i].energy);
    it->reciprocity = std::max(it->reciprocity, measures[i].reciprocity);
    it->structure = std::max(it->structure, measures[i].structure);
  }
  // The measured losses by family and roughness.
  for (std::size_t i = 0; i < targets.size(); ++i) {
    const Composed* c = composed_at(i);
    if (c == nullptr || c->energy != Energy::kLoss) continue;
    std::printf("    loss %-22s roughness %.1f cos_o %.2f: %.4f (%s)\n",
        c->family.c_str(), c->roughness, c->cos_o, measures[i].energy,
        c->label.c_str());
  }
  for (const Family& f : families) {
    const char* kind = f.kind == Energy::kFurnace ? "|albedo - 1|"
        : f.kind == Energy::kLoss ? "loss" : "albedo - 1";
    std::printf("  %-22s %4d: max %s %.3g, reciprocity %.2g, structure %.2g\n",
        f.name.c_str(), f.count, kind, f.energy, f.reciprocity, f.structure);
  }

  // glTF PBR's measures (docs/design/GLTF_PBR.md section 8.1).
  if (first_gltf < first_lobes) {
    double furnace = 0.0, bound = 0.0, oracle = 0.0, stored = 0.0;
    for (std::size_t i = first_gltf; i < first_lobes; ++i) {
      const Gltf& c = gltf_full[gltf[i - first_gltf]];
      (c.Furnace() ? furnace : bound) =
          std::max(c.Furnace() ? furnace : bound, measures[i].energy);
      oracle = std::max(oracle, measures[i].structure);
      stored = std::max(stored, measures[i].reciprocity);
    }
    std::printf("  gltf-pbr               %4zu: max |albedo - 1| %.3g (furnace), "
        "albedo - 1 %.3g, definition oracle %.3g, stored closure %.2g\n",
        first_lobes - first_gltf, furnace, bound, oracle, stored);
  }

  // Standard Surface's measures (docs/design/STANDARD_SURFACE.md section
  // 7.2): the furnace's deviation, the largest excess over 1 elsewhere, and
  // the loss of each variant that refracts through a rough solid interface.
  if (first_standard < targets.size()) {
    double furnace = 0.0, excess = 0.0, oracle = 0.0, stored = 0.0;
    struct Loss {
      std::string variant;
      float roughness = 0.0f;
      double loss = 0.0;
    };
    std::vector<Loss> losses;
    for (std::size_t i = first_standard; i < targets.size(); ++i) {
      const Standard& c = standard_full[standard[i - first_standard]];
      const Result& r = results[i];
      if (c.Furnace()) {
        furnace = std::max(furnace, measures[i].energy);
      } else {
        excess = std::max(
            {excess, r.albedo[0] - 1.0, r.albedo[1] - 1.0, r.albedo[2] - 1.0});
      }
      if (c.Lossless() && c.RoughSolidRefraction() && !c.PartialInside()) {
        auto it = std::find_if(losses.begin(), losses.end(),
            [&](const Loss& l) {
              return l.variant == c.variant && l.roughness == c.roughness;
            });
        if (it == losses.end()) {
          losses.push_back({c.variant, c.roughness, 0.0});
          it = losses.end() - 1;
        }
        it->loss = std::max(it->loss, measures[i].energy);
      }
      oracle = std::max(oracle, measures[i].structure);
      stored = std::max(stored, measures[i].reciprocity);
    }
    for (const Loss& l : losses) {
      std::printf("    loss standard-surface %-28s roughness %.1f: %.4f\n",
          l.variant.c_str(), l.roughness, l.loss);
    }
    std::printf("  standard-surface       %4zu: max |albedo - 1| %.3g (furnace), "
        "albedo - 1 %.3g, definition oracle %.3g, stored closure %.2g\n",
        targets.size() - first_standard, furnace, excess, oracle, stored);
  }
  if (!composed.empty()) {
    failed += CheckEon();
    failed += CheckGlossyDiffuse();
    failed += CheckOpenPbrAbsorption();
    failed += CheckOpenPbrMedia();
    failed += CheckOpenPbrTransmission();
    failed += CheckOpenPbrMetal();
    failed += CheckOpenPbrCoat();
    failed += CheckFuzz();
  }
  if (!lobes.empty() || !standard.empty()) {
    failed += CheckOrenNayarZero();
    failed += CheckStandardFormulas();
  }

  // Section 7's assertion 6: the tables.
  if (tables) {
    const lotus::AlbedoLayout layout = lotus::ReadAlbedoLayout();
    if (int(std::size(kAlbedoData)) != layout.size) {
      std::printf("FAIL tables: bsdf-albedo-tables.inc holds %zu floats, albedo.slang %d\n",
          std::size(kAlbedoData), layout.size);
      ++failed;
    } else {
      for (bool at_nodes : {true, false}) {
        const auto errors = lotus::CheckTables(AlbedoData(), at_nodes,
            at_nodes ? lotus::kTableTolerance : kCentreQuadrature,
            at_nodes ? kNodeStrides : kCentreStrides);
        for (int part = 0; part < lotus::kAlbedoParts; ++part) {
          const char* name = lotus::kAlbedoPartNames[part];
          const double allowed =
              at_nodes ? kNodeTolerance : kInterpolationTolerance[part];
          std::printf("  6 tables %s %-20s %5lld points: max error %.3g at %s\n",
              at_nodes ? "nodes  " : "centres", name, errors[part].points,
              errors[part].error, errors[part].where.c_str());
          if (!(errors[part].error <= allowed)) {
            std::printf("FAIL tables: %s %s error %.3g above %.3g\n", name,
                at_nodes ? "node" : "centre", errors[part].error, allowed);
            ++failed;
          }
        }
      }
    }
  }
  if (failed > 0) {
    std::printf("lotus-bsdf-test: %d configurations failed\n", failed);
    return 1;
  }
  std::printf("lotus-bsdf-test: passed\n");
  return 0;
}

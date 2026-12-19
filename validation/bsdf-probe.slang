// SPDX-License-Identifier: Apache-2.0
// The BSDF API's functions (docs/design/BSDF_API.md section 3) and the
// composed closures' (docs/design/LAYERED_BSDF.md section 7), exported for
// lotus-bsdf-test and lotus-bsdf-tables: `slangc -target cpp` compiles this
// module and the real shader modules it imports to C++, which they run on
// the CPU (BSDF_API.md section 7.1). Arguments are float arrays so the C++
// names no generated type.
import bsdf.bsdf;
import bsdf.albedo;
import bsdf.composed;
import bsdf.lobes;
import bsdf.openpbr;
import common.spectrum;

// UsdPreviewSurface's closure inputs, as kMaterialFloats floats in the
// order of ProbeMaterial in bsdf-test.cpp.
BsdfClosure ProbeClosure(float* m) {
  return MakeBsdfClosure(MakePreviewClosure(
      SpectrumFromRgb(float3(m[0], m[1], m[2])), m[3], m[4], m[5],
      m[6] != 0.0, SpectrumFromRgb(float3(m[7], m[8], m[9])), m[10],
      SpectrumFromRgb(float3(m[11], m[12], m[13])), m[14] != 0.0,
      m[15] != 0.0));
}

float3 Load3(float* v) {
  return float3(v[0], v[1], v[2]);
}

void Store3(float3 value, float* v) {
  v[0] = value.x;
  v[1] = value.y;
  v[2] = value.z;
}

OpenPbrMedium LoadMedium(float* data) {
  OpenPbrMedium medium;
  medium.color = SpectrumFromRgb(Load3(data));
  medium.depth = data[3];
  return medium;
}

// Replay smooth glass hits. Each record contains RGB, depth, IOR, signed
// solid ID (+entry, -exit), view cosine, lobe variate and outgoing length.
// Return the number of segments completed before an invalid transition.
__extern_cpp export int LotusProbeOpenPbrPath(float* hits, int count,
    float* table_data, float* result) {
  ProbeTables tables;
  tables.data = table_data;
  OpenPbrMedia media;
  media.count = 0;
  const Spectrum white = SpectrumConstant(1.0);
  const OpenPbrCoat coat = {0, white, 0, 1, float3(0, 0, 1), 0};
  for (int i = 0; i < count; ++i) {
    float* hit = hits + 9 * i;
    OpenPbrSolid solid;
    solid.medium = LoadMedium(hit);
    solid.ior = hit[4];
    solid.id = uint(abs(hit[5]));
    const bool entering = hit[5] > 0.0;
    float incident, target;
    if (!OpenPbrBoundaryIndices(media, solid, entering, incident, target)) return i;
    const float3 wo = float3(sqrt(1.0 - hit[6] * hit[6]), 0, hit[6]);
    ComposedBuilder builder = ComposedBegin();
    OpenPbrAddBase(builder, white, 1, 0, white, 1, 0, target,
        float3(0, 0, 1), coat, incident, 0, 1, solid.medium, wo, tables);
    BsdfSampleResult sample;
    if (!ComposedSample(ComposedFinalize(builder, wo), wo,
        float3(0.2, 0.3, hit[7]), sample)) return i;
    if (!OpenPbrCrossBoundary(media, solid, entering, sample.transmitted)) return i;
    float* segment = result + 4 * i;
    Store3(SpectrumToRgb(OpenPbrTransmittance(OpenPbrCurrentMedium(media),
        hit[8])), segment);
    segment[3] = sample.wi.z;
  }
  return count;
}

// result: BsdfEvaluate's RGB, then BsdfPdf.
__extern_cpp export void LotusProbeEvaluate(float* material, float* wo,
    float* wi, float* result) {
  const BsdfClosure closure = ProbeClosure(material);
  Store3(SpectrumToRgb(BsdfEvaluate(closure, Load3(wo), Load3(wi))), result);
  result[3] = BsdfPdf(closure, Load3(wo), Load3(wi));
}

// result: wi, weight, pdf, delta, transmitted. Returns 1 on success.
__extern_cpp export int LotusProbeSample(float* material, float* wo, float* u,
    float* result) {
  BsdfSampleResult sample;
  const bool success = BsdfSample(ProbeClosure(material), Load3(wo), Load3(u),
      sample);
  Store3(sample.wi, result);
  Store3(SpectrumToRgb(sample.weight), result + 3);
  result[6] = sample.pdf;
  result[7] = sample.delta ? 1.0 : 0.0;
  result[8] = sample.transmitted ? 1.0 : 0.0;
  return success ? 1 : 0;
}

// --- Composed closures (docs/design/LAYERED_BSDF.md section 7) ---------------

// The albedo tables as bsdf-test.cpp and lotus-bsdf-tables bind them.
struct ProbeTables : IAlbedoTables {
  float* data;
  float Fetch(uint index) {
    return data[index];
  }
};

// A composed closure is described by a program of floats, read in order;
// each lobe pushes its range on a stack and each operation combines the
// ranges on top of it, so the lobes stay contiguous. Operations, with their
// operands (normals are unit, in the shading frame):
static const int kOpEnd = 0;
static const int kOpLambert = 1;     // colour rgb, normal xyz
static const int kOpSchlick = 2;     // f0 rgb, f90 rgb, alpha, normal xyz, compensate
static const int kOpDielectric = 3;  // eta, tint rgb, alpha, scatter, thin, normal xyz, compensate
static const int kOpMix = 4;         // m: pops fg, then bg
static const int kOpLayer = 5;       // pops base, then top
static const int kOpScale = 6;       // rgb: the range on top
static const int kOpAttenuate = 7;   // transmittance rgb, normal xyz, eta: the range on top
static const int kOpAdd = 8;         // pops two ranges
static const int kOpFuzz = 14;       // colour rgb, roughness, normal xyz
static const int kOpGlossyDiffuse = 16;  // see Program::GlossyDiffuse
static const int kOpEon = 15;        // colour rgb, roughness, normal xyz
static const int kOpSheen = 9;       // colour rgb, roughness, normal xyz
static const int kOpTransmit = 10;   // kOpSchlick's operands: the lobe mirrored
static const int kOpLayerScalar = 11;  // pops base, then top
static const int kOpOrenNayar = 12;  // colour rgb, roughness, normal xyz
static const int kOpConductor = 13;  // n rgb, k rgb, alpha, normal xyz, compensate

ComposedBuilder ProbeBuilder(float* program, float* table_data, float3 wo) {
  ProbeTables tables;
  tables.data = table_data;
  ComposedBuilder closure = ComposedBegin();
  uint2 stack[8];
  uint depth = 0;
  int at = 0;
  for (int step = 0; step < 64; ++step) {
    const int op = int(program[at]);
    if (op == kOpLambert) {
      const uint k = ComposedAdd(closure, MakeLambertLobe(
          SpectrumFromRgb(Load3(program + at + 1)), Load3(program + at + 4)),
          wo, tables);
      stack[depth++] = uint2(k, k + 1);
      at += 7;
    } else if (op == kOpSchlick) {
      const uint k = ComposedAdd(closure, MakeGgxSchlickLobe(
          SpectrumFromRgb(Load3(program + at + 1)),
          SpectrumFromRgb(Load3(program + at + 4)), program[at + 7],
          Load3(program + at + 8), program[at + 11] != 0.0), wo, tables);
      stack[depth++] = uint2(k, k + 1);
      at += 12;
    } else if (op == kOpTransmit) {
      Lobe lobe = MakeGgxSchlickLobe(
          SpectrumFromRgb(Load3(program + at + 1)),
          SpectrumFromRgb(Load3(program + at + 4)), program[at + 7],
          Load3(program + at + 8), program[at + 11] != 0.0);
      lobe.transmit = true;
      const uint k = ComposedAdd(closure, lobe, wo, tables);
      stack[depth++] = uint2(k, k + 1);
      at += 12;
    } else if (op == kOpGlossyDiffuse) {
      const uint begin = closure.closure.count;
      OpenPbrCoat coat;
      coat.weight = program[at + 15];
      coat.color = SpectrumFromRgb(Load3(program + at + 16));
      coat.roughness = program[at + 19];
      coat.ior = program[at + 20];
      coat.normal = Load3(program + at + 21);
      coat.darkening = program[at + 25];
      OpenPbrAddBase(closure, SpectrumFromRgb(Load3(program + at + 1)),
          program[at + 4], program[at + 5],
          SpectrumFromRgb(Load3(program + at + 6)), program[at + 9],
          program[at + 10], program[at + 11], Load3(program + at + 12),
          coat, program[at + 24], program[at + 26], program[at + 27],
          LoadMedium(program + at + 28), wo, tables);
      stack[depth++] = uint2(begin, closure.closure.count);
      at += 32;
    } else if (op == kOpEon) {
      const uint k = ComposedAdd(closure, MakeEonLobe(
          SpectrumFromRgb(Load3(program + at + 1)), program[at + 4],
          Load3(program + at + 5)), wo, tables);
      stack[depth++] = uint2(k, k + 1);
      at += 8;
    } else if (op == kOpOrenNayar) {
      const uint k = ComposedAdd(closure, MakeOrenNayarLobe(
          SpectrumFromRgb(Load3(program + at + 1)), program[at + 4],
          Load3(program + at + 5)), wo, tables);
      stack[depth++] = uint2(k, k + 1);
      at += 8;
    } else if (op == kOpConductor) {
      Lobe lobe = MakeGgxConductorLobe(
          SpectrumFromRgb(Load3(program + at + 1)),
          SpectrumFromRgb(Load3(program + at + 4)), program[at + 7],
          Load3(program + at + 8));
      lobe.compensate = program[at + 11] != 0.0;
      const uint k = ComposedAdd(closure, lobe, wo, tables);
      stack[depth++] = uint2(k, k + 1);
      at += 12;
    } else if (op == kOpFuzz) {
      const uint k = ComposedAdd(closure, MakeFuzzLobe(
          SpectrumFromRgb(Load3(program + at + 1)), program[at + 4],
          Load3(program + at + 5)), wo, tables);
      stack[depth++] = uint2(k, k + 1);
      at += 8;
    } else if (op == kOpSheen) {
      const uint k = ComposedAdd(closure, MakeSheenLobe(
          SpectrumFromRgb(Load3(program + at + 1)), program[at + 4],
          Load3(program + at + 5)), wo, tables);
      stack[depth++] = uint2(k, k + 1);
      at += 8;
    } else if (op == kOpLayerScalar) {
      const uint2 base = stack[--depth];
      const uint2 top = stack[--depth];
      ComposedLayerScalar(closure, top.x, base.x, base.y, wo);
      stack[depth++] = uint2(top.x, base.y);
      at += 1;
    } else if (op == kOpDielectric) {
      const uint k = ComposedAdd(closure, MakeGgxDielectricLobe(
          program[at + 1], SpectrumFromRgb(Load3(program + at + 2)),
          program[at + 5], uint(program[at + 6]), program[at + 7] != 0.0,
          Load3(program + at + 8), program[at + 11] != 0.0), wo, tables);
      stack[depth++] = uint2(k, k + 1);
      at += 12;
    } else if (op == kOpMix) {
      const uint2 fg = stack[--depth];
      const uint2 bg = stack[--depth];
      ComposedMix(closure, bg.x, fg.x, fg.y, program[at + 1]);
      stack[depth++] = uint2(bg.x, fg.y);
      at += 2;
    } else if (op == kOpLayer) {
      const uint2 base = stack[--depth];
      const uint2 top = stack[--depth];
      ComposedLayer(closure, top.x, base.x, base.y, wo);
      stack[depth++] = uint2(top.x, base.y);
      at += 1;
    } else if (op == kOpScale) {
      const uint2 range = stack[depth - 1];
      ComposedScale(closure, range.x, range.y,
          SpectrumFromRgb(Load3(program + at + 1)));
      at += 4;
    } else if (op == kOpAttenuate) {
      const uint2 range = stack[depth - 1];
      ComposedAttenuate(closure, range.x, range.y,
          SpectrumFromRgb(Load3(program + at + 1)), Load3(program + at + 4),
          program[at + 7]);
      at += 8;
    } else if (op == kOpAdd) {
      const uint2 second = stack[--depth];
      const uint2 first = stack[--depth];
      stack[depth++] = uint2(first.x, second.y);
      at += 1;
    } else {
      break;
    }
  }
  return closure;
}

ComposedClosure ProbeComposed(float* program, float* table_data, float3 wo) {
  return ComposedFinalize(ProbeBuilder(program, table_data, wo), wo);
}

// result: ComposedEvaluate's RGB, then ComposedPdf.
__extern_cpp export void LotusProbeComposedEvaluate(float* program,
    float* tables, float* wo, float* wi, float* result) {
  const ComposedClosure closure = ProbeComposed(program, tables, Load3(wo));
  Store3(SpectrumToRgb(ComposedEvaluate(closure, Load3(wo), Load3(wi))),
      result);
  result[3] = ComposedPdf(closure, Load3(wo), Load3(wi));
}

// result: as LotusProbeSample's. Returns 1 on success.
__extern_cpp export int LotusProbeComposedSample(float* program, float* tables,
    float* wo, float* u, float* result) {
  BsdfSampleResult sample;
  const bool success = ComposedSample(
      ProbeComposed(program, tables, Load3(wo)), Load3(wo), Load3(u), sample);
  Store3(sample.wi, result);
  Store3(SpectrumToRgb(sample.weight), result + 3);
  result[6] = sample.pdf;
  result[7] = sample.delta ? 1.0 : 0.0;
  result[8] = sample.transmitted ? 1.0 : 0.0;
  return success ? 1 : 0;
}

// result: the whole closure's albedo toward wo as a layer above it sees it.
__extern_cpp export void LotusProbeComposedAlbedo(float* program,
    float* tables, float* wo, float* result) {
  const ComposedBuilder builder = ProbeBuilder(program, tables, Load3(wo));
  Store3(SpectrumToRgb(ComposedAlbedo(builder, 0, builder.closure.count,
      Load3(wo))), result);
}

// --- glTF PBR (docs/design/GLTF_PBR.md section 8.1) --------------------------

// m: kGltfFloats floats in the order of GltfMaterial in bsdf-test.cpp: base
// colour rgb, roughness, metallic, the dielectric's F0, specular, specular
// colour rgb, transmission, clearcoat, its roughness and normal xyz, sheen
// colour rgb and roughness.
GltfPbrTerms ProbeGltfTerms(float* m, float* table_data, float3 wo) {
  ProbeTables tables;
  tables.data = table_data;
  GltfPbrInputs inputs =
      MakeGltfPbrInputs(SpectrumFromRgb(Load3(m)), m[3], m[4]);
  inputs.dielectric_f0 = m[5];
  inputs.specular = m[6];
  inputs.specular_color = SpectrumFromRgb(Load3(m + 7));
  inputs.transmission = m[10];
  inputs.clearcoat = m[11];
  inputs.clearcoat_roughness = m[12];
  inputs.clearcoat_normal = Load3(m + 13);
  inputs.sheen_color = SpectrumFromRgb(Load3(m + 16));
  inputs.sheen_roughness = m[19];
  return MakeGltfPbrTerms(inputs, wo, tables);
}

// The closure the scene pass builds at a hit, through the BSDF API's
// dispatch.
BsdfClosure ProbeGltf(float* m, float* table_data, float3 wo) {
  return MakeBsdfClosure(kGltfPbrClosure,
      MakeGltfPbrClosure(ProbeGltfTerms(m, table_data, wo), wo));
}

// The same closure as a stored reservoir surface rebuilds it: from the
// terms as the surface packs them, without a table.
BsdfClosure ProbeGltfStored(float* m, float* table_data, float3 wo) {
  float lanes[kGltfPbrLanes];
  PackGltfPbrTerms(ProbeGltfTerms(m, table_data, wo), lanes);
  return MakeBsdfClosure(kGltfPbrClosure,
      MakeGltfPbrClosure(UnpackGltfPbrTerms(lanes), wo));
}

// The number of lobes the closure has.
__extern_cpp export int LotusProbeGltfLobes(float* material, float* tables,
    float* wo) {
  return int(ProbeGltf(material, tables, Load3(wo)).composed.count);
}

// result: BsdfEvaluate's RGB, then BsdfPdf.
__extern_cpp export void LotusProbeGltfEvaluate(float* material, float* tables,
    float* wo, float* wi, int stored, float* result) {
  const float3 o = Load3(wo);
  BsdfClosure closure;
  if (stored != 0) {
    closure = ProbeGltfStored(material, tables, o);
  } else {
    closure = ProbeGltf(material, tables, o);
  }
  Store3(SpectrumToRgb(BsdfEvaluate(closure, o, Load3(wi))), result);
  result[3] = BsdfPdf(closure, o, Load3(wi));
}

// result: as LotusProbeSample's. Returns 1 on success.
__extern_cpp export int LotusProbeGltfSample(float* material, float* tables,
    float* wo, float* u, float* result) {
  BsdfSampleResult sample;
  const bool success = BsdfSample(ProbeGltf(material, tables, Load3(wo)),
      Load3(wo), Load3(u), sample);
  Store3(sample.wi, result);
  Store3(SpectrumToRgb(sample.weight), result + 3);
  result[6] = sample.pdf;
  result[7] = sample.delta ? 1.0 : 0.0;
  result[8] = sample.transmitted ? 1.0 : 0.0;
  return success ? 1 : 0;
}

// --- Standard Surface (docs/design/STANDARD_SURFACE.md section 7.2) ----------

// m: kStandardFloats floats in the order of Standard::Pack in bsdf-test.cpp.
StandardSurfaceTerms ProbeStandardTerms(float* m, float* table_data,
    float3 wo) {
  ProbeTables tables;
  tables.data = table_data;
  StandardSurfaceInputs inputs = MakeStandardSurfaceInputs();
  inputs.base = m[0];
  inputs.base_color = SpectrumFromRgb(Load3(m + 1));
  inputs.diffuse_roughness = m[4];
  inputs.metalness = m[5];
  inputs.specular = m[6];
  inputs.specular_color = SpectrumFromRgb(Load3(m + 7));
  inputs.specular_roughness = m[10];
  inputs.specular_ior = m[11];
  inputs.transmission = m[12];
  inputs.transmission_color = SpectrumFromRgb(Load3(m + 13));
  inputs.transmission_extra_roughness = m[16];
  inputs.thin_walled = m[17] != 0.0;
  inputs.entering = m[18] != 0.0;
  inputs.sheen = m[19];
  inputs.sheen_color = SpectrumFromRgb(Load3(m + 20));
  inputs.sheen_roughness = m[23];
  inputs.coat = m[24];
  inputs.coat_color = SpectrumFromRgb(Load3(m + 25));
  inputs.coat_roughness = m[28];
  inputs.coat_ior = m[29];
  inputs.coat_normal = Load3(m + 30);
  inputs.coat_affect_color = m[33];
  inputs.coat_affect_roughness = m[34];
  return MakeStandardSurfaceTerms(inputs, wo, tables);
}

BsdfClosure ProbeStandard(float* m, float* table_data, float3 wo,
    int stored) {
  StandardSurfaceTerms terms = ProbeStandardTerms(m, table_data, wo);
  if (stored == 1) {
    float lanes[kStandardSurfaceLanes];
    PackStandardSurfaceTerms(terms, lanes);
    terms = UnpackStandardSurfaceTerms(lanes);
  }
  return MakeBsdfClosure(kStandardSurfaceClosure,
      MakeStandardSurfaceClosure(terms, wo, stored != 2));
}

// result: BsdfEvaluate's RGB, then BsdfPdf.
__extern_cpp export void LotusProbeStandardEvaluate(float* material,
    float* tables, float* wo, float* wi, int stored, float* result) {
  const float3 o = Load3(wo);
  const BsdfClosure closure = ProbeStandard(material, tables, o, stored);
  Store3(SpectrumToRgb(BsdfEvaluate(closure, o, Load3(wi))), result);
  result[3] = BsdfPdf(closure, o, Load3(wi));
}

// result: as LotusProbeSample's. Returns 1 on success.
__extern_cpp export int LotusProbeStandardSample(float* material,
    float* tables, float* wo, float* u, float* result) {
  BsdfSampleResult sample;
  const bool success = BsdfSample(
      ProbeStandard(material, tables, Load3(wo), 0), Load3(wo), Load3(u),
      sample);
  Store3(sample.wi, result);
  Store3(SpectrumToRgb(sample.weight), result + 3);
  result[6] = sample.pdf;
  result[7] = sample.delta ? 1.0 : 0.0;
  result[8] = sample.transmitted ? 1.0 : 0.0;
  return success ? 1 : 0;
}

// result: the emission factor's RGB at the cosine mu.
__extern_cpp export void LotusProbeStandardEmission(float coat,
    float* coat_color, float coat_ior, float mu, float* result) {
  Store3(SpectrumToRgb(StandardSurfaceEmissionFactor(coat,
      SpectrumFromRgb(Load3(coat_color)), coat_ior, mu)), result);
}

// result: the data's size, then each table's offset and node counts.
__extern_cpp export void LotusProbeAlbedoLayout(int* result) {
  result[0] = int(AlbedoTableSize());
  for (uint table = 0; table < kAlbedoTableCount; ++table) {
    const uint3 shape = AlbedoTableShape(table);
    result[1 + 4 * table] = int(AlbedoTableOffset(table));
    result[2 + 4 * table] = int(shape.x);
    result[3 + 4 * table] = int(shape.y);
    result[4 + 4 * table] = int(shape.z);
  }
}

// result: a node's cosine, alpha, relative index and thin-wall flag.
__extern_cpp export void LotusProbeAlbedoNode(int table, int cosine, int alpha,
    int layer, float* result) {
  Store3(AlbedoTableNode(uint(table), uint(cosine), uint(alpha), uint(layer)),
      result);
  result[3] = AlbedoTableNodeThin(uint(table), uint(layer)) ? 1.0 : 0.0;
}

// result: the parameters at a point of a table's grid, as for a node.
__extern_cpp export void LotusProbeAlbedoPoint(int table, float x_cosine,
    float x_alpha, int sheet, float x_index, float* result) {
  Store3(AlbedoTablePoint(uint(table), x_cosine, x_alpha, uint(sheet), x_index),
      result);
  result[3] = table == int(kAlbedoDielectric) && sheet == int(kDielectricThin)
      ? 1.0 : 0.0;
}

// A table's interpolated value.
__extern_cpp export float LotusProbeAlbedoLookup(float* table_data, int table,
    float cos_theta, float alpha, float eta, int thin) {
  ProbeTables tables;
  tables.data = table_data;
  if (table == int(kAlbedoGgx)) {
    return AlbedoGgx(tables, cos_theta, alpha);
  }
  if (table == int(kAlbedoSchlickShare)) {
    return AlbedoSchlickShare(tables, cos_theta, alpha);
  }
  if (table == int(kAlbedoSheen)) {
    return AlbedoSheen(tables, cos_theta, alpha);
  }
  return AlbedoDielectric(tables, cos_theta, alpha, eta, thin != 0);
}

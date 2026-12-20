# Scene snapshots and the GPU scene

`include/lotus/render_world.hpp` owns the host-neutral CPU scene interface.
`RenderWorld` remains the mutable entry point; `LotusScene` is its mesh,
material and lighting state, published through `FrameSnapshot::scene`. Only standard C++
types cross this boundary. Camera conventions are in the header and the
[camera evidence](../reports/2026-10-04-foundation-camera-boundary.md).

## Geometry and placement

Each entry in `LotusScene::meshes` has a stable, host-supplied string key and
a `SceneMesh` record. Keys iterate in deterministic order.

- `MeshGeometry` contains object-space float positions, uint32 triangle
  indices and one authored coarse-face index per triangle (`source_faces`).
  Its optional `normals` are object-space shading normals, one
  per triangle corner (corner `k` of triangle `t` at `3t + k`), so every
  interpolation a host has reaches the core the same way. They need not be
  unit length; empty means the surface shades with its geometric normal.
  Its `texcoords` are named texture-coordinate sets, each one (s, t) per
  triangle corner in the same layout; a material's texture inputs read the
  set it names. Its `colors` are named linear RGB sets, finite but not
  clamped, each one value per triangle corner in the same layout or a single
  value for the whole mesh; a material's `base_color_primvar` reads the set
  it names.
- `MeshInstance` contains visibility and `world_from_object`, using the
  core's column-major matrix convention for column vectors.
- Without `MeshInstance::instancer_transforms` a mesh has one ordinary
  placement. With them it is an instancer prototype, placed once per entry,
  in order, at the entry times `world_from_object`; an empty list places it
  nowhere. `PlacementTransforms` returns each placement's composed
  transform, and `Multiply` is the composition.
- `SceneMesh::geometry` shares an immutable geometry buffer among all of a
  mesh's placements.

`SetMesh` validates and owns the geometry, inserting or replacing the keyed
record. Instancer transforms are copied with the record. `SetMeshInstance` updates an existing placement without copying its
geometry. `RemoveMesh` removes the keyed record. Invalid indices, mismatched
face mappings, normals or texture-coordinate sets that are not one per
triangle corner or not finite, an unnamed texture-coordinate set,
non-finite positions or transforms (instancer transforms included), empty insertion keys and
instance updates without geometry throw `std::invalid_argument` without
changing the world.

`Commit` publishes the scene and its revision. A retained snapshot stays
unchanged across edits and removals: changed scene records are copied only
when shared with a snapshot, and their geometry buffers remain shared until
geometry changes. Identical input and removal of a missing key do not advance
the revision. Camera-only changes share the same scene. An unchanged commit
does not traverse or copy the meshes.

`FrameSnapshot::triangle_count` counts visible scene triangles, once per
placement, plus any
explicit bootstrap triangles. Counts exceeding uint32 throw
`std::overflow_error`. `DrawSummary` describes the
bootstrap raster pass: it selects one fixed triangle when any visible
triangle exists. It does not draw the stored scene geometry; the scene
reaches the GPU through the update plan below. `RenderScene` uses only its
camera matrix and traces the GPU scene instead of its bootstrap counts.

## Materials and environment

`include/lotus/material.hpp` owns the Lotus material IR of Renderer Phase
1.5 ([design policy §18](../design/DESIGN_POLICY.md#18-material-ir)): a
`Material` that host translators produce and the GPU material table
evaluates, independent of any authoring schema. Its layout is the
[material IR v2](../design/MATERIAL_IR_V2.md): a `MaterialGeometry` that
every shading model shares (`texcoords`, `texcoord_fallback`, `opacity`,
`opacity_texture`, `opacity_threshold`, `normal`, `normal_texture` and
`base_color_primvar`), and a `surface` variant holding one model's
parameters, whose index `Model()` returns as a `ShadingModel`.
`UsdPreviewSurface` (`PreviewSurface`, reached through `Preview(material)`),
[MaterialX's glTF PBR](#gltf-pbr) (`GltfPbr`, through `Gltf(material)`),
[Standard Surface](#materialx-standard-surface) and [OpenPBR](#materialx-openpbr)
each have their own parameters. A default `Material` is a default
`UsdPreviewSurface`. Values are linear RGB,
and `UsdPreviewSurface`'s fields and defaults are:

| Field | Default | Range | Meaning |
| --- | --- | --- | --- |
| `base_color` | `(0.18, 0.18, 0.18)` | each in [0, 1] | Lambert albedo, and the metal's reflectance at normal incidence |
| `roughness` | `0.5` | [0, 1] | GGX roughness; alpha is its square, at least 10⁻³, so 0 is a near-mirror |
| `metallic` | `0` | [0, 1] | metal fraction; the remainder is a dielectric coat over Lambert |
| `ior` | `1.5` | finite, ≥ 1 | constant dielectric index relative to air; 1 removes the interface |
| `use_specular_workflow` | `false` | boolean | use explicit specular F0, ignoring metallic and ior |
| `specular_color` | `(0, 0, 0)` | each in [0, 1] | specular-workflow F0, with a white grazing limit |
| `emission` | `(0, 0, 0)` | finite, ≥ 0 | radiance emitted from both sides |
| `normal` | `(0, 0, 1)` | each in [-1, 1] | tangent-space shading normal, normalized after evaluation |
| `opacity` | `1` | [0, 1] | surface coverage, optionally replaced by `opacity_texture` |
| `opacity_threshold` | `0` | [0, 1] | positive values select binary masking; 0 selects stochastic coverage |
| `transmission` | `0` | [0, 1] | share of the non-metal part that is a transmitting dielectric interface instead of the coat over Lambert |
| `transmission_color` | `(1, 1, 1)` | each in [0, 1] | tint of the light the interface transmits, applied at every crossing |
| `thin_walled` | `false` | boolean | the transmitting surface is a thin wall enclosing no medium, rather than the boundary of a closed solid |

Each input is a constant or, when its `TextureInput` is set
(`base_color_texture`, `roughness_texture`, `metallic_texture`,
`emission_texture`, `normal_texture`, `opacity_texture`, `specular_color_texture`), a texture lookup that replaces the constant, as
`UsdUVTexture` does:

- The lookup names a texture by its key in `LotusScene::textures`. A key
  with no texture makes it return its `fallback` (default (0, 0, 0, 1)),
  unscaled.
- Otherwise the texture is filtered bilinearly, at level 0 and without
  mipmaps, at the material's texture coordinates; outside [0, 1] each
  coordinate follows its `wrap_s` or `wrap_t`: `Black` (transparent black,
  the default), `Clamp`, `Repeat` or `Mirror`. The result is
  `texel * scale + bias` (defaults 1 and 0).
- A colour input takes the result's red, green and blue (`channel` 0); a
  scalar input takes its `channel`, 0 to 3. The value is clamped into the
  input's range: [0, 1] for base colour, specular colour, roughness, metallic and opacity, and
  non-negative for emission and [-1, 1] for normal RGB.
- The texture coordinates are the mesh's set named `Material::texcoords`,
  interpolated at the hit. A mesh without that set, or an empty name, uses
  `texcoord_fallback` (default (0, 0)). A material has one
  texture-coordinate source for all its lookups.
- Each lookup then reads at its own `st_transform`, the row-major 2×3 matrix
  `(m0 s + m1 t + m2, m3 s + m4 t + m5)`, the identity by default. A normal
  map's tangent frame follows the transformed coordinates.

`base_color_primvar` names a colour set as the base colour's source: the
set's value at the hit, clamped into [0, 1], replaces `base_color`, which
stays the value on a mesh without that set. A base colour texture input wins
over it. No other input reads a colour set.

The normal input is already signed tangent-space data. Lotus applies only
the lookup's authored scale and bias, with no implicit decoding to [-1, 1].
For the usual unsigned 8-bit encoding, author RGB scale 2, bias -1 and
`sourceColorSpace = raw`, following the
[UsdPreviewSurface specification](https://openusd.org/release/spec_usdpreviewsurface.html).
Normal input evaluation and the tangent-frame fallback are described
[below](#path-tracing).

Opacity is **presence coverage**: when `opacity_threshold > 0`, opacity
greater than or equal to it accepts the surface, and smaller values reject
it. With threshold 0, acceptance has probability opacity. A rejected
surface passes the ray straight through; an accepted one has its full BSDF
and emission, without another opacity factor. This scales the expected
entire surface response. It does not model glass, refraction, absorption,
or the specification's `opacityMode = transparent` lighting response;
`opacityMode` is not read. Thresholds are constants, not texture inputs.
Non-finite evaluated texture opacity is treated as zero; finite results
are clamped to [0, 1].

**Transmission** is refraction through a dielectric interface, the
[transmission contract](../design/TRANSMISSION.md) of LOTUS-TRANSMISSION-01.
`transmission`, `transmission_color` and `thin_walled` are constants with no
texture inputs, and the interface refracts with `roughness` and `ior`, as
the coat reflects. The transmitted light is tinted by `transmission_color`;
`base_color` no longer reaches the transmitted share. A solid must be closed
and its triangles wound outwards: its inside is the side its object-space
winding normal points away from. A thin wall has no inside. Nothing is
absorbed or scattered inside a medium. Opacity stays coverage, tested first:
an accepted surface has its full BSDF, transmission included. Transmission
with `use_specular_workflow`, which has no index to refract with, throws
`std::invalid_argument`.

A `Texture` holds decoded texels, four channels each, rows from the top of
the image, so (s, t) = (0, 0) is its bottom-left corner as in USD:
`Rgba8Unorm`, `Rgba8Srgb` (sRGB-encoded colour, linear alpha; lookups
decode it before filtering) or `Rgba32Float`. `LotusScene::textures` keys
them by stable host-supplied identifiers and shares their texels with
retained snapshots; `SetTexture` inserts or replaces one and
`RemoveTexture` removes one. A texture input may name a key before its
texture exists.

`LotusScene::materials` maps stable host-supplied keys to materials, in
deterministic order; `SetMaterial` inserts or replaces one and
`RemoveMaterial` removes one. A mesh binds to a key with `BindMaterial`, and
`SceneMesh::material` holds the key. An empty key, or one with no material,
means the default `Material`, so a binding may name a material before it
exists and outlives the material's removal. `SetMesh` keeps a mesh's binding
when it replaces the geometry or the instance. `LotusScene::environment` is
a constant environment radiance, finite and non-negative, black by default,
changed with `SetEnvironment`.

`LotusScene::environment_map`, set or removed with `SetEnvironmentMap`, is an
optional environment image (`EnvironmentMap`) whose radiance adds to the
constant's in every direction a path escapes in:

- `texture` names a texture in `LotusScene::textures`, which may come
  later; a key with no texture contributes nothing. The image follows the
  OpenEXR latitude-longitude layout in its frame: column 0 is longitude +π
  and the last column −π, the top row latitude +π/2 (+Y) and the bottom
  row −π/2 (−Y); latitude 0 is +Z at longitude 0 and +X at longitude π/2.
  It is filtered bilinearly, repeating across longitudes and clamped at the
  poles; negative texels count as 0.
- `scale` multiplies the texels' RGB: UsdLux's `color * intensity *
  2^exposure`, finite and non-negative.
- `world_from_environment` orients it. Only its orientation counts:
  `EnvironmentFrame` orthonormalizes the linear part's X, Y and Z columns in
  that order (Gram–Schmidt), so a scale or shear does not distort the image
  and a mirroring transform mirrors it.

Out-of-range values, an empty material or
texture key, an environment image with an empty key, a negative or
non-finite scale, or a frame that is not finite or whose axes are not
independent, a texture input without a key, with a channel out of range or
with a non-finite scale, bias or fallback, a texture whose texels do not
match its size and format or are not finite, and a binding for a missing
mesh throw `std::invalid_argument` without changing the world.

### glTF PBR

`GltfPbr` is MaterialX's glTF PBR surface, `ND_gltf_pbr_surfaceshader`
2.0.1, with its core inputs ([contract](../design/GLTF_PBR.md)) and its
index, specular, transmission, clearcoat and sheen
([extensions contract](../design/GLTF_PBR_EXTENSIONS.md)). Each input but
the strength, the index and the coat's normal map is a `MaterialInput`: a
constant `value` and an optional `texture` lookup that replaces it, as
above. The defaults are the node definition's, so a default `GltfPbr` is a
rough white metal:

| Field | Default | Range | Meaning |
| --- | --- | --- | --- |
| `base_color` | `(1, 1, 1)` | each in [0, 1] | the diffuse lobe's albedo, and the metal's reflectance at normal incidence |
| `metallic` | `1` | [0, 1] | the mix between the dielectric over the diffuse lobe and the metal |
| `roughness` | `1` | [0, 1] | both reflection lobes' GGX roughness; alpha is its square, at least 10⁻³ |
| `emissive` | `(0, 0, 0)` | finite, ≥ 0 | emitted colour before the strength, from both sides |
| `emissive_strength` | `1` | finite, ≥ 0 | a constant factor on `emissive` |
| `ior` | `1.5` | finite, ≥ 1 | the dielectric's index: its reflectance at normal incidence is `((1 − ior) / (1 + ior))²`. A constant |
| `specular` | `1` | [0, 1] | the dielectric reflection's weight |
| `specular_color` | `(1, 1, 1)` | finite, ≥ 0 | a factor on that reflectance at normal incidence; the product is clamped to 1 |
| `transmission` | `0` | [0, 1] | the share of the dielectric's base that transmits instead of scattering diffusely: a thin surface that does not refract, tinted by `base_color` |
| `clearcoat` | `0` | [0, 1] | the weight of a dielectric coat of index 1.5 over everything else |
| `clearcoat_roughness` | `0` | [0, 1] | the coat's roughness; alpha is its square, at least 10⁻³ |
| `clearcoat_normal_texture` | none | — | a tangent-space lookup for the coat's normal. Without one the coat lies about the mesh's shading normal, which the geometry's normal map does not move |
| `sheen_color` | `(0, 0, 0)` | each in [0, 1] | the sheen's colour; its largest channel is the sheen's weight |
| `sheen_roughness` | `0` | [0, 1] | the sheen's roughness; the lobe's is its square, at least 0.005 |

Its normal and its coverage are the material's `MaterialGeometry`. It is shaded by its own
[closure](#path-tracing), not `UsdPreviewSurface`'s: nothing converts one
model's parameters into the other's. `base_color_primvar` drives no glTF
PBR input.

## Analytic lights

`LotusScene::lights` maps stable host-supplied keys to `Light` records, in
deterministic order: UsdLux's sphere, rect, disk and distant lights
(`LightShape`). `SetLight` inserts or replaces one and `RemoveLight`
removes one. A light only emits: it neither reflects nor blocks light, and
camera rays do not see it, as they do not see the environment.

- `world_from_light` places the light's frame. A sphere is centred on its
  origin, and its `radius` scales by the cube root of the frame's absolute
  determinant (its scale when uniform), so it stays a sphere. A rect
  (`width` along X, `height` along Y) or disk (`radius`) is centred in the
  frame's XY plane and takes the full transform, so a non-uniform scale or
  a shear makes it a parallelogram or an ellipse. It emits from its -Z
  side only, the side to which the frame's inverse transpose takes -Z. A
  distant light shines along the frame's -Z axis from beyond the scene,
  within a cone of angular diameter `angle` degrees (360 at most); at 0 it
  is a parallel light.
- `radiance` is UsdLux's `color * intensity * 2^exposure`, linear RGB. A
  parallel light has no radiance: its value is the irradiance on a surface
  facing it.
- `normalize` divides the radiance by the light's world-space area, or for
  a distant light of positive angle by UsdLux's size factor, π sin²θ for a
  half angle θ up to 90° and (2 − sin²θ) π beyond, so that the light's
  power, or a distant light's irradiance at normal incidence, does not
  change with its size. A parallel light ignores it.

A non-finite transform or radiance, negative radiance or sizes, an unknown
shape and an empty key throw `std::invalid_argument` without changing the
world. Lights do not count towards `FrameSnapshot::triangle_count`.

## Update plan

`include/lotus/extraction.hpp` owns the host-neutral update plan.
`SceneExtraction::Update` compares a snapshot's scene with the one it last
planned and returns a `SceneUpdate`:

- `geometry_releases`: geometry buffers the scene no longer references, in
  the previous scene's key order;
- `geometry_uploads`: geometry buffers that become resident, in key order;
- `geometry_replacements`: optional one-to-one correspondence between a
  released source and an uploaded source edited under the same mesh key.
  A source still used by another mesh is never replaced in place; moving
  a mesh onto already-resident geometry carries no correspondence. Reset
  carries none. The backend validates both addresses against the plan;
- `texture_releases` and `texture_uploads`: the same for textures. Every
  texture in the scene is resident, whether a material names it or not;
- `instances`: when `instances_changed`, the complete replacement list,
  one `SceneInstance` (geometry, composed `world_from_object`, material
  slot and texture-coordinate set) per placement of each visible mesh with
  triangles, in key order and then placement order. The set is the index,
  in key order, of the geometry's set that the material's lookups read, or
  `kNoTexcoords` when the material has neither a texture input nor a
  non-identity constant normal, or the geometry has no such set;
- `materials`: when `materials_changed`, the complete material table: the
  default `Material` at slot 0, then the scene's materials in key order,
  each a `SceneMaterial` with the resident texture each texture input's key
  names (null without one). A mesh whose binding names no material gets
  slot 0. A GPU scene, and the extraction after `Reset`, start with the
  default alone, so a scene without materials plans no table;
- `environment` and `environment_map`: when `environment_changed`, the
  scene's environment radiance and its image as a `SceneEnvironmentMap`:
  the resident texture its key names, its scale and its frame. The image
  is absent when the scene has none, when its key names no texture and
  when its scale is black. A GPU scene, and the extraction after `Reset`,
  start from black without an image, so only a different environment is
  planned;
- `lights`: when `lights_changed`, every analytic light, in key order. A
  GPU scene, and the extraction after `Reset`, start without lights.

A geometry buffer or a texture is identified by its address. Every mesh with triangles
keeps its geometry resident, even hidden or placed nowhere, so visibility,
transform, placement and binding changes rewrite only the instances, and a
material's value edit rewrites only the material table, and a light edit
plans only the lights. Adding or removing
a material moves the later slots, so it rewrites both. A texture edit
replaces the texture (a release and an upload) and the table that samples
it; a material edit that changes its texture-coordinate set rewrites the
instances too. Geometry without
triangles is never resident or instanced. The extraction holds a reference to every resident
buffer, so an address is not reused before its release.

An unchanged scene pointer, including a camera-only commit, returns an
empty plan without traversing the scene. Every plan must be applied in
order. `Reset` is for a lost GPU scene: the next plan uploads everything
again and releases nothing.

## GPU scene

The Vulkan backend owns the GPU scene inside `Lotus::OffscreenRenderer`
(`include/lotus/vulkan_backend.hpp`); its Vulkan objects stay in
`backend/vulkan/`. `UpdateScene` validates the whole plan, then releases,
creates and uploads, and returns after the uploads have completed. An
empty plan records no GPU work.

- Each resident geometry has one device-local buffer: the positions as
  tightly packed float triples, then, at an offset aligned to the device's
  storage-buffer offset alignment, the triangles as uint32 triples and,
  when the geometry has normals, at the next aligned offset, the corner
  normals as float triples, then each texture-coordinate set, in key
  order, as float pairs at the next aligned offset. Normals and texture
  coordinates are geometry: changing them replaces the CPU source and
  uploads its contents, but a compatible replacement retains GPU storage
  and its BLAS as described [below](#acceleration-structures). When the
  replacement also keeps the buffer's layout (the same normal count and
  texture-coordinate set sizes), only its sections whose contents differ —
  positions, normals, each texture-coordinate set — are staged and copied;
  the triangles and unchanged sections stay on the device. A layout change
  stages the whole buffer.
- Geometry occupies a slot in the GPU scene's geometry table. A released
  slot is reused lowest first, so slots are deterministic for a
  deterministic sequence of plans. Compatible replacements keep their slot;
  their buffer keeps its capacity unless the new attributes need more.
- Each resident texture is a device-local, sampled 2D image of one level,
  `R8G8B8A8_UNORM`, `R8G8B8A8_SRGB` or `R32G32B32A32_SFLOAT`, in the
  shader-read layout, with a slot in the GPU scene's texture table. Slots
  are reused lowest first, as geometry slots are. The table holds at most
  1,024 textures, the size of the scene passes' sampled-image array.
- One device-local instance buffer holds a 128-byte record per instance:
  the column-major `world_from_object`, the device addresses of its
  geometry's positions and triangles (zero without acceleration
  structures), the geometry slot, the material slot, the address of
  its corner normals (zero without normals), and the address and index of
  the texture-coordinate set its material reads (zero and `kNoTexcoords`
  without one), and the address and index of the colour set its base colour
  reads (zero and `kNoColors` without one). It grows when
  needed and is rewritten only when the instances change.
- One device-local material table holds a 192-byte record per material
  ([material IR v2 §5](../design/MATERIAL_IR_V2.md#5-gpu-layout)): a
  16-byte header (the `ShadingModel` in the low byte of its first word and
  the model's flags above it, the first binding's index, and a 64-bit mask
  of the slots that have a lookup), 32 bytes of geometry (the
  texture-coordinate fallback, opacity and threshold, the constant tangent
  normal), then the model's parameters, zero beyond them. For
  `UsdPreviewSurface` they are base colour and roughness, emission and
  metallic, specular colour and ior, transmission colour and weight, and
  its flags are the specular workflow (1) and thin walls (2); for glTF PBR,
  base colour and roughness; emissive and metallic; the emissive strength,
  the dielectric's reflectance at normal incidence (computed from `ior` in
  double precision), specular and transmission; specular colour and
  clearcoat; sheen colour and roughness; clearcoat roughness and `ior`. Standard Surface stores six colour and
  weight pairs (base, specular, transmission, sheen, coat and emission),
  ten other scalar inputs and the specular and coat reflectances at normal
  incidence, computed in double precision. Its thin-wall flag is 1.
  OpenPBR stores five colour and weight pairs (base, specular, transmission,
  fuzz and coat), then base diffuse roughness, metalness, specular
  roughness and IOR, fuzz roughness, coat roughness, IOR and darkening,
  then transmission depth. The
  stride is the largest model's block. A binding
  table of 96-byte lookups follows the records in the same buffer, one per
  set mask bit, each material's in slot order: slot *k*'s lookup is binding
  `lookup_base` plus the set bits below *k*. Slots 0 and 1 are opacity and
  normal in every model, so the any-hit test never reads the model;
  `UsdPreviewSurface` numbers base colour, roughness, metallic, emission
  and specular colour 2 to 6, and glTF PBR base colour, metallic, roughness
  and emissive 2 to 5, then specular, specular colour, transmission,
  clearcoat, its roughness and normal, and sheen colour and roughness 6 to
  13 (`TextureInputs` order). [Standard Surface](../design/STANDARD_SURFACE.md#4-ir-parameters)
  uses slots 2 through 19, ending with the coat normal and the two emission
  inputs. A lookup holds its
  texture slot, its sampler (`wrap_s * 4 + wrap_t`), its channel, its mode
  (a lookup, or one whose key names no texture, which returns the
  fallback), scale, bias, fallback and the two rows of its coordinate
  transform. A constant material reads no binding. The table reaches the
  device with the first instances and is rewritten whole whenever the plan
  changes it. A plan is rejected when an instance's slot lies outside the
  table, including a table that shrinks below the slots of instances it
  leaves unchanged, when an instance reads a texture-coordinate set its
  geometry lacks, and when the table after the plan samples a texture that
  is not resident.
- One device-local buffer holds the composed closures'
  [directional albedo tables](../design/LAYERED_BSDF.md#56-directional-albedo-tables),
  76,800 floats (307 KB) of committed data
  (`backend/vulkan/bsdf-albedo-tables.inc`). It is renderer data, uploaded
  once when the scene is created on a device with acceleration structures
  and never rewritten; the scene passes read it through its device address
  when they shade a glTF PBR surface.
- One device-local light table holds, for each instance record, a uint32:
  its first entry or `kNoLights`, padded to 16 bytes; then a 16-byte entry
  per triangle of every instance whose material's emission estimate is
  positive, in instance and triangle order, and one per analytic light of
  positive weight: the probability with which the table chooses it, its
  alias-method threshold and alias, and its instance, or `kAnalyticLight`
  with the light's index. A 96-byte world-space record per analytic light
  follows: a sphere's centre and radius, a rect's or disk's centre, half
  axes, emitting normal and area, a distant light's direction and the
  1 − cos of its cone's half angle, the normalized radiance (a parallel
  light's irradiance) and its entry's probability. A distant light whose
  cone is too narrow for float densities (1 − cos below the smallest
  normal float) is kept as a parallel light of the cone's irradiance.
  The analytic-light crossing hierarchy follows: 64-byte interior nodes of
  a binary hierarchy over the sphere, rect and disk lights (n − 1 nodes
  for n ≥ 2 such lights, one for a single light), each holding its two
  children's float bounds and references, then a uint32 index per distant
  light ([path tracing](#path-tracing)).
  Black lights, lights of zero size and lights whose normalized radiance
  exceeds float range are left out. The table is rebuilt from the plan's instances, their geometry
  and transforms, the material table and the lights whenever the instance
  records, the material table or the lights are rewritten
  ([light sampling](#light-sampling)).
- An environment image with a lit texture gets one device-local buffer: an
  80-byte record (the rows of the rotation from world space to the image's
  frame, the scale, the texture slot, the sampler that repeats across
  longitudes and clamps at the poles, and the distribution's columns and
  rows), then its sampling distribution as floats over a grid of at most
  2,048 × 1,024 cells, each the mean of the texels whose centres it holds:
  each cell's density per unit image area, the rows' cumulative
  distribution, then each row's over its cells
  ([light sampling](#light-sampling)). It is rebuilt on the host, and the
  light table with it, whenever the plan changes the image, its scale or
  its frame; an image whose texels are all black gets none.
- The constant environment is host state: a plan that changes only the
  constant records no GPU work, and the scene pass reads it with each
  frame.
- Uploads go through a persistent, grow-only host-visible staging buffer,
  in one submission per plan, followed by a barrier that makes them
  visible to later shader reads and transfers. Texture copies go to the
  new images in the transfer layout, which then move to the shader-read
  layout.

`GpuSceneStats` reports resident geometry and textures, instances, material
table entries, the light table's emissive triangles and analytic lights,
whether the scene passes read an environment image (`environment_map`) and
whether the light table samples it (`environment_sampled`), its bytes
(`light_hierarchy_bytes` counting the crossing hierarchy within the light
table's) and
lifetime upload counts, light-table and environment-image rewrites
included. `ReadBackScene`
copies the device buffers and images back for validation: the corner
normals and texture-coordinate sets (`GpuGeometryContents`), each
instance's set, the material table with each lookup's texture slot
(`GpuMaterialContents`) and the textures' texels (`GpuTextureContents`). A failed update or readback leaves the renderer failed, as a
failed frame does: create a renderer and reset the extraction.

The scene pass traverses the acceleration structures built from these
buffers and reads a hit's instance record and, through its addresses, the
hit triangle. Source-face indices stay on the CPU.

### GPU scene memory

The scene owns a private Vulkan memory allocator for geometry, instance and
material buffers, BLAS/TLAS storage, scratch, staging, readback and textures.
Compatible resources share memory blocks using deterministic first-fit
placement; released ranges coalesce and can be reused without moving live
resources. Pools separate memory types, device-address flags, mapped host
buffers and optimal images. Buffer/image granularity therefore never places
a buffer beside an optimal image in one block. Required dedicated allocations
use a separate block and are freed with their resource.

Device pools grow in 16 MiB blocks and host pools in 4 MiB blocks, or the
request size for larger resources. Host blocks stay mapped; noncoherent
range starts and sizes respect the atom size, so flush/invalidate affects
only the owning range. At most one empty block per compatible pool stays
cached; excess empty blocks are freed. Staging and scene readback buffers
keep their capacity between calls, growing when required. Rendering and
scene updates finish their GPU use before a resource returns its range;
scene destruction destroys bound resources before freeing the blocks.

`GpuSceneStats::memory` reports `GpuMemoryStats`: current/peak block counts,
dedicated blocks, live ranges, reserved/occupied/free bytes, the largest
individual free range, lifetime device allocations/frees and successful
suballocations/reuses. Occupied bytes include resource requirements and
noncoherent atom padding; these statistics cover scene memory, excluding
offscreen attachments, accumulation and presentation. The largest free
range is a raw measure across pools, not a promise that a request with
different memory requirements can use it. `renderer.scene.memory` checks
readback, deletion/reinsertion, unchanged commits and unchanged frames;
the [pool report](../reports/2026-10-10-gpu-memory-pools.md) holds measurements.

The actual block count is bounded by `maxMemoryAllocationCount` minus 16
slots reserved for renderer resources outside the scene. Cached empty
blocks are retired if the bound would otherwise be reached. An exhausted
allocation count or failed Vulkan allocation produces an explained failed
update under the existing renderer-failure contract. This replaces the
former per-geometry/per-BLAS allocation-count gate.

Limitations: fixed block sizes can retain slack, large working buffers keep
their high-water capacity, and live ranges are neither relocated nor
defragmented. There is no eviction policy or sparse storage; the
memory-budget extension is only observed, by the
[renderer residency](#renderer-residency) report. Noncoherent-only hardware and driver-mandated dedicated allocations
are not measured; explicit dedicated fallback is tested. These are accepted
storage limitations while the fixed performance baseline evaluates actual
scene sizes.

### Renderer residency

`OffscreenRenderer::Residency()` returns a `GpuResidency` without recording
GPU work: every allocation the renderer makes itself, as
`GpuAllocationGroup`s of an owner and memory kind, with allocation counts
and Vulkan allocation sizes (alignment included). The scene pools count
their reserved blocks, split by the memory type's `DEVICE_LOCAL` flag;
dedicated buffers and images count under their owner, classified by the
memory type their creation chose. Owners are stable names: `scene.pools`,
`constants.path`, `targets.bootstrap`, `targets.scene`, `wavefront.state`,
`temporal.surfaces`, `temporal.validity`, `temporal.metadata`,
`temporal.radiance`, `temporal.filter`, `restir.initial`, `restir.history`,
`restir.surfaces`, `restir.spatial` and `present.view`; a `.readback` suffix
marks the host mirror frames copy that owner's products into (`restir.surfaces`
has none). A mirror is allocated by the
first frame that needs it, one with `OffscreenTarget::read_back` (or, for the
scene targets, one restoring preserved contents through it), and then
persists with its owner; frames that keep their products on the GPU, as the
viewport and Hydra's presentation do, allocate none
([evidence](../reports/2026-10-26-lazy-readback-mirrors.md)).
`device_local_bytes` and `host_bytes` sum the groups. Swapchain images are counted
(`swapchain_images`) but their memory belongs to the presentation engine.

When the device exposes `VK_EXT_memory_budget`, the renderer enables it and
each `GpuMemoryHeap` reports the driver's estimate of the whole process's
usage and budget in that heap; this includes pipelines, descriptor and
query pools, swapchain images and any other renderer in the process.
Without the extension `budget_available` is false, `budget_detail` says
why and both values are 0.

`lotus-headless --benchmark-residency <json-path>` samples `Residency()` in
seven modes, each on a fresh renderer: progressive reference and wavefront,
temporal metadata, temporal radiance, SVGF (5 iterations), ReSTIR temporal
and spatial reuse over metadata, and SVGF with both reuse passes. Each
samples after creation, after the workload's initial `UpdateScene` and after
every frame; frames render one sample with `read_back = false`, as the
viewport and Hydra do, unless `--residency-read-back 1` reads every frame
back. The reservoir modes run temporal and spatial reuse, or temporal reuse
alone with `--residency-restir-spatial 0`. The report
(`lotus-residency-benchmark-v1`) gives the three kinds of sample per mode
and the largest of each sampled sum and heap usage, `sampled_peak`: not a
continuous peak. `frame_gpu_ms` lists each frame's scene duration and
reservoir pass timestamps (null without timestamps); frames are not warmed
up and the scene duration already includes the reservoir passes.

| Option | Default | Range |
| --- | --- | --- |
| `--benchmark-label` | empty | build identity |
| `--residency-workload` | `cornell-v1` | a [fixed workload](#fixed-benchmarks) |
| `--residency-mode` | all | one mode id |
| `--residency-width`, `--residency-height` | 1920, 1080 | 16–8192 |
| `--residency-frames` | 3 | 1–16 |
| `--residency-read-back` | 0 | 0 or 1 |
| `--residency-restir-spatial` | 1 | 0 or 1 |

CTest `lotus-renderer-residency-benchmark` runs every mode at 40x24,
without and with readback, and checks each owner's allocation count and
per-pixel lower bound (no `.readback` owner without readback), that the
groups sum to the totals and that each frame has a timing entry; its no-driver variant checks the explained
SKIP. `lotus-renderer-restir-gpu` checks that frames without readback leave
the mirrors unallocated and that the first read-back frame after them
returns the same bytes as a renderer that read back every frame. The
[residency report](../reports/2026-10-26-frame-residency.md) measures 1080p
and 4K; [lazy mirrors](../reports/2026-10-26-lazy-readback-mirrors.md)
remeasure them.

## Acceleration structures

When the device exposes `VK_KHR_acceleration_structure` with the
`accelerationStructure` and `bufferDeviceAddress` features, the renderer
enables them and the GPU scene keeps one BLAS per resident geometry and one
TLAS over the instances. Without them the buffers are still uploaded, no
acceleration structure exists, and `GpuSceneStats::acceleration_detail`
says why; `renderer.scene.acceleration` is then a SKIP.

- Geometry buffers also carry device addresses and acceleration-structure
  build-input usage. A BLAS is built from the geometry buffer when it is
  uploaded: one non-opaque triangle geometry, built for fast trace with
  `VK_GEOMETRY_NO_DUPLICATE_ANY_HIT_INVOCATION_BIT_KHR` and
  `VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_UPDATE_BIT_KHR`. The query evaluates
  coverage before confirming candidates, once per intersection. Geometry
  may be shared by different alpha materials, and coverage edits rewrite
  the material table without rebuilding a BLAS or TLAS. Hidden geometry
  keeps its BLAS. A replacement with the same vertex count and exactly
  the same triangle indices retains the BLAS: changed positions refit it
  in place, while normal, UV or source-face-only edits leave it unchanged.
  A changed vertex count or indices builds a new BLAS, even when the
  primitive count is unchanged. Plans without replacement correspondence
  use the ordinary release/build path. Uploads reject non-finite positions
  and invalid indices before changing the scene, preserving Vulkan's
  [update constraints](https://docs.vulkan.org/refpages/latest/refpages/source/vkCmdBuildAccelerationStructuresKHR.html).
  Production BLAS compaction is disabled: the measured size/copy evaluation
  did not establish a favorable end-to-end trade-off
  ([evaluation](../reports/2026-10-10-blas-refit-compaction.md)).
- The TLAS has one instance per instance record, in the same order, so a
  ray query's instance index is the instance record's index. Each instance
  references its geometry's BLAS with the record's transform, mask `0xFF`
  and facing culling disabled; the custom index is unused.
- An instance rewrite in which every instance keeps its BLAS and its
  transform and whose BLAS bounds are unchanged, such as a material binding
  change, leaves the TLAS as it is. One in which every instance keeps its
  BLAS but a transform or referenced BLAS bounds change updates (refits)
  the TLAS in place. Any other rewrite, including one that
  changes the instance count, rebuilds it. The TLAS storage grows when a
  build needs more and is otherwise reused.
- The builds are recorded in the plan's one submission after its copies,
  BLASes first, using a grow-only scratch buffer, and `UpdateScene`
  returns after they complete.

`GpuSceneStats` counts the BLASes, the TLAS instances, their storage bytes,
and lifetime BLAS builds/updates, TLAS builds and TLAS updates. Geometry
upload/release counters describe logical CPU-source residency changes, even
when the corresponding GPU storage survives. `ReadBackScene`
also returns the TLAS build input decoded
(`GpuSceneContents::tlas_instances`), each BLAS reference resolved to its
geometry slot. Primary-ray correctness is also checked against independently
projected CPU triangles ([ray-query report](../reports/2026-10-05-primary-rays.md)).

### Scene update timestamps

Where the queue supports timestamps (`GpuSceneStats::timestamps_available`),
the plan's submission writes one timestamp before its copies and one after
each of its three phases: the copies, the BLAS builds/refits and the TLAS build or
refit. The barriers between the phases keep each from starting before the
previous one finishes, so `GpuSceneEvidence::timings` gives each phase's
GPU duration as `upload_gpu_ms`, `blas_build_gpu_ms` and
`tlas_build_gpu_ms`. A phase the plan does not need reports 0, and a call
that submits nothing, such as an empty or environment-only plan, reports
`timings.available` false. `renderer.scene.timestamp` times a 131,072-triangle
grid with 1,024 instancer placements through insertion, a transform edit
(a TLAS refit), a material binding, a material edit, an unchanged commit
and removal: every
phase a step runs must measure a positive duration, except the removal's
empty TLAS build, and every other phase must report 0. Its detail lists the
durations; it is a SKIP without timestamp support
([evidence](../reports/2026-10-05-gpu-timestamps.md)).

## Primary rays

`CreateOffscreenRenderer` accepts optional `RayQueryShaders` with explicit
vertex and fragment SPIR-V paths (`path_trace.{index}.vert.spv` and
`path_trace.{index}.frag.spv`, indices 0 through 13). `ShadersIn`
uses `{index}` in the filename to select the compiled pass. An explicit
fragment or compute file still uses specialization constant 0. On devices
with acceleration structures,
`VK_KHR_ray_query` and the `rayQuery` feature, it enables ray queries;
The scene passes also need `fragmentStoresAndAtomics`, `shaderInt64` (the
instance records' addresses), RGBA32F colour attachments with
storage and readback, and the texture table: `descriptorBindingPartiallyBound`
and `shaderSampledImageArrayNonUniformIndexing`, descriptor limits that
allow 1,024 sampled images and 16 samplers in the fragment stage, and
linearly filtered RGBA8 and RGBA32F images with transfers.
`RayQueryCapability` reports support
and the reason when any of these is absent. Supplying both shader paths
creates the scene render pass, 15 persistent graphics pipelines for 14
passes (camera and depth share a shader pair), a descriptor set and a uniform block
alongside the bootstrap pipeline. The descriptor set's partially bound
array of 1,024 sampled images holds a descriptor for each resident
texture's slot, written before a frame when the textures changed; a
released slot's stale descriptor is never read. Sixteen immutable bilinear
samplers without mipmaps, one per pair of wrap modes, go with it; black is
the transparent black border. Missing
shader files on a supported device fail creation; omitting the paths
preserves bootstrap-only callers and makes `RenderScene` fail with an
explanation.

`RenderScene` unprojects Vulkan near/far clip coordinates at pixel centres,
using the inverse of `DrawSummary::world_to_clip` after clip-space conversion.
It supports perspective (including an infinite far plane) and orthographic
cameras, honours display/data windows, and traces triangles with material coverage without
facing culling. Rays begin at the near plane and stop at the far plane. A
singular or non-finite camera fails before recording GPU work.

The scene passes render into their own RGBA32F colour and D32 depth
targets, separate from the bootstrap's RGBA8 ones; each set follows the
clear flags, target reuse and resize rules. The *camera pass* traces each
pixel centre: its closest alpha-accepted hit writes its projected Vulkan window depth
through the existing depth test, and misses preserve the clear or
preceding attachment values. What the colour holds is
`PathTracingSettings::output`: `Barycentrics` is the camera pass's closest
triangle's barycentric weights with alpha 1, the intersection diagnostic;
the *surface pass* writes a diagnostic of the pixel centre's closest hit,
with alpha 1: `ShadingNormal` is the world-space shading normal (below)
the path tracer
would evaluate the hit's BSDF around, the normal diagnostic
of [design policy section 25](../design/DESIGN_POLICY.md#25-debug-and-validation),
`Albedo` the base colour and `RoughnessMetallic` (roughness, metallic, 0),
both after texture lookups;
`Radiance`, the default, is the accumulated path-traced radiance of the
*radiance pass* (below), drawn after the camera pass has written depth.
The TLAS and accumulation-image descriptors and the uniform block (the
environment, the background, the display-window mapping, the instance
records' address and the settings) are updated before each synchronous
submission, so scene rebuilds cannot leave a stale reference. Before any
scene update, there is no TLAS and the passes only clear.

Depth and surface diagnostics apply the same coverage policy, using a
fixed per-pixel seed at sample index 0, independent of the progressive
radiance sample. For fractional opacity, depth is one deterministic
coverage realization, not averaged depth. Cut-outs give exact visibility.

`GpuFrameEvidence::ray_query_used` identifies this path. Where the graphics
queue supports timestamps, a persistent query pool measures the scene
render pass, including clears and excluding readback; the last submission's
`primary_ray_gpu_ms` and `primary_ray_timestamp_available` carry that result.
`GpuFrameEvidence::host_timings` splits a passing call's host wall time,
from a steady clock, into target/descriptor preparation and constant writes,
command recording, fence reset and queue submission, the fence wait,
readback invalidation and product copies, and results/evidence assembly.
The GPU copies the products into host-visible buffers allocated from
host-cached memory where the device offers it (invalidated when not
coherent), so the copies to the products are cached reads
([evidence](../reports/2026-10-25-frame-host-split.md)); the same applies
to the temporal and reservoir readback mirrors. Buffers the host only
writes, such as constants, keep the first host-visible, preferably coherent,
type.
The headless report checks `renderer.ray_query.capability`, `.triangle` and
`.timestamp` with the barycentric output; unavailable features give
explained SKIPs.

## Path tracing

The `Radiance` output is the reference path tracer of
[design policy section 9](../design/DESIGN_POLICY.md#9-baseline-path-tracer):
one camera path per pixel per sample.
`PathTracingSettings::light_sampling` chooses how a path finds emission:
by BSDF sampling alone, the brute-force estimator of the committed
reference, or also by next event estimation
([light sampling](#light-sampling)).
`PathTracingSettings::integrator` selects how the paths are scheduled: the
reference integrator follows each path to its end in a fullscreen fragment
pass (`backend/vulkan/shaders/path_trace.slang`), and the
[wavefront integrator](#wavefront-integrator) passes them between queues
of compute kernels. Both call the same transport steps
(`shaders/common/transport.slang`), so everything below holds for either.

- **Alpha acceptance.** Every triangle candidate evaluates only its opacity
  input before confirmation. Rejection keeps the ray interval, without an
  origin offset, scattering event, throughput change or bounce limit.
  Primary and secondary rays use the same rule. Fractional coverage draws
  from the path RNG; opacity 0, opacity 1 and masks consume no random
  numbers, preserving the opaque reference sample sequence. Primary misses
  use the clear background, secondary misses use the environment. Colour
  alpha with a transparent clear estimates the probability that a primary
  sample accepts any surface.
- **Hit reconstruction.** The instance record's transform places the hit
  triangle's corners in world space; the position is interpolated from the
  barycentrics, and the geometric normal is turned to face the incoming
  ray. Surfaces are two-sided. The hit's material is the material table's
  entry at the instance record's material slot. For a transmitting
  material, the ray enters the solid when it opposes the outward normal:
  the world-space winding normal times the sign of the determinant of the
  instance transform's linear part, so a mirroring transform keeps the
  inside.
- **Texture lookups.** When any of the material's inputs is a lookup, the
  instance's texture-coordinate set is interpolated with the barycentrics
  (or the material's fallback is used), and each lookup samples its
  texture as [above](#materials-and-environment), with the sampler of its
  wrap modes, at (s, 1 - t), since texture rows run from the top. The
  results replace the constants before the BSDF is built. A material
  without lookups interpolates no texture coordinates; a non-identity
  constant normal may still read the set to build its tangent frame.
- **Shading normal.** With supplied normals, the hit triangle's corner
  normals are interpolated with the barycentrics, transformed by the
  cofactor matrix of the transform's linear part (the inverse transpose up
  to a scale) and normalized, then turned to the geometric normal's side.
  The geometric normal stands in without supplied normals, where the
  interpolated normal vanishes, and where the shading normal faces away
  from the incoming ray, which the BSDF could not reflect. The BSDF is
  sampled and evaluated around the shading normal; ray origins are still
  offset along the geometric one.
- **Normal maps.** After the mesh normal is evaluated, the material's
  signed tangent normal perturbs it. The world-space triangle edges and
  its selected corner UVs supply the UV Jacobian. The tangent follows
  increasing s, projected perpendicular to the mesh shading normal and
  normalized; the bitangent is its cross product with that normal, signed
  towards increasing t. Mirrored UVs, mirrored transforms, non-uniform
  scales and shear therefore retain their handedness. Tangents use USD's
  upward t, independent of the image-row flip in texture sampling.
  Missing coordinates, degenerate or ill-conditioned UVs, or a vanishing
  projected tangent use the existing Duff normal-only orthonormal frame.
  The mapped vector is normalized and turned to the geometric normal's
  side. A zero or non-finite vector, or one facing away from the ray,
  leaves the mesh shading normal. The identity `(0, 0, 1)` takes the
  existing path exactly, preserving untextured reference images. Tangents
  are computed per hit; there are no stored vertex tangents or MikkTSpace
  compatibility guarantees.
- **Emission** is added at every hit, the camera's included. With light
  sampling, emission that a sampled direction finds is weighed against
  next event estimation's density for the same point, unless the direction
  was a delta or transmitted one, which next event estimation cannot
  sample: then the emission it finds, the analytic lights it crosses and
  the environment image it escapes to are added unweighted. The path
  records this in its flags; the wavefront integrator stores the flag in
  the last density's word.
- **Analytic lights.** A scattered ray adds the radiance of each
  [analytic light](#analytic-lights) it crosses before its hit, or before
  it escapes: a sphere's near side from outside it, a rect's or disk's
  emitting side, and, for a ray that escapes, each distant light whose
  cone holds its direction. Lights block neither rays nor one another,
  and camera rays pass them. With light sampling, each is weighed against
  next event estimation's density for the direction.
  `PathTracingSettings::light_crossing` chooses how a ray finds them. With
  `LightCrossing::Hierarchy`, the default, it descends the GPU scene's
  crossing hierarchy and tests only the sphere, rect and disk lights whose
  bounds its segment overlaps, and tests the distant lights only when it
  escapes. The hierarchy splits the lights at the median of their centres
  along the axis over which they spread most, so its depth is at most
  ⌈log₂ n⌉; each light's bounds are widened by 10⁻⁴ of its extent plus
  10⁻⁵ of its coordinates' magnitude and rounded outwards, so that rounding
  cannot hide a light the per-light test would find.
  `LightCrossing::Linear` tests every analytic light in order. Both apply
  the same per-light test, so they find the same lights; a ray's three or
  more crossed lights may be summed in a different order. Changing it does
  not restart the accumulation.
- **Direct light.** With light sampling, each scattering event that may
  continue samples one emissive triangle or analytic light through a
  shadow ray, after Russian roulette and before the BSDF sample
  ([light sampling](#light-sampling)). Under BSDF sampling, the same event
  adds each parallel light, which no sampled direction can find, through a
  shadow ray of its own, drawing no random numbers.
- **BSDF.** Every closure provides `BsdfEvaluate`, `BsdfPdf` and
  `BsdfSample`, whose measures, sample weights and random-number use the
  [BSDF API](../design/BSDF_API.md) defines; `lotus-bsdf-test` checks them
  on the CPU. `UsdPreviewSurface`'s closure is a dielectric GGX coat over
  Lambert, blended with the existing
  GGX metal by `metallic`. Dielectric F0 is `((ior - 1)/(ior + 1))²`;
  `ior = 1` removes the interface and recovers uncoated Lambert. In the
  specular workflow, explicit `specular_color` supplies F0 and metallic and
  ior are ignored. Schlick Fresnel has a white grazing limit (including
  the established metal approximation). The diffuse base is attenuated
  on both entry and exit by `(1 - F(wi.z)) (1 - F(wo.z))`, and by the
  non-metal fraction. Reflection uses height-correlated Smith masking and
  alpha `max(roughness², 0.001)`. This reciprocal, single-scattering coat
  omits internal diffuse reflections, GGX multiple-scattering compensation,
  transmission and refraction. A non-finite specular lookup falls back to
  its constant F0. The GGX selection probability is the metal fraction plus
  the non-metal fraction times the maximum component of view Fresnel,
  clamped to [0.05, 0.95] for an active dielectric. The same probability
  weights the GGX visible-normal and cosine-hemisphere PDFs. Samples use
  the complete BSDF's f·cos divided by that mixture density; invalid
  below-surface samples terminate without resampling. For pure metal,
  the GGX density cancels analytically in the weight for mirror precision.
  [Measured verification](../reports/2026-10-08-dielectric-specular.md).
- **glTF PBR's closure** ([contract §6](../design/GLTF_PBR.md#6-the-closure),
  [extensions §6](../design/GLTF_PBR_EXTENSIONS.md#6-the-closure))
  is the [composed closure](../design/LAYERED_BSDF.md) its node definition's
  graph reduces to with iridescence and anisotropy at their defaults:
  a clearcoat over a sheen over
  `mix(layer(GgxSchlick(f0, f90), mix(Lambert(base_color), transmission, transmission)), GgxSchlick(base_color, 1), metallic)`,
  at most six lobes, of which a material builds only those with a weight:
  one with every extension at its default builds the core's three, with the
  core's values bit for bit. The GGX lobes are compensated for multiple
  scattering, `1 + F0 (1 − E1) / E1`, and each layer's base is scaled by
  one minus its top's directional albedo toward the viewer, so a white
  base colour returns everything at every metallic, roughness, transmission
  and specular weight, under any untilted coat and any grey sheen.
  - The dielectric's reflection has `f0 = min(specular_color · F0(ior), 1) · specular`
    and `f90 = specular`. A coloured one dims its base by its largest
    channel, as glTF's specular extension does.
  - Transmission is glTF's thin surface: the reflection lobe mirrored
    through the tangent plane with a Fresnel of 1, tinted by `base_color`,
    without refraction and independent of `ior`. The node definition's
    graph has a refracting `dielectric_bsdf` there; the
    [contract](../design/GLTF_PBR_EXTENSIONS.md#62-transmission-is-thin)
    states the difference. The integrators treat its samples as any
    transmission event's.
  - The clearcoat is a dielectric reflection of index 1.5 with the exact
    Fresnel term, about its own normal, its alpha floored like the base's,
    so it is never a delta. A reflecting lobe scatters into the shading
    normal's hemisphere only: a tilted coat loses what it would send below
    it, up to 5% at a 45° tilt.
  - The sheen is MaterialX's `sheen_bsdf` in its `conty_kulla` mode,
    sampled uniformly over the hemisphere. Its albedo exceeds 1 toward
    grazing outgoing directions at small roughness, where the closure
    scales the lobe to return exactly what it receives.

  The albedos come from the tables, read once per hit: 32 values for the
  base, 16 more under a sheen and 80 more under a coat. Alpha is
  `max(roughness², 0.001)`, where the definition clamps at 10⁻⁵: roughness
  0 is a near-mirror, never a delta. One lobe is chosen in proportion to
  its estimated contribution toward the viewer, at least 0.05, and a
  sample's weight is the closure's f·cos over the mixture density.
  The scene passes compile the composed closure with six lobes and without
  a dielectric's refraction, thin wall and delta paths and without
  attenuation, which no implemented model builds; `lotus-bsdf-test`
  compiles all of it, and holds this closure to an independent evaluation
  of the node definition, a white furnace and the closure a stored
  reservoir surface rebuilds.
- **Transmission.** With metal fraction `m` and `transmission` `t`, the
  surface is `m · metal + (1 − m) · [(1 − t) · coat + t · dielectric]`; the
  layered lobes above share `1 − (1 − m)t`, the metal's renormalized over
  it. The dielectric interface uses the exact unpolarized Fresnel
  reflectance, which is 1 beyond the critical angle on leaving a solid.
  Below the alpha floor, or at `ior = 1`, it is smooth: it reflects about
  the shading normal and refracts by Snell's law along Dirac deltas, and at
  `ior = 1` passes straight through, tinted, at any roughness. Otherwise it
  is the GGX dielectric of Walter et al. (2007): reflection about a visible
  normal, and refraction through it with radiance scaled by `1/η²`, where
  `η` is the index ratio across the interface from the incoming side. A
  thin wall reflects `2R / (1 + R)` and transmits the rest straight
  through, or, when rough, as its reflection lobe mirrored through the
  tangent plane. The scattering event draws the same three random numbers:
  the first chooses the interface with probability `(1 − m)t` and is
  rescaled for the layered lobes otherwise, so `t = 0` takes the layered
  path exactly. Within the interface, reflection has the probability of
  its reflectance. Its weights are `G2/G1`, times the tint for a
  transmission and divided by `η²` for a solid's; the smooth ones omit
  `G2/G1`. BSDF evaluation and its density cover the whole sphere, rough
  refraction and a rough wall's transmission included, in the measures
  of the [BSDF API](../design/BSDF_API.md#5-measures); next event
  estimation, MIS and ReSTIR's targets ask for the reflection side only:
  the layered lobes and the interface's rough reflection. A rough
  interface loses its microfacets' multiple scattering uncompensated.
  [Measured verification](../reports/2026-10-29-dielectric-transmission.md).
- **Environment.** A scattered ray that escapes adds the throughput times
  the environment radiance: the constant's plus the environment image's
  in its direction, weighed by MIS under light sampling
  ([below](#light-sampling)). Camera rays that miss do not see it.
- **Termination.** A path ends after `PathTracingSettings::max_bounces`
  scattering events (64 by default; 0 keeps only the emission the camera
  sees), when a sampled direction is not on its lobe's side of both the
  shading normal and the geometric surface: above both for a reflection,
  below both for a transmission (with authored normals the two can
  disagree), or by Russian
  roulette: before the fourth and every later scattering event, it
  continues with probability `min(max throughput component, 0.95)` and its
  throughput is divided by that probability. Inside a transmitting
  Standard Surface solid of index above 1 the cap is 1. This avoids
  multiplying a surviving high-throughput path by 1/0.95 at each
  [internal reflection](../reports/2026-12-20-standard-surface-hydra.md#sampling-inside-rough-glass).
- **Ray origins** are offset along the geometric normal, towards the side
  the continuation leaves into (Wächter and Binder, *Ray Tracing Gems*
  chapter 6), and secondary rays are unbounded.

- **Randomness.** A sample's PCG sequence is seeded from the pixel's index
  in the target and its sample index: an accumulation's k-th sample uses
  `PathTracingSettings::sample_index + k`. The same scene, camera, target
  and settings render the same bytes.

Light-carrying values in the shaders are `Spectrum`
(`shaders/common/spectrum.slang`), which holds RGB today
([DES-Q3](../design/DESIGN_POLICY.md#53-open-questions)).

### Accumulation and the pixel filter

Each submission of a `Radiance` frame adds one sample per pixel to an
RGBA32F accumulation image: the sum of the radiance of the samples that hit
the scene, and their count.

- **Pixel filter.** A 1-pixel box: a sample's camera ray goes through a
  uniformly distributed point of the pixel's square, through the display
  window's mapping, and every sample has weight 1. Pixels are estimated
  independently.
- **Output.** The colour is the mean of the pixel's `n` samples, a missed
  sample counting as the target's clear colour: hit radiance with alpha 1,
  so with a transparent clear, alpha is the pixel's coverage. It is not
  clamped or tone mapped. A pixel none of whose samples hit keeps the colour
  attachment, cleared or preserved.
- **Continuing and restarting.** A frame continues the accumulation when its
  camera, target size, display and data windows, `integrator`,
  `sample_index` and `max_bounces` match the previous `Radiance` frame's
  and no nonempty
  `UpdateScene` came between; otherwise it restarts it. Recreating the
  targets restarts it too. The clear colour and `max_samples` do not, and a
  `Barycentrics` frame leaves it as it is. `frame_count` samples split over
  several calls give the same bytes as one call.
- **Limit.** `PathTracingSettings::max_samples`, when nonzero, caps the
  samples per pixel; a frame with nothing left to add makes one submission
  that writes the same mean again.
  `GpuFrameEvidence::samples_per_pixel` reports the count, and
  `frames_rendered` the submissions.

`renderer.path.bsdf` and `renderer.path.multibounce` check the transport
against radiance known in closed form or by independent quadrature
([report](../reports/2026-10-05-bsdf-multibounce.md));
`renderer.path.normals` checks the `ShadingNormal` output against an
independent double-precision oracle, and Lambert and mirror radiance that
authored normals decide
([report](../reports/2026-10-06-authored-normals.md));
`renderer.path.textures` checks the `Albedo` and `RoughnessMetallic`
outputs against an independent oracle of Vulkan's bilinear filter and
address modes, and the exact radiance of textured Lambert and emissive
surfaces ([report](../reports/2026-10-06-textures.md));
`renderer.path.normal_maps` compares mapped shading normals with an
independent UV-Jacobian and bilinear oracle, and checks exact mirror
radiance ([report](../reports/2026-10-08-normal-maps.md));
`renderer.path.accumulation` checks the box filter's coverage against the
projected triangle's area in each pixel, unclamped HDR output, split frames
and the restart rules
([report](../reports/2026-10-05-hdr-accumulation.md)).

### Reference images

The reference path tracer's images are of one fixed scene, rendered by
`lotus-headless`
([design policy §26](../design/DESIGN_POLICY.md#26-reference--deterministic-mode)).

- **Scene.** A Cornell box, 128×128 pixels, defined in
  `adapters/common/reference.cpp`. The box spans [-1, 1]³ and is open
  towards the camera. Its walls have a dielectric coat over Lambert:
  white floor, ceiling and back,
  a red left wall and a green right wall. Under the ceiling hangs a black
  emitter with radiance (15, 13, 10). Inside stand a GGX metal block
  (base (0.95, 0.85, 0.6), roughness 0.35) and a white coated diffuse block.
  Dielectrics use the default ior 1.5 and roughness 0.5. The
  environment is black, the bounce limit is the default 64, and the camera
  is 3 units in front of the box with a 45° vertical field of view. Every
  camera ray enters the box, so every pixel's alpha is 1.
- **Deterministic mode.** An image is a function of its first sample index,
  its sample count, the scene, the camera and the target
  ([accumulation](#accumulation-and-the-pixel-filter)). `lotus-headless
  --write-reference <directory>` renders the reference from sample index 0:
  - `cornell-box-mean.pfm`: 1024 samples per pixel in one accumulation.
  - `cornell-box-variance.pfm`: each pixel's per-sample variance,
    estimated from 64 accumulations of 16 samples. These are the same
    1024 samples.

  Both files are committed in `validation/reference/`, regenerated for
  the dielectric coat ([evidence](../reports/2026-10-08-dielectric-specular.md)). Each is a
  little-endian RGB portable float map, with rows from the bottom.
- **The compared images.** `renderer.path.reference` renders one
  accumulation from sample index 2²⁰, independent of the reference's
  samples. It stops at 1, 16, 64, 256 and 1024 spp and compares each image
  with the reference. `--images <directory>` writes the images as
  `cornell-box-NNNNspp.pfm`. `ost build` and the evidence CTest write them
  to `build/<target>/reference-images/`.
- **Statistical match (DES-Q5).** For `N` samples against the reference's
  `M`, a pixel's difference has variance `s²(1/N + 1/M)`, where `s²` is the
  reference's per-sample variance. An image matches the reference when, in
  every channel, two mean differences are within 5 standard errors:
  - the mean difference over the whole image;
  - the mean difference over every tile. A tile is 8×8 pixels, doubled
    until it holds at least 1024 samples, so 32×32 at 1 spp.

  A float-rounding floor of 10⁻⁶ + 10⁻⁵ of the reference's magnitude is
  added to each standard error. For an estimator with less variance than
  the reference's, such as NEE / MIS, `s²` overstates the variance, so the
  test is conservative.
- **Checks on the metric.** The same check renders the scene with the red
  wall reflecting 10% more, at 1024 spp, and the comparison must reject
  it. It also re-renders the reference's own samples and reports whether
  they reproduce the committed mean bit for bit. That is expected only on
  the device and build that wrote the reference, so it does not decide the
  check.

### Material fixtures

LOTUS-MATERIAL-01's `UsdPreviewSurface` fixtures and the MaterialX fixtures
of LOTUS-MTLX-01, LOTUS-TRANSMISSION-01, LOTUS-MATERIALX-04 and LOTUS-MATERIALX-05 are committed USD files in
`validation/materials/`, each with reference images in
`validation/reference/`. `scripts/material_fixtures.py write` generates the
USD files and the images in `validation/materials/textures/`: 8-bit PNG
images without gamma or colour-space chunks, and a Radiance HDR image with
flat scanlines; its `check` command and unit test
fail when a committed file differs from what it generates.
`adapters/common/material_fixtures.cpp` mirrors each fixture as a Lotus
scene, written independently in C++: what the
[Hydra translator](#materials) should extract from the file, decoded
texels included. The mirror keys textures by their files relative to
`validation/materials/` where the translator names resolved paths.

**`material-basics-v1`** covers base colour and metallic/roughness, the
first two items of the
[audit order](../design/ROADMAP_POLICY.md#practical-foundation-workstreams).
A 4×4 grid of UV spheres (32 segments, 16 rings, authored vertex normals,
subdivision scheme none) of radius 0.4 and centres 0.9 apart stands in front
of an unbound backdrop quad at z = −1 whose `displayColor` is 0.5. A camera
at z = 6.5 has focal length 50 over a 32 aperture, so the tangent of half
its field of view is 0.32. A dome of intensity 0.5 and a 3×3 rect light of
intensity 4 at (1.5, 2.5, 4), turned 20° about Y and −30° about X, light it.
Every camera ray hits the backdrop or a ball. The rows, from the top:

| Row | Balls | Authored inputs |
| --- | --- | --- |
| Base colour | White, Red, Dark, Clamped | `diffuseColor` 0.8 grey, (0.8, 0.1, 0.05) and 0.04 grey; (1.25, 0.5, −0.25) with roughness 1.5, which translate to (1, 0.5, 0) and 1 |
| Dielectric roughness | Gloss0, Gloss25, Gloss50, Gloss100 | 0.5 grey at roughness 0, 0.25, 0.5 and 1 |
| Metal roughness | Metal0, Metal25, Metal50, Metal100 | metallic 1 over (0.95, 0.64, 0.54) at roughness 0, 0.25, 0.5 and 1 |
| Workflows | Metallic25, Metallic75, Ior25, Specular | metallic 0.25 and 0.75 over (0.9, 0.6, 0.2) at roughness 0.3; ior 2.5; `useSpecularWorkflow` with `specularColor` (0.9, 0.6, 0.3), whose authored metallic 1 and ior 3 are not read |

Its negative control is the half-rough metal with a 10% darker base colour.

**`material-textures-v1`** covers textures and UV, the third audit item,
at 160×160 under the same camera, lights and backdrop. A 5×5 grid of unit
quads facing the camera, scaled to 0.7 with centres 0.8 apart, carries
`UsdUVTexture` lookups. Unless stated, a card reads `diffuseColor` from the
4×4 RGB `palette.png` under `sRGB` with both wraps `clamp`, through a
`UsdPrimvarReader_float2` of `st`, per face vertex from (0, 0) to (1, 1).
The images are `palette.png` (red 40 + 60x, green 40 + 60y, blue 200 or 60
alternating, x and y the texel's column and row from the top), the
one-channel `ramp.png` (15 + 15(x + 4y)), the two-channel `grey-alpha.png`
(50 + 60x, alpha 230 − 60y), the RGBA `rgba.png` (220 − 60x, 40 + 60y,
40 + 60((x + y) mod 4), alpha 30 + 65x) and the one-channel 64×64
`checker.png` of one-texel cells. The rows, from the top:

| Row | Cards | Authored inputs and expected translation |
| --- | --- | --- |
| Wrap modes | UseMetadata, Clamp, Repeat, Mirror, Mixed | `st` from −0.5 to 1.5; wraps unauthored (`useMetadata`, black), `clamp`, `repeat`, `mirror`, and `repeat` in s with `black` in t |
| Colour spaces and channels | Srgb, Raw, Auto, Grey, GreyAlpha | the palette under `sRGB`, `raw` and unauthored (`auto`, which is sRGB for an 8-bit three-channel image); `ramp.png` and `grey-alpha.png` under `auto`, which stay linear as (r, r, r, 1) and (r, r, r, g), the latter's `a` driving roughness |
| Channels and images | Alpha, Orm, ScaleBias, Missing, NoFile | `rgba.png` under `sRGB` with roughness from its linear `a`; under `raw`, roughness from `g` and metallic from `b` over a constant copper; the raw palette with scale (2, 2, 2, 1) and bias (−0.5, −0.5, −0.5, 0); an unresolvable `./textures/missing.png`, keyed by that path, with scale 0.5 and fallback (0.9, 0.2, 0.6, 1); no file, keyed `\|auto`, with fallback (0.2, 0.6, 0.9, 1) |
| Texture-coordinate sources | Vertex, Indexed, Named, Constant, Absent | `st` per vertex; per face vertex indexed by (1, 0, 2, 3), mirroring s; the reader of `uv1`, `st` turned a quarter; an unconnected `st` of (0.6, 0.3); the reader of a missing `absent` set with fallback (0.1, 0.9) |
| Connections and minification | Transform2d, SecondSource, ColourOnScalar, ScalarOnColour, Minified | a `UsdTransform2d` between reader and texture, rotation 30, scale (2, 2) and translation (0.25, 0), which is translated; metallic from `ramp.png` through a second reader of `uv1`; roughness from an `rgb` output; `diffuseColor` from an `r` output; each of these three takes its default and warns. `checker.png` under `raw` with `repeat`, about 2.4 texels per pixel |

Its negative control is the Repeat card's coordinates half a texel off in
s, as a texel-centre convention error would place them.

**`material-normals-v1`** covers shading normals, tangents and normal
maps, the fourth audit item, at 160×160 under the same camera, lights and
backdrop, on the same 5×5 grid. Spheres are a coarse unit sphere (16
segments, 8 rings, subdivision scheme `none` unless stated) scaled to 0.35;
cards are `material-textures-v1`'s, with `st` per face vertex from (0, 0) to
(1, 1). The mesh-normal rows share a 0.6 grey material of roughness 0.3;
the others are 0.7 grey at roughness 0.4 and read `normal` from the RGB
4×4 `tilts.png` (red 32 + 64x, green 224 − 64y, blue 200) under `raw` with
scale (2, 2, 2, 1), bias (−1, −1, −1, 0) and `clamp`, unless stated: a dome
tilted towards increasing s on the right and increasing t at the top.
`tilts-dx.png` stores the same dome with green 31 + 64y, running down as
DirectX-convention maps do. The rows, from the top:

| Row | Objects | Authored inputs and expected extraction |
| --- | --- | --- |
| Mesh-normal interpolation | Faceted, Vertex, FaceVarying, Uniform, Primvar | no normals (geometric shading); vertex `normals`; `primvars:normals` per face vertex indexed by the face-vertex indices; `uniform` face-centroid directions; `primvars:normals` per vertex over a `normals` attribute of (0, 0, 1), which loses |
| Meshes without usable normals | Computed, LeftHanded, Malformed, Bilinear, Inward | `catmullClark` without normals, Storm's coarse smooth normals; the same with every face reversed under `leftHanded`, which triangulates and computes to the same normals; three vertex normals for 114 points under `catmullClark`, which warn and are computed; `bilinear` without normals, geometric; vertex normals pointing inwards, which the shader turns to the geometric side |
| Normal-map encodings | Mapped, Auto, Unscaled, DirectX, Constant | the map as above; without `sourceColorSpace`, so `auto` decodes the 8-bit map as sRGB; under `raw` without scale and bias, read as signed values in [0, 1]; `tilts-dx.png` with scale (2, −2, 2, 1) and bias (−1, 1, −1, 0), the Mapped card's normals again; the constant (0.4, 0.3, 0.866), which names no texture-coordinate set and so takes the normal-only frame |
| Tangent frames | MirroredS, Rotated, MirroredTransform, Stretched, AbsentSet | the Mapped material with `st` mirrored in s; turned a quarter; under scale (−0.7, 0.7, 0.7); under scale (0.7, 0.35, 0.7); the reader of a missing `absent` set with fallback (0.25, 0.75), one texel at the normal-only frame |
| Normal maps on spheres | SphereVertex, SphereFaceted, SphereComputed, SphereGlossy, SphereConstant | `st` per face vertex, longitude by latitude times (4, 2), with the map under `repeat`: over vertex normals, no normals and `catmullClark` normals; over vertex normals on a copper metal of roughness 0.25; the Constant material over vertex normals |

Its negative control is the Mapped material's green read flipped, as a
DirectX/OpenGL convention error would read it; it changes five cards.
`usdchecker` reports the Auto, Unscaled and DirectX lookups, which depart
from the specification's normal-map encoding on purpose.

**`material-emission-v1`** covers emission, the fifth audit item, at
160×160 under the same camera, lights and backdrop, on the same 5×5 grid of
`material-normals-v1`'s cards and coarse spheres. Unless stated, a material
authors only `emissiveColor`, its other inputs taking their defaults; cards
have no texture coordinates, and textured ones `st` per face vertex from
(0, 0) to (1, 1), reading `material-textures-v1`'s images under `clamp`.
`glow.hdr` is a 4×4 Radiance image whose texel at column x and row y from
the top has mantissas (240 − 50x, 80 + 50x, 160) and exponent 127 + y, so
it decodes exactly to the mantissas times 2^(y − 9): from at most 0.47 on
the top row to 3.75 on the bottom one. The rows, from the top:

| Row | Objects | Authored inputs and expected translation |
| --- | --- | --- |
| Constant emission | Warm, Bright, Dim, Clamped, NonFinite | (1, 0.6, 0.2); (6, 6, 6), above 1 and kept; (0.05, 0.1, 0.2); (2, −1, 0.5), which translates to (2, 0, 0.5); (inf, 1, 1), whose non-finite component leaves the default (0, 0, 0) |
| Emitters' surfaces and transforms | Metal, Back, Mirrored, Stretched, Sphere | (0.6, 0.2, 0.1) over a copper metal of roughness 0.25 on a sphere with vertex normals; Warm on a card wound clockwise, seen from behind; under scale (−0.7, 0.7, 0.7); under scale (0.7, 0.35, 0.7); (0.4, 0.8, 1) on a sphere without normals |
| 8-bit emission maps | Srgb, Raw, Auto, Grey, ScaleBias | the palette under `sRGB`, `raw` and unauthored (`auto`, sRGB); `ramp.png` under `auto`, linear (r, r, r); the raw palette with scale (3, 3, 3, 1) and bias (0.2, 0.1, 0, 0) |
| Fallbacks and HDR maps | Missing, Inverted, Hdr, HdrAuto, HdrSrgb | an unresolvable `./textures/missing.png` with fallback (2, 1, 0.5, 1); the raw palette with scale (−1, −1, −1, 1) and bias (1, 1, 1, 0); `glow.hdr` under `raw` and unauthored, both linear `Rgba32Float`, and under `sRGB`, which the adapter decodes on the CPU |
| Arrangements in assets | Tilted, TexturedSphere, Shared, Unlit, Subset | Warm on a card turned 60° about X; the sRGB palette under `repeat` on a sphere with `st` longitude by latitude times (4, 2); one sRGB palette lookup driving both `diffuseColor` and `emissiveColor`; the same emission over `diffuseColor` (0, 0, 0) and `ior` 1, which removes the specular interface, as an unlit asset would be authored; a card of two quads bound to a 0.6 grey of roughness 0.3 whose right face a `GeomSubset` binds to Warm |

Its negative control is the sRGB palette decoded as raw, as a colour-space
error would read an emission map; it changes four objects. `usdchecker`
reports only the unresolvable `missing.png`.

**`material-alpha-v1`** covers alpha masks, the sixth and last audit item,
at 160×160 under the same camera, lights and backdrop, on the same 5×5 grid
of cards and coarse spheres. Constant cards are teal, (0.2, 0.6, 0.7);
masks read `opacity` from a lookup's `a` and `diffuseColor` from its `rgb`
under `clamp` at `st` per face vertex from (0, 0) to (1, 1), with
`opacityThreshold` 0.5, unless stated. `cutout.png` is an 8×8 RGBA image
of red 60 + 20x, green 200 − 15y and blue 60, whose alpha is 255 on a disc
of 24 texels, 96 on a ring of 20 around it and 0 in the 20 corner texels.
The rows, from the top:

| Row | Objects | Authored inputs and expected translation |
| --- | --- | --- |
| Constant coverage | Half, Quarter, Zero, Presence, Clamped | `opacity` 0.5, 0.25 and 0, stochastic coverage; 0.5 with `opacityMode = presence`, which is not read, so Presence is Half; opacity 1.5 and threshold 2, which clamp to 1 and 1 and accept |
| Constant thresholds | Below, Equal, Above, NonFinite, ThresholdMap | opacity 0.4, 0.5 and 0.6 under threshold 0.5: rejected, accepted at equality, accepted; opacity −inf and threshold inf, which keep the defaults 1 and 0; opacity 0.5 under a threshold connected to `ramp.png`'s `r`, which takes the default 0 and warns |
| Masks by image | Alpha, Cutout, GreyAlpha, Ramp, NoAlpha | `rgba.png` under `sRGB`, whose linear alpha rises with x; `cutout.png` under `sRGB`; `grey-alpha.png` unauthored, linear, its `a` the image's second channel; teal with `opacity` from `ramp.png`'s `r` under `raw`; the RGB palette under `sRGB`, whose `a` is 1 |
| Lookups | Fractional, Inverted, BlackBorder, Missing, Minified | `cutout.png` without a threshold, stochastic; teal with `cutout.png`'s alpha under scale (1, 1, 1, −1) and bias (0, 0, 0, 1), a hole; the palette under `black` with `st` from −0.5 to 1.5, whose border is transparent black; an unresolvable `./textures/missing.png` with fallback (0.9, 0.2, 0.6, 0.3) without a threshold, coverage 0.3; teal with `opacity` from `checker.png`'s `r` under `raw` and `repeat`, about 2.4 texels per pixel |
| Arrangements in assets | Stacked, SphereCutout, GlowingMask, GlowingHalf, DisplayOpacity | two quads bound to Half, the unit card and a 0.6 one 0.4 in front of its upper right; `cutout.png` under `repeat` on a sphere with vertex normals and `st` longitude by latitude times (4, 2), whose far side shows through; `emissiveColor` (1, 0.6, 0.2) masked by `cutout.png`'s alpha; the same emission at `opacity` 0.5; an unbound card with `displayColor` teal and `displayOpacity` 0.3, its coverage |

Its negative control decodes the alpha of the 8-bit sRGB images as sRGB,
as a decoder treating alpha as colour would; it changes six objects.
`usdchecker` reports only the unresolvable `missing.png`, not the
threshold's connection.

**`material-mtlx-v1`** covers the MaterialX Standard Surface subset at
160×160 under the same camera, lights and backdrop, on a 5×5 grid of the
emission fixture's spheres, with vertex normals, and cards. Every material's
surface is an `ND_standard_surface_surfaceshader` behind
`outputs:mtlx:surface`; images are `ND_image` nodes at the default
coordinates, `st`, under the default periodic address modes unless stated.

| Row | Objects | Authored inputs and expected translation |
| --- | --- | --- |
| Constants | Defaults, Weighted, Metal, Ior, NoSpecular | nothing authored, so base colour 0.8 and roughness 0.2; `base` 0.5 times `base_color` (0.9, 0.3, 0.1); `metalness` 1 over (0.95, 0.64, 0.54) at `specular_roughness` 0.3; `specular_IOR` 2.5 over (0.1, 0.2, 0.6) at 0.1; `specular` 0, which suppresses reflection, over 0.6 grey at 0.1 |
| Constants on cards | Emissive, Opacity, Clamped, Lobes, Precedence | black with `emission` 2 times `emission_color` (1, 0.6, 0.2); teal with grey `opacity` 0.5, stochastic coverage; `base` 1.5 times (1, 0.5, −0.25), `metalness` −1 and `specular_roughness` 1.5, which translate to (1, 0.5, 0), 0 and 1; teal with `coat` 1, `sheen` 0.5 and `subsurface` 1, of which only subsurface is ignored and warns; blue (0.1, 0.2, 0.8) beside a red universal `UsdPreviewSurface`, which the MaterialX surface overrides |
| Images | Srgb, Raw, WeightedImage, Channels, EmissionMap | the palette under `srgb_texture`; the palette without a colour space, raw; the sRGB palette under `base` 0.5, a separate weight; copper with `metalness` from `ND_extract_vector3` index 2 of `rgba.png` and `specular_roughness` from `ramp.png`, both raw; black with `emission` 1 times `ND_convert_vector3_color3` of the raw palette |
| Coordinates | Periodic, Clamp, Mirror, Constant, Named | the sRGB palette over `st` from −0.5 to 1.5 under the default periodic, `clamp`, `mirror` and `constant` address modes, the last with a transparent black border; the palette at `ND_geompropvalue_vector2` `uv1`, `st` turned a quarter |
| Normals and graphs | NormalMap, NormalScale, Tiled, Fileless, Untranslated | `ND_normalmap_vector2` of `tilts.png` on a sphere with `st` longitude by latitude times (4, 2), scale 2 and bias −1; the same map on a card at `scale` (0.5, 0.5), x and y scale 1 and bias −0.5; `ND_tiledimage_color3` with `uvtiling` (1, 1), Srgb's lookup; an `ND_image_color3` without a file whose `default` (0.2, 0.6, 0.9) is a constant; `ND_power_color3FA` of the sRGB palette, a graph that does not fold, which keeps the default and warns |

Its negative control ignores WeightedImage's base weight, as a translator
reading only `base_color` would; it changes one card. Its Lobes card
authored `transmission` 1 until transmission was translated; `subsurface`
replaced it, so that the card and the images stay as they were. Its
Untranslated card multiplied the palette by 0.5 until
[graphs were folded](#materialx-node-graphs); a power replaced the product
for the same reason.

**`material-graphs-v1`** covers the
[MaterialX graph translation](../design/MATERIALX_TRANSLATION.md#7-tests) at
160×160 under the same camera, lights and backdrop, on a 5×5 grid of cards
with `st` over the unit square. Every material is a Standard Surface whose
inputs a node graph drives; the palette is `palette.png` under
`srgb_texture` unless stated.

| Row | Objects | Authored graph and expected translation |
| --- | --- | --- |
| Colour space and channels | SrgbConstant, LinearConstant, SrgbImage, RawImage, Separate | `base_color` (0.8, 0.4, 0.2) authored in `srgb_texture`, decoded when folded; the decoded colour authored linear, the same material; the palette under `srgb_texture`; the palette without a colour space, raw; copper with `specular_roughness` and `metalness` from `ND_separate3_vector3`'s `outy` and `outz` of `rgba.png` |
| Arithmetic | ColorImage, Multiply, Mix, Weighted, Add | `ND_gltf_colorimage`'s `outcolor` with `color` (1, 0.5, 0.25, 1), a lookup scaled per channel; `ND_multiply_color3FA` by 0.5; `ND_mix_color3` of the palette over black at 0.5; `base` 0.5 times the palette — three ways to produce the same image; `ND_add_color3FA` of the halved palette and 0.1, scale 0.5 and bias 0.1 |
| Coordinates | Tiled, PlaceSrt, PlaceTrs, GltfRotated, CoordinateMath | `ND_tiledimage_color3` with `uvtiling` (2, 3) and `uvoffset` (0.25, 0.5); the palette at `ND_place2d_vector2` about (0.5, 0.5) with scale (2, 1), rotation 30 and offset (0.1, 0.2) in operation order 0, then 1; `ND_gltf_image_color3` with the same scale, rotation and offset; the palette at `ND_geompropvalue_vector2` `st` times (2, 2) plus (0.25, 0) |
| Normals and arithmetic | GltfNormal, NormalMap, Invert, Combine, Clamp | `ND_gltf_normalmap` of `tilts.png`; `ND_normalmap_float` of the same image, the same lookup but for its value without the image; `ND_invert_color3`, scale −1 and bias 1; `ND_combine3_color3` of the palette's separated channels with red halved; `ND_clamp_color3` to [0, 1], which is `base_color`'s own range, so SrgbImage's material |
| Defaults and diagnostics | MixDefault, Fileless, Folded, Alpha, Diagnosed | `ND_mix_color3` of the palette over (0.2, 0.6, 0.9) with no `mix`, the background; an `ND_gltf_image_color3` without a file, its `default` 0.5 grey times `factor` (0.4, 1, 1.6); `ND_power_color3FA` of a constant sum, folded to a constant; a colour-4 `rgba.png` through `ND_convert_color4_color3` with `specular_roughness` from `ND_extract_color4` index 3; `ND_multiply_color3` of two images, which keeps the default and warns |

The Hydra test also compares the materials that say one thing in two ways
with each other: SrgbConstant and LinearConstant; Multiply and Mix;
Clamp and SrgbImage; and GltfNormal and NormalMap apart from
their fallback. The headless comparison also substitutes Multiply for
Weighted and checks the image against the same reference. Its negative control turns GltfRotated's rotation the other
way, as a translator that did not negate glTF's rotation would; it changes
one card.

**`material-transmission-v1`** covers the
[transmission contract](../design/TRANSMISSION.md) at 160×160 under the
same camera, lights and backdrop, on the middle three rows of the grid:
the MaterialX fixture's spheres, with vertex normals, and cards. Every
material is a Standard Surface whose `transmission` is a constant 1 unless
stated, at `specular_IOR` 1.5 and Standard Surface's default roughness 0.2
unless stated.

| Row | Objects | Authored inputs and expected translation |
| --- | --- | --- |
| Solid spheres | Smooth, Rough, Tinted, Matched, Partial | `specular_roughness` 0; 0.35; `transmission_color` (0.9, 0.45, 0.15) at 0; (0.5, 0.8, 0.9) at `specular_IOR` 1 and roughness 0.4, which passes straight through, tinted; `transmission` 0.5 over teal at `metalness` 0.25 and roughness 0.15 |
| Thin-walled cards | ThinSmooth, ThinRough, ThinTinted, ThinMatched, ThinDense | `thin_walled` true with roughness 0; 0.4; `transmission_color` (0.3, 0.7, 0.9) at 0.1; (0.9, 0.6, 0.3) at `specular_IOR` 1; `specular_IOR` 2.42 at 0 |
| Spheres | Mirrored, Depth, NoSpecular, Ignored, Graph | Smooth's material under x scale −0.35, which keeps the solid's inside; amber `transmission_color` under `transmission_depth` 0.5, which translates to white and warns; `specular` 0, which keeps `specular_IOR` to refract with; `transmission_scatter` (0.5, 0.2, 0.1) and `transmission_dispersion` 20, ignored with a warning; `transmission` from `ND_image_float` of `ramp.png`, over teal at 0.3 |

Its negative control ignores Tinted's transmission colour, as a translator
that read only the weight would; it changes one sphere.

**`material-transforms-v1`** covers `UsdTransform2d` at 160×160 under the
same camera, lights and backdrop, on cards on the middle three rows. Lookups
repeat and are of `palette.png` under sRGB at `st` unless stated.

| Row | Cards | Authored transform and expected translation |
| --- | --- | --- |
| The transform's parts | Scale, Rotate, Translate, Combined, Flip | scale (2, 2); rotation 30; translation (0.25, 0.5); rotation 30, scale (2, 1) and translation (0.25, 0); scale (−1, 1) |
| Other inputs and chains | NormalTurned, NormalTiled, PerInput, Chain, Emission | `tilts.png` as a normal map under rotation 90, whose tangent frame must turn with it; under scale (3, 3); an untransformed base colour with roughness from `ramp.png` under scale (4, 4); scale (2, 2) feeding rotation 45, which compose; the palette as emission over black under rotation 60 |
| Other coordinates and limits | ConstantIn, Absent, Coverage, Identity, Connected | a constant `in` (0.5, 0.25) and translation (0.125, 0.5); a reader of an absent set, whose fallback (0.125, 0.25) the scale (2, 2) still applies to, both clamped; `cutout.png`'s alpha as a mask under rotation 45; a transform with no authored parameter; a connected rotation, which is not translated, so `diffuseColor` takes its default and warns |

Its negative control reverses Rotate's rotation. The references come from the
shader they check, so the headless check also bakes each material's shared
transform into its mesh's coordinates and fallback and requires that image to
match the same reference: the lookup and the tangent frame must agree with
transforming the coordinates directly.

**`material-subsets-v1`** covers `GeomSubset` bindings at 160×160 under the
same camera, lights and backdrop, on the middle three rows: cards of two
quads, left (face 0) and right (face 1), and a coarse sphere with vertex
normals. Looks are a 0.6 grey, a red and a blue of roughness 0.3 unless stated.

| Row | Objects | Authored subsets and expected parts |
| --- | --- | --- |
| Bindings | Partial, Full, Unbound, NoBinding, OtherFamily | Red on the right over the mesh's grey; red and blue on both faces, leaving no part for the mesh's own binding; red on the right of an unbound card with teal `displayColor`, whose left takes the private material; a subset without a binding, which UsdImaging gives the mesh's blue, so that no part splits off; a subset of family `other` binding red, which UsdImaging hands over and Storm shows |
| Part contents | Sets, Emitter, Covered, Overlap, OutOfRange | a sRGB palette at `st` on the right and at `uv1` on the left, each part reading its own set; emission (2, 1, 0.5) on the right, which enters the light table; `opacity` 0.5 on the right; two subsets naming the right face, where the first keeps it and the second, left empty, makes no part, with a warning; an index out of range, which warns and is dropped |
| Geometry | Sphere, Hole, Shared, Colored, Mirrored | red on the top 32 faces, both parts keeping the mesh's normals; face 0 a hole, leaving only the subset's part; two subsets sharing red; a reader of `tint` vertex colours on the right, each part keeping its corners; red on the right under x scale −0.7 |

Its negative control ignores Partial's subset binding, as a host reading only
the mesh's binding would.

**`material-primvars-v1`** covers colour primvars and display coverage at
160×160 under the same camera, lights and backdrop, on the middle three rows.

| Row | Objects | Authored primvars and expected translation |
| --- | --- | --- |
| `UsdPrimvarReader_float3` on `diffuseColor` | Vertex, Varying, FaceVarying, Uniform, Constant | `tint` per point; per point as `varying`; indexed per face vertex; per face of two quads; one value, stored once for the mesh |
| Readers' edges and an unbound mesh | ReadDisplay, Absent, Clamped, Glowing, DisplayVertex | a reader of a bound mesh's constant `displayColor`; a reader of an absent set, whose fallback (1.5, 0.25, −0.5) clamps; a `float3` `tint` (1.5, −0.5, 0.5) the shader clamps, beside a `point3f` `rest`, which is no colour set; a reader on `emissiveColor`, which keeps black and warns; an unbound card's vertex `displayColor` |
| Unbound meshes | DisplayUniform, DisplayIndexed, OpacityColor, OpacityOnly, OpacityVertex | per-face `displayColor`; indexed per-face-vertex; constant teal with `displayOpacity` 0.25; `displayOpacity` 0.5 alone, over the default grey; a vertex `displayOpacity`, which warns and stays opaque |

Its negative control swaps Vertex's red and blue.

**`material-gltf-v1`** covers [MaterialX's glTF PBR](#materialx-gltf-pbr)
([contract §8.3](../design/GLTF_PBR.md#83-the-fixture)) at 160×160 under
the same camera, lights and backdrop, on a 5×5 grid of coarse spheres with
vertex normals and cards with `st` over the unit square. Every material is
an `ND_gltf_pbr_surfaceshader`; images repeat.

| Row | Objects | Authored inputs and expected translation |
| --- | --- | --- |
| Constants, on spheres | Defaults, Dielectric, Glossy, Metal, Mixed | no input, the definition's rough white metal; (0.8, 0.2, 0.1) at metallic 0 and roughness 0.5; 0.5 grey at metallic 0 and roughness 0.1; copper at metallic 1 and roughness 0.3; (0.9, 0.6, 0.2) at metallic 0.5 and roughness 0.3 |
| Textures | Image, Factor, ColorImage, Packed, Rotated | the sRGB palette as usd-gltf-plugins authors a base colour, `ND_image_color4` through `ND_convert_color4_color3`; the same times (1, 0.5, 0.25) by `ND_multiply_color3`; `ND_gltf_colorimage` with that `color`, the same material; copper with roughness and metallic from `ND_extract_vector4` at 1 and 2 of `rgba.png` as `ND_image_vector4`; `ND_gltf_colorimage` with scale (2, 1), rotation 30 and offset (0.1, 0.2) |
| Normals and emission | GltfNormal, NormalMap, NormalMetal, Emissive, EmissiveMap | `ND_gltf_normalmap` of `tilts.png` on a 0.7 grey of roughness 0.4; `ND_normalmap_float` of the same image, the same lookup but for its value without the image; the map on a copper metal sphere of roughness 0.25 with `st` longitude by latitude times (4, 2); `emissive` (1, 0.6, 0.2); the sRGB palette as `emissive` with `emissive_strength` 2 |
| Alpha | Opaque, Mask, MaskZero, MaskAll, Blend | `alpha` 0.3 under the default `OPAQUE`, which does not read it; `cutout.png`'s colour with its alpha under `MASK` at the default cutoff 0.5; `alpha` 0.2 under `MASK` with cutoff 0, opaque; `MASK` with cutoff 1.5, which hides the card; the cut-out under `BLEND`, stochastic coverage |
| Unrepresented inputs | Iridescence, Thickness, Unlit, Anisotropy, VertexColor | `iridescence` 1 and `thickness` 1 over the Dielectric material, each raising `UnrepresentedInput` and rendering as it; a black base of roughness 1 that emits teal, with `specular` 0 as the plugin authors `KHR_materials_unlit`, so without a reflection lobe; `anisotropy_strength` 1, as the first two; a base colour of `ND_geompropvalue_color3` times a factor, which raises `UnsupportedNode` and keeps the default white |

Its negative control reads Packed's metallic from green and its roughness
from blue. The Hydra test also requires Factor and ColorImage to translate
to one material, GltfNormal and NormalMap to differ only in their fallback,
and Iridescence, Thickness and Anisotropy to be Dielectric's material.

**`material-gltf-extensions-v1`** covers the model's
[extensions](../design/GLTF_PBR_EXTENSIONS.md#74-the-fixture) on the same
grid, with spheres wrapped in `st`, longitude by latitude times (4, 2),
where a lookup reads. Scalar lookups read channels of `rgba.png` as
`ND_image_vector4` through `ND_extract_vector4`.

| Row | Objects | Authored inputs and expected translation |
| --- | --- | --- |
| Reflection, on spheres | IorOne, IorHigh, SpecularHalf, SpecularTint, SpecularMap | (0.8, 0.2, 0.1) at roughness 0.2 with `ior` 1, which reflects nothing, and 2.4; `specular` 0.5; 0.6 grey with `ior` 2.4 and `specular_color` (1, 0.3, 0.1); `ior` 2.4 with `specular` from the image's red |
| Transmission, on cards | Glass, GlassRough, GlassTinted, GlassHalf, GlassMap | white with `transmission` 1 at roughness 0 and 0.4; teal at roughness 0; (0.9, 0.6, 0.2) with `transmission` 0.5 at roughness 0.3; `transmission` from the image's green |
| Clearcoat, on spheres | Coat, CoatMetal, CoatRough, CoatOverBumps, CoatNormal | `clearcoat` 1 over the red dielectric at roughness 0.7; 0.5 over copper; with `clearcoat_roughness` 0.5; over a base with `ND_gltf_normalmap` of `tilts.png` as `normal`, the coat staying smooth; with that map as `clearcoat_normal` over a smooth base |
| Sheen, on spheres | Sheen, SheenColor, SheenRough, SheenMap, SheenCoat | over a dark rough dielectric: white at `sheen_roughness` 0.7; (0.9, 0.4, 0.1) at 0.5; 0.5 grey at 1; the sRGB palette with roughness from the image's green; the coloured sheen under `clearcoat` 1 |
| Together and unrepresented | All, CoatMap, SpecularColorMap, Thickness, Diagnosed | every extension on one metallic-0.3 material; `clearcoat` and its roughness from the image's red and blue; `specular_color` from the palette; GlassTinted with `thickness` 1, which raises `UnrepresentedInput` and stays thin; Coat with `iridescence` 1 and `anisotropy_strength` 1, each raising `UnrepresentedInput` |

Its negative control exchanges CoatRough's `clearcoat` and
`clearcoat_roughness`. The Hydra test also requires Thickness to be
GlassTinted's material, Diagnosed to be Coat's, and the base's and the
coat's normal maps to stay apart.

**`material-standard-surface-v1`** covers [six rows of Standard Surface
materials](../design/STANDARD_SURFACE.md#74-the-fixtures), including two
independent base lookups, a separate coat normal, emission through coat
and textured transmission. The negative control exchanges coat and sheen
colours on CoatedSheen.

**`material-openpbr-v1`** compares [five spheres and five textured
cards](../design/OPENPBR.md#textured-surfaces). The negative control
removes the independent coat normal map from CoatNormal. The other
objects keep their original materials.

- **glTF PBR furnace.** `renderer.path.gltf_furnace` renders a white glTF
  PBR plane in a white constant environment through an orthographic
  camera, at view cosines 1, 0.5 and 0.125, under both integrators with
  BSDF sampling and NEE/MIS, at 32 spp: metallic 0 and 1 at roughness 0.2
  and 1, then a clearcoat, a rough half-weight clearcoat, a white sheen,
  `transmission` 1 and 0.5, and every extension together, 120 planes. No
  scattered ray meets the plane again, so each image's mean is the
  closure's albedo, which must be 1 within five standard errors and the
  albedo tables' bound of 8·10⁻³. It crosses the table buffer, the scene
  pass and the integrators with a known answer, and the transmitting
  planes cross a composed closure's transmitted sample.
- **Standard Surface furnace.** `renderer.path.standard_surface_furnace`
  uses the same cameras and sampling modes on six white planes. The two
  dielectrics (roughness 0.2 and 1), coat, sheen and thin wall expect 1,
  and the conductor expects 0.99. The bound is five standard errors plus
  0.02 for the closure and table approximation.
- **OpenPBR.** `renderer.path.openpbr_furnace` checks rough diffuse and a
  coated dielectric/metal mixture under fuzz at three angles, with the
  same bound as Standard Surface. `renderer.path.openpbr_glass` checks
  two nested index-matched boxes under a white sky on both integrators.
  Each medium contributes one scene unit of absorption. A rectangle
  at their centre adds light after half a unit in each medium.
- **Coated emission.** `renderer.material.standard_surface_emission`
  checks the radiance of a tilted plane at 0, 45 and 70 degrees with
  independent fallback lookups for strength and colour. A diffuse plane
  lit by the back side of an index-matched coated emitter must also agree
  with a double-precision integral over both planes. Both integrators run
  the two checks with BSDF sampling and NEE/MIS.
- **Analytic transmission.** `renderer.material.transmission` checks the
  dielectric lobe against independent double-precision oracles through
  both integrators, BSDF sampling and NEE/MIS, and the reference
  integrator with initial reservoirs, at 64 spp under orthographic views.
  Preview and Standard Surface share the smooth-interface checks and
  furnace tests. The rough thin-wall quadrature applies to Preview alone.
  Smooth solid slabs and smooth thin walls at 0, 45 and 70 degrees before a
  parallel emitter of radiance 1 behind them, under a black sky, must
  transmit `(1 − R) / (1 + R)` times their tint per crossing; a mirrored
  slab must keep its inside; a rough thin wall at 0 and 60 degrees must
  transmit its directional transmittance by half-vector quadrature; an
  index-matched rough wall must pass its tint. With the emitter a black
  absorber and the sky white, a slab and a wall at 60 degrees must reflect
  `2R / (1 + R)`. Under a white sky alone, a smooth solid sphere, a cube
  that exercises total internal reflection and a thin-walled sphere must
  render 1 at 256 spp with up to 1024 bounces, since light trapped near a
  faceted sphere's rim would otherwise be cut; a rough sphere's loss is
  recorded. Then, in a glass scene lit from behind and in front, NEE/MIS
  and initial reservoirs at 256 spp must match BSDF sampling's 4096-spp
  estimate by the DES-Q5 metric, and both integrators must render its
  64 spp bit for bit.
- **Reference.** `lotus-headless --write-material-reference <directory>`

  renders each mirror in a cleared GPU scene in deterministic mode with BSDF
  sampling from sample index 0: `<fixture>-mean.pfm` holds 4096 samples per
  pixel in one accumulation, and `<fixture>-variance.pfm` each pixel's
  per-sample variance, estimated from 64 accumulations of 64 of the same
  samples.
- **`renderer.material.fixtures`** renders each mirror, in a cleared GPU
  scene, from sample index 2²⁰ through the reference integrator with BSDF
  sampling and with NEE/MIS, and through the wavefront integrator with
  NEE/MIS. Each accumulation stops at 16 and 256 spp and is compared with
  the reference by the [DES-Q5 metric](#reference-images); `--images` writes
  the images as `<fixture>-<mode>-NNNNspp.pfm`. The metric must reject each
  fixture's negative control at 256 spp, and the check records whether the
  reference's own samples reproduce it bit for bit.
- **Hydra.** CTest `lotus-renderer-hydra-material-fixtures` opens each USD
  file through UsdImaging and requires the delegate's scene snapshot to be
  the mirror: the same materials, bindings, triangles, texture coordinates,
  decoded textures (size, format and texels), lights and environment
  exactly, and the same positions, normals, transforms and camera to float
  rounding (2·10⁻⁶, relative above 1). Its GPU-gated `-gpu` variant renders
  the stage through Hydra at 256 spp from sample index 2²⁰ under NEE/MIS
  and BSDF sampling, requires each image to be the backend's image of the
  mirror bit for bit, and compares it with the same reference by the same
  metric.

### Wavefront integrator

`Integrator::Wavefront` is the Renderer Phase 2 integrator
([design policy section 7](../design/DESIGN_POLICY.md#7-wavefront-path-tracing)):
the transport above split into compute kernels
(`backend/vulkan/shaders/wavefront/wavefront.slang`, one entry point
compiled separately per kernel) that run before the scene render pass.

- **Path state.** One slot per target pixel holds the path's ray,
  throughput, last sampling density, radiance, random-number state and the
  hit its ray found between kernels, plus the OpenPBR medium stack.
  Six sections of 16-byte entries (ray origin, ray direction, throughput,
  radiance with the random-number state, hit and four encoded instance
  slots) use 96 bytes per pixel. Each is an array over the slots, so a kernel
  reads and writes only the sections it uses
  (`backend/vulkan/shaders/common/path_state.slang`). A slot's pixel is
  the slot itself and a queued path's depth is its bounce, so neither is
  stored. The last density shares its word with the path flag. Shading
  computes segment length from the reconstructed hit and the ray origin.
  A camera path's throughput
  and last density are not stored either: shading at bounce 0 takes them
  from the path's start. When a path ends, its radiance entry becomes its
  sample in the accumulation's form, the radiance and a weight of 1; a
  camera ray that misses leaves zero. Two ray queues and the hit queue
  each hold up to one slot index per pixel. Each bounce has a ray-queue
  and a hit-queue descriptor: the queue's length and its indirect
  dispatch, which every append keeps current with atomics. The buffers are
  created by the first wavefront frame at a target size, kept until the
  targets are replaced, and are outside the
  [scene memory](#gpu-scene-memory) statistics.
- **Kernels.** *Camera* starts the frame's camera path at every pixel of
  the data window and traces its camera ray: a hit is queued for shading,
  and a miss adds no sample. Then, in each round, *shade* runs one
  scattering event of every queued hit, with
  [light sampling](#light-sampling) tracing its shadow ray inline, and
  queues the continuation ray for the next bounce, or ends the path; from the second round on, *intersect*
  first traces the bounce's ray queue, queuing a hit for shading and
  ending the path of a ray that misses with the environment. After the
  rounds, *tail* follows every path still queued to its end in one
  invocation, as the reference integrator does. Every kernel after the
  camera kernel dispatches indirectly from its queue's descriptor; no
  kernel only does bookkeeping. The render pass's camera pass writes depth
  as before, and a resolve pass adds each pixel's sample from its slot to
  the accumulation (restarting it when the frame is the first sample) and
  writes the accumulated mean.
- **Rounds.** A call records a round for the bounces its previous
  sample's queues held at least 1/16 of the camera rays
  (`kWavefrontTailDivisor`), at least the camera rays' round; the first
  wavefront call records a round for every bounce, `max_bounces + 1`. Fewer recorded
  rounds move work from the rounds to the tail without changing a path's
  transport; a round whose queue is empty dispatches no groups.
  `max_bounces` above `kMaxWavefrontBounces` (1024) fails the frame without
  failing the renderer.
- **Equivalence.** Each path draws its random numbers in the reference
  integrator's order, so a sample index selects the same paths. The
  device's floating-point results may still differ between the fragment and
  compute pipelines; equivalence is judged by the
  [reference tolerance](#reference-images), and bitwise agreement is
  recorded, not required.
- **Evidence.** `GpuFrameEvidence::wavefront_path_counts` holds, for the
  last sample a call added, how many paths entered the ray queue at each
  bounce (element 0 being the camera rays), up to the last bounce that
  traced one; the tail counts its rays at the bounce they leave from.
  `GpuFrameEvidence::wavefront_rounds` is how many of those bounces ran as
  rounds. `GpuFrameEvidence::wavefront_timings` sums that sample's
  camera, intersect, shade and tail GPU durations between timestamps;
  `primary_ray_gpu_ms` still times the whole scene pass, kernels and
  resolve pass included.
- **Requirements.** The scene passes' queue family must also support
  compute, and the renderer needs the wavefront kernels' SPIR-V
  (`RayQueryShaders::wavefront`); without it, a wavefront frame fails.
  The Hydra adapter installs it beside the plugin and selects the
  integrator with the `lotus:wavefront` render setting
  ([below](#integrator-selection-through-hydra)).

`renderer.path.wavefront` runs the `bsdf`, `normals`, `textures`,
`normal_maps`, `opacity`, `multibounce` and `accumulation` scenarios with
the wavefront integrator. Where a fractional coverage draw precedes
scattering (a 25% white layer lit by a light behind the camera's near
plane), the wavefront integrator's 32-spp mean must match the reference
integrator's within 5 standard errors. The reference-image comparison
follows, with the wavefront integrator. It then
renders the same 64 samples of the reference scene with both integrators
and records how many values differ, checks one more sample's queue
occupancy (every camera ray counted, no bounce queuing more paths than the
one before, the tail tracing the bounces after the rounds) and kernel
timings, and checks that switching integrators restarts the accumulation
and that the bounce limit fails cleanly
([equivalence report](../reports/2026-10-10-wavefront-equivalence.md),
[scheduling report](../reports/2026-10-10-wavefront-scheduling.md),
[path-state report](../reports/2026-10-10-wavefront-path-state.md),
[camera and resolve report](../reports/2026-10-11-wavefront-camera-resolve.md)).

### Light sampling

The backend also offers opt-in `LightSampling::RestirInitial` at the primary
surface, retaining NEE/MIS at later bounces. Its candidate measures, emission
partition, diagnostics and limits are owned by the
[reservoir reference](RESTIR.md#initial-gpu-lighting).

`PathTracingSettings::light_sampling` selects the Renderer Phase 3
estimator ([roadmap policy](../design/ROADMAP_POLICY.md#renderer-phase-3--direct-lighting--nee--mis)).
`LightSampling::Bsdf` is brute force: emission counts only where a camera
ray or a sampled BSDF direction happens to find it, except a parallel
light's, which each scattering event adds through its own shadow ray,
drawing no random numbers. The committed reference images are its images; `--write-reference` and the reference check's
bitwise reproduction use it, and so do the transport checks whose exact
expectations are its samples. `LightSampling::Mis`, the default, adds next
event estimation, both integrators running it in the same random-number
order. Changing it restarts the accumulation.

- **Light table.** Each triangle of an instance whose material emits gets
  an entry ([GPU scene](#gpu-scene)), weighed by its world-space area,
  computed in double precision, times its material's emission estimate:
  the mean of its RGB emission, or for a lookup the bound
  `max(scale, 0) + max(bias, 0)` for texels in [0, 1], or the fallback
  when the key names no texture. A float texture's texels may exceed 1, and
  the bound then underestimates its triangles' weight. Coverage is not part
  of the estimate: a masked or partly covered emitter keeps its whole
  weight, and samples landing where it is not present contribute nothing.
  An environment image gets the last
  entry, weighed as a distant light is by the flux through a disk of the
  scene's radius over 2π: π² R² times the mean of its distribution's cell
  values. Each [analytic light](#analytic-lights)
  that emits gets an entry too, weighed by its estimated power over 2π,
  the scale of a triangle's weight (a triangle emits from both sides): half
  its mean normalized radiance times its area, or for a distant light half
  its mean irradiance at normal incidence times the squared radius of the
  sphere about the instances' bounding box, which a disk of that radius
  intercepts. Entries are chosen by Vose's alias method in proportion to
  their weights; each stores its own probability, and an analytic light's
  record a copy. The estimate only steers sampling: emission it misses is
  still found by BSDF sampling, at full weight where the table's density
  is 0.
- **Sampling.** Four random numbers choose an entry, as a column and its
  alias, and a point uniformly by area on its triangle. The point's
  radiance is its emission after texture lookup times its coverage
  (opacity, or 0 or 1 under a mask), the probability that a ray reaching
  it stops there. Its density per solid angle is the entry's probability
  divided by the triangle's area, times the squared distance over the
  cosine at the light. A point below the geometric surface, or one in a
  direction the BSDF does not reflect, contributes nothing, as a sampled
  direction there would. An analytic light uses the same four numbers: a
  sphere seen from outside is sampled uniformly over the cone it subtends,
  then at the cone direction's point on its near side (Pharr et al.,
  *Physically Based Rendering*, 4th edition, section 6.2.4); a rect
  uniformly by area, a disk by Shirley and Chiu's concentric mapping; a
  distant light uniformly over its cone, and a parallel light in its one
  direction with its selection probability as its density. A rect or disk
  seen from behind, or a sphere from inside, contributes nothing. The
  environment image's two numbers choose a row by the rows' cumulative
  distribution and a cell of the row by its own, each continuously, so the
  direction is uniform within its cell (Pharr et al., *Physically Based
  Rendering*, 3rd edition, sections 13.6.7 and 14.2.4). A cell's value is
  the mean of its scaled RGB radiance times sin θ at its row's centre, so
  directions are chosen in proportion to radiance per solid angle; the
  density per solid angle is the entry's probability times the cell's
  density per unit image area over 2π² sin θ. A table without entries
  draws no random numbers.
- **Shadow rays** run from the offset hit position to the point, offset
  off an emissive triangle towards the receiver; they end at an analytic
  light's point, and are unbounded towards a distant light. The first opaque surface
  blocks them; a partially covering surface multiplies the light they
  carry by `1 - coverage`, drawing no random numbers, whose expectation is
  what traced rays' coverage tests produce. Shadow rays towards the
  environment image are unbounded, as towards a distant light. An accepted
  transmitting surface blocks them too: carrying light through it would be
  caustic transport through light sampling, which is
  [deferred](../design/TRANSMISSION.md#7-shadow-rays-and-the-light-table).
  At a transmitting surface a light point below the geometric surface
  contributes nothing, and a fully delta surface (smooth, `transmission`
  1, not metallic) still draws the four numbers and adds nothing; light
  behind or inside glass is found by BSDF sampling alone.
- **MIS.** A light sample is weighed by the power heuristic of its density
  against `BsdfPdf` for the same direction, and emission a sampled
  direction finds by the power heuristic of that direction's density
  against the light table's for the hit point, and so is an analytic
  light's radiance that a sampled direction crosses, against its
  selection probability times its density for the direction; the camera's
  view of an emitter is unweighted, and so is parallel light, and so is
  light found after a delta or transmitted direction. An escaping

  sampled direction's environment-image radiance is weighed against the
  image's selection probability times its density for the direction. The constant environment is not sampled:
  BSDF sampling's cosine-weighted directions sample it better than uniform
  directions do, and escaping rays add it unweighted
  ([measurement](../reports/2026-10-11-emissive-nee-mis.md#the-constant-environment)).
- **Determinism.** Under BSDF sampling no step draws a number or adds a
  term, so the committed reference is reproduced bit for bit. The
  wavefront shade kernel traces the shadow ray inline and, for the emission
  weight and, with analytic lights, for the lights a ray crossed, reads the
  path's ray origin section.
- **Cost.** Light selection takes constant time. With the crossing
  hierarchy (the [default](#path-tracing)), a ray tests only the lights
  whose bounds it enters: on the measured device a 256-light 128×128
  light-sampled frame costs 1.3–1.7× a one-light frame, where testing every
  light cost 9–10×, and the hierarchy adds about 0.1 µs per light of
  slope ([evidence](../reports/2026-10-25-light-crossing-hierarchy.md)).
  Under BSDF sampling every scattering event still loops over the analytic
  lights for parallel lights, and the wavefront shade kernel keeps its
  shadow rays inline
  ([exit review](../reports/2026-10-12-renderer-phase3-exit.md)).

`renderer.path.light_sampling` compares the Cornell box's images under
light sampling at 1–1024 spp with the committed reference by the DES-Q5
metric through both integrators, and renders the same 64 spp through both
(bit for bit on the measured device). Open scenes lit by a constant sky
alone, and by the sky and two emitters (one textured, half covered and of
unequal triangles, one constant) through a 25% coverage layer, are compared
at 256 spp with BSDF sampling's 4096-spp estimate and its per-pixel
variance. It records each estimator's per-sample variance, and in the
Cornell box its GPU time per sample; light sampling must at least halve the
Cornell box's variance and must not raise the sky-lit scene's. It also
checks the light-table sizes, that switching the estimator restarts the
accumulation and that a constant environment edit leaves the table alone
([evidence](../reports/2026-10-11-emissive-nee-mis.md)).

`renderer.path.analytic_lights` lights an uncoated Lambert floor under a
black sky, in OrthographicCamera's view, with each kind of analytic light
alone: a sphere scaled into the camera's view and a smaller normalized
one (whose irradiance does not depend on its radius), a tilted rect behind
whose plane part of the floor lies, a normalized disk stretched
into an ellipse, a normalized 20° distant light and a parallel light; then
with all of them and an emissive square. Each 1024-spp image under either
estimator, and the combined scene's under either integrator, is compared
by the DES-Q5 metric with an independent double-precision oracle: the
floor's albedo over π times the lights' irradiance (Lambert's formula for
polygons, a 1024-gon for the disk, the projected solid angle of a sphere's
or cone's cap, a parallel light's cosine), averaged over 4×4 points of
each pixel. Light sampling must lower each sphere, rect, disk and cone
light's per-sample variance; the combined scene's variance and GPU time
per sample under both estimators, and whether both integrators render its
64 spp bit for bit, are recorded. With the lights above an opaque roof
beyond the camera's near plane the floor must be black under either
estimator and integrator, and under a roof of 50% coverage half as
bright; with the lights below the opaque roof as a ceiling, which every
sampled direction hits, it must match the oracle without the distant
lights under either estimator and integrator. A light edit must restart the accumulation and rewrite only the
light table, and black and zero-size lights must stay off the GPU
([evidence](../reports/2026-10-11-analytic-lights.md)).

`renderer.path.environment` first lights a mirror floor, which reflects
OrthographicCamera's rays straight up, with an 8×4 image whose regions
the OpenEXR layout puts at +Z, ±X, −Z and the poles, under six frames that
each turn a different region up; under BSDF sampling each sample must be
that region's scaled colour exactly, and with a constant sky their sum.
It then lights the Lambert floor with OpenUSD's Stinson Beach image
(`validation/assets/StinsonBeach.hdr`), its pole tilted to the floor's
normal, turned and scaled non-uniformly, plus a constant sky, and compares
1024-spp images by the DES-Q5 metric with an independent double-precision
oracle: the floor's albedo over π times the irradiance by the midpoint
rule on 4×4 points per texel of the bilinear image. Light sampling must
match it through both integrators. The sun holds over half the image's
power in ten texels, which BSDF sampling hits too rarely for the metric's
normal approximation, so both estimators are compared on a copy whose
texels are limited to 8, and light sampling must lower both images'
per-sample variance; each estimator's variance and GPU time per sample
are recorded. An open scene with a glossy metal panel and a 25% coverage
layer under the copy is compared at 256 spp with BSDF sampling's
4096-spp estimate through both integrators, which must render its 64 spp
the same. An image edit must restart the accumulation and rewrite only
the image's distribution and the light table, a constant edit neither,
and an image whose key names no texture must stay off the GPU
([evidence](../reports/2026-10-11-environment-importance-sampling.md)).

### Fixed benchmarks

`lotus-headless --benchmark <json-path>` runs six procedural workloads from
`adapters/common/workloads.cpp`, sharing the reference path tracer and
Cornell scene definition. Workload identities are versioned; changes to
their geometry, textures, materials or camera require a new identity before
comparing measurements. Build identity is supplied with `--benchmark-label`;
the JSON also captures compiler, configuration, OS/architecture, CPU logical
processor count, GPU identity, driver and validation state.

Each workload uses a fresh renderer, a square 128-pixel target and the
reference camera. `--benchmark-size` (16–4096) changes the target's side
for exploratory measurements, recorded as `procedure.width` and `height`;
the Cornell image is compared with the reference only at 128, which
`procedure.cornell_reference_compared` records. Defaults are 8 warmup frames from sample index 1, followed
by a reset to sample index 0 and 64 measured frames, one pixel sample per
frame, with 64 maximum bounces. `--benchmark-frames` and
`--benchmark-warmup` accept 1–4096. `--benchmark-sample-index` selects the
first measured sample (default 0), recorded as `procedure.sample_index`.
The half-open measured range must end at or below 2²¹, where the separate
variance batches start; negative, overflowing and overlapping ranges fail
before output is written. Warmup starts at sample index 1, except at 0
when the measured start is 1, so changing the sequence always resets
accumulation at the measurement boundary.
`--benchmark-integrator reference`
(the default) or `wavefront` selects the
[integrator](#wavefront-integrator), recorded as `procedure.integrator`.
`--benchmark-light-sampling bsdf` (the default, so that earlier
measurements stay comparable) or `mis` selects the
[light sampling](#light-sampling), recorded as `procedure.light_sampling`.
`--benchmark-light-crossing hierarchy` (the default) or `linear` selects
how rays find the analytic lights they cross
([path tracing](#path-tracing)), recorded as `procedure.light_crossing`;
`scene.light_hierarchy_bytes` records the hierarchy's size, and
`scene.materials` and `scene.material_bytes` the material table's entries
and device bytes, its binding table included.
`textured-v1`, `instanced-v1` and `geometry-v1` use a white environment,
coated diffuse surfaces and deterministic grid heights; their light tables
are empty. The lit workloads light the Cornell box's geometry by analytic
lights and by OpenUSD's Stinson Beach image
(`validation/assets/StinsonBeach.hdr`), read from `assets/` beside the
executable.

| Identity | Workload |
| --- | --- |
| `cornell-v1` | The committed reference's scene: 36 triangles in 8 geometries/placements. Its final image must satisfy the [reference tolerance](#reference-images). |
| `textured-v1` | 16 independent 32×32-quad patches, 32,768 unique triangles, 16 materials and 16 procedural 256×256 RGBA8 sRGB textures, with per-corner UVs. |
| `instanced-v1` | One two-triangle prototype in a 64×64 placement grid (4,096 instances). |
| `geometry-v1` | One indexed 512×512-quad grid, 524,288 triangles and 263,169 vertices. |
| `lights-v1` | The Cornell box without its ceiling and emissive panel: 32 triangles in 6 placements, lit by a normalized 0.53° distant light through the open top, a sphere, a rect and a disk light, under a black environment. |
| `environment-v1` | The Cornell box's blocks on its floor scaled to 120 units: 26 triangles in 3 placements under the Stinson Beach image, its sun behind the camera, which looks 25° down. |

`--benchmark-workload <id>` selects one fixture; omitting it retains the
original six. `cornell-gltf-v1` is `cornell-v1` with every material
[glTF PBR](#gltf-pbr) of the same base colour, roughness and emission: what
the second shading model costs beside the first on one scene. Its image is
not `cornell-v1`'s, since the closures differ.

`cornell-materialx-v1` exercises all four shading models in one dispatch.
The red wall uses glTF PBR with clearcoat, the green wall uses Standard
Surface with sheen and the tall metal block uses OpenPBR with coat and
fuzz. The white surfaces and light retain PreviewSurface. The geometry
and camera match `cornell-v1`. The different closures change secondary
paths as well as shading cost.

The additional `many-lights-v1` fixture retains the Cornell
ceiling, removes its emissive panel (34 triangles, 7 placements), and places
256 sphere lights in a 16×16 grid at y=0.85, radius 0.025, radiance
(12, 10, 8), under a black environment. Its ID fixes those parameters.
Unknown IDs fail before output is written. As a light-count control,
`--benchmark-light-grid <1..16>`, accepted only with that workload, replaces
the grid by one of the given side over the same footprint (x and z from
−0.9 to 0.9, or one light at the centre) with the same radius and total
power, each radiance scaled by 256/side². It is recorded as
`procedure.light_grid`, null for the fixture itself.

The viewport's `--workload <id>` uses the same factory and authored camera
without free-camera navigation. It excludes USD input and interaction/resize
tests; omitting it keeps normal interactive behavior. Licensed environment
assets accompany both executables. `--benchmark-warmup N` requires a
benchmark path and a finite frame limit greater than N. It resets the sample
sequence after N discarded frames, and cuts temporal history at that boundary.
The existing viewport JSON fields still describe the whole run; `measurement`
records the post-warmup frame count, raw GPU/CPU populations, mean, median,
nearest-rank p95 and measured pass means. Missing GPU timestamps and passes
are null. The CPU population includes UI, scene update, render and present;
GPU durations exclude untimed presentation/UI/debug passes.

The [shared manifest](../../validation/performance-workloads.json)
fixes MIS, resolution, sample index, bounces, frames, warmup, repeat count
and the permitted motions.
The [runner](../../scripts/performance_baseline.py) invokes either or both
adapters sequentially, preserving reports/logs and headless PFM hashes.
Its `run.json` records build identity, clock conditions, effective manifest,
integrator and capability skips separately from correctness evidence. Each
attempt records its command, log path, report path if present, status and
exit code (null when launch fails or the process times out). A 300-second
timeout preserves partial stdout/stderr and any partial report; launch
errors also have a log. Process failures, timeouts and invalid reports
stop the campaign without retries, retaining earlier successful attempts.
Exit 77 requires a diagnostic to count as a capability skip.
It refuses duplicate workload selections and a nonempty output directory
before launching, to prevent overwriting evidence. `--sample-index` overrides
the manifest's default measured sequence for headless runs only; a nonzero
value with a viewport is rejected before launch. The effective manifest and
each headless report must agree on the sequence start. `--motion` selects one
of the manifest's `motions` for headless runs only (static by default; a
moving run with a viewport is rejected before launch). The effective manifest
records it, and each report must agree and must have edited every measured
frame with the expected refits. The viewport has no motion mode, and neither
frontend covers temporal/SVGF modes or peak process VRAM here.
Headless per-sample variance remains an efficiency proxy;
the viewport does no image readback or quality measurement.

The separate [quality runner](../../scripts/quality_curve.py) measures a
shared static workload at 128×128 with MIS and 64 bounces. It defaults to
`cornell-v1`, using sample index 2²⁰,
disjoint from the committed BSDF reference's 1024 samples starting at 0.
Defaults are 1, 16, 64 and 256 spp, eight discarded warmup frames and three
fresh-process repetitions per checkpoint. `--frames`, `--runs` and `--warmup`
bound the procedure; `--integrator` selects either existing path tracer.
`--workload` selects one shared-manifest ID. Outside Cornell,
`--reference-run` is required: a baseline `run.json` with exactly one
successful headless Reference PT attempt for that workload, MIS, 64 bounces,
one sample per frame and matching dimensions. The reference must contain
more samples than every requested checkpoint. Its image hash must match
the baseline entry, and the RGB PFM must be finite with matching dimensions.
Failed/skipped runs, mismatched settings, missing evidence and modified
images are rejected before launching or creating output. The reference
run, benchmark report, log and PFM are copied under `reference/` and hashed
in `quality.json`, preserving provenance alongside the measured curves.
An explicit reference may also replace Cornell's committed image.
Repeat `--sample-index N` to measure up to sixteen disjoint sample ranges.
Every range spans the largest requested checkpoint; duplicates, overlaps
and intersections with the reference (by default indices 0–1023), warmup
(1 through the warmup count) or variance (starting at 2²¹) are rejected before writing
output or launching. Adjacent, nonoverlapping ranges are permitted.
Each checkpoint runs independently through the shared baseline runner and
retains its manifests, reports, logs and PFMs. Failed attempts stop the
campaign without retries; explained capability skips remain skips.

Its `quality.json` (`lotus-quality-curve-v2`) identifies the `workload` and
retains executable/reference SHA-256 identities, linear-RGB MSE/RMSE over every pixel/channel, image
hashes and sums of the raw measured GPU and blocking render-wall durations.
GPU sums are null without timestamps. These are rendering times excluding
startup, warmup, variance and update checks, not whole-process latency.
`sample_indices` records the selected starts, replacing v1's singular
`sample_index`. Each checkpoint and curve identifies its `sample_index`.
Timing repeats within a sequence use the same sample prefix and must have
identical image hashes. `sample_populations` counts each sequence once
(run 0), retaining RMSE minimum, median, maximum, mean and sample standard
deviation (null for one sequence). Repetitions never enlarge this quality
population. Disjoint indices do not prove statistical independence of the
pseudorandom generator, and this bounded population does not establish
confidence intervals. Times and targets remain per sequence and repetition;
they are not pooled into a population speed ranking.
Each curve links raw attempt evidence through its checkpoint's `run_summary`.
With multiple sequences, raw files live below `sequence-N/`; one sequence
keeps the previous checkpoint directory layout. A later sequence failure
retains completed earlier curves, but leaves `sample_populations` empty
and the campaign unsuccessful.

For each `--rmse-target` (defaults 0.2 and 0.1), the reported time is the
first observed checkpoint whose error and all later observed errors are at
or below that target. Unreached targets have null samples and times; there
is no interpolation or extrapolation between measured sample counts.
This is time to a finite-reference error threshold on one static fixture,
not error against ground truth or a continuous convergence guarantee.
Both the committed BSDF and explicit MIS references have finite-sample noise;
no noise-floor subtraction is made. The
[single-sequence report](../reports/2026-10-25-quality-curve.md)
and [population report](../reports/2026-10-25-quality-populations.md), plus
the [textured comparison](../reports/2026-10-25-textured-quality.md),
own observations and remaining limits.

Optional `--gpu-telemetry nvidia-smi` writes one `*.gpu.json` per attempted
process, linked by `gpu_telemetry` in `run.json`. The
`lotus-gpu-telemetry-v1` sidecar retains timestamped observations for every
NVIDIA device, identified by UUID: driver, power state, graphics/memory
clocks (MHz), GPU utilization (%) and whole-device used/total memory (MiB).
It records raw samples, query durations and per-device min/max ranges.
Unsupported numeric counters are null. Missing tools/devices, timeouts and
malformed responses produce an explicit unavailable or partial telemetry
status with diagnostics; they do not change the renderer's result or retry
the query. Earlier samples and the sidecar survive renderer failure.

The collector samples before launch, periodically across the process and
after exit; these observations include initialization, warmup, variance
measurements and teardown, without frame synchronization. The default
100 ms delay is between queries, whose own duration adds to the interval;
`--gpu-sample-ms` accepts 100–10000 ms. A query can take up to five seconds.
Per-device sampled maxima include other processes, can miss short-lived
allocations and are **not peak process VRAM**. All-device reporting does
not identify which device the renderer selected. Polling may perturb
timings, so it is disabled by default; observed clocks do not prove locked
clocks or a stable performance baseline. The collector never changes clock
settings. See the [collector evidence](../reports/2026-10-24-gpu-telemetry.md).

The report schema is `lotus-benchmark-v1`, separate from OpenStrata's
renderer-evidence schema. It retains raw GPU-pass and blocking render wall
durations plus mean, median, min, max and nearest-rank p95. Pixel samples/s
divide full-frame pixel samples (including misses) by total GPU or wall
time. Only one sample is rendered per call: the backend's final-submission
timestamp cannot be mistaken for the total of a multi-frame call. The
report does not record the GPU's power state, which the driver may lower
between the measured frames; GPU durations are comparable only between
runs made in the same state
([path-state report](../reports/2026-10-10-wavefront-path-state.md#power-states)).

Every workload also renders 16 fresh accumulations of 16 samples from
sample index 2²¹: `per_sample_variance` is the mean over pixels and
channels of each value's variance across them, times 16, and
`variance_gpu_ms` that times the median GPU frame time (null without
timestamps). The time to a given variance is proportional to it, so the
ratio of two runs' values is their ratio of times to equal quality. The
scene's `emissive_triangles`, `analytic_lights` and `environment_sampled`
describe its light table.

Unchanged-scene CPU cost covers `Commit`, extraction and empty `UpdateScene`,
including invariant checks, in 16 batches of 1,000 calls. Rendering and these
updates must leave scene memory, upload and acceleration counters unchanged.
Initial upload/BLAS/TLAS build, one compatible point edit and one transform
edit record blocking backend-update wall time and per-phase GPU timestamps;
CPU scene construction/extraction is outside these update timings. Build and
update counters check that the point edit refits BLAS and TLAS, and the
transform edit refits only TLAS. Each update kind is a single observation per
invocation, not a distribution.

`--benchmark-motion camera|transform|deform` (default `static`, recorded as
`procedure.motion`) instead edits the scene before every measured frame:
it pans the camera's view along x, translates the workload's edited mesh
along x, or shears that mesh's object-space z by x. The offset grows linearly
from the warmup pose to `procedure.motion_amplitude` (0.05) at the last
frame, so consecutive frames always differ, and every measured frame is one
sample after an accumulation restart. The deformed geometry copy is prepared
outside the timed edit. Each frame's `motion` series retain authoring
(`SetCamera`/`SetMeshInstance`/`SetMesh` plus `Commit`), extraction with the
draw summary, blocking `UpdateScene` wall time, its upload/BLAS/TLAS
timestamps and staged bytes. Camera motion must produce empty plans; a
transform must refit only the TLAS and a deformation the edited BLAS and the
TLAS, without builds, in every frame. `motion` totals these refits and upload
submissions, with the scene pool before motion beside the after-motion pool
fields. Variance, the Cornell comparison, unchanged batches and the single
refits apply to one static pose; moving reports null them. The edited mesh
is fixed per workload, so for `instanced-v1` it moves or deforms all 4,096
placements. Hydra dirty tracking, temporal history and viewport presentation
are outside this measurement.

Scene-pool reserved/occupied bytes include device-local and host-visible
resources and exclude renderer targets/constants. Total VRAM is explicitly
unavailable (`null` with a reason), and so are rays/s and average path depth
for the reference integrator. With the
wavefront integrator, each scene's `wavefront` measurements hold the rays
traced per frame from its queue counts, rays per camera path, rays per GPU
second, the bounces run as rounds and per-kernel GPU durations, the tail's
included; they are `null` for the reference
integrator. The blocking render wall duration includes GPU waits,
readback and product copies; `render_host_ms` retains the same frames'
`host_timings` phases (`prepare`, `record`, `submit`, `wait`, `readback`,
`results`) as series, whose sum excludes `RenderScene`'s argument checks.
Enabled validation layers add to the phases whose calls they intercept. A
queue without timestamp support retains wall measurements and emits null
GPU durations/rates.

Each successful scene writes a final RGB PFM beside the JSON, named
`<report-stem>-<scene-id>.pfm`, and checks finite, visible, nonblack output.
Validation messages fail the invocation. Exit codes are 0 for success, 77
for explained unavailable capability, 1 for failures and 2 for CLI errors;
skipped/failed scenes have null measurements. Benchmark options cannot be
mixed with correctness-report options. CTest checks the report contract and
invalid arguments, with an isolated missing-driver variant on Vulkan builds.
Measured numbers and repeatability evidence are in the
[fixed baseline report](../reports/2026-10-10-performance-baseline.md);
times to equal quality on all six workloads are in the
[Renderer Phase 3 exit review](../reports/2026-10-12-renderer-phase3-exit.md).

## Hydra extraction

The adapter keys each mesh by its `SdfPath` string and reads points,
topology, transform, visibility and instancer placements only when their
dirty bits require it. Points and topology are cached so a transform,
visibility or instancer update does not fetch or re-triangulate geometry.

Coarse polygons use OpenUSD's
[`HdMeshUtil` triangulation](https://openusd.org/dev/api/class_hd_mesh_util.html):
fan triangles, winding normalization, hole-face exclusion and coarse-face
mapping. Subdivision refinement and general concave-polygon tessellation
are not implemented. Materials
are [below](#materials).

The `normals` primvar, which UsdImaging takes from `primvars:normals` over
the `normals` attribute, becomes the corner normals: a constant value for
every corner, a uniform value per corner of its face's triangles, a vertex
or varying value by the corner's point, and face-varying values
triangulated by `HdMeshUtil` the way the faces are, holes and orientation
included. Indexed primvars are flattened. Normals whose count does not
match their interpolation, with an index out of range, of another type
than float triples or with a non-finite value are ignored with a warning,
and the mesh uses the same fallback as one without authored normals.
Authored normals are read when the normals or the primvars are dirty.

Without usable authored normals, a mesh whose subdivision scheme is neither
`none` nor `bilinear` receives Storm's coarse smooth normals, using
`Hd_VertexAdjacency` and `Hd_SmoothNormals` from `hd`. Each point's incident
polygon corners contribute their edge cross products before triangulation;
the sum is normalized and expanded to triangle corners. Left-handed
orientation reverses the contributions. As in Storm, hole faces contribute
to adjacency even though they are not traced. Unreferenced points and
degenerate corners contribute zero; a vanishing interpolated normal uses
the geometric normal in the shader. Point and topology edits recompute the
normals, including scheme, orientation and hole changes; removing authored
normals restores the fallback. Usable authored normals win on every scheme.
This smooths the coarse mesh; it does not refine subdivision surfaces or
evaluate limit normals or subdivision creases. `none` and `bilinear` without
authored normals retain geometric shading normals. The UsdImaging test
compares the generated corners with an independent double-precision oracle
([evidence](../reports/2026-10-07-computed-normals.md)).

Every other primvar whose values are float pairs (`float2`, `double2` or
`half2`, such as `texCoord2f[] primvars:st`) becomes a texture-coordinate
set of its name, expanded to corners in the same way, indexed ones
flattened; one that cannot be used warns and is left out. Every primvar of
float triples with a colour role or none (`color3f`, `float3`, not `point3f`,
`vector3f` or `normal3f`) becomes a colour set of its name in the same way,
except that a constant one is stored once for the mesh, and that a mesh with
no binding on itself or on a subset keeps no constant set: nothing would
read it, and a constant `displayColor` is then its private material's.
`points` and `widths` are not read. Texture-coordinate sets, colour sets,
`displayColor` and `displayOpacity` are read with the normals.

`GeomSubset`s the mesh's topology hands over with a material of their own
split it into one scene mesh per subset, named by the mesh's path and
`.lotus:subset:<name>`, bound to that material. Faces no such subset names
stay under the mesh's own path and binding, which disappears when no face
remains. A subset resolved to the mesh's own material, as UsdImaging resolves
one without a binding, makes no part. A face belongs to the first subset naming
it. Each part keeps the triangle order and only the points it uses, in their
order, and the mesh's normals and sets at its corners; normals are computed
before the split, so they stay smooth across parts. Parts share their mesh's
transform, visibility, instancers and render-pass selection. A subset's
overlap with an earlier one and an index out of range warn. Hydra hands over
an invisible mesh's topology without its subsets, so the parts merge until it
is shown again. Faces that an invisible subset hides are not read.

A mesh bound to a `UsdSkel` skeleton has its points computed: UsdImaging hands
them over as the output of a Hydra ext computation. Under scene indices the
`points` primvar is gone, and `UsdImagingDelegate` still answers it with the
rest points, so a computed `points` wins over the primvar. The delegate supports
`extComputation` sprims, and when a mesh's points or primvars are dirty it runs
the computations that output `points` and `normals` on the CPU, during sync.
That covers OpenUSD's linear and dual-quaternion skinning, rigid bindings and
blend shapes. Posed points then follow the path of any deforming mesh: a time
change replaces the geometry, the GPU scene refits its BLAS and the accumulation
restarts. UsdImaging withholds a skinned mesh's authored normals, which would not
fit the pose. As in Storm, such a mesh therefore shades faceted under the `none`
and `bilinear` schemes and with smooth normals from the posed points under the
others. With `USDSKELIMAGING_ENABLE_NORMAL_COMPUTATIONS` set, the computed
normals become its corner normals. GPU skinning is not implemented: OpenUSD's
GLSL kernels are not used. Influences that do not match the points warn in
OpenUSD, which passes the points on unskinned, as if in skeleton space
([evidence](../reports/2026-10-31-skinned-meshes.md)).

Malformed mesh input is warned about and removes any earlier geometry for
that mesh. A later valid sync recovers it. Mesh destruction removes its scene
record. `HdLotusRenderDelegate::GetFrameSnapshot` exposes the same CPU snapshot
for inspection without creating a GPU renderer.

Each Hydra render pass plans and applies a scene update before its frame,
and a newly created renderer resets the extraction.
On ray-query devices each pass adds one sample with `RenderScene`, with
`max_samples` set to the `convergedSamplesPerPixel` render setting (64 by
default), `sample_index` to the `lotus:sampleIndex` render setting (0 by
default), `integrator` to the `lotus:wavefront` render setting
([reference by default](#integrator-selection-through-hydra)) and
`light_sampling` to the `lotus:lightSampling` render setting
([light sampling by default](#light-sampling-through-hydra)); the render
pass and the colour buffer report convergence when the
accumulation reaches its sample count. Point, normal, topology, transform,
visibility and instancer edits, like camera, framing,
`lotus:sampleIndex`, `lotus:wavefront` and `lotus:lightSampling` changes,
restart the
accumulation. Other devices
retain the bootstrap path and converge after one pass. Dome lights feed the
constant environment or the environment image and the other UsdLux
lights the analytic lights as
[below](#lights); a lighting change restarts the accumulation. The host evidence log identifies the choice as
`ray_query=1` or `0`, with each pass's `integrator` (`reference` or
`wavefront`), `wavefront_rounds` (0 unless the pass added a wavefront
sample), `light_sampling` (`mis` or `bsdf`), `emissive_triangles`,
`analytic_lights`, `environment_sampled`, `sample_index`, `samples` and
`converged`.
`HdLotusRenderDelegate::GetGpuSceneStats` returns the GPU scene after the
latest pass, and `GetFrameEvidence` that pass's `GpuFrameEvidence` without
its colour and depth products.

### Lights

The delegate supports `domeLight`, `sphereLight`, `rectLight`, `diskLight`
and `distantLight` sprims. Visibility is read from the scene delegate,
including inherited visibility; `HdLight::DirtyParams` covers it as well
as parameter edits, and `DirtyResource` also refreshes the light. A light's
radiance is `color * intensity * 2^exposure`, using Hydra's
`HdLightTokens` parameters and the defaults white, 1 (50,000 for a
DistantLight) and 0 from
[UsdLux](https://openusd.org/release/user_guides/schemas/usdLux/LightAPI.html).
Negative intensity and colour channels are clamped to zero; non-finite
inputs or a radiance outside float range warn.

An untextured visible dome contributes constant linear RGB radiance; a
hidden, zero-intensity or invalid one contributes black. Transforms have
no effect on a uniform environment. Contributions are summed in path
order with double precision and stored in the existing
`LotusScene::environment`. A sum above float range saturates to the
largest finite float per channel. This numeric guard is not a useful
rendering range.

A dome with `texture:file` becomes the scene's
[environment image](#materials-and-environment) instead: its radiance is
the image's scale, and its frame is its world transform after its
`domeOffset` (DomeLight_1's alignment of its pole axis, which UsdImaging
supplies), applied as Storm applies it. The image is decoded with Hio as
material textures are, under a key of the dome's own, when its file
changes; colour, intensity, exposure, transform and visibility edits
keep the decoded image, and a hidden dome keeps it resident while it
contributes nothing. `texture:format` `automatic` and `latlong` are read;
a dome whose format is `angular`, `mirroredBall` or
`cubeMapVerticalCross`, whose file cannot be decoded, or whose transform
has no orientation warns and contributes its radiance as an untextured
dome. The scene holds one image: the first textured dome in path order
that emits is it, and any further one that emits is left out with a
warning.

Each visible sphere, rect, disk or distant light becomes an
[analytic light](#analytic-lights) keyed by its path: its shape, its world
transform (`HdLight::DirtyTransform`), its radiance, `normalize`,
`radius`, `width`, `height` and `angle`, with UsdLux's defaults. Negative
sizes count as 0 and angles are clipped to [0, 360], as UsdLux specifies.
A hidden light is left out, and so, with a warning, is one with a
non-finite value or transform or an out-of-range radiance. Textures,
shaping (cone and IES), shadow controls, colour temperature, diffuse and
specular multipliers, `treatAsPoint` and light and shadow linking are not
read, and cylinder, portal, geometry and mesh lights are not supported.

With no synced domes and no synced analytic lights, the adapter uses its
fallback environment: through the Hydra plugin, as in usdview and
`usdrecord`, OpenUSD's Stinson Beach image installed in
`lib/usd/hdLotus/assets`, unscaled and with its pole on world +Y whatever
the stage's up axis; for a delegate created directly, or when that image
cannot be read, white. An authored light that is invisible, black or
invalid still suppresses that fallback, so a stage lit only by a sphere or
the sun has a black sky; destroying the last one restores it. A light from
`HdxTaskController`, usdview's Camera Light, adds to the fallback, and its
Dome Light replaces it as any dome does. Fallback sprims never contribute. The scene snapshot changes only when the
aggregate environment or a light changes, so equivalent lighting edits
preserve the accumulation. A lighting-only change neither uploads geometry
nor rebuilds acceleration structures. A camera sample that misses shows the
environment image along the pixel's centre, opaquely, as Storm's skydome
does: `PathTracingSettings::environment_background`, which the adapter takes
from `domeLightCameraVisibility` (usdview's Dome Light Textures Visible, on
unless set off). It changes no sample, so toggling it does not restart the
accumulation, and its depth stays clear. With the setting off, without an
image or in a scene with no geometry, camera misses keep their AOV clear
background; a uniform environment lights secondary misses only, and camera
rays do not see analytic lights.

Colour temperature, diffuse/specular contribution controls,
`texture:format` other than latitude-longitude, light/shadow linking,
light filters, portals and instanced lights are not evaluated. Light
sampling samples a textured dome's image in proportion to its radiance;
an untextured dome is left to BSDF sampling
([light sampling](#light-sampling)). CTest `lotus-renderer-hydra-light`
checks composed dome edits and snapshot lifetimes; its GPU-gated `-gpu`
variant checks analytic mirror radiance, accumulation restarts and
unchanged upload/build counters
([evidence](../reports/2026-10-08-dome-lights.md)). CTest
`lotus-renderer-hydra-analytic-lights` checks each analytic light's
translation, edits, visibility, clipped and invalid values and the
fallback environment; its GPU-gated `-gpu` variant requires the backend's
converged images under both estimators bit for bit, their statistical
agreement, and that a light edit restarts the accumulation and rewrites
only the light table
([evidence](../reports/2026-10-11-analytic-lights.md#hydra)). CTest
`lotus-renderer-hydra-dome-texture` reads Stinson Beach through a dome and
requires Hio's texels to equal the headless checks' decoding of the
committed image bit for bit, the dome's radiance as the image's scale, its
transform and DomeLight_1's `poleAxis` as its frame, edits that keep the
decoded image, a hidden dome, the first of two textured domes beside an
untextured one, unreadable formats and files lighting uniformly, and the
fallback image giving way to domes and scene lights but not to a host's
light ([evidence](../reports/2026-10-31-fallback-environment.md)); its
GPU-gated `-gpu` variant reflects a synthetic image's regions off a
mirror under turned domes and DomeLight_1 pole axes, exactly, without
geometry or acceleration-structure work
([evidence](../reports/2026-10-11-environment-importance-sampling.md#hydra)).

### Deterministic mode through Hydra

A converged Hydra image is the backend's deterministic image
([reference images](#reference-images)): a function of the
`lotus:sampleIndex`, `convergedSamplesPerPixel`, `lotus:wavefront` and
`lotus:lightSampling` render settings, the
scene the pass selects, the camera with its framing, and the colour AOV's
size and clear colour. `lotus:sampleIndex` is the RNG seed: the first
sample index, so the k-th pass's sample uses `lotus:sampleIndex + k`.
Indices whose distance is less than the sample count share samples, as
`renderer.path.reference` avoids by starting at 2²⁰. Negative values count
as 0, and a sample count below 1 as 1. The bounce limit stays at the
default 64.

Hydra's frame count does not feed the random numbers, so the converged
image does not depend on how many passes a host ran before, how it
interrupted or restarted the accumulation, or which renderer instance
traced it. One exception: lowering `convergedSamplesPerPixel` below the
samples already accumulated keeps them, as `max_samples` does; the image
is then that larger count's.

### Integrator selection through Hydra

The `lotus:wavefront` render setting selects
`PathTracingSettings::integrator`: true selects the
[wavefront integrator](#wavefront-integrator), false (the default) the
reference integrator. Its descriptor holds a `bool`, so usdview lists it
as the checkable *Wavefront integrator* item of its Hydra Settings menu.
A value that is not a `bool` is converted by `VtValue::Cast`, and one that
cannot be selects the reference integrator. A change of integrator
restarts the accumulation. Both integrators draw the same samples, so the converged
images differ by floating-point evaluation at most; on the measured device
they are identical. The plugin installs `wavefront.0.comp.spv` through `wavefront.3.comp.spv` with its other
shaders under `lib/usd/hdLotus/shaders`, and the release requires it there
and under `bin/shaders`.

CTest `lotus-renderer-hydra-integrator` (GPU-gated) converges a UsdImaging
stage at 8 spp under each integrator and checks that each pass's sample
came from the selected integrator (only wavefront frames report queue
occupancy, one camera path per pixel), that each restart takes exactly
the sample count, that each converged image is the backend's image for
that integrator bit for bit, that the two images' channel means agree
within 10⁻³, and that toggling the flag and a new delegate reproduce the
images. The usdview smoke test checks the installed plugin's menu item,
triggers it, checks that the accumulation restarted and wavefront rounds
ran, and that unchecking it reproduces the earlier screenshot
([evidence](../reports/2026-10-11-hydra-integrator-selection.md)).

### Light sampling through Hydra

The `lotus:lightSampling` render setting selects
`PathTracingSettings::light_sampling`: true (the default) adds next event
estimation with multiple importance sampling, false leaves
[BSDF sampling](#light-sampling) alone. Like `lotus:wavefront` it is a
`bool`, so usdview lists it as the checkable *Light sampling (NEE + MIS)*
item of its Hydra Settings menu, checked by default; a value that cannot
be cast to `bool` selects light sampling. A change restarts the
accumulation. `UsdPreviewSurface` emission (`emissiveColor`) and the
sphere, rect, disk and distant lights and a textured dome's image are
what the light table samples; an untextured dome is left to BSDF
sampling.

The opt-in [Hydra reservoir setting](RESTIR.md#hydra-controls-and-diagnostics)
overrides this flag while enabled; disabling it restores the flag's selection.

CTest `lotus-renderer-hydra-light-sampling` (GPU-gated) converges a
UsdImaging stage lit by an emissive panel at 16 spp under each estimator
and checks the flag's descriptor, the panel's two light-table triangles,
that each converged image is the backend's image for that estimator bit
for bit, that the two images' channel means agree within five standard
errors of their pixel differences, and that toggling the flag and a new
delegate reproduce the images. The usdview smoke test checks the
installed plugin's menu item, unchecks it, checks that the accumulation
restarted, and that checking it again reproduces the earlier screenshot
([evidence](../reports/2026-10-11-emissive-nee-mis.md#hydra)).

### Render-pass selection

A render pass traces the meshes of its collection whose render tag it was
given. A render-index rprim under none of the collection's root paths, under
one of its exclude paths, or with a render tag outside the pass's render
tags is hidden for that pass; with no render tags every tag is traced, as
`HdRenderPass` specifies. The collection's material tag is ignored, as a
path tracer traces every material in one pass. Hydra syncs only rprims
whose tag some task requests, so an rprim it never synced is absent, while
one that was synced and then deselected stays in the CPU scene with its
geometry.

Selection hides rather than removes: the pass's snapshot is the CPU
snapshot with the excluded meshes' `visible` cleared, so their geometry and
BLASes stay resident and a selection change, such as usdview's proxy or
guide purpose toggles, rewrites only the instances and restarts the
accumulation. The selection is computed only when the collection, the render
tags, the render index's rprims or an rprim's render tag changes, and the
hidden copy of the scene only when that selection or the CPU scene changes
and hides a visible mesh; an unchanged frame neither traverses the scene nor
plans GPU work. `HdLotusRenderDelegate::GetSelectedSnapshot` returns the
latest pass's snapshot, recorded before the pass checks its AOVs, while
`GetFrameSnapshot` remains the whole CPU scene.

Every render pass of a delegate shares one renderer and GPU scene, so two
passes with different selections, like two with different cameras, restart
each other's accumulation. A mesh synced directly by a test, outside any
render index, is traced by every pass.

The CPU scene and Hydra extraction tests, plus multi-triangle bootstrap AOV
regression coverage, are recorded in the
[mesh extraction report](../reports/2026-10-05-cpu-mesh-extraction.md); the
update plan and GPU scene tests in the
[GPU scene upload report](../reports/2026-10-05-gpu-scene-upload.md); the
acceleration-structure checks in the
[BLAS and TLAS report](../reports/2026-10-05-blas-tlas.md); primary-ray CPU
comparisons and Hydra silhouette checks in the
[ray-query report](../reports/2026-10-05-primary-rays.md); materials, the
environment and the path tracer in the
[BSDF and multi-bounce report](../reports/2026-10-05-bsdf-multibounce.md); accumulation and
progressive Hydra convergence in the
[HDR accumulation report](../reports/2026-10-05-hdr-accumulation.md); the
reference images and the statistical match in the
[reference images report](../reports/2026-10-05-reference-images.md);
instancer placements against UsdGeom, and their GPU instances, in the
[Hydra instancers report](../reports/2026-10-05-hydra-instancers.md);
collection and render-tag selection in the
[render-pass selection report](../reports/2026-10-05-render-pass-selection.md);
deterministic Hydra renders against the backend's in the
[Hydra deterministic mode report](../reports/2026-10-05-hydra-deterministic-mode.md);
the material IR, the material table and the `UsdPreviewSurface`
translation in the [material IR report](../reports/2026-10-05-material-ir.md);
textures, texture coordinates and texture lookups in the
[textures report](../reports/2026-10-06-textures.md).

### Instancers

`HdLotusInstancer` places an instancer's prototypes, with OpenUSD's
hdEmbree instancer as the model. A prototype mesh syncs its instancer and
the instancer's parents, then sets `instancer_transforms` to one transform
per instance index the instancer gives it. For column vectors, an
instance's transform is the instancer transform × translation × rotation ×
scale × instance transform, each factor from its
`hydra:instanceTranslations`, `hydra:instanceRotations`,
`hydra:instanceScales` or `hydra:instanceTransforms` primvar when present,
in half, single or double precision (matrices single or double); an index
beyond a primvar's array leaves that factor out. A nested instancer's instances repeat for each
instance of its parent, the parent's transform applied last. Point
instancers, nested point instancers and native instancing reach the adapter
this way through UsdImaging. Per-instance primvars other than these, such
as a per-instance colour, are not read. A mesh without an instancer keeps
its one ordinary placement.

### Materials

The delegate supports the `material` sprim. A material translates its Hydra
material network (`GetMaterialResource`) into the material IR whenever its
parameters or resource are dirty and stores the result under its `SdfPath`
string; destroying the sprim removes it. A mesh binds to its
`GetMaterialId` path, read when its material id is dirty, so a material's
value edit rewrites only the material table and a binding change only the
instances. The fallback material sprim is never stored. A bound `GeomSubset`
is [a scene mesh of its own](#hydra-extraction), following the same rules.

The delegate requests the `mtlx` render context
(`GetMaterialRenderContexts`): a material with an `outputs:mtlx:surface`
hands over that network, and one with only a universal `outputs:surface`
its universal network. A material with both is translated from its
MaterialX surface, as Storm renders it.

The material translator (`adapters/hydra2/src/material_translator.*`) reads
the network's surface terminal when it is a `UsdPreviewSurface`, or
MaterialX's `ND_UsdPreviewSurface_surfaceshader`, which it reads the same
way:

| IR field | Input | Rule |
| --- | --- | --- |
| `base_color`, `base_color_texture` | `diffuseColor` | each component clamped to [0, 1] |
| `roughness`, `roughness_texture` | `roughness` | clamped to [0, 1] |
| `metallic`, `metallic_texture` | `metallic` | clamped to [0, 1]; 0 under `useSpecularWorkflow` |
| `emission`, `emission_texture` | `emissiveColor` | each component clamped to be non-negative |
| `normal`, `normal_texture` | `normal` | signed RGB clamped to [-1, 1], then normalized in the shader |
| `opacity`, `opacity_texture` | `opacity` | clamped to [0, 1]; scalar texture channels including alpha |
| `opacity_threshold` | `opacityThreshold` | constant clamped to [0, 1] |
| `ior` | `ior` | constant clamped to [1, largest finite float]; read in the metallic workflow |
| `use_specular_workflow` | `useSpecularWorkflow` | constant; nonzero selects the specular workflow |
| `specular_color`, `specular_color_texture` | `specularColor` | RGB clamped to [0, 1]; read only in the specular workflow |

An unauthored input, a non-finite value and a value of another type take
the input's default. An input a `UsdUVTexture` drives becomes a texture
lookup:

| `TextureInput` | `UsdUVTexture` | Rule |
| --- | --- | --- |
| `channel` | the connected output | `rgb` for a colour or normal input; `r`, `g`, `b` or `a` for a scalar |
| `texture` | `file`, `sourceColorSpace` | the key `<resolved path>|<colour space>`; the authored path when it does not resolve |
| `wrap_s`, `wrap_t` | `wrapS`, `wrapT` | `black`, `clamp`, `repeat`, `mirror`; `useMetadata`, the default, is black |
| `scale`, `bias`, `fallback` | the same inputs | float4, defaults (1, 1, 1, 1), (0, 0, 0, 0) and (0, 0, 0, 1) |
| `Material::texcoords`, `texcoord_fallback` | `st` | a `UsdPrimvarReader_float2`'s `varname` and `fallback`, or, unconnected, no set and `st`'s value |

The colour space is `sourceColorSpace`, or the `colorSpace:file` input
colour space UsdImaging hands it over as: `raw` and linear or data colour
spaces are raw, `sRGB` and `srgb_*` spaces sRGB, and anything else `auto`.
A material has one texture-coordinate source, its first lookup's; a
material without lookups names none, so a constant normal there always
takes the normal-only tangent frame, even on a mesh with `st`. An input
driven by anything else (another node type, a colour output on a scalar or
a scalar output on a colour, a connected `UsdTransform2d` parameter, or a
second texture-coordinate source) takes its default and raises an
`UnsupportedGraph` [diagnostic](#material-diagnostics) naming the node the
connection reads.
A `UsdTransform2d` between the reader and the texture becomes the lookup's
`st_transform`: `in * scale * rotate + translation`, with the rotation
counter-clockwise in degrees, composed along a chain and from a constant `in`
as well as a reader's output. A non-finite parameter keeps its default. Storm
does not follow a chain.
A `UsdPrimvarReader_float3` on `diffuseColor` names the base colour's colour
set, and its fallback, clamped, is the constant on a mesh without that set.
On other inputs it is a connection like any other.
A `UsdUVTexture` without a file is a lookup whose key names no image, which
returns its fallback. A surface shader other than these, the
[Standard Surface](#materialx-standard-surface), [OpenPBR](#materialx-openpbr) and
[glTF PBR](#materialx-gltf-pbr), or a network without a
surface, warns and leaves the default material.
Texture-driven `ior` and `opacityThreshold`, which the specification makes
interface-only, are diagnosed the same way. `opacityMode`,
`clearcoat`, `clearcoatRoughness`, `occlusion` and `displacement` are not
read.

#### MaterialX Standard Surface

Hydra translates `ND_standard_surface_surfaceshader` 1.0.1 into
[`Lotus::StandardSurface`](../design/STANDARD_SURFACE.md#4-ir-parameters).
The default base colour is 0.8 and specular roughness is 0.2. Each
supported numeric input accepts a constant or one folded lookup.
Weights and colours can use different images at the same coordinates.
A constant zero transmission, sheen, coat or emission weight disables
the corresponding colour and shape inputs.

| Compatibility | Inputs | Interpretation |
| --- | --- | --- |
| Supported | `base`, `base_color`, `diffuse_roughness`, `metalness`, `specular`, `specular_color`, `specular_roughness` | Each component clamps independently to [0, 1]. Zero specular leaves the refraction index intact. |
| Supported | `transmission`, `transmission_color`, `sheen`, `sheen_color`, `sheen_roughness`, `coat`, `coat_color`, `coat_roughness` | Each component clamps to [0, 1]. Transmission colour tints each crossing at zero depth. |
| Supported | `emission`, `emission_color` | Non-negative, attenuated by the coat. |
| Partial | `specular_IOR`, `coat_IOR`, `transmission_extra_roughness`, `coat_affect_color`, `coat_affect_roughness` | Constants only. Indices clamp to at least 1, extra roughness to [−1, 1] and coat effects to [0, 1]. |
| Partial | `opacity`, `thin_walled` | Constant ACEScg luminance (0.2722, 0.6741, 0.0537) clamped to [0, 1] for opacity. An authored boolean selects thin walls. |
| Partial | `normal`, `coat_normal` | Tangent-space normal maps. Only the base accepts a tilted constant map. The coat defaults to the geometry normal. |
| Unsupported | `specular_anisotropy`, `specular_rotation`, `coat_anisotropy`, `coat_rotation`, `tangent` | Isotropic lobes. Nonzero anisotropy is diagnosed. |
| Unsupported | `transmission_depth`, `transmission_scatter`, `transmission_scatter_anisotropy`, `transmission_dispersion` | No participating medium. Positive depth leaves transmission white and raises a diagnostic. |
| Unsupported | `subsurface`, `subsurface_color`, `subsurface_radius`, `subsurface_scale`, `subsurface_anisotropy`, `thin_film_thickness`, `thin_film_IOR` | Nonzero subsurface weight or film thickness raises a diagnostic. The base stays diffuse. |

The [closure](../design/STANDARD_SURFACE.md#6-the-closure) floors
reflecting GGX alpha at 0.001 and sheen roughness at 0.005. The specular
layer attenuates the diffuse and refracted light below it. Rough refraction
loses energy without compensation. The dielectric albedo table clamps
indices to [1.01, 3], with index 1 handled separately. A tilted coat uses
its own frame over the base.

#### MaterialX OpenPBR

`ND_open_pbr_surface_surfaceshader` 1.1.1 translates to `Lotus::OpenPbr`.
The [layer model](../design/OPENPBR.md) reads colours and weights
for base, specular, transmission, fuzz and coat. It also reads
`base_diffuse_roughness`, `base_metalness`, `specular_roughness`,
`specular_ior`, `transmission_depth`, `fuzz_roughness`, `coat_roughness`,
`coat_ior` and `coat_darkening`. Colours, roughnesses, metalness,
darkening and weights are in [0, 1] except that specular weight can
exceed 1. Both indices are at least 1 and depth is nonnegative.

Graphs may fold to constants or supply texture lookups for colours,
weights, roughnesses, metalness, coat darkening and geometry opacity.
A lookup replaces the constant. The two indices and transmission depth
remain constant. At zero depth a transmission colour map tints the
interface. At positive depth the colour defines homogeneous absorption
inside the solid, so Hydra diagnoses a connected image and keeps white.
The scene API rejects a transmission colour map with positive depth.

`geometry_normal` and `geometry_coat_normal` accept independent normal
maps. Each uses its own transformed texture coordinates and the mesh
normal. An unmapped coat keeps the mesh normal even on a mapped base.

| Compatibility | Inputs | Interpretation |
| --- | --- | --- |
| Supported | `base_weight`, `base_color`, `base_diffuse_roughness`, `base_metalness`, `specular_weight`, `specular_color`, `specular_roughness` | Glossy dielectric and metal mixture. |
| Supported | `fuzz_weight`, `fuzz_color`, `fuzz_roughness`, `coat_weight`, `coat_color`, `coat_roughness`, `coat_darkening` | Fuzz over coat over base. |
| Supported | `transmission_weight`, `geometry_opacity` | Use full opacity on solid boundaries. |
| Partial | `specular_ior`, `coat_ior`, `transmission_depth` | Constants only. |
| Partial | `transmission_color` | A map requires zero depth. |
| Partial | `geometry_normal`, `geometry_coat_normal` | Independent tangent-space maps. Only the base accepts a tilted constant map. |
| Unsupported | `specular_roughness_anisotropy`, `coat_roughness_anisotropy`, `geometry_tangent`, `geometry_coat_tangent` | Isotropic lobes. Hydra diagnoses nonzero anisotropy and authored tangents. |
| Unsupported | `geometry_thin_walled`, `transmission_scatter`, `transmission_dispersion_scale`, `subsurface_weight`, `thin_film_weight`, `emission_luminance` | Enabling these features raises a diagnostic. |
| Without effect | `transmission_scatter_anisotropy`, `transmission_dispersion_abbe_number`, `subsurface_color`, `subsurface_radius`, `subsurface_radius_scale`, `subsurface_scatter_anisotropy`, `thin_film_thickness`, `thin_film_ior`, `emission_color` | These inputs belong to unsupported features. They do not independently trigger a diagnostic. |

Start in vacuum and use one instance per closed solid with consistent
outward winding. Both integrators track up to four strictly nested solids.
Invalid boundary sequences and overflow on transmission end the path.
Overlapping solids, camera starts inside a solid and priority resolution
are unsupported. Keep transmissive boundaries fully covered.

Other unsupported MaterialX surfaces raise `UnsupportedSurface` and leave
the default material.

#### MaterialX glTF PBR

An `ND_gltf_pbr_surfaceshader` surface translates into the
[glTF PBR model](#gltf-pbr) ([contract §5](../design/GLTF_PBR.md#5-translation)),
each input an authored constant or a [node graph](#materialx-node-graphs).
The reader names all 29 inputs of the definition; this is the model's
compatibility table.

| Input | Status | Translation |
| --- | --- | --- |
| `base_color` | Supported | `base_color`; each component clamped to [0, 1] |
| `metallic`, `roughness` | Supported | clamped to [0, 1]. Partial at roughness below 0.032: alpha is at least 10⁻³, where the definition's is 10⁻⁵ |
| `emissive`, `emissive_strength` | Supported | each component clamped to be non-negative; the strength a non-negative constant, and a connection on it `UnrepresentedInput` |
| `normal` | Supported | an `ND_normalmap` or `ND_gltf_normalmap` of an image, or of its default, into the geometry's normal. An authored constant, which is in world space, is `UnrepresentedInput` |
| `alpha`, `alpha_mode`, `alpha_cutoff` | Supported | the geometry's coverage: `OPAQUE` (0) is opacity 1 and does not read `alpha`; `MASK` (1) is `alpha` against the cutoff as threshold; `BLEND` (2) is `alpha` as stochastic coverage. `MASK` with a cutoff of 0 or less is opacity 1, and with a cutoff above 1 opacity 0, since the threshold 0 means stochastic coverage. A connected mode or cutoff, or another mode, is `UnsupportedValue`, and the surface is opaque |
| `occlusion` | Without effect | a path tracer computes occlusion; its graph is not read |
| `tangent` | Without effect | while `anisotropy_strength` is 0 |
| `ior` | Supported | a constant, clamped to at least 1; a connection is `UnrepresentedInput` and the index stays 1.5 |
| `specular`, `specular_color` | Supported | the weight clamped to [0, 1], the colour to be non-negative. Partial under a coloured `specular_color`: the base is dimmed by the reflection's largest channel, a rule the definition's `layer` leaves to the renderer |
| `transmission` | Partial | clamped to [0, 1]. A thin surface that does not refract and has no Fresnel term of its own, as glTF specifies without its volume extension, where the definition's graph has a refracting `dielectric_bsdf` |
| `clearcoat`, `clearcoat_roughness`, `clearcoat_normal` | Supported | the weight and roughness clamped to [0, 1]; the normal an `ND_normalmap` or `ND_gltf_normalmap` of an image, and an authored constant `UnrepresentedInput`. The roughness and the normal are read only under a clearcoat. Partial at a roughness below 0.032, as the base's, and under a tilted normal, whose reflection below the shading normal is dropped |
| `sheen_color`, `sheen_roughness` | Supported | the colour clamped to [0, 1], the roughness, read only under a sheen, to [0, 1]. Partial toward grazing views at a roughness below about 0.4, where the lobe is scaled to return no more than it receives |
| `iridescence`, `anisotropy_strength` other than 0 | Unsupported | `UnrepresentedInput`; `iridescence_ior`, `iridescence_thickness` and `anisotropy_rotation` do nothing without them |
| `thickness` above 0, an authored `attenuation_distance`, `attenuation_color` other than white, `dispersion` above 0 | Unsupported | `UnrepresentedInput`. The definition's own graph reads none of them; a transmitting surface stays thin whatever its thickness |
| Vertex colour: `ND_geompropvalue_color3` or `ND_geompropvalue_float` in a graph | Unsupported | `UnsupportedNode`; the input keeps its default |
| A parameter or connection the definition does not name | — | `UnknownInput` |

A material with an unsupported input renders with every input that
translates. The surface's lookups share one texture-coordinate set, as
every material's do.

#### MaterialX node graphs

A Standard Surface input reads an authored constant or a MaterialX node
graph (`adapters/hydra2/src/material_graph.*`,
[contract](../design/MATERIALX_TRANSLATION.md)). A graph translates when it
folds exactly into a constant, or into one lookup of one image with a scale
and a bias per channel, a channel choice and a coordinate transform — the
IR's [texture input](#materials-and-environment). Anything else leaves the
input at its node definition's default with a
[diagnostic](#material-diagnostics); a graph is never approximated.
Constants fold in double precision and are stored as floats. The translator
links no MaterialX library: a compound node has a rule of its own, equal to
its MaterialX 1.39.5 library graph.

Identifiers are MaterialX 1.39.5's; `*` stands for `float`, `color3`,
`color4`, `vector2`, `vector3` and `vector4`, with the `FA` forms that take
a scalar second operand.

| Node | Translation |
| --- | --- |
| `ND_constant_*`, `ND_dot_*` | the value; `ND_dot` passes its input through |
| `ND_convert_*` | a scalar constant spreads to every component; a narrower type keeps the first components and a wider one gains 0, and 1 in the fourth; a lookup converts only between three- and four-component types, its fourth component then 1 |
| `ND_extract_*`, `ND_separate2_*`, `ND_separate3_*`, `ND_separate4_*` | a constant's component or a lookup's channel, at a constant `index` or by the output's name (`outx`…`outw`, `outr`…`outa`) |
| `ND_combine2_*`, `ND_combine3_*`, `ND_combine4_*` | constants; or channels 0, 1, 2 (and 3) of one lookup in order, each with its own scale and bias |
| `ND_add_*`, `ND_subtract_*` | constants fold; with one lookup, the constant moves the bias, and a lookup that is subtracted has its scale negated |
| `ND_multiply_*`, `ND_divide_*` | constants fold; a constant scales a lookup's scale, bias and fallback; a lookup divides only by a constant without a zero component |
| `ND_invert_*` | `amount` − `in`, with a constant `amount` |
| `ND_mix_*` | `bg` (1 − `mix`) + `fg` `mix` with a constant `mix`, a lookup on one side; an unconnected `mix` is 0 |
| `ND_clamp_*` | constants fold; a lookup's clamp passes only as the last node before a surface input whose own range lies inside [`low`, `high`] (under a weight of 1, for `base_color` and `emission_color`), where it changes nothing |
| `ND_min_*`, `ND_max_*`, `ND_power_*`, `ND_absval_*`, `ND_sqrt_*`, `ND_floor_*`, `ND_ceil_*` | constants fold; of a lookup, not translated |
| `ND_image_*` | a lookup of `file` with the key `<resolved path>|<colour space>`; `uaddressmode` and `vaddressmode` `periodic` (the default) repeat, and `clamp`, `mirror` and `constant` (transparent black) map to the IR's; `default` is the fallback; the coordinates are `texcoord`'s, the `st` set when it is unconnected, or a constant point. Without a file, the node is its `default` constant |
| `ND_tiledimage_*` | the same, periodic, at `texcoord` × `uvtiling` − `uvoffset`; real-world sizes other than (1, 1) are not translated |
| `ND_gltf_image_*` | an image at `ND_place2d` with the node's `pivot`, the inverse of its `scale`, its `rotate` negated and its `offset` negated in u, in its `operationorder`; times `factor` |
| `ND_gltf_colorimage` | the colour-4 `ND_gltf_image` in order 0 with periodic addressing, whatever the node's own `operationorder` and address modes say, as its library graph does; times `color` and a constant `geomcolor`; `outcolor` is its RGB and `outa` its fourth channel |
| `ND_gltf_normalmap_vector3_1_0` | the vector-3 `ND_gltf_image` under `ND_normalmap` with scale 1; its `default` is the flat normal |
| `ND_texcoord_vector2` | the `st` set for index 0; other indices are not translated |
| `ND_geompropvalue_vector2` | the `geomprop` set, with `default` as its fallback |
| `ND_place2d_vector2` | an affine map composed into the lookup's `st_transform`: about `pivot`, divide by `scale`, rotate and subtract `offset` (order 0), or subtract, rotate and divide (order 1), from constant parameters |
| `ND_rotate2d_vector2`; `ND_add_vector2`, `ND_subtract_vector2`, `ND_multiply_vector2`, `ND_divide_vector2` on coordinates | composed into `st_transform` with the other side constant; `ND_rotate2d` turns (x, y) into (c x + s y, −s x + c y) |
| `ND_normalmap_float`, `ND_normalmap_vector2` | the image's unsigned tangent-space normal signed by scale 2 and bias −1, with x and y times a constant `scale`; only with its default frame inputs, and only on a normal input |

Two lookups under one node, a scalar lookup spread over several
components, a connected `index` or string, an input of another type than
its connection, and an authored input a node's definition does not name do
not translate. A material still has one texture-coordinate set, its first
lookup's; each lookup has its own transform.

Colour spaces follow the working space, linear Rec.709. On a colour image's
`file`, and on a constant colour, no colour space and `lin_rec709`, `raw`,
`data` and `none` are raw; `srgb_texture` decodes, by the texture's sRGB
format or on the CPU when a constant folds; OpenUSD's names for the same
two spaces, `lin_rec709_scene` and `srgb_rec709_scene`, read the same; and
any other space is read as raw with a `Substituted` diagnostic. A float or
vector image has no colour space. UsdImaging hands a colour space over as
`colorSpace:<input>` beside the parameter.

`filtertype` `closest` and `cubic` are read as linear, and `constant`
addressing with a non-zero `default` reads black outside the image, each
with a `Substituted` diagnostic. An image `layer` and a `framerange` are
not translated.

The translator holds each node's inputs, types and defaults, and each
compound node's rule.
CTest `lotus-renderer-hydra-material-graph` fixes, without a device: every
row above and every exclusion's diagnostic from hand-built networks; each
compound node against its library graph transcribed into primitive nodes;
every held definition against the runtime's through `SdrRegistry`, and the
three surface definitions' versions against
[the pinned ones](../design/MATERIAL_IR_V2.md#3-versions-contract-103);
every Standard Surface input as translated, diagnosed or without effect;
glTF PBR's input table, alpha modes, the networks usd-gltf-plugins authors
and each of its 29 inputs likewise;
and `validation/materials/graph-stage-v1.usda` and `gltf-stage-v1.usda`,
whose UsdShade networks and referenced `.mtlx` documents translate to one
material each.

#### Material diagnostics

A translation records everything it did not represent exactly as a list of
`HdLotusMaterialDiagnostic`: a kind, the surface input affected, the path
and identifier of the node at which translation stopped, and the rule in
one clause. **A translation without diagnostics is complete**: every
authored input, connection and terminal was read and is represented
exactly.

| Kind | Result in the image |
| --- | --- |
| `UnsupportedSurface` | the default material |
| `UnsupportedTerminal` | the surface renders; a connected displacement or volume terminal does nothing |
| `UnsupportedNode`, `UnsupportedGraph`, `UnsupportedValue` | the input takes its node definition's default |
| `UnrepresentedInput`, `UnknownInput` | the input is ignored |
| `Substituted` | the stated substitute |

One input raises one diagnostic: the node nearest the surface at which
folding stopped, or, when the graph folds, the first substitution made in
it. Hydra offers no way to fail a material's load, so the strongest outcome
is the default material with a warning. Whenever it translates a material
the adapter warns: a line per outcome naming the inputs it befell (the
three `Unsupported` graph kinds share one), then a line per input with its
kind, node and rule. [`asset_survey.py`](../../scripts/asset_survey.py)
classifies these lines.

A mesh without a material binding uses its constant `displayColor` as
linear RGB base colour, with components clamped to [0, 1], a non-constant
one as the base colour's colour set, and the other material defaults. A
constant `displayOpacity` below 1 becomes its coverage, clamped to 0 below;
a non-constant, malformed or non-finite one warns and leaves the surface
opaque, as a value of 1 or more does without asking for a material. A bound
material decides its own coverage. The adapter stores this private material
under the
mesh's `lotus:displayColor` property path, which cannot collide with a
material prim path. Indexed constants are supported; absent, empty,
malformed or non-finite colours use the default grey. Authored bindings always win, including
missing or unsupported materials. Primvar edits update the colour, and
binding a surface, removing the colour or removing the mesh releases the
private material. CTest `lotus-renderer-hydra-material` and its `-gpu`
variant check these transitions and the rendered radiance; the
[material fixtures](#material-fixtures) check committed `UsdPreviewSurface`
and MaterialX assets from file to image.

The adapter decodes each image a material names with Hio
(`HioImage::OpenForReading` under the source colour space) when the first
material names its key, and removes the texture when the last one stops.
One channel becomes (r, r, r, 1), two (r, r, r, g) and three (r, g, b, 1),
as Storm samples them. 8-bit images stay 8-bit, `Rgba8Srgb` when Hio
reports them sRGB (under `auto`, 8-bit three- and four-channel images
without colour metadata) and `Rgba8Unorm` otherwise; 16-bit, half and float
images become `Rgba32Float`, decoded from sRGB on the CPU when Hio reports
them sRGB. An image that cannot be read, of an unsupported pixel format, or
with a non-finite value warns, and its lookups return their fallbacks. An
image is not read again until no material names it, so editing a file on
disk is not seen while it is in use. UDIM tiles, wrap metadata and premultiplied
alpha are not supported.

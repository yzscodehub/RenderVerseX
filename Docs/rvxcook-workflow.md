# RVXCook Workflow

## Optional static geometry companion

The explicit geometry mode consumes a single cooked mesh artifact. Keep its output
in a new directory outside the published model package. The parent directory must
already exist. The ordinary V3 model and V4 catalog, materials and load path are unchanged.

```powershell
build/win_x64_release/Source/Programs/RVXCook/Release/RVXCook.exe --virtual-geometry build/VG/smoke/package/cooked/vg-32-2-2-v1/scene.rvdeps/meshes.rva build/VG/example 128
```

Use 64 or 128 triangles per leaf. The offline builder accepts nonempty input up to
512 MiB, static indexed LOD0 triangles, unnormalized float3 positions and contiguous
zero-base sections. It groups triangle centroids in Morton order within each section
and uses the original triangle ordinal to break ties. The original VB and IB remain
the exact, stable ray tracing proxy in this experiment. No simplified proxy or new
BLAS is generated. Material identifiers refer to section slots on the source mesh.
Consumers still need to check instance materials, opacity, deformation and feature
support before choosing the cluster path.

The new file is `geometry.rvvg`. V1 integers and float32 bit patterns are little endian.

| Byte offset | Data |
|---|---|
| 0 | Eight bytes `RVXVGEO\0` |
| 8 | Six uint32 values for version 1, flags 0, leaf limit, cluster count C, triangle count T, reserved 0 |
| 32 | 32-byte SHA-256 of the complete source mesh artifact |
| 64 | C records of 44 bytes. Mesh, section, material, first ordinal offset, triangle count, then AABB minimum and maximum float3 |
| 64 + 44C | T uint32 mesh-local triangle ordinals. Fetch all three original indices in order |
| 64 + 44C + 4T | 32-byte SHA-256 of all preceding companion bytes |

The runtime decoder receives the expected source digest and the corresponding decoded
mesh records. It rejects unknown versions, invalid lengths, mismatched material ranges,
missing or duplicate triangles and bounds that exclude geometry. A failed decode clears
the candidate. A missing or rejected companion leaves the original geometry available.
There is no automatic discovery, packaging or streaming of these experimental files.
An interrupted write can leave a private `geometry.partial` file. Use a new output
directory for a retry.

### Optional paged companion

Use the explicit page command to retain the same LOD0 clusters and group their
original index triplets into independently readable pages. This is an alternative
output for the standalone geometry mode. Both modes accept the same leaf limits.

```powershell
build/win_x64_release/Source/Programs/RVXCook/Release/RVXCook.exe --virtual-geometry-pages build/VG/smoke/package/cooked/vg-32-2-2-v1/scene.rvdeps/meshes.rva build/VG/pages-example 128
```

The output is `geometry.rvpages`. Record both SHA-256 values printed by the
successful cook in the trusted asset record. Supply those two expected values
to `Resource::VirtualGeometryPageArchive::Open` from
`Resource/Cooked/VirtualGeometryPages.h`. Opening reads the header and directory.
Keep the archive alive and immutable during concurrent calls to `ReadPage`.
Every call reads at most 64 KiB of payload and verifies its page digest, section
ordinals and vertex bounds. Check the returned boolean before using the decoded
triangles. A rejected read clears its output. All other pages remain addressable.

For bounded CPU residency, include `Resource/Cooked/VirtualGeometryPageCache.h`.
Pass the same path and trusted digests plus a positive slot limit to
`Resource::VirtualGeometryPageCache::Open`. Each open owns a separate archive,
LRU and quarantine set. Keep the source immutable until teardown. The cache
has a single consumer. Run `Acquire` on the IO worker since a miss performs
synchronous file IO. Consume or copy the returned span before the next
`Acquire` or cache destruction. `GetResidency` leaves the LRU order unchanged.

The archive's `ReadPageChecked` and the cache's `Acquire` return
`VirtualGeometryPageReadStatus`. Only `Ready` publishes triangles. Treat
`InvalidPage` as a caller error. Retry `Unavailable` after storage recovers.
The cache quarantines `Corrupt` pages after a complete read fails content
validation. A failed acquisition clears the borrow and retains good pages.
Open a new cache with independently verified digests after replacing an asset.
The existing boolean `ReadPage` API still accepts only `Ready`.

The slot limit is clamped to the directory page count. Each resident slot
holds at most 64 KiB of decoded triangles. `GetResidentPayloadBytes` counts
those triangles only. Budget separately for directory and slot metadata,
allocator overhead, transient read and decode buffers and consumer copies.
No GPU resource is created by opening or reading this cache.

V2 uses a 128-byte header, 80 bytes per page, 44 bytes per cluster and 16 bytes
per source triangle. A page contains whole clusters from one mesh section.
Its payload records each original mesh-local triangle ordinal and three uint32
vertex indices. The directory, including both tables, is limited to 64 MiB and
the file to 1 GiB. Directory hashing covers the header and both tables with bytes
88 through 119 set to zero. The vertex streams, material slots and stable proxy
still come from the original model. Page lookup and optional main-view drawing
are explicit consumer responsibilities. See the [live Gorge experiment](../ArchitectureReview/LiveClusters.md).

This document describes the current RenderVerseX asset cook workflow for engineers and CI jobs. It records the implemented command line contract, profile syntax, output layout, and validation gates for cooked runtime assets.

## Command

`RVXCook` cooks importable source assets from a source directory into runtime `.rva` artifacts and writes a deterministic `RVX_COOK_MANIFEST_V2` manifest. Before publication, the AssetPipeline writer reopens the staged manifest through the Resource runtime reader; a manifest that runtime cannot admit is never published.

```powershell
build\win_x64_debug\Source\Programs\RVXCook\Debug\RVXCook.exe `
  --source Assets\Source `
  --output build\Cooked `
  --manifest build\Cooked\CookManifest.rvxmanifest `
  --profile Assets\CookProfile.rvxprofile `
  --rewrite-gltf-texture-uris `
  --fail-on-errors
```

Supported options:

- `--source <dir>`: source asset directory.
- `--output <dir>`: cooked output directory.
- `--manifest <path>`: manifest path; defaults to `<output>/CookManifest.rvxmanifest`.
- `--profile <path>`: versioned cook profile.
- `--texture-compression <auto|none|bc1|bc3|bc5|bc7>`: global texture compression mode.
- `--rewrite-gltf-texture-uris`: emit runtime `.gltf` copies with external image URIs redirected to cooked `.rva` textures.
- `--non-recursive`: cook only direct children of `--source`.
- `--fail-on-errors`: return non-zero when any manifest entry failed.

## Source model contract

glTF and GLB are the always-available source model formats in a Developer
build. When `RVX_ENABLE_FBX=ON` and the vcpkg `fbx` feature is selected, `.fbx`
is registered once as a Model source format. All accepted model formats pass
through `ModelImporter` and the same canonical Model cook tail.

FBX support is intentionally limited to static models. The importer uses
right-handed Y-up coordinates, converts units to one meter, triangulates
polygons, preserves node-local transforms, splits complete vertex attribute
tuples at UV/hard-normal seams, and emits material-part index ranges. Skin,
animation, blend shape, embedded texture, missing external texture, and source
root escape inputs fail with an unsupported-feature or containment diagnostic.

Shipping host and target Presets set `RVX_ENABLE_FBX=OFF` and select no vcpkg
FBX feature. Shipping consumes the resulting cooked model and never links the
source importer or its parser dependency.

## Cook Profile

Profiles are line-oriented text files. Empty lines and lines starting with `#` or `;` are ignored.

```ini
RVX_COOK_PROFILE_V1
texture.compression=none
texture.compression[Textures/BaseColor_*.tga]=bc7
texture.compression[Textures/*_Normal.tga]=bc5
texture.compression[Textures/Foliage*.tga]=bc3
texture.compression[Textures/AO.tga]=bc1
mesh.generateTangents=true
mesh.optimizeMesh=false
mesh.generateLODs=true
mesh.lodCount=2
mesh.lodReductionFactor=0.5
environment.quality=high
```

Rules:

- The first non-comment line must be `RVX_COOK_PROFILE_V1`.
- `texture.compression` and `texture.compression.default` set the default texture mode.
- `texture.compression[pattern]` applies to normalized source-relative paths.
- Patterns are case-insensitive and use `/` separators; `*` and `?` wildcards are supported.
- Later matching rules override earlier matching rules.
- Supported modes are `auto`, `none`, `bc1`, `bc3`, `bc5`, and `bc7`.
- `mesh.generateTangents`, `mesh.optimizeMesh`, `mesh.generateLODs`, `mesh.lodCount`, and `mesh.lodReductionFactor` set global options for the canonical model cook tail; an importer may reject an option it cannot honor.
- `mesh.lodCount` must be between 1 and 16; `mesh.lodReductionFactor` must be greater than 0 and less than 1.
- `environment.quality` accepts exactly one of `validation`, `low`, `default`,
  or `high`. Duplicate assignments, numeric values and unknown names fail.
  It affects only environment imports and participates in the canonical cook
  settings/hash. Omitting it retains the existing Low bake; runtime render
  quality cannot recover detail discarded by the bake.
- High currently bakes 128x128 environment/prefiltered cubemap faces,
  32x32 irradiance faces, seven prefiltered mip levels, a 128x128 BRDF LUT,
  and 256 convolution samples. It is an explicit bake profile, not a claim
  of scene visibility, global illumination or path-traced equivalence.

Current automatic texture selection keeps existing behavior: normal maps use BC5, alpha color textures use BC3, opaque RGBA color/data textures use BC1, and unsupported texture layouts fall back to uncompressed payloads with a manifest warning. BC7 is explicit opt-in through the CLI or profile.

## Outputs

A directory cook commits when the new output directory and, if requested,
its separate external manifest have both been published. A manifest inside
the directory moves with it. Publication failures before that point attempt
to restore the previous generation. If restoration fails, the diagnostic
reports incomplete rollback and identifies the affected paths.

After commit, failure to remove an old backup produces a warning with its
path. The new package remains published and the other backup is cleaned up
independently. Inspect any retained backup before removing it. The two
renames do not guarantee uninterrupted access for concurrent readers or
crash recovery.

For each importable source file, `RVXCook` writes a sibling cooked artifact under `--output` with the same relative path and a `.rva` extension. The manifest records source path, output path, asset type, success/failure, warnings, timestamps, and output size.

Texture artifacts use `RVX_TEXTURE_PREBAKE_V1` and include metadata such as `format`, `usage`, `srgb`, `requestedCompressionMode`, `compression`, and `dataSize`. Supported cooked compressed texture formats are BC1, BC3, BC5, and BC7.

HDR and EXR inputs are environment assets, not ordinary textures. Their `RVX_ENVIRONMENT_ARTIFACT_V2` products contain canonical RGBA16F environment, irradiance and prefiltered cubemap mip chains plus a RGBA16F BRDF LUT. The artifact records the source identity, environment options hash, intensity, per-section SHA-256 values, and an envelope payload hash.

Audio inputs produce `RVX_AUDIO_ARTIFACT_V2` products containing interleaved PCM16 samples, sample rate, channel count, frame count, loop metadata, and an envelope payload hash. Runtime Audio and Environment loaders accept these products only from Cooked or Package domains; source decoding is supplied exclusively by the development composition.

Models use the single `RVX_MODEL_ARTIFACT_V3` envelope. It records the logical
asset id, package-relative mesh dependency, an explicit optional animation
dependency, content-bound `RVX_MATERIAL_ARTIFACT_V2` dependencies, node
hierarchy, bounds, writer ABI, flags, payload size, and content hash. A material
artifact contains the immutable material descriptor, V2 parameter layout,
typed specular, clearcoat, transmission, volume, IOR and emissive-strength
values, texture-slot metadata, contained texture dependencies, and
dependency/content hashes. Runtime has no Material V1 reader. The readers
reject all retired model and material formats,
absolute/UNC/drive-relative or parent-traversal dependencies, malformed
hierarchies, size/count/depth limit violations, layout/hash mismatch,
truncation, and duplicate bindings. Runtime resolves every dependency below
the mounted cooked root and repeats a canonical containment check before
loading it.

Mesh and shader artifacts use their own `.rva` headers and are loaded by header
dispatch rather than extension guessing. Mesh artifacts can include lower LOD payloads
with compacted vertex attributes and remapped UInt32 index data when
`mesh.generateLODs=true`.

## glTF Runtime Rewrite

When `--rewrite-gltf-texture-uris` is set, `RVXCook` performs the normal cook first, then writes runtime `.gltf` copies under `--output`.

Rewrite behavior:

- Only external `images[].uri` strings are mutated.
- `data:` URIs, URI-scheme paths, and already cooked `.rva` URIs are left unchanged.
- A URI is rewritten only when it resolves to a successfully cooked texture manifest entry.
- Runtime glTF copies are appended to the manifest as successful `Mesh` entries.
- The runtime glTF manifest entry includes a warning such as `runtimeGltfTextureUriRewrites=5`.

This is the recommended authored-material workflow: keep source glTF files pointing at authored images, select texture formats in the cook profile, and load the rewritten runtime glTF from the cooked output directory.

## Validation Gates

Current regression gates for this workflow:

- `RenderHonestyValidationFixture.RVXCookCliWritesManifestForTextureDirectory`
- `RenderHonestyValidationFixture.RVXCookCliAppliesTextureCompressionProfileRules`
- `RenderHonestyValidationFixture.RVXCookCliAppliesMeshProfileLODOptions`
- `RenderHonestyValidationFixture.RVXCookCliWritesBC7TextureArtifact`
- `RenderHonestyValidationFixture.RVXCookCliRewritesGltfTextureUrisToCookedArtifacts`
- `RenderHonestyValidationFixture.RVXCookCliRejectsInvalidMeshCookProfile`
- `RenderHonestyValidationFixture.ResourceManagerLoadsCookedMeshArtifactWithLOD`
- `GPUResourceManagerValidation.BC7TextureDataUploadsWithBlockLayout`
- `CookedEnvironmentAudioArtifactValidation.*`
- `CookedModelProductValidation.*`
- `FBXImporterValidation.*`
- `FBXCookPipelineValidation.*`
- `Architecture.FBXImportContract`

## Known Limits

- The current BC7 encoder is deterministic and legal, but not an offline-quality exhaustive encoder.
- `--rewrite-gltf-texture-uris` handles `.gltf` JSON files; binary `.glb` rewrite is not implemented.
- Cook cache/DDC and content-addressed incremental skip are future work.
- Mesh LOD generation currently uses deterministic triangle-subset compaction; it writes real lower LOD payloads, but it is not a production-quality geometric simplifier.
- FBX is a verified static-model subset; skeletal, animation, morph, and embedded-texture import remain unsupported.

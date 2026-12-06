# Native draw replay

This developer reference covers offline fixtures and bounded native rendering
diagnostics, not player setup. Use [Development](../docs/development.md) to
build the tools and [Native shader artifact
generation](../docs/native-shaders.md) to prepare shader inputs. A fixture
pass establishes only its declared forms and controls, not general game
coverage.

`native_draw_replay.exe` is built only by a developer build
(`REREVVED_DEVELOPER=ON`, preset `win-amd64-developer`, target
`native_draw_replay`; see [Development](../docs/development.md#developer-build)).
It consumes one validated TOML recipe and writes two
color sample planes in guest order, followed by two packed depth planes when
depth is enabled, after the D3D12 queue fence completes:

```
native_draw_replay.exe <recipe-file> <output-samples-file>
```

The title driver supplies `-Stage Replay`, `-ReplayRecipe`, and
`-ReplayOutput`; that stage runs the replay executable of the developer build
directory (`out/build/win-amd64-developer`) and never starts the guest
application. The output file must be absent and its parent directory
must exist. The live diagnostic sections below use separate title launch flags.

## Find a diagnostic

- [Prepared RGBA8/R8 forms](#rgba8r8-prepared-exact-form-matrix),
  [pixel register LOD](#pixel-register-lod-fixture) and
  [BC1](#128x128-bc1-prepared-fixture): representative CPU fixture checks.
- [Native draw worker](#native-draw-worker) and
  [draw recipe schemas](#draw-recipe-schemas): worker caches and recipe files.
- [Textured recipes](#textured-triangle-recipes),
  [depth state](#depth-and-rasterizer-state) and
  [gameplay scenes](#owned-gameplay-scenes): supported recipe state.
- [RGBA8/R8 region](#rgba8r8-region-form),
  [float](#float-form) and
  [CPU cube](#cpu-cube-form) forms: frozen form tables and one CPU
  fixture check each.

## RGBA8/R8 Prepared exact-form matrix

These unsigned, nonstacked 2D forms are frozen in the table below. The
`native_prepared_rgba8_matrix_fixture` case runs CPU-only checks of the first
form, `rgba8-8-packed-base`: fixture layout and descriptor words, the weighted
shaders and register image, the SDK layout and packed offsets against the
frozen rows, the independent raw decode against the pixel oracle, the
production upload against that decode (including the poisoned packed-base
prefix), and component sensitivity of the expected pixels. The other rows, and
every GPU comparison, mutation and omission control, are not run. Pitch uses
32-texel fetch units; minimum LOD is zero.

| Form | Pitch | Declared/effective maximum LOD | Texture IDs |
|---|---|---|---|
| RGBA8 linear packed 8x8 | 2 | 3/0 | 18 |
| R8 linear packed 512x512 | 16 | 9/9 | 125,126 |
| RGBA8 linear packed 256x4 | 8 | 8/0 | 130 |
| RGBA8 linear packed 256x1 | 8 | 8/0 | 131 |
| RGBA8 tiled 32x32 | 1 | 0/0 | 133 |
| RGBA8 tiled 128x64 | 4 | 0/0 | 134,136 |
| RGBA8 tiled 64x64 | 2 | 0/0 | 137,139,141,142,143,144,147 |
| RGBA8 tiled 128x128 | 4 | 0/0 | 138,145,146 |
| RGBA8 tiled 64x128 | 2 | 0/0 | 148 |

RGBA8 uses `k8in32` and raw swizzle `0x60A`; R8 uses `kNone` and
`0x124`. The fixture retains all six captured descriptor words apart from
relocated physical pages, including declared LODs and zero mip pages.
Textures 18, 130 and 131 have zero mip pages: the reference's
SDK `src/graphics/pipeline/texture/util.cpp:77` clamps them to effective
LOD0, and `cache.cpp:1429` stores that normalized maximum in the Original
key (line locators at SDK `ab2531a`). The title
[`native_texture_upload.cpp`](../src/gpu/d3d12/native_texture_upload.cpp)
lines 226-269 applies the same clamp. The oracle covers that one effective
level; declared nonzero levels are clamped by the zero mip page.

The frozen layout table lives in
[`native_prepared_rgba8_matrix_forms.h`](../tests/gpu/native_prepared_rgba8_matrix_forms.h).
R8's separate mip range is 126752 bytes, including its 3872-byte packed
tail at 122880. Packed RGBA8 base extents are 1888, 20480 and 17408 bytes
for 8x8, 256x4 and 256x1. LOD0 starts at byte offsets 64, 16384 and
16384, respectively. The 8x8 Prepared range retains the already covered
legacy 2048 bytes. The check compares the real versioned upload
with independently decoded bytes and poisons the prefix at offset zero, so
reading a packed base from offset zero fails the check.

The raw CPU oracle implements the
[revision-pinned Xenos 2D tiling formula](https://github.com/gildor2/UModel/blob/de8fbd3bc922427ea056b7340202dcdcc19ccff5/Unreal/UnTexture.cpp#L489)
without production conversion or SDK address helpers. It reverses endian
bytes, selects guest components and checks every texel of every effective
level. Packed mip and tail offsets come from the frozen table, which the guard
checks against SDK `GetPackedMipOffset`, so they are not independent of that
helper. Hashed per-texel X/Y/channel patterns, which no nonzero shift or
transpose of a level preserves, feed a weighted dot-product
shader with weights 1,2,4,8 and RGB replacement. The CPU check zeroes each
component of every level and requires the expected pixels to change, so each
component is output-sensitive, including R8's alpha-only swizzle. The expected
canvases are built with presenter alpha 255. No shader runs: the synthetic
shader is not rendered and does not accept the saved shader graph.

Every form uses UV bias `0.25/baseExtent` on each axis. With integer-position
Original and translated-native sampling the coordinate is
`(pixel+0.25)*levelExtent/baseExtent`. The CPU check requires identical texels
and no samples at texel edges for both conventions at every pixel and level of
the checked form. `PA_SU_VTX_CNTL` selects D3D centers.

## Pixel register-LOD fixture

The `native_pixel_lod_fixture` case checks, on the CPU only, explicit
register LOD for all eight levels of a linear 128x128 RGBA8 texture. The fixed
UV is `(0.5+0.25/128, 0.5+0.25/128)`. Its independent CPU oracle selects that
coordinate at each level. The check covers both axes at every level,
requiring the same interior texel under integer-position Original sampling
and plain pixel centers, with a fetch epsilon margin of `1.5/1024` base texels.
Solid mip colors do not prove spatial texel coverage
or general filtering behavior.

## 128x128 BC1 Prepared fixture

The `native_prepared_bc1_fixture` case checks, on the CPU only, all
eight levels of a linear packed 128x128 BC1 texture: descriptor words, the
independent k8in16 decode against the production upload, and the expected
canvases. The fixed UV is
`(0.5+0.25/128, 0.5+0.25/128)`. The independent CPU oracle selects that
coordinate, and the check covers both axes at every level against both
pixel-center conventions with a fetch epsilon margin of `1.5/1024` base texels.
Solid mip colors do not prove spatial block coverage,
BC1 interpolation or transparency conformance.

## Native menu frame

The same tool accepts a frame recipe containing two ordered menu halves:

```toml
frame_schema_version = 1
gamma_table = "gamma.bin"

[[halves]]
draws = ["left-scene/frame.toml", "left-ui/frame.toml"]

[[halves]]
draws = ["right-scene/frame.toml", "right-ui/frame.toml"]
```

Each draw uses schema 2 at 640x720 and omits captured initial color and depth
attachments. Each half starts with transparent black and far depth; subsequent
draws retain those attachments on the GPU. After the last draw, a GPU pass
averages guest sample planes with byte half-up rounding and applies the 256
packed gamma entries. The output is one 1280x720 RGB10A2 image, with an
additional `<output>.samples` file containing left sample 0, left sample 1,
right sample 0 and right sample 1 in RGBA8. Frame replays submit at most two
draws per GPU fence and remain bounded diagnostics. Standalone draw replay
submits and waits for its single draw.

## Native draw worker

The native worker keeps bounded pipeline caches for its device. Guest pipeline
keys include the exact shader bytes and effective fixed state. Helper shaders,
root signatures, descriptor heaps and fixed helper constants are also reused;
each draw slot updates its descriptors after its preceding batch fence.
Recorded draws retain their pipeline objects across cache eviction. Resolve
and readback resources are allocated only for a requested
output. One retained output bundle is reused when extent, format, sample count,
sample plane layout, gamma presence and readback capacity are compatible; a
changed key recreates the bundle. Gamma table bytes update the retained gamma
constants for each requested output. Shutdown drains GPU use before releasing
the cache, and a restarted worker creates a fresh device cache. Two draw slots
each retain independent vertex, index and stage-constant uploads, texture/upload
resources and shader-visible descriptor heaps. Buffers grow only when required.
Every draw refreshes its slot after the prior batch fence, with constant
padding and retained tails cleared. Texture rows, constants and little-endian
indices are written directly into mapped upload memory, without temporary
padded input vectors. Texture footprint padding is cleared on every refresh.
Recipe admission bounds each geometry buffer
to 16 MiB and each constant buffer to 64 KiB per draw slot. Each packed texture slot
retains one texture and one upload buffer. Matching extent, mip count, dimension,
array size and format reuse the texture; changed keys recreate it. Upload
capacity grows only when needed
within the existing footprint limit. Every textured draw refreshes pixels,
component mappings and sampler state, transitioning reused textures through
copy-destination state after the prior batch fence. Four color targets and the
optional depth target retain compatible extent, format and sample-count
allocations across frames. Every frame still clears its color targets and
initializes depth at its first depth-enabled draw; supplied initial samples are
reapplied. Readback restores writable attachment states before completion.
Each frame ends with a submitted, completed batch before readback or publication;
an odd final draw submits alone. Only one frame is in flight. Replay timing
counters report CPU preparation/recording and duration of fence waits separately,
plus recorded draws and queue submissions. Time spent preparing texture and draw
uploads is part of recording time. It includes allocating, mapping, padding and
copying uploads, but excludes allocating texture objects, querying footprints
and updating descriptors. Shutdown logs those cumulative
counters; they are not GPU timestamps or physical presentation timing.

The Windows `native_frame_stream` CTest exercises attachment preservation,
next-frame clears, gamma channel mapping and updates, pipeline variant reuse,
identity of shader bytes, submission without readback, terminal renderer failure,
shutdown and restart. It requires a D3D12 device and is enabled with
`$env:REREVVED_TEST_NATIVE_D3D12 = '1'` before running CTest; otherwise it is
reported as skipped.

## Draw recipe schemas

The standalone replay tool configures diagnostics from the debug layer and DRED before
device creation. It owns its queue, command objects, resources, and completion
fence.

Schema 1 admits the captured untextured panel pair. Schema 2 supports translated
triangle draws with one to sixteen packed float4 vertex attributes and up to
32 packed texture bindings. Both use these base tables:

```
schema_version = 1

[paths]
vertex_dxil = "vertex.vs_6_0.dxil"
pixel_dxil = "pixel.ps_6_0.dxil"
vertices = "vertices.float4.bin"
indices_u32 = "indices.u32.bin"
vertex_constants = "vertex-constants.bin"
pixel_constants = "pixel-constants.bin"
shared_constants = "shared-constants.bin"
initial_samples = "initial-samples.rgba"

[target]
width = 640
height = 720
sample_count = 4
sample_mask = 9
clear_color_rgba8 = [0, 0, 0, 0]

[draw]
topology = "triangle_list"
indexed = true
vertex_stride_bytes = 32
vertex_attribute_count = 2
index_count = 30
texture_mask = 0

[shader]
vertex_hash = "0x11213E38D7154104"
pixel_hash = "0x3A92D78FE55C7B83"

[viewport]
x = 0.0
y = 0.0
width = 1280.0
height = 720.0
min_depth = 0.0
max_depth = 1.0

[scissor]
left = 0
top = 0
right = 640
bottom = 720

[blend]
enabled = true
alpha_to_coverage = false
logic_op_enabled = false
source_color = "source_alpha"
destination_color = "inverse_source_alpha"
color_op = "add"
source_alpha = "source_alpha"
destination_alpha = "inverse_source_alpha"
alpha_op = "add"
write_mask = 15
```

`vertices.float4.bin` is packed little-endian float32 TEXCOORD0 then TEXCOORD1
(32 bytes per vertex). `indices.u32.bin` is little-endian uint32. Constant
files are little-endian float4 register bytes and may be padded by the
harness to the D3D12 256-byte CBV alignment. `initial_samples` is two
concatenated 640 * 720 * 4 byte RGBA8 planes for the supported capture (the
parser also accepts separate `initial_sample0` and `initial_sample1` paths).
Omitting both color inputs in schema 2 initializes the target with
`clear_color_rgba8`. Schema 1 requires both complete captured color planes.
Host sample 0 maps to guest sample 0 and host sample 3 maps to guest sample 1.
Schema 1 uses host sample mask `0x9`; this restricts coverage before attribute
interpolation and can differ from Xenos ROV centroid interpolation.
Schema 2 also admits `sample_mask = 15`: the supplied pixel shader must export
`SV_Coverage = 0x9` on every non-discarded path. This retains four coverage
samples for interpolation and restricts color writes afterward. The harness
does not inspect shader computation to enforce that export contract. Neither
mode alone establishes parity; compare the resulting sample bytes.
The output path is the second CLI argument and is not taken from the recipe.

Schema 2 accepts optional `[target] format = "rgb10a2_unorm"`; the default is
`rgba8_unorm`. RGB10A2 initial and output samples are little-endian uint32
values with R in bits 0-9, G in 10-19, B in 20-29, and A in 30-31. Both formats
use four bytes per sample. Texture sampling, render targets, and readback retain
the declared target precision. The RGB10A2 subset requires depth disabled.
`clear_color_rgba8` remains four normalized byte components in either format.

The executable uses the native renderer's D3D12 device, direct queue, fence,
and renderer thread. It requires translated DXIL supplied by the recipe and
rejects non-triangle geometry, non-uint32 indices, invalid ranges, unsupported
sample state, and inputs that exceed limits before creating GPU work. Depth is optional
in schema 2; stencil testing is disabled.

## Textured triangle recipes

For schema 2, set `vertex_attribute_count` to the translated VS input count,
`vertex_stride_bytes` to that count times 16, and provide consecutive float4
`TEXCOORD0` through `TEXCOORD<count-1>` values. Decode guest vertex formats and
endianness before writing the vertex file; leave destination swizzles to the
translated shader. Preserve non-finite guest float payloads; finite checks
apply to interpreted state such as viewports, depth clears and samplers.
Shader hashes must be nonzero provenance identifiers; the
harness does not derive or authenticate them from DXIL bytes.

With `texture_mask = 1`, add both tables below. The texture file contains
tightly packed subresources ordered first by array slice and then by mip,
without padding for upload rows. A legacy table omitting `mip_levels` and
`dimension` remains a single
2D mip. Supported `format` strings are `rgba8_unorm`, `r8_unorm`, `bc1_unorm`,
`bc2_unorm`, `bc3_unorm`, `rgba16_float`, `rg16_float`, and `r32_float`. BC
payloads retain their compressed blocks. `mip_levels` must fit the declared extent. Set
`dimension = "cube"` for a square six-face cube; the default is `"2d"`. Cube
payloads contain all six faces, each with the complete mip chain. `swizzle`
selects RGBA components with values 0 through 3, constant zero with 4, and
constant one with 5.

```toml
[texture]
file = "texture.bin"
format = "rgba8_unorm"
width = 64
height = 64
mip_levels = 1
dimension = "2d"
swizzle = [0, 1, 2, 3]

[sampler]
min_linear = true
mag_linear = true
mip_linear = true
anisotropy = 0
address_u = 3
address_v = 3
address_w = 3
min_lod = 0.0
max_lod = 0.0
mip_bias = 0.0
border = [0.0, 0.0, 0.0, 0.0]
```

Sampler address values use D3D12 numbering: wrap 1, mirror 2, clamp 3, border 4,
and mirror-once 5. Translate enums from foreign capture tools explicitly. Payload
lengths must match the declared dimensions and format exactly; the harness
adds D3D12 copy-footprint padding and keeps upload resources alive until fence
completion.

The optional `anisotropy` uses the Xenos enum: zero disables it, while one
through five select anisotropic filtering at 1x, 2x, 4x, 8x and 16x. Anisotropic
1x remains distinct from the ordinary linear filter. Omission preserves the
disabled default.

For multiple textures, supply one `[[textures]]` table per descriptor in order
and set `texture_mask` to the contiguous low bits for that count. For example,
thirteen textures use `8191`. The translator's ordered `texture_fetches` list
maps guest fetch constants to these packed descriptors. Use one shared
`[sampler]`, or matching ordered `[[samplers]]` tables and a shader translated
with `independent_samplers = true`. Mixing the two sampler forms is rejected.

The shader binding contract is:

| Input | Register | Space |
|---|---|---|
| Vertex constants, at least 256 float4 values | b0 | 4 |
| Pixel constants, at least 224 float4 values | b1 | 4 |
| Shared constants, at least 336 bytes | b2 | 4 |
| Packed Texture2D SRVs, up to 32 | t0 onward | 0 |
| Packed TextureCube SRVs, up to 32 | t0 onward | 2 |
| Shared sampler, or one per texture | s0 onward | 3 |

Both stages must agree on the supplied layout for shared constants. Texture and
sampler arrays must stay within the supplied descriptor count. The native
descriptor table contains one bounded range for each texture register space;
the ranges are disjoint in table order because D3D12 SRVs carry one view
dimension, and the same slot index is used in space 0 and space 2. An unused
dimension receives a null SRV. Volume textures remain unsupported. A successful replay
proves execution and readback;
compare the sample bytes against the captured draw to assess rendering parity.

## Depth and rasterizer state

Schema 2 accepts these optional tables. Without them, depth is disabled and
culling is off.

```toml
[depth]
enabled = true
write_enabled = true
compare = "less_equal"
initial_clear = 1.0
initial_samples = "depth-before.bin"

[rasterizer]
cull = "back"
front_counter_clockwise = false
```

Depth uses a native four-sample `D24_UNORM_S8_UINT` resource. Comparisons are
`never`, `less`, `equal`, `less_equal`, `greater`, `not_equal`, `greater_equal`,
and `always`; culling is `none`, `front`, or `back`. The supplied vertex and
pixel shaders must preserve the captured depth and winding semantics. A pixel
shader that does not export guest depth must not introduce an `SV_Depth` output.

`initial_clear` initializes every depth sample. The optional `initial_samples`
file replaces host samples 0 and 3 with two packed depth planes, each exactly
`width * height * 4` bytes. Each little-endian uint32 is `depth24 << 8`; the
low stencil byte must be zero. Depth initialization uses sample-masked draws,
and depth tests and writes use the native DSV. Stencil remains zero.

With depth enabled, the output contains color sample 0, color sample 1, depth
sample 0, then depth sample 1. Depth readback uses the same packed format as
the input. These are sample planes, not a guest resolve. With depth disabled,
the output contains only the two color planes.

## Owned gameplay scenes

The native renderer reconstructs the two main scene color halves from guest
geometry, translated shaders, copied textures, native black/far clears, depth,
blending, resolve and gamma. It requires a pinned shader catalog and complete
inputs for every main scene draw. It supports the observed indexed triangle
lists and strips, per-texture samplers, 2D and cube mip chains, and vertex
texture fetches at LOD zero. Unsupported state stops the replay. Later fog
composition and HUD passes remain outside the native scene boundary, and final
Xenos presentation pixels are never used as native draw inputs.

Shaders with `SQ_PROGRAM_CNTL.param_gen` enabled also declare
`generated_pixel_parameters = true` in their catalog entry. The native shader
builder replaces the register selected by `SQ_CONTEXT_MISC.param_gen_pos`
with integer pixel coordinates and the front/back face sign for triangle
draws. This lets screen-space effects sample depth at the current pixel.
Catalog loading and draw conversion reject a missing or mismatched declaration.

A vertex shader translated for pretransformed pixel positions declares
`screen_space_position = true` in its catalog entry. The guest state for it
has clipping off and the viewport transform disabled (`PA_CL_CLIP_CNTL`
`0x90000`, `PA_CL_VTE_CNTL` `0x400`), and the translated shader maps pixels to
the full viewport itself. Draw conversion admits that state only with the
flag (`screen_space_position_unpinned`) and the flag only with that state
(`viewport_transform_unexpected`). An absent key means false and the ordinary
`0x80000`/`0x43F` state.
Depth copies select the requested guest sample; they do not average depth
across geometry edges.


## RGBA8/R8 region form

The frozen rows in `tests/gpu/native_prepared_rgba8_matrix_forms.h` specify
layout independently of row order; ten RGBA8/R8 rows are frozen. The
`native_prepared_rgba8_matrix_fixture` case checks only the first
(`rgba8-8-packed-base`) on the CPU. The `r8-1024-regions` row uses unsigned
linear `k_8`, 1024x1024, raw pitch 32, `kNone`, swizzle `0x124`, and one
1048576-byte level. No check exercises its region-copy writes or readbacks.

## Float form

The `native_prepared_float_matrix_fixture` case covers `r32-float-512-tiled`: signed
`k_32_FLOAT`, 512x512, raw pitch 16, tiled `k8in32`, swizzle `0xB68`, raw signs
`0x55`, `num_format=1`, and LOD0 only. Its frozen layout has 2048-byte rows and
a 1048576-byte base allocation. The CPU check compares this layout and every
tiled address against the SDK helpers separately from the oracle.

The oracle reconstructs tiled addresses and reverses each binary32 word without
SDK decoding helpers, comparing every decoded value bit for bit with the
fixture and with the production upload. A second upload with nonzero low
mantissa bits checks that the decoder keeps them. Spatial values are the odd
numerators -7 through 7 divided by 8. Two identical samples with weights
`(1/16,1/128,7/128,1/16)` produce `(numerator+16)/64` from `(R,1,1,1)`; the
expected output bytes are 36, 44, 52, 60, 68, 76, 84 and 92. The check
requires each readout to stay strictly inside the byte range and at least 7/64
byte from a rounding boundary. The shader and the expected canvases are not
rendered, and no GPU comparison, localized mutation, constant-selection
control, level omission, callback rejection or device-removal case is run.

Every sample uses a bias of one quarter of a texel with a CPU guard for both
pixel-center conventions. These synthetic checks cover descriptor
interpretation and upload bytes. They do not establish guest initialization,
completeness of captured region writes, or the float producer's conversion
formula.

## CPU cube form

The `native_prepared_cube_matrix_fixture` case checks the first of three frozen
six-face linear packed cube forms, 64x64, seven-level RGBA8 with k8in32 and
swizzle `0xA0A` (B,G,R,constant one; texture 38). The frozen table also holds
signed RGBA16F with k8in16 and identity mapping (textures 39..41), and 128x128,
eight-level unsigned BC3 with k8in16 and identity mapping (texture 63); no
check runs those two rows.

The CPU check decodes the cube pixel shader's ALU and fetch fields, compares the
SDK layout and every face, level and texel address with the frozen tables
(including poisoned padding), and requires the production upload to equal the
raw-decoded payload with one span per face and level. The expected 1280x720
atlas has six columns and four rows of 64x64 panels; columns select faces and
rows project R,G,B,A separately into RGB. RGBA8's A row is constant 1.0
regardless of guest alpha bytes, and terminal alpha remains 255. The oracle uses
a local scalar IEEE-half decoder and frozen tables, without SDK layout, endian,
conversion or half helpers; production helpers run separately as guards against
those tables. Xenos face orientation is corroborated by
[revision-pinned Xenia emulator research](https://github.com/xenia-project/xenia/blob/95a5c3ee250f80c3b9d139658649d9ffb6db3eec/src/xenia/gpu/dxbc_shader_translator_alu.cc#L233);
the oracle shares no executable code with it. Nothing is rendered, so this is
not acceptance of the saved scene's shader and sampler graph.

A bias of one quarter of a base texel makes integer and half-integer pixel
centers select the same interior texel at every LOD. The CPU guard includes
Original's 1.5/1024 base texel adjustment, strict major axes, panel bounds and
complete texel coverage. The last level must still tell faces and channels
apart.

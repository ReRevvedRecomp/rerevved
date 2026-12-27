# Native shader adapter

This directory contains the inputs for reproducing the raw adapter used by
[native shader artifact generation](../../docs/native-shaders.md). The
reconstruction is pinned to upstream
https://github.com/zolaware/reblue-XenosRecomp.git at
339af41df2c23dbe3256c1c377716b81a0e0fe6b. The upstream license is retained in
[`LICENSE.md`](LICENSE.md).

## Reconstruct the adapter

`build_adapter.py` extracts pinned upstream blobs and initialized submodules into
a fresh generated tree, applies raw-interface.patch, then applies the separate
pixel-register-lod.patch, fetch-write-mask.patch, exec-clause-gate.patch,
register-lod-flow.patch, loop-constants.patch and container-mode.patch in that
order. It never edits
the source repository. Put the generated build under `out/build/`. Windows
builds require Git, CMake, Ninja and a C++23 compiler initialized in the shell.
Use `--source-repo` with a checkout at the pinned revision and initialized
submodules; `--build-root` and `--diagnostics-root` must name absent directories.
`build_adapter.py --help` lists the arguments.

The focused stdlib unittest suite accepts NATIVE_SHADER_ADAPTER as the exact
executable path. Without that variable, it looks for
out/build/native-shader-adapter/cmake/raw_adapter.exe. If the external builds
are missing, executable checks are skipped. Checks that existing directories are
preserved still run.

## Translation contract

The executable accepts this raw interface:

```text
adapter --raw vs|ps words.le registers.le output.hlsl common.h hash
```

The title's raw_adapter.cpp decodes the register snapshot and passes it to
the selected pixel fetch checks. Descriptor LOD bias bits 12..21 at
0x4800 + 6 * fetchIndex + 4 must be zero, and selected relative fetch source or
destination addressing is rejected. The current input hash for the title's adapter
is recorded in manifest.json.

Pixel register LOD is admitted for an unpredicated normalized 2D fetch or the
canonical cube chain below with useRegLod set, register gradients clear, zero
LOD bias and zero coordinate offsets. The register LOD is state for each pixel that
only executed setters update, as in the SDK's
DxbcShaderTranslator::ProcessTextureFetchInstruction, which writes it under the
setter's predicate. An absolute scalar SetTextureLod is emitted in place,
wrapped in `if (p0)` or `if (!p0)` for a predicated instruction or a
cond_pred_exec clause. A fetch needs an earlier unconditional top-level setter,
so no pixel reads the unset value; a fetch reached only by conditional setters
is refused. useCompLod with register LOD follows the same translator: the
register LOD scales the coarse screen gradients by exp2(lod) through
tfetch2DComputedRegisterLod. It is admitted only for a top-level 2D fetch whose
mip filter is not base-map. Unsupported modes fail before creating the output
file. Ordinary implicit sampling and the existing vertex level zero
specialization remain on their existing paths.

Register LOD needs structured control flow. In a pixel shader with a
SetTextureLod or register LOD fetch, register-lod-flow.patch proves a
predicated if/else diamond: a predicated jump over a then block that ends in
the opposite predicated jump past the else block, with no p0 writer in the
then block and no other branch into it. The second jump then structures as
unconditional. Any other predicated jump keeps the upstream switch(pc)
fallback, which register LOD refuses. Shaders without register LOD skip the
proof and use the upstream translation.

exec-clause-gate.patch gives cond_pred_exec clauses in both stages the SDK's
clause semantics. As DxbcShaderTranslator::UpdateExecConditionalsAndEmitDisassembly,
the whole clause body runs under a test of p0 on clause entry, so a setp inside
it does not skip the rest. Instruction predicates inside still test the current
p0. A clause that ends the shader returns only from inside its gate, as
ProcessExecInstructionEnd breaks out within the open exec conditional. Upstream
already gates cexec bool clauses the same way. When a conditional or nested
end is the last clause, the alpha test or half-pixel offset epilogue is also
emitted after it, because the SDK completes the shader after its main loop.

loop-constants.patch reads each loop's SHADER_CONSTANT_LOOP word at draw
time, as the SDK's DXBC translator does: loop shaders declare
g_LoopConstantsArr at c21 of the shared constants (bytes 336..463 hold
i0..i31, after the booleans), and loop-free shaders are unchanged. Count is
bits 0..7 (zero skips the loop), start bits 8..15 and signed step bits
16..23 (xenos.h LoopConstant); reserved bits are ignored. aL is saved and
restored around each loop, and repeat loops keep the outer aL, matching
ProcessLoopStartInstruction and ProcessLoopEndInstruction. Only canonical
loops are admitted: loop_start skips to the instruction after its loop_end,
and loop_end jumps back to the first body instruction. Other targets are
refused as noncanonical, as are predicated breaks and calls.
A vertex fetch whose destination swizzle writes no component (only keep,
zero or one) emits no fetch assignment, only its constant components; dxc
rejects the empty write mask.

The cube register LOD specialization admits one cube ALU, its absolute
reciprocal and multiply-add, and one cube fetch using result.yxw. The frozen
ALU chain uses direction r0.xyz, result r1, and absolute c0.x = 1.5. Its
words are authored and decoded with SDK ucode structures in the cube fixture.
All existing register LOD guards apply. Changing face coordinates, the chain,
the cube count or the index input fails before output publication. The emitted
cube operation restores r0.xyz, records one direction, and passes the W index
and registerLod to TextureCube.SampleLevel in resource space 2. This supports
the authored fixture, without accepting general cube face manipulation.

## Container mode

```text
adapter --container container.bin output.hlsl common.h metadata.json
```

The input is one Xenos shader container (at most 4 MiB). Every offset, count
and extent is checked against the container before it is dereferenced, and a
bad container fails before either output exists. The stage comes from the
container flags; stage metadata, the constant table and the definition table
come from the container. Container mode has no register-file input: it keeps
the numeric constant ABI and generic vertex interface of raw-interface.patch
and reads draw-time state from the control ABI below. Raw mode is unchanged.

A vertex stage declares `in uint iVertexId : SV_VertexID` and starts every
register at zero except r0.x, which holds `float(iVertexId)`. This is the
vertex index load of the SDK's DxbcShaderTranslator
(StartVertexShader_LoadVertexIndex), without the steps the draw already
performed: the index buffer's endian swap, VGT_INDX_OFFSET, the 24-bit mask and
the VGT_MIN_VTX_INDX/VGT_MAX_VTX_INDX clamp. The draw submits indices with
those applied and a base vertex of zero, so SV_VertexID is the SDK's value.
The SDK's line-loop closing vertex is zeroed only for line loops, which the
draw refuses.

`output.hlsl` and `metadata.json` must be distinct, absent paths. Both
documents are built and staged beside their targets before either is renamed
into place, so a failure at any step leaves neither. The HLSL begins with
`common.h` verbatim. Control-flow targets are checked as in the corpus
extractor: a call or loop target must be a real instruction and a jump may
target the end. Unsupported instructions fail with a message and no output:
vertex memexport (an export register of 32 or above), a 1D texture fetch other
than the plain pixel fetch below (a vertex stage, get-weights or register LOD
each fail with `unsupported container texture dimension: 1D`), a texture opcode
other than fetch, get-weights and pixel set-LOD, a vertex fetch with relative
addressing, a vertex texture fetch that is not a plain normalized 2D fetch, any
export register the stage interface does not model, and a texture fetch that
sets a control the emitter does not model: relative addressing, instruction LOD
bias, register gradients or unnormalized coordinates. A texture fetch is also
refused when it carries a per-instruction mag, min or mip filter or anisotropy
override (`filter override`), when its destination writes only zero, one and
keep (`constant-only destination`, where the SDK samples nothing; for 2D
get-weights only the x and y selectors count, since the SDK computes no z or w), and, in a
pixel stage, when it has no register LOD and its computed-LOD flag is clear or
its mip filter is the base map (`explicit LOD without register LOD`, where the
SDK samples at an explicit LOD). One slot fetched with two dimensions, 1D and 2D
included, is refused. A float literal record outside its
stage's half of the unified file (a pixel record must start at register 256 or
above, a vertex record must end below 256), or with zero dwords, is refused.

A pixel stage's plain `TextureFetch` with dimension 1D is admitted under the
same restrictions as the 2D fetch. It samples a 2D resource one texel high
through `tfetch2D`, as the SDK's DxbcShaderTranslator does for a 1D texture
(it pads the coordinates to `(x, 0)` and uses the first offset component
only): the call passes `float2(r.x, 0.0)` and `float2(offset_x + 1.5 / 1024,
0.0)`, with `offset_x` in texels (the instruction's half-texel field halved).
The slot is recorded as `1d`, and its descriptor is a 2D descriptor. Like the
2D fetch it samples implicitly with the slot's one sampler.

The SDK adds 1.5 / 1024 texel to the offset of every sampled fetch, in any
stage, and divides the sum by the texture size, so 1D and 2D fetches, register
LOD helpers included, pass the offset plus 0.00146484375 (exact in float,
printed with eleven decimals) in each component they sample. The 1D width is
the 2D resource's width, so the constant is not halved. A pixel stage's 2D
get-weights passes the same offset plus 0.00146484375: the SDK uses
`offset + 1.5 / 1024 - 0.5` and `getWeights2D` subtracts the 0.5. Get-weights
has no sampler or LOD in the SDK, so the filter and LOD refusals do not apply
to it, and a vertex stage get-weights is refused with the vertex sampling mode.
The 3D emission has no offset.

A cube fetch passes `float3(offset_x + 1.5 / 1024, offset_y + 1.5 / 1024,
offset_z)` after `cubeMapData` (before `registerLod`), with the same units as
above. The SDK rounds only the two face coordinates and adds `offset_z` to the
face index unrounded. `cubeOffsetDirection` in the shared header recovers the
face and its coordinates from the direction the cube instruction stored, using
the SDK's major axis tie order, adds `2 * offset.xy / size` to them (the SDK
adds `offset / size` to the coordinates in 1 to 2 before it maps them to -1 to
1), moves the face index by `offset.z` with a floor at zero and a ceiling of
five, and rebuilds the direction with the SDK's face to direction mapping.
The cube register LOD guard still refuses a nonzero instruction offset.

### Metadata (schema_version 1, control_abi_version 1)

Every number is a JSON integer; microcode and literal values are the container
words as read (big-endian words decoded to integers).

| Key | Meaning |
|---|---|
| `stage` | `vs` or `ps` |
| `container` | `length` (virtual plus physical size) and the header words |
| `microcode` | `physical_offset`, `bytes` of the translated microcode |
| `stage_header` | the stage metadata words |
| `interpolators` | per record: `word`, `usage_index`, `usage`, `register`, `list_index` |
| `vertex_elements` | vertex stage records: `word`, `address`, `usage`, `usage_index` |
| `linkage_lists` | the raw per-record linkage words (bit 0x1000 ends a list) |
| `constants` | constant table entries: name, register set, index, count, type, `has_default` |
| `literals` | null, or `header`, `float`, `int4` (register, values, extra_word; as stored, the guest loader does not read them) and `trailing_words`. Each `float` record has `register` (unified file), `stage_register` (stage-relative: pixel records subtract 256), `dwords`, `physical_offset`, `values`, and `positions`, one `[stage register, component]` per dword |
| `textures` | referenced fetch slots in slot order: `slot`, `dimension` (`1d`, `2d`, `3d` or `cube`) |
| `inputs` | pixel stage: the interpolator registers the stage declares, the inputs whose sample mode joins its signature |
| `register_lod.zero_descriptor_bias_slots` | fetch slots whose draw descriptor LOD bias bits 12..21 must be zero (replaces the snapshot read at 0x4800 + 6 * slot + 4) |
| `register_lod.effective_ps_c0_x_bits` | null, or 1069547520 (0x3FC00000): the effective pixel constant c0.x the canonical cube chain needs, after the literal overlay (replaces the snapshot read at 0x4400) |
| `outputs` | pixel stage: `metadata_mask`, `color_targets` (exported colors), `depth` (a depth export instruction exists), `metadata_depth`, `alpha_test_applicable` (color 0 exported), `supported_alpha_functions` (the comparisons the shader implements: 4 greater and 6 greater-equal) |
| `vertex_texture_fetch` | vertex stage: a vertex texture fetch exists; the translator samples it at level zero |
| `fetch_sites` | vertex stage, in instruction order: `index` (control and attribute index), `slot`, `destination_register`, `has_record`, `mini_fetch`, `predicated`, `predicate_condition`, `words` (the 3 microcode words) |
| `fetch_destination_registers` | the destination registers the fetch switch can write |
| `export_sites` | vertex stage: `index` (control index), `slot`, `record`, `original_destination` for each linkage-listed export |
| `uses_loops` | the shader declares the loop constants |

A float literal record writes its `dwords` values starting at component 0 of
`stage_register`: dword k goes to stage register `stage_register + k / 4`,
component `k % 4`, so a count that is not a multiple of four writes only the
leading components of its last register and a one-dword record writes one
component. The `positions` list states each destination. The translator never
reads the literals; the draw overlays them in guest order, later records over
earlier ones, on the effective constants.

### Control ABI

The controls extend SharedConstants (cbuffer b2, space4) after the existing
fields; offsets of the boolean, half-pixel, alpha-threshold and loop constants
are unchanged. Register c30 is reserved. Values are 32-bit words; a cbuffer
register holds four.

| Register | HLSL name | Stage | Use |
|---|---|---|---|
| c21..c28 | `g_LoopConstantsArr[8]` | both, loops only | SHADER_CONSTANT_LOOP words i0..i31 |
| c29 | `g_UserClipPlane0` | vertex, user-clip variant | clip plane |
| c31.x | `g_PixelControl.x` (`g_AlphaFunction`) | ps | comparison; only 4 (greater) and 6 (greater-equal) are implemented, any other value fails every pixel |
| c31.y | `g_PixelControl.y` | ps | alpha test enabled when nonzero |
| c31.z | `g_PixelControl.z` | ps | the SV_Coverage mask |
| c31.w | `g_PixelControl.w` | ps | generated pixel parameter: 0 none, else interpolator register N + 1 receives the pixel address and face sign |
| c32.x | `g_PixelOutputControl.x` (`g_ColorOutputScale`) | ps | scale applied to oC0.xy |
| c33..c48 | `g_FetchControlArr[16]` | vs, fetch sites | one uint4 per site, in `fetch_sites` order |
| c49..c56 | `g_ExportControlArr[8]` | vs, export sites | 32 words, word i is `export_sites[i]` |

A fetch control uint4 for site k is:

- x bits 0..5 destination register, which must be in `fetch_destination_registers`
  (any other value writes nothing); bit 8 set makes the fetch predicated and
  bit 9 is the p0 value it needs to run. A draw derives bits 8 and 9 from the
  effective instruction's predicate fields (`predicated`, `predicate_condition`),
  because a guest patch moves whole instructions, including mini fetches whose
  stride and offset come from the preceding full fetch.
- y destination swizzle, 3 bits per component from x (bits 0..2) to w (bits 9..11):
  0..3 take the fetched component, 4 writes 0.0, 5 writes 1.0 and 6 or 7 keep
  the register's component.
- z source attribute: the index of the fetch site (0..`fetch_sites` - 1) whose
  input TEXCOORD is read, so a patched draw can feed one site from another
  site's attribute.
- w unused.

An export control word for site i has bit 0 set to run the export and clear to
skip the whole instruction, as the guest linkage patch's no-op replacement
does; bits 8..11 select the destination interpolator (oTexCoord0..15). The
instruction's original destination is `original_destination`. A pixel shader's
alpha test, `oC0.xy` scale and coverage use the pixel controls; the vertex
epilogue applies `g_HalfPixelOffset`.

### Guards that move to the draw

The adapter no longer reads state, so a draw must refuse before submission
when:

- any `zero_descriptor_bias_slots` slot has a nonzero descriptor LOD bias;
- `effective_ps_c0_x_bits` is not null and the effective pixel c0.x, after the
  literal overlay, is not that value;
- a bound texture's dimension is not the `dimension` of its slot;
- the alpha test is enabled with a comparison outside
  `supported_alpha_functions`, as the existing path refuses (it also needs
  rasterized depth);
- the guest interpolation control is the reserved value 3, or its centroid set
  has no compiled variant.

### Interpolation variants

A pixel stage's signature is the sample mode (center or centroid) of its
declared `inputs`. The guest control (SQ_CONTEXT_MISC bits 2..3) selects it:
0 makes every input centroid, 1 none, 2 centroid for each input whose bit in
the sample pattern (SQ_INTERPOLATOR_CNTL bits 16..31) is clear, and 3 is refused.
The effective centroid set is that selection intersected with `inputs`; a
recipe builds one variant with `centroid_inputs`, and the draw must find a
variant whose recorded `centroid_inputs` equals it.

### Build recipes

`scripts/build-native-shaders.py` accepts a schema 2 recipe with a `containers`
list (`stage`, `hash`, `container`) in place of the register snapshot and
produces DXIL only. It runs the adapter once per container. The textures of
all stages in a recipe share one descriptor table: each referenced slot gets
the rank of its slot among the sorted union as its descriptor index (texture
and sampler), recorded as `texture_bindings` in generation.json; a slot used
with two dimensions in any stage is refused. A `1d` slot indexes the same 2D
descriptor heap as a `2d` slot. `centroid_inputs` (default none)
selects the interpolation variant and must name declared inputs.

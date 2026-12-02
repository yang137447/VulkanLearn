# Dye LOD preview (zhexing-dye)

Purpose: iterate on the 谪星 LOD2 base/dye atlas + 16x16 palette without the G66
client. This is a **data/algorithm preview**, not a production candidate and not a
DP/perf measurement.

## Inputs

The DP repository bake writes a preview payload:

```powershell
C:\Python27\python.exe <dpOptimize>\scripts\zhexing_lod_dye_bake.py `
  --dp 5 --color c001 `
  --out <dpOptimize>\report-workspace\runs\buyanzhihua-5004-test-20261124\dp5_dye_stage `
  --res-subdir character\players2025test\fashigh_f_5004\b_f_5004a_dp5_dye `
  --preview-export <dpOptimize>\report-workspace\runs\buyanzhihua-5004-test-20261124\vl_preview
```

`vl_preview/` contains `body.bin`, `body.json`, and the three TGA atlases.

## Build assets

```powershell
& "C:\Program Files\Python314\python.exe" tool/dye/build_preview_assets.py `
  --preview-dir <dpOptimize>\report-workspace\runs\buyanzhihua-5004-test-20261124\vl_preview `
  --color c001
```

This writes into the sibling resources worktree:

- `Maps/SC_dye_lod/Source/Meshes/body_dp5.glb`
- `Maps/SC_dye_lod/Source/Textures/*.png`
- `Maps/SC_dye_lod/{Textures,Materials,Meshes}/*.json`
- `Maps/SC_dye_lod/SC_dye_lod.json`

The generator saves PNGs in the DP bake's top-down row order. VulkanLearn's
file-backed material path applies its own V flip, which is what makes the authored
atlas rows land on the baked UVs; do not pre-flip the PNGs (an A/B capture showed
the pre-flipped variant sampled the wrong tiles).

## Capture

```powershell
.\tool\dye\capture_dye.ps1 -Color c001
```

Output: `<resourcePath>/Generated/Screenshots/dye-<color>.bmp`, logs under
`<resourcePath>/Generated/Dye/`.

One-shot build + capture:

```powershell
.\tool\dye\run_preview.ps1 -PreviewDir <dpOptimize>\...\vl_preview -Color c001
.\tool\dye\run_preview.ps1 -PreviewDir <dpOptimize>\...\vl_preview_c002 -Color c002
```

Verified 2026-11-24: c001 renders lavender/white, c002 renders gold/white from the
same mesh and atlas, confirming palette row + group-id plumbing.

## Current scope

- Body only (4 primitives: skin / opaque / alphatest / blend), no hair.
- `M_dye_preview*.json` + `M_dye_preview.surface.glsl` mirror the G66
  `pbr_character_simple_dyetex` palette/mask math.
- Lighting is neutral HDRI + one directional key; colors are for A/B within this
  scene, not a G66 absolute match.
- G66 remains the final gate for DP count, LOD switching and low-end GPU behavior.

## Normal-only crystal comparison

Pass the neutral `*_static_crystal_normal.tga` from the DP bake's
`--crystal-vertex-dye --source-alpha-ref --static-crystal-pbr` sample. Its UV0
tile layout must match the existing preview base atlas.

```powershell
py -3 tool/dye/crystal_normal_probe.py --normal-atlas <atlas.tga> --color c040
foreach ($view in 'front','oblique') {
    foreach ($mode in 'original','strong','faceted','contrast') {
        .\tool\dye\capture_dye.ps1 -Scene "Generated/Dye/CrystalNormals/$mode/SC_crystal_$view.json" -Name "crystal-normal-$mode-$view"
    }
}
```

Each view uses the same dye, roughness and lighting for all variants. Only the
normal atlas changes: original RG, XY strength ×2.5, XY strength ×2.5 with
hard triangular facets, or smaller facets with more strongly tilted normals
snapped to eight directions. No optical, refraction or caustic pass is used.
Generated assets stay under `resourcePath/Generated/`.
`SC_crystal_high_reference.json` provides a raised oblique view for qualitative
comparison with the archived G66 High shot; the lighting and pose do not match.

To compare the authored crystal detail instead of procedural facets:

```powershell
py -3 -B tool/dye/crystal_detail_bake.py --normal-atlas <atlas.tga> --source-res K:/future/res --source-mtg <b_f_5004a_high.mtg>
```

This generates `detail_base`, `detail_baked`, `detail_roughness`, `detail_metallic`,
`detail_gloss`, `detail_gloss_stronger`, and `detail_gloss_plates` scenes
under the same probe folder.
All fixtures relocate group 14 into the unused final atlas tile,
duplicating its albedo so the other materials sharing the original tile remain
unchanged. The bake uses the current 5004 shared UV layout; a different LOD
layout needs reprojection. `detail_baked` adds only the authored masked detail
normal at its full authored strength using angle-correct blending before
filtering to 512 px. `detail_roughness` keeps those normals and adds an
experimental roughness-only atlas, mapping the detail perturbation to
roughness 0.17–0.42. `detail_metallic` keeps that roughness and varies only
the target tile's metallic value from 0 to approximately 0.65.
`detail_gloss` holds that metallic value and lowers roughness to 0.08–0.24.
`detail_gloss_stronger` reuses the exact same PBR atlas and increases the
authored detail-normal strength by 1.75× without scaling the base normal.
`detail_gloss_plates` applies that stronger normal and glossy PBR only inside
the UV mask rasterized from the two front plate components. The rest keeps
the authored detail and original preview PBR defaults.
`detail_fixed_contrast` keeps the plates' glossy PBR and adds a fixed neutral
contrast field to their base color, derived from the baked normal and stored
before runtime dye. `detail_fixed_only` uses that same base color but restores
authored detail normals and the original preview PBR defaults. No fixture
changes palette colors, material buckets, or optical effects.

# Realtime Surfel GI Probe

> 状态：**当前契约**。范围仅为显式开启的静态、单段漫反射探针。

工程方案与验证进度另见 [Surfel GI 实施方案与进度](../plan/rendering/surfel-gi-implementation-plan.md)。

## Authoring and lifetime

`surfelGi: true` on a scene opts into the realtime probe. The World candidate
captures the frozen scene and mesh inputs already owned by the offline adapter.
It accepts untextured Lambert meshes, explicitly authored `M_surfelEmitter`
meshes, a camera, at most one directional light and no active environment.
Gameplay, spawn recipes and unsupported scene objects produce no GI cache;
an unavailable bake by itself does not reject World loading.
Geometry, reflectance, emitter radiance and directional visibility are
bake-time inputs; geometry and material changes require a new World bake.
Moving/skinned geometry, point/spot lights, multiple bounces and non-deferred
receivers are outside this probe's scope.

An opted-in scene can supply a `surfelGiProxy` array instead of using the
visible mesh draws as GI transport input. The frozen scene JSON is the only
source of this geometry; proxy triangles are not World objects, never enter
the base or shadow draw lists, and do not replace the original visible
materials. The array contains 1–16 groups with `role` and `triangles`.
Each triangle contains three numeric XYZ vertices in world centimetres;
winding determines the one-sided surfel normal. Non-occluder groups also
supply linear RGB `reflectance` in [0, 1].

- `receiver`: generates lookup samples, reflects directional light and occludes.
- `source`: reflects directional light and occludes, but does not enter lookup.
- `occluder`: goes in the BVH and resolve visibility lists without generating samples.
- `reservedReceiver`: starts as a source and is eligible for experimental
  camera-driven receiver activation on a zoned, full-only probe.

There must be at least one receiver group and at most 96 triangles across all
groups. The scene validator checks the outer array type; the worker rejects an
invalid group, degenerate geometry or exhausted budget without stopping normal
rendering. Proxy mode still requires an authoring scene, no active environment
and at most one directional light. Proxy reflectance is a diffuse approximation;
this path does not sample the visible textures, add emissive materials or relax
the receiver's normal/plane tests.

The CPU worker prepares the full set of source surfels, directional visibility
and the world occluder BVH once. It splits the lookup grid in two on the axis
with the most cells by default and bakes the block on the initial camera's side first.
An optional `surfelGiZones` object divides the same grid into left, center,
right, and upper receiver zones. `leftEndZCm`, `rightBeginZCm`, and
`upperBeginYCm` are snapped to the nearest interior cell boundaries; the
two Z planes must leave a nonempty center. Before starting each unbaked
zoned block, the worker selects the nearest remaining block to the
latest available same-World camera position (or the initial pose).
Render-frame camera publication uses a try-lock and never waits for
the worker. Baking or ready blocks are not restarted or reordered.
Each block traces only the receiver rows it needs, including a 38 cm
interpolation halo. The full scene remains eligible as a source or occluder,
including across the split and outside the camera view.

For zoned probes only, `VULKANLEARN_SURFEL_PROGRESSIVE=1` enables view-gated
coarse-first baking. At each batch boundary, a block is eligible for a coarse
result only if its grid bounds intersect the latest camera frustum and it
has the best camera score among intersecting blocks. The score is the sum of
squared distances to the camera and a point 300 cm ahead; it does not measure
screen area or test occlusion. If no coarse job is eligible, the worker runs
a full job. A block already baked at full quality does not get a coarse
version retroactively. All four blocks still get full results. The worker can
switch tasks after up to 16 receiver entries, retaining their cursors and
memoizing transport for later batches, halos, and refinement. Shared scene
preparation and final block packing are not time-sliced.

The coarse version uses even-indexed receiver surfels from the shared sample
list; the full source and occluder sets, interpolation radius, and visibility
tests apply. Coarse density can miss local coverage. Refinement restores all
receivers and the same full payload as a regular bake. `VULKANLEARN_SURFEL_PROGRESSIVE=all`
retains the all-block coarse wave followed by the full wave for comparison.
Non-zoned probes and the default configuration retain full-only baking.

Each block packs the unit-white directional response, independent emissive
irradiance, surfel position/normal/area and local triangle occluders into a
256-wide RGBA32F World texture. The GPU rescales only the directional response
by current light RGB and lux. A missing, disabled, or mismatched direction
does not suppress static emissive transport.

The committed World starts a single CPU worker job; it does not wait for GI.
The worker checks a monotonically increasing bake revision while preparing
geometry, tracing and packing. The render thread polls for a matching World
generation and revision without waiting on the worker. Finished blocks can
queue independently; a second result does not overwrite an unconsumed first.
The render thread records at most
64 KiB per normal frame, with one staging slot reused only after its last
submitted epoch completes. It publishes the texture only after the final copy
and shader-read transition have completed. A discarded command buffer does not
advance the copy cursor. A superseded upload is retained until its last
submitted epoch completes and never enters the World descriptor snapshot.
Installed textures use the existing per-image World binding refresh and
resource retirement path.
Up to eight results can queue (four coarse, four full). When the staging
slot next becomes free, view-gated mode drops queued coarse results that
no longer match the current focus, and prioritizes the focused coarse or
full result before background full results. The all-block mode chooses
coarse before full, using the current-view score within each quality.
An in-flight upload is not interrupted. The prior version remains bound
until the complete new texture passes the same publication gate. Replacements
are direct; there is no temporal blend or GPU-time-based throttling.
All qualities share the 64 KiB/frame ceiling.

For zoned, full-only probes, `VULKANLEARN_SURFEL_UPLOAD_SCHEDULER=priority`
prioritizes the current focus when starting an upload; `yield` adds
reconsideration on completed-slice boundaries. When the focus has a ready
result, `yield` can suspend the current image and select the focused one.
At most two partial textures are retained; if the slot is already occupied,
only the two started uploads can swap, and a third is not admitted until
one completes. Both use the same staging buffer and byte ceiling.
Paused images remain transfer destinations and resume at the saved row.
Neither incomplete image is bound, and a World switch discards both after
the staging fence. The default scheduler is unchanged (bake order, no yield);
these modes do not modify CPU baking and do not combine with coarse-first.

Each block can contribute independently once its copy completes; missing
blocks add no GI. An unsplit grid with one cell on every axis has one block.
This is progressive publication of a static probe, not streaming residency,
eviction, or camera-driven surfel generation.

On a zoned proxy with reserved receivers, ordered full-quality uploads and
no diagnostic transport override, the worker can activate up to eight
reserved samples per batch and 128 per World. The checks use the latest
same-World view, a 300 cm distance limit, facing, and the frustum; they do
not sample the GBuffer or test camera occlusion. A reserved sample must
belong to exactly one lookup block including its halo. Compatible
receivers within 10 cm suppress duplicates. Reserved samples already
participate in the frozen source and occluder sets, so activation leaves
existing transport rows valid. The worker bakes missing receiver rows,
repacks only the affected block, and waits in the background for that
replacement's publication before starting the next batch. Uploads share the
64 KiB/frame ceiling, and the old block remains live until replacement.
There is no eviction, runtime sample generation, or automatic activation
for existing scenes that do not author this role.

`VULKANLEARN_SURFEL_INCREMENTAL_FEEDBACK=1` adds a depth confirmation step
for this experiment. Every eighth eligible render frame, a free readback
slot can copy up to 32 projected reserve probes (128 bytes) from resolved
`D32_SFLOAT` scene depth. The render thread consumes only submitted,
completed copies and hands the worker one result tagged with World
generation and bake revision. A probe confirms when the reconstructed
depth surface is within 6 cm of the reserved point. An occupied slot or
contended mailbox does not make the render thread wait. This path does not
consume `debugview 126` tile output or create receivers at unreserved positions.

`VULKANLEARN_SURFEL_INCREMENTAL_FEEDBACK=tiles` selects a separate compute
path that shares the empty-cell predicate with mode 126. It samples up to
512 tiles across the projected bounds of up to 128 reserve targets, tests up to four depth and
material probes per tile, and writes at most one world position per tile.
One 16496-byte mapped buffer holds the dispatch inputs and position/normal results. The
worker receives reserve indices matched within 32 cm of completed GPU
positions through the same World/revision gate. This still activates
reserved receivers rather than allocating new samples at arbitrary pixels.

`VULKANLEARN_SURFEL_INCREMENTAL_FEEDBACK=auto` uses the same bounded
compute dispatch across the viewport, without requiring reserved receivers.
It rotates probe positions across feedback dispatches. For each probe it
checks up to 16 local candidates with approximate normal and plane tests,
then ranks gaps beyond 25 cm with a bias toward nearby pixels in the lower
center of the viewport. This is an admission estimate, not the lighting
visibility test.
On an opted-in zoned static proxy with ordered full-quality uploads, the
worker creates receiver-only surfels from the completed GBuffer positions
and normals. The tile shader reconstructs the geometric normal from
neighboring depth only when emitting a candidate. It orients the normal
toward the material normal and falls back to that material normal if
reconstruction fails. Generated points do not enter the frozen source
index or occluder BVH. Admission tests the existing grid and rejects points
outside it or within one lookup radius of a neighboring block. Within the
local grid neighborhood it rejects compatible points within 25 cm, then
bakes up to eight new receivers per replacement, with at most 128 resident
generated receivers per World and subject to the overall sample limit.
When full, automatic generation can reuse a generated slot outside the
expanded camera frustum for at least one second and farther than 250 cm.
Static and reserved receivers are not recycled. For a cross-block reuse,
the old block's removal must publish before the freed slot can be reused.
`VULKANLEARN_SURFEL_TEST_NO_RECYCLING=1` disables recycling for validation. This path
changes receiver coverage, not the fidelity of the authored transport geometry.
The `auto` zoned proxy path accepts blueprint instances without adding
their meshes to frozen transport; a scene environment can contribute normal
IBL but is not baked into the proxy. The tile feedback pass rejects
DefaultLit skinned pixels using `gbufferVelocity.w`. This does not track
arbitrary movable rigid objects.

`VULKANLEARN_SURFEL_TEST_SECOND_BOUNCE=1` is a validation-only control for
zoned proxy scenes with coarse-first disabled. It evaluates the original
first-bounce transport for all samples, including source-only surfaces,
then transfers that frozen irradiance once through each intermediate
surface's diffuse reflectance divided by π. It adds the result to the
first bounce before packing, with the same grid, visibility, and texture
layout; no feedback, new source geometry, or extra contribution in the
default path. This full-scene diagnostic work precedes block packing and
does not represent the cost or update schedule of a production second bounce.

`VULKANLEARN_SURFEL_TEST_TRANSPORT=links` or `sun` is an alternative
validation control for the same zoned, full-only proxy path. `links`
bypasses surfel-to-surfel occlusion during the single-bounce bake, retaining
source shadowing; it can change which links fit the neighbor cap. `sun`
only bypasses directional source shadowing and retains directional facing
and surfel-to-surfel occlusion. Both keep proxy geometry and the GPU's
pixel-to-surfel visibility unchanged. These intentionally nonphysical
controls override the two-bounce payload and are not production settings.

`VULKANLEARN_SURFEL_TEST_EDGE_BOUNDED=1` refines only the receiver sample
patches of a zoned proxy. It starts with the same area-based 25 cm
subdivision and bisects any child along its longest edge until every
leaf edge is at most 54 cm. Each leaf centroid represents its own area.
Source-only positions, the occluder BVH, lookup radius, and acceptance
thresholds do not change; receiver patches also participate in transport,
so their refinement can change the lighting. The usual sample and
per-cell candidate limits still apply. This is not a guarantee of
coverage on surfaces that do not match the proxy.

`M_surfelEmitter` is a one-sided opaque material. Its `u_surfelEmission`
is linear RGB radiance (0–10000 cd/m² per channel), shared by visible
surface emission and the surfel bake. A mesh using the material illuminates
other surfaces only in an opted-in scene. The source is added once, through
the same surfel area, facing and visibility weights; receivers' resulting
reflected light is not fed back. General emissive materials, emissive maps,
decals and particles do not become surfel emitters automatically. The
existing offline path tracer does not accept this material.

## Resolve

`deferredLighting` consumes `surfelGiBasis`, `surfelGiBasisUpper`,
`surfelGiBasisThird`, and `surfelGiBasisFourth` at set 3 bindings 17–20.
The last two slots are only used by zoned probes. Each absent block aliases the already-sampled `gbufferC`;
the format signature rejects the fallback. The first available block provides
the common grid layout. Each query cell has a single owner, so the shader
never adds both blocks' halo contributions. No extra GBuffer channel is used.

`debugview 92` shows published cells with candidates in green and cells owned
by the not-yet-published block in orange. Black denotes no known coverage
(including before any block is published); the colors indicate cache state,
not necessarily nonzero indirect light. This view bypasses exposure and tone
mapping.
`debugview 114` also displays receiver ownership: ready left/center/right/upper
zones are blue/green/violet/cyan, pending zones still orange.
`debugview 115` encodes exact per-pixel reception: blue for an eligible
surface, red for a positive resolved receiver weight above `1e-4`, and
green for any incident irradiance channel above `1e-6`. Geometry without a
valid receiver appears blue even if a nearby lookup cell has candidates.
It bypasses tone mapping and does not bake or change production lighting.
`debugview 116` separates rejection by the furthest stage reached by any
candidate (cell/candidates, distance, normal, plane, segment, weight, or
accepted). Missing and pending cells share the no-candidate color; use it
after all blocks publish. The view does not skip any receiver visibility.
`debugview 117` uses the same rejection palette, but supplies a
depth-reconstructed geometric normal to the exact lookup. On each axis
it chooses the one-sided pair with the smaller two-tap depth slope error;
invalid pairs, excessive slope error, or a degenerate cross product fall
back to the material normal. The reconstructed normal is oriented to the
same hemisphere as the material normal. `debugview 118` audits fallback
in red, successful reconstruction in green, and successful reconstruction
whose dot product with the material normal is below `0.98` in cyan.
Neither mode changes the sample plane, shadow test, or production path.
`debugview 119` applies the same reconstructed normal and fallback to the
exact GI lighting query, then displays isolated diffuse GI like mode 91.
`debugview 120` uses that exact query in full deferred composition like
mode 96 for profiling. Both wait until the published cell has at least one
receiver candidate before rebuilding the normal. `debugview 122` is the
profiling control that reconstructs before looking up the cell. In
`debugview 121`, red is unequal irradiance between those two query paths,
green is positive reference irradiance above `1e-6`, and blue is a skipped
reconstruction on an otherwise eligible pixel. The lookup normal does not
replace the material's shading normal, and these modes do not change normal
rendering.

`debugview 123` is a read-only fragment shader experiment on the resolved
GBuffer. The top-left fragment of each 16×16 tile checks up to 16 fixed
probes and encodes the first uncovered probe, the first uncovered probe on
an incompatible plane or normal, and the count of eligible probes. Receiver
coverage uses the exact query with the pre-decal material normal; only
plane grouping uses a reconstructed geometric normal when available.
`debugview 124` runs the receiver check per pixel and flags eligible pixels
next to sky or a cardinal-neighbor view-depth jump greater than 10 cm.
`debugview 125` writes a blank target as the profiling baseline.
`debugview 126` probes four pixels per tile and nominates only outside the
known grid or in published cells with zero candidates. It skips pending
cells, uses material normals for grouping (dot threshold 0.9, plane
tolerance 4 cm), and does not scan candidates, reconstruct normals, or
trace visibility. A non-empty cell is treated as covered even if an
exact lookup would reject every candidate. All four modes bypass tone
mapping and leave pool allocation and production lighting alone.

`debugview 127` draws published receiver surfels as surface-aligned
markers against the resolved geometry. Static receivers are cyan and
activated reserve or generated receivers are orange. Display radii derive from sample
area and are clamped to 1.5–8 cm; they do not represent the 38 cm lookup
radius. The view shows visible deferred surfaces, not pending points,
source-only surfels or the complete offscreen pool.

Generated receivers fade near the edge of their lookup support, after
normalized interpolation. Static and activated reserve receivers retain
their previous weighting; their share of the accepted weight restores
full strength where they dominate.

`debugview 96`–`98` are deferred GI profiling views with the same direct
lighting and composition. Mode 96 uses the full lookup, 97 bypasses only
the per-pixel receiver-to-surfel segment tests, and 98 reads the cell
without scanning its candidates. Mode 98 emits a tiny candidate-count
signal so the cell read is observable to the shader compiler. None of
these modes rebakes or changes CPU visibility. Use mode 0 for normal
rendering; modes 97 and 98 are not valid lighting substitutes.

The optional `VULKANLEARN_SURFEL_TEST_DEPTH_MOMENTS=1` experiment adds one
4×4 hemisphere to each packed receiver surfel. The background CPU worker
traces four fixed rays in each azimuth/elevation bin, up to twice the
38 cm lookup radius, using the same scene BVH. It stores normalized first
and second depth moments (eight RGBA32F texels per packed receiver).
Ordinary modes still use the exact segment tests when the optional
moments are present. `debugview 99` profiles the approximate lookup and
`debugview 109` shows its GI-only result for comparison with 91. The
approximation fetches one angular bin and scales interpolation weights
with a variance bound; it falls back to exact segments without a payload.
This experiment does not suppress the CPU bake's transport or source
visibility tests, and it uses the same 64 KiB/frame upload budget.

The separate `VULKANLEARN_SURFEL_TEST_CLEARANCE=1` payload stores one extra
texel per receiver for four geometric clearance bounds. It does not bake
or upload the 4×4 moments and takes precedence if both experimental flags
are set. A signed sample offset distinguishes the two payload formats;
each diagnostic falls back to exact tests when its own format is absent.
The worker projects padded triangle bounds
into the surfel frame and tests overlap with the actual interpolation slab.
For each tangent-plane quadrant it records a lower bound on the squared
distance to any potential blocker. `debugview 110` profiles the hybrid
query; `debugview 111` shows its pure GI. The hybrid skips intersection
only when the segment is strictly shorter than the bound, not because
all four depth rays in a bin missed. Otherwise it runs the original
triangle loop. Missing data, or proxy coordinates outside the supported
±10000 cm precision domain, do not enable that shortcut. Scenes with
`surfelGi: true` can set `surfelGiVisibility: "hybrid"` to request this
payload and use it in normal rendering; omission or `"exact"` preserves
the exact path. A test payload can override the packed format, but if it
omits clearance, normal rendering falls back to exact. Debug modes 91
and 96 always provide the exact reference, even on an opted-in scene.

`debugview 112` compares exact and forced hybrid and `debugview 113`
compares exact and the scene's normal policy from the same pixel and cache.
Their raw RGB mask is red for unequal irradiance, green for nonzero
reference irradiance and blue if a potential-occluder loop was skipped
because a directional clearance bound covered the segment.

The lookup uses a 38 cm spatial grid. It rejects distant samples, mismatched
normals, and samples outside the receiver's tangent plane tolerance. It also
tests the receiver-to-surfel segment against local baked triangles, independently
of bake-time surfel-to-surfel visibility. Accepted neighbors are weighted by
sample area and distance. No valid samples means no added light.

The result contributes only to the `DefaultLit` indirect diffuse term in
scene-linear HDR. Direct light, sky IBL, specular IBL, and SSR retain their
existing paths. The prototype is bounded to 4096 surfels, 96 source triangles,
8192 lookup cells and 128 candidate surfels per cell; an overflow leaves the
affected probe or block unavailable rather than silently truncating coverage.

## Verification

- `vl_offline_adapter_tests --gtest_filter=SurfelGiProbe.*` checks CPU
  transport, and exact agreement of both split grids' candidate payload and
  occluder lists with the unsplit reference for both probe scenes.
- `vl_renderer_backend_tests --gtest_filter=SurfelGiGraph.*` checks fallback
  compilation.
- `vl_renderer_backend_tests --gtest_filter=SurfelGiUpload.*` checks the
  byte budget, discarded-recording retry, and final-fence gate.
- `pwsh -File tool/validation/surfel/validate-surfel-gi-async.ps1` injects
  a two-second startup delay and a separate three-second second-block delay,
  checks camera/render progress, pixels before/between/after publication,
  upload slices and completion epochs, and rejection of the old block when
  switching Worlds while the second block is pending. It requires the
  paired resources checkout and `build-surfel/bin/main_game.exe`.
- Load `Maps/SC_surfel_gi_probe/SC_surfel_gi_probe.json`; `debugview 91`
  isolates deferred Surfel GI, and `debugview 0` restores normal composition.
  The image test is white-floor bounce with the red wall out of view and
  no red transfer across the thin partition.
- `Maps/SC_surfel_emissive_probe/SC_surfel_emissive_probe.json` has no
  directional light and uses an 18 cm partition. The red emitter illuminates
  the floor through the doorway but not through the solid wall. In `debugview 91`
  the lamp's own surface emission is not included in the image.
- `Maps/SC_surfel_sponza/SC_surfel_sponza_gi.json` uses the same visible
  geometry, lights and camera as `SC_surfel_sponza.json`; only a local set
  of floor and column faces receives GI. The GI variant authors
  `surfelGiVisibility: "hybrid"`; the no-GI scene remains unchanged. Run
  `py -3 tool/validation/surfel/make-sponza-gi-proxy.py` after importing the
  pinned Sponza source. `pwsh -File tool/validation/surfel/profile-sponza-local-gi.ps1`
  profiles steady frames before uploads, with one block, and with both blocks.
- `pwsh -File tool/validation/surfel/profile-sponza-query.ps1` profiles the
  three diagnostic modes only after both blocks publish.
  `pwsh -File tool/validation/surfel/capture-sponza-occlusion.ps1`
  captures the same pure GI view with and without one invisible proxy
  occluder. Visible draws, source groups and receiver groups remain identical.
- `pwsh -File tool/validation/surfel/compare-surfel-depth-moments.ps1`
  captures exact and experimental GI from the same uploaded cache for the
  thin-wall, doorway, and Sponza fixtures. `profile-sponza-query.ps1
  -CompareDepthMoments` compares steady timings with the same depth payload.
  `-CompareHybrid` on either script selects the conservative hybrid;
  the capture script additionally requires byte-identical BMPs in that mode.
  Add `-CameraSweep` to the hybrid capture to check multiple settled
  wall, doorway, pillar, and block-seam poses per scene.
- `py -3 tool/validation/surfel/validate-surfel-camera-path.py` drives
  consecutive camera poses and checks the same-frame red, green and blue
  masks on the thin-wall, doorway and Sponza paths. It verifies consecutive
  render identities rather than comparing two independently timed fly-throughs.
  `profile-sponza-query.ps1 -CompareScenePolicy` compares the authored
  exact and hybrid policies in normal rendering with the same payload.
- `py -3 tool/validation/surfel/make-sponza-gi-proxy.py --zones` writes
  the separate `SC_surfel_sponza_gi_zones.json` version using the original
  mesh and authored GI proxy regions. `validate-sponza-zones.py` checks
  reprioritized and bounded uploads, the continuous ground-to-gallery
  camera route, region coverage, and cancellation on a World switch.
- `py -3 tool/validation/surfel/validate-sponza-progressive.py` checks
  batch resumption, focus-based admission while turning and looking away,
  coarse/full upload fences, and World-switch cancellation. It compares
  full-only, all-block coarse, and view-gated publication and render-frame
  intervals in a scripted move upstairs. The timing runs inject no delays.
  `--only upload-ab` compares full-only upload order, start priority, and
  completed-slice yield on the same route, including the exact resumed row
  and budget. `--only upload-check` runs the resume case with Vulkan
  validation; `--only upload-switch` checks disposal of both partial images
  when leaving the World.
- `py -3 tool/validation/surfel/validate-sponza-bounce.py` compares the raw
  receiver mask and isolated GI at the same four Sponza camera poses for
  one and two bounces. It does not classify the cause of pixels that remain
  dark with valid receivers; that needs a separate blocker/source control.
- `py -3 tool/validation/surfel/validate-sponza-transport.py` categorizes
  exact receiver rejection at the left viewpoint, and compares separate
  bake-time link and directional source-shadow controls at the right
  viewpoint without changing the resolved receiver mask.
- `py -3 tool/validation/surfel/validate-sponza-sampling.py` compares
  area-only and edge-bounded receiver acceptance at the same four
  viewpoints, plus the CPU sample count and total packed bytes.
  `make-sponza-gi-proxy.py --zones-left-receivers` generates a separate
  four-block asset with 30 additional original curtain receiver triangles.
  `validate-sponza-sampling.py --left-proxy` keeps area sampling for both
  assets and compares them without changing the visible scene.
  `make-sponza-gi-proxy.py --zones-auto-receivers` instead ranks the
  front-facing triangles of the pinned curtain mesh by projected coverage
  at the left camera and writes a separate scene under `Generated/Validation`.
  `validate-sponza-sampling.py --auto-proxy` checks that scene against the
  same four-zone baseline. This is offline fixture generation, not runtime
  sampling from the camera.
- `py -3 tool/validation/surfel/validate-sponza-geometric-normal.py`
  compares material and geometric-normal rejection on the same resident
  curtain cache. It also checks that fallback pixels retain their
  original classification and that geometry-independent stages are invariant.
- `py -3 tool/validation/surfel/validate-surfel-geometric-light.py`
  compares modes 91 and 119 on the same resident cache at settled thin-wall,
  door-jamb and curtain poses. It checks illuminated and blocked reference
  patches, records display-space pixel differences, and measures steady
  deferred pass timings for modes 122 and 120 at the curtain viewpoint.
  The motion checks replay the door and curtain paths in modes 91, 119,
  and 121; each capture sequence contains consecutive render frames.
  The same-frame audit compares reconstruction before and after the cell
  gate without using independently timed screenshots as the oracle.
- `py -3 tool/validation/surfel/validate-surfel-tile-gbuffer.py` compares
  decoded exact and fast tile markers against the per-pixel reference
  and measures fast-mode GPU elapsed time against the blank mode on
  the door and Sponza fixtures.
  Pixel statistics exclude the top 80 rows containing the HUD. Counts of
  missing pixels in tiles without a proposal do not measure recovery by a
  nominated receiver, or misses within a tile that emitted a proposal.
- `make-sponza-gi-proxy.py --zones-incremental-receivers` writes generated
  Sponza activation and frozen control scenes. `validate-surfel-incremental.py`
  checks batch budgets, bounded uploads, visible GI gain, and revisiting the
  same view without inserting additional receivers. `--feedback` also
  requires completed depth confirmation before activation. `--switch-only`
  pauses a replacement after its first submitted slice and checks that it
  is discarded when switching Worlds. `--tiles` requires compute feedback
  and can also be combined with `--switch-only`. `--expanded` verifies a
  curtain-to-gallery route and saves mode 127 captures. `--generated`
  compares the same Sponza scene with and without automatic generation;
  that fixture contains no reserved receivers.

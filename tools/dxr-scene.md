# Selective DXR over the host frame

Use the ASI and DX12 helper from the same package. The game supplies colour, depth, camera transforms, material buffers and optional effect guides. It remains responsible for the original picture, UI and post-processing. The adapter sends geometry, textures, transforms and lights to the helper. Full-scene Hybrid and Path Tracing views are retired on this branch.

## Connecting another host

The reusable entry point is `RenderScene::DX12::Renderer` in `source/helper/renderer_dx12.hpp`. The host owns the device, queues, frame fences, presentation and resource lifetimes. Supply a `RenderScene::Packet` to `Update` and the matching `ScreenInputs` and `Targets` to `Render`. Translate engine material classes, units and raster offsets in the adapter. GTA IV uses `raytracing_scene_protocol.hpp` for that translation and shared memory for transport. A host with direct DX12 access can submit packets in process.

Keep the packet alive through rendering and completion feedback. When rotating packet storage, call `Update` before querying `Frame` or `Ready` for the next frame. An unpublished packet on a valid host is a transient success. `Frame` returns null, `Ready` is false and `Render` records nothing. A rejected device or queue also detaches the previous packet but returns false. Check recovery by submitting a published frame, an unpublished one and then another published frame. The first frame back must ignore temporal history.

Set `Targets::glassHistoryAvailable` only if the glass target preserves the result of the immediately preceding scene frame. Leave it false for a cleared target or a ring of independent textures. This skips allocation and writes of the optional R32 distance texture. If that allocation fails on a healthy device, glass reflections still trace every frame. Reuse starts only after a frame has stored both colour and distance. Distant panes can reuse colour when both the pane and its virtual image still project into the same glass texel after jitter. Check a slow sideways pan across window frames beyond 42 m at even and odd render sizes.

Drain submitted work before releasing resources. Call `ReleaseRayTracingPasses` to keep the scene, or `ReleaseRayTracing` before unmapping its packet. Both preserve upscaling and frame generation contexts. Use `Release` for full teardown before changing devices.

For upscaling alone, `renderer_upscaler.hpp` accepts `UpscaleInputs` without a scene packet. A host with its own NGX project ID can pass it as the final argument to `Upscaler::Init`. Supply HDR colour, standard depth, motion, output, render and display sizes, jitter, camera parameters and frame time. Set the motion scale to the render dimensions for previous-minus-current UV vectors without jitter. Frame generation also needs the camera basis and matching presentation resources. Use the same frame ID for preparation and generation. Keep the HUD-less image separate when available. The IPC helper and the standalone interface use the same DLSS runtime and FSR upscale, prepare and generate descriptors. Each host owns its SDK contexts, queue handoffs and swap chain.

Select SDR or scRGB HDR in `CreateFrameGen`. Eight-bit output requires SDR. Recreate the generation context when switching transfer functions. The per-frame `maxLuminance` is the display peak in nits for HDR only. Missing or invalid HDR peaks fall back to 1000 nits.

Pass the elapsed time between rendered frames in milliseconds. Nonpositive or nonfinite values and gaps of at least 250 ms restart temporal history with a nominal 60 Hz interval. Keep the explicit reset for cuts during shorter intervals.

Standalone `Upscale` starts fresh on the first frame of a context and after any rejected input or failed SDK recording. Call `InvalidateUpscaleHistory()` if the host discards a recorded list or skips upscaling for a frame. Check recovery by submitting two valid frames at different render sizes, an oversized frame, then a valid one. Only the second frame should reuse history.

The first successful generation seeds history. A repeated or skipped frame ID, missed generation, failed dispatch or camera cut also requires a fresh seed. A standalone host can start at ID zero. Check `FrameInterpolated()` after `GenerateFrame` succeeds to decide whether to show the extra frame. Submit the reset dispatch even when showing only the real frame. Call `InvalidateFrameGenHistory()` when discarding a recorded list. The IPC helper returns the effective reset with the Evaluate response so the game can make the same presentation decision.

Keep each active render rectangle within the maximum specified for its context. The standalone interface rejects empty or oversized inputs before recording SDK work. Both display dimensions may be zero to use the configured size. FSR also accepts a smaller output rectangle. DLSS writes the full configured output. Recreate the affected contexts when increasing the allocation.

For a split FidelityFX runtime, place the effect DLLs beside the loader. The embedded renderer opens these providers by absolute path and holds them through SDK shutdown. The dedicated helper owns its own process search path for delayed loading. Check startup with only the upscaler, only interpolation alongside DLSS, and both providers. In each case verify the menu choices and the provider logs, then restart the renderer with a different directory and confirm the original modules have been released.

## How a surface is selected

1. The helper classifies 8×8 tiles. It rejects reflection-only pixels with negligible specular weight or insufficient gloss before reconstructing position. Wet candidates still need a normal test. Lighting owners remain eligible on matte surfaces. It considers specular or wet pixels within 45 m where the host SSR mask leaves a gap. Surface lighting uses one rotating pixel per 2×2 block within 100 m. Budget pressure narrows that range to 60 m. Water with its own guide uses a separate pass.
2. For a candidate requiring independent confirmation, the helper casts a camera ray through a narrow interval around the host depth. The half-width is 0.3% of eye distance clamped to 2.5–15 cm. The query checks alpha coverage and rejects disagreeing normals. Both effects share one result. For lighting alone a flat, opaque building can also confirm nearby pixels in the same 4×4 patch. They must agree on material and normal, lie within 25 cm of the sample and stay within 1.2 cm of its plane. This is approximate at coplanar seams. Without the host material ID texture the helper traces each candidate independently, skips whole-sample GI reuse and keeps only the conservative SSR coverage test. A missing motion texture also prevents whole-sample reuse. Reflection candidates always need their own confirmation.
3. The base G-buffer uses four bytes per allocated pixel. It holds a normal from the scene, host roughness and two eligibility bits. Surface lighting can also retain [material and visibility data](#surface-materials) at one sample per 2×2 block. The host supplies fine normal detail and depth. The scene must still include off-screen objects to provide shadow casters and reflection hits.
4. Sharp reflections use eight full-resolution depth steps and up to three refinements. With host SSR coverage the search reaches 2 m for receivers within 20 m. Without a mask it reaches 3–6 m within 35 m. Ambient occlusion and diffuse GI share a short screen segment within 18 m. Diffuse and reflected colour skip screen traversal on cuts and when motion vectors are unavailable. For a confirmed contact the camera projection of the depth texel and its motion vector must lead to visible positions less than one pixel apart in the previous frame. Pan past a coloured wall, then track a moving vehicle. A static wall can keep contributing during a pan while an independently moving source should fall back to tracing. A screen hit skips diffuse traversal and stays out of the GI history. Its temporary record retains the facing cosine for contact shading, so the final pass can reuse the normal test. Near sun shadows try the same depth crossing within 1.25 m for receivers closer than 18 m. Invalid crossings, disocclusions and screen edges leave the regular environment and DXR paths available. These searches run in the helper.
5. The helper resolves lighting differences using depth and normals and exports reflection colour and confidence. FusionFix's SSR shader composites reflections with the game frame. Strong SSR hits retain priority. DXR fades between 35 and 45 m. The existing glass, water, fog and mirror passes have their own coverage rules.

The visibility check adds work even on pixels that later reuse history. Scene collection, acceleration structure updates, screen classification and composition also have a cost. Compare GPU time on the same route before drawing conclusions about performance.

## Windows on opaque facades

Some apartment blocks share a single deferred material between wall and glass. On `aprts_03_mh4_lmap` the gloss byte is 113 on both, below the default 0.5 cutoff. Specular intensity distinguishes the window samples (100 and 128) from stone (0).

The GTA IV adapter supplies `WindowFinish` to SSR and DXR. On untagged surfaces with |normal Z| below 0.15 and gloss at least 0.35, specular red from 0.25 to 0.425 raises the reflection gloss smoothly up to 0.88. The original lighting G-buffer stays intact. The helper accepts this optional profile through `ScreenInputs`. Zero leaves gloss unchanged. Other polished vertical surfaces with the same inputs can also qualify.

Deferred lighting uses the same profile at c196. It applies a common RGB gain after blending the sky, SSR and DXR and before adding direct sun. Peaks up to one keep their original colour. Higher peaks use a divisor of 1 + mask × (peak − 1) / 8. This preserves hue and avoids a brightness jump on sky misses. Both reflection options off, zero intensity or missing G-buffer inputs disable the profile.

Check a low window facing another building at street level with SSR alone, DXR alone and both. In source view, compare the pane with the stone border while moving sideways. Check a steep upward view separately, where a ray may genuinely miss and keep the sky. Repeat with wet pavement and car paint in view.

## Camera rays at grazing angles

The GTA IV adapter adds half a render pixel to the current and previous DXR raster offsets on both axes. The helper samples at pixel centres and D3D9 placed the depth samples at integer coordinates. At a fixed render size the origin shifts cancel in the motion delta. During a resize, the FSR lighting mask removes the current raster offset before scaling and adds the previous offset afterwards. SDK jitter remains the original projection jitter.

The storefront pass, SSR, AO, indirect lighting and contact shadows use the same texture origin. The offset uses the full render dimensions even for a half-resolution pass. Check a vertical window frame while panning at full and half SSR resolution, then cross a dynamic resolution change. Water can read the current fog copy. Check that the reflection stays aligned with the water silhouette both before and after the fog pass.

From near (-954.4, 903.2, 13.7), look down the road towards the bridge with the camera pitched down about 15 degrees. Toggle RT sun shadows and compare the road and pavement in front of the cars. A narrow brightness step used to cross the road near row 384 at 1920×1080 with the horizon at row 221. Tilt the camera and check grazing angles with temporal jitter on and off. Also check a vertical wall at a shallow angle and the alignment of reflected window edges.

## Surface materials

**Graphics → Ray Tracing → Surface Materials** maps to `RayTracedReceiverMaterials` in `[REFLECTIONS]`. It defaults to 1. This option refines existing lighting effects. Each effect still has its own switch. Disabling the option restores the previous scalar shadow and AO correction. Changing it invalidates history. The helper also uses that fallback if the optional buffer allocation fails.

- A confirmed lighting sample retains its current TLAS instance, diffuse texture slot and emission flag. The plane shortcut shares a constant finish when the host supplies diffuse colour or the instance has no base texture. Emission, a sampled base colour and texture-dependent roughness or metallic factors require separate camera hits. Check a flat wall with a patterned roughness map through all four lighting phases. Repeat with the host diffuse input disconnected and a coloured base texture. Adjacent samples with different materials receive less weight during reconstruction. Instance IDs are valid only within the frame.
- The material word contains RGB565 base colour and quantized roughness, metallic and specular values. Imported PBR maps supply roughness and metallic factors. Host diffuse retains priority for decals and fine detail. With no host diffuse, a resident base texture or instance colour takes precedence over estimated HDR chromaticity. This approximation omits secondary texture layers and damage.
- On a solid emitter the finish bits instead hold compressed HDR emission. Shadowing reserves up to the existing colour in each channel. Matching the same instance and plane limits spill onto nearby walls. Separate transparent emitters keep their existing pass.
- Two alternating RGBA8 planes hold local shadow loss in RGB and ambient loss in alpha. The helper reuses depth, normal, motion and luminance checks from lighting history. Local shadows respond to changes in colour even on stationary surfaces. The host supplies a combined image, so separating the contributions of overlapping lights remains approximate.
- With DXR AO enabled, a rotating GTAO slice samples up to four nearby depths per fresh lighting owner. Its 32 cm reach fades between 12 and 18 m from the eye and at high budget pressure. The stronger of screen and ray occlusion applies to the estimated ambient component. If the ray already exceeds the faded maximum horizon loss, the four depth taps are skipped. With host AO enabled and both GI and mesh emission disabled, compare the diffuse ray count in deep contact shadows and open areas. Pixels already darker than the strongest possible ray correction need no additional ray. Light materials recover some of that energy through a multi-bounce fit. When the host has applied AO, the helper skips the horizon and bounce fit and corrects only residual ray occlusion. The `268435456` quality-disable bit also skips the new contact and bounce terms.

The four planes together cost `16 × ceil(width/2) × ceil(height/2)` bytes at allocation capacity, about 7.91 MiB at 1920×1080. The allocation remains resident across menu toggles. Reflection-only sessions do not allocate it. There is no new traversal or dispatch stage. Material fetches, depth samples, filtering and storage cost GPU time. Check the helper allocation log and compare classification, lighting and resolve timings at the same pressure and resolution.

For comparison, keep `RayTracedScreenEffects = 15` and toggle **Surface Materials** after startup has completed. Check a cool headlight and warm lamp overlapping across a post, wheel contact against light pavement, bright signs and thin poles. Drive past the same surfaces and check for coloured trails, halos and flicker. Repeat with only AO enabled, then only local shadows. Compare an odd internal resolution and a resolution change. The last row and column should clear and reproject like the interior.

Pan past a bright coloured surface close to a pale wall. Check a narrow red strip against the wall at nearly identical depth. The diffuse screen filter reduces the weight of neighbours with different chromaticity, retaining full weight for a dimmer patch of the same colour. Near black it falls back to depth filtering. Check the reflected image separately. Its prefilter keeps the original depth weights.

Check diffuse brightness at close range. A short screen hit, a moving source and a static traced hit share the same upper bound for diffuse transfer. Dim contacts retain the proximity boost. A single bright HDR source with RGB (16, 8, 2) should enter reflection filtering as (8, 4, 1). The direct and traced diffuse paths should keep the same hue across this limit. Repeat with host SSGI enabled to check that its share is removed after limiting the full bounce.

## Local lighting and shadows

The host supplies the direct lighting in the primary HDR image. DXR estimates how much of that light the geometry blocks, with an ambient floor to protect indirect illumination. It evaluates local lighting on reconstructed reflection and bounce hits. A reflection can also reuse visible scene colour. The host still owns its existing material and contact passes unless the adapter confirms a handoff.

Each primary lighting sample keeps two dominant lamps. With reservoirs enabled it can also test one candidate selected from the remaining lights. Window emitters, outdoor fills and short flashes have separate paths. The coarse XY masks cover 24 m cells. Spotlights and ordinary point fills reach zero just before 65.1% of their radius. The CPU and GPU use the same light types for this shorter bound. Wrapped point fills, windows and outdoor point fills retain their full radius. Spotlight masks include the horizontal offset of both apertures. Empty primary cells can skip camera confirmation when local shadows are the sole consumer. Reflections, indirect lighting and full-resolution flash correction remain eligible independently.

A spotlight with positive half-spacing can represent two apertures. For either dominant rank, the helper estimates their relative contributions at the surface and tests both shadow segments when the weaker contribution reaches 0.002. If both are occluded they remove at most the original lamp's share. Only the strongest visible endpoint can receive a separate pane transmission test. A reservoir sample chooses one aperture by its share and keeps its one-ray limit. The fog pass has its own pressure limit on split visibility.

At night, park near a post and move the beam across it. Compare the shadow on the pavement and the beam in fog with `RayTracingQualityDisable` at 0 and 16384. Check one working lamp, two working lamps, a street light, and a flashing light. With `RayTracingRayCounters` enabled, `DXR paired spots per frame` reports selected pairs, second aperture tests, partially blocked pairs and single tests. A cached triangle can answer a test without a traversal. For timings turn counters off and compare the same view at similar pressure. The second aperture can cost an extra traversal for each of the two dominant lights.

## Reflected lamps and driver mirrors

GTA IV map lights describe illumination volumes. The adapter keeps the source hint for light selection and shadow casters, then clears the visible aperture flag. Reflections use the emissive mesh or captured sprite. In a tunnel, follow a row of strip lights in a car roof. There should be no extra round emitter suspended below the strip. A fixture with no captured visual representation can still light the road.

With native TAA and only RT reflections enabled, compare the mirrors against the same view with FSR at native resolution. Check that the view inside the glass changes as the car moves and when only the camera turns. Pan beyond each screen edge and back. When no mirror or closed medium is visible, the native path can skip the HDR copy. Repeat during vehicle streaming and after a camera cut.

For first-person mirrors, drive past vertical posts at constant speed and then turn the camera with the car stopped. Check both door mirrors and the interior mirror. The adapter poses the glass and its target together. Full and motion packets aim the centre ray from the rendered eye, keeping the outline fixed. Native mirror passes use the final seat position when available in that frame.

Planar mirror insets fade distant surfaces into the directional sky from 60% of the reflected ray limit. Emission starts fading at 75%. Both reach the same background at the limit (at most 200 m in the game adapter). The fade remains active without volumetric fog. With fog enabled, the existing air density strengthens it without additional visibility rays. Interior blending limits the background to ambient light in enclosed spaces. The fade runs before glass tint and mirror history. Debug views and refracted paths bypass it.

Check a long straight road in the centre and side mirrors. Compare a clear day, wet dusk and a tunnel entrance. Near vehicles should stay sharp, distant headlights should outlast the road detail, and the horizon should not flash as geometry crosses the limit. Geometry omitted inside the clear range can still pop.

## Screen effects and fallback

`[REFLECTIONS] RayTracedScreenEffects` controls which overlapping FusionFix passes yield to DX12. The default 15 enables all four handoffs. Add the desired bits or set 0 to keep all enabled D3D9 passes.

| Bit | D3D9 work skipped | Required DXR effect |
| --- | --- | --- |
| 1 | SSR march, fill and SSR history | Reflections with a valid reflection copy |
| 2 | Screen AO | Ambient occlusion |
| 4 | SSGI | Diffuse GI |
| 8 | Sun contact shadows | Sun shadows |

Each handoff requires the same effect on the preceding evaluated frame, usable camera history and normal display mode. The game makes one decision per frame. If the preceding evaluation is still recording commands, the last completed acknowledgement can cover one consecutive submission for effects enabled in both. Camera cuts, gaps, startup without a confirmed frame and completed submissions missing their acknowledgement restore the enabled host passes. A failure during submission can leave a one-frame gap. The mask only controls host work. DX12 retains its own distance limits, sampling and response. AO is applied during the lighting resolve, so the result can differ from host material modulation. Local light contacts keep their own per-light checks. The D3D9 reflection composite stays in place.

A change in host AO or SSGI coverage disables whole-sample reuse for that frame and reduces the corresponding history weight. When SSGI starts, stops or changes its intensity, range or ray length while active, the helper restarts the short lighting history and seeds fresh diffuse reservoirs. The host share scales the bounded diffuse bounce, so a very bright visible hit still receives the intended reduction. The glossy correction uses the full incident colour as its reference. Adaptive GI uses its variance only on a matching receiver in the same cell. Pan past a post against a wall and check that newly visible wall pixels use the normal sampling budget until they have matching history. Reflections, fog and unrelated lighting retain their history. Texture uploads can clear cached radiance independently of a camera cut. When indirect lighting is active, visibility uses the same validated subpixel history taps. Weak support fades at thin silhouettes.

For a night-time regression check, face a shop sign and watch the shadow under the sign and the window over the awning. Compare mask 15 with 9 (host AO and SSGI), 11 (host SSGI) and 13 (host AO). Restore 15. With ray counters enabled, check `DXR continuity` over 300 frames for history resets and changes in host coverage. A steady view should keep the same owner across consecutive evaluations even under variable GPU load.

## Profiling selective work

With counters off, reflection-only pixels covered by the shared SSR mask can skip depth reconstruction. Profiling keeps the original eligibility counts. The light grid header stores separate word masks for secondary hits and primary shadows. Emergency lights and ordinary fills alone cannot trigger a primary shadow query. Window and outdoor fills retain their dedicated visibility path.

- Compare `DXR early exits per frame` with `DXR selective per frame` and the classify GPU duration. A material rejection skips unprojection for a pixel that previously could fail later. It does not imply a saved DXR traversal.
- Compare first blockers against single emitter queries. Check dimmer-controlled lenses and layered signs in front of opaque walls. Keep exposure, budget and camera position consistent.
- For periodic CPU spikes compare `DXR.Collect.Static` with `DXR.Static.Scan`, `DXR.Static.Rank`, `DXR.Static.LodMeshes` and `DXR.Static.Instances`. The latter four measure pool traversal, visibility and sorting, parent selection and model resolution, and placement assembly. These are nested timings. Use a capture long enough for several refreshes and compare p95 and p99 frame times.
- `DXR.Pose.Skeleton` covers skeleton reads and conversion within `DXR.Collect.Poses`. Compare similar pedestrian counts and nearby traffic. The adapter batches matrix and translation reads without changing the pose cadence or LOD thresholds.
- `DXR.Publish.Motion` measures the attempt to reuse the instance table. A rejected attempt can be followed by `DXR.Publish.Full` in the same frame. Both are part of `DXR.Publish`. With scene logging enabled, `unchanged poses` counts skipped records across motion and membership updates. Saved bytes refer to the shared packet. `static rows reused` counts packed material and transform records reused after checking admission and texture bindings.

Full packet CPU scopes separate residency and placement checks (`DXR.Publish.Admission`), geometry, texture and instance writes (`DXR.Publish.Pack`) and placement fallback (`DXR.Publish.Commit`). These are nested in `DXR.Publish.Full`. Other work includes setup and sign updates. World lookups check the mesh ID against the live cost entry, and eviction clears the index before removing entries.

Actor arrivals and departures still require a membership packet. If the static suffix is byte-identical, preserve physical slots in the overlap and move only the displaced edge. The helper rechecks GPU descriptor blocks against their previous contents, including newly exposed slots on growth. Compare `DXR scene upload per build`, full packet CPU time and TLAS decisions during a drive. Exercise removal, reappearance and camera cuts with mirrors and storefronts visible.

`DXR slowest scene CPU frame` breaks down the longest scene build in the same interval as `DXR scene CPU`. The packet interval includes the reported fence wait. Release covers completed resource retirements. Residency covers eviction and detail trimming. Textures include command list setup and the atlas. Geometry includes skinning, BLAS commands, detail and attributes. Instances covers packing and metadata preparation. The last interval includes buffer copies, TLAS commands and submission. These are CPU durations. Use `DXR scene GPU` for execution times.

The scene queue uploads textures. Each of three fenced 32 MiB upload slots holds texture footprints and one 20-byte record per updated slot. Each record contains the precomputed LOD scale and 8×8 opacity map. Adjacent records share one copy command. Slots map directly to SRVs. Explicitly marked sRGB inputs use hardware decoding before filtering. The game adapter still supplies linear data. After textures, the same allocation can hold new BLAS vertices, indices, skin palettes and opacity indices. The packet fence protects both uses. The detail queue retains separate resources on its own fence. Oversized transfers use temporary staging resources. Check `DXR BLAS uploads` for the split. The scene memory estimate includes this ring in uploads. Compare the texture payload in `DXR scene` with the committed texture allocations, metadata table and surface atlas in `DXR scene buffers`. The helper queries D3D12 for each successful texture creation. Pending release includes old texture, mesh and attribute allocations still held until a scene submission completes. A missing size disables background release while the affected resource is held. Use `DX12 local memory` for the process budget and actual usage. For texture streaming checks, drive past cutout fences, leaves and signs, then revisit the same street after a scene reset.

Geometry packets and archives share record bounds and layout checks. An out-of-range triangle index rejects its mesh in the live builder before skinning or BLAS submission. The mesh reports `UINT32_MAX` for the required size to prevent budget retries. Archive validation rejects the entire invalid capture.

The helper batches skinning dispatches before BLAS refits. Adjacent meshes with identical matrix bytes can share a palette upload. Each mesh keeps its own output buffer and scratch range. Check the shared palette byte counter, render-thread pose traffic and helper BLAS timings separately.

### Static scene collection

With staged scanning enabled, the adapter starts preparing previously visible building models after 160 ms. `DXR.Static.WarmLod` processes at most 48 IDs per update and stops after the current model at 350 microseconds or 128 KiB of mesh copies. The refresh validates drawable, fragment, shader group, skeleton and LOD identities before consuming a batch. In-place material changes that preserve these identities can lag by one refresh. Animated roots and additive models are excluded from reuse.

The GTA IV adapter starts rejecting distant buildings and dummy objects 64 ms after each static refresh. It checks up to one sixteenth of each pool per game update. It keeps only excluded slot generations. Bounds are measured from the previous collection centre with room for 18 m of player travel, radius tolerance and building prefetch. Moving roots stay eligible. The animated building pool is always scanned live.

The refresh is due after 500 ms or more than 12 m of player travel. The 18 m guard allows a vehicle to cross the threshold between samples without losing completed work. At refresh the adapter rereads nearby entities, recycled slots and any unfinished part in pool order. LOD selection, filtering and publication still use a single complete scene. A pool layout change invalidates that pool's prefilter. Building swaps, rule changes, moves beyond 18 m, radius changes beyond tolerance and long collection gaps bypass the prefilter. An unreported in-place move of a distant static entity without a slot change can take until the following refresh to appear.

Compare `[DEBUG] RayTracingStagedScan = 1` (default) with 0 under the same settings. Reload with Ctrl+Shift+F10. Measure `DXR.Static.Prefilter` on preparation frames and `DXR.Static.Scan` on publication frames. `DXR.Static.Filter` measures matching the previous snapshot, filtering static row indices and updating windows. Prop replacement reuses immutable source rows. Check a destructible prop before and after the active object replaces its static counterpart, including its material, shadow and reflection. Prefilter and filter times are included in `DXR.Collect` outside `DXR.Collect.Static`. Check mean CPU time and frame p99 together. Repeat while driving, crossing streaming boundaries, passing traffic lights and approaching an animated building.

## Controls and verification

Use the graphics menu to enable individual effects. Ctrl+Shift+F1 cycles reflection diagnostics, Ctrl+Shift+F2 returns to normal and Ctrl+Shift+F4 opens the editor. The same channels are available through `python3 tools/dxr_editor.py view` with `off`, `albedo`, `normals`, `surface`, `textures`, `families`, `sources` or `lenses`.

- Hold weather, resolution and camera position fixed. Capture the host frame with DXR off, then try reflections alone, sun shadows alone, local shadows alone and the combined configuration.
- Move past a parked car, wet pavement, railings and a shop window. Check edges in motion, missing geometry, the 35–45 m transition, screen exits, camera cuts and changes to render resolution. Repeat with SSR disabled and with direct dispatch.
- With reflections off, check that sun and local shadows remain visible. Check water-only and fog-only sessions for stale lighting. Watch the HUD and menus across toggles.
- Set `RayTracingRayCounters = 1` under `[DEBUG]` for diagnostics. In the helper log, `DXR selective per frame` reports candidate queries, matched surfaces, screen reflections and sun blockers averaged over 300 profiled frames. Matches should never exceed queries. Compare these with the reflection and shadow ray counts. The additional `DXR selection per frame` line counts shared plane confirmations, skipped weak emitter proposals, diffuse screen hits and fog guide attempts. Under budget pressure weak proposals can be sampled at one quarter rate with reciprocal compensation. Check dark scenes for noise. `DXR trace GPU avg ms` splits the aggregate trace time into preparation, classification and reflection work. CPU scopes `DXR.Collect.Models` and `DXR.Collect.Poses` measure dynamic model resolution and instance assembly. Immutable object and vehicle batches expire in 48–95 ms, sooner on resource identity changes, rule changes or building swaps. Periodic static refreshes prune expired batches and recheck models with previous or current additive draws. Transforms and pose updates still run each frame. Disable counters for timing, allow pipeline warmup and record frame-time percentiles, CPU scene time and GPU time.

## Wet reflections and animated signs

In the normal view at night, use the Burger Shot corner near (-198, 275, 14) during rain. Compare the neon in a puddle, on the surrounding wet film and on the car. Tilt the camera down until only the reflection remains. Check the cycling neon on model 17242 and the video wall on 17236. With `RayTracingSceneLog` enabled, the Signs log reports how many placements used their own animation tracks outside a captured draw. Changes in animation alone should leave the geometry revision intact.

For layered video walls, look up from (-234, 442, 14) towards (-229, 460, 32). Compare the green bottle and the yellow phone panel on model 17234 in modes 0 and 22. In the native draw, both use a shared 128 × 128 overlay tiled at roughly 128 texels per metre. The bottle artwork uses about 18 texels per metre. As the camera pulls back, the fine grid should fade before the lettering loses detail. Check for moving dark bands during slow pans and verify that the grid remains visible up close.

For scrolling LEDs, face the boards near (-269, 421, 39), then turn away while keeping a reflective surface in view. Check the ticker run and dot counts in the material inspector. Visible boards get first use of the column budget. Offscreen boards must still be submitted by the game and within the DXR scene radius.

## Moving aircraft

On Complete Edition, watch a low pass over Alderney near `(-1508, 324, 17)` in a reflection and the original frame. Locate the moving building with model hash `0xE63C5DAF` (model 2247) and follow one entity through the 320–600 m overlap between the horizon and the local scene. Check that the wings and nose move continuously against the sky, including with a stationary camera. Follow the aircraft beyond 600 m while still inside the far clip.

## Intact fragment props

DXR places each rigid child in the root drawable's bind pose. On Complete Edition, the child at `fragType+0xD4[i]` stores its drawable at `+0x90` and its skeleton index in the word at `+0x0E`. The game reads that word at `0x8DE966` and `0x8DE565` for the matrix and bone tables. The byte at `+0x0C` selects a bit at `0x5F8B3E`. Coinciding values can hide a binding error.

For a placement check, use an intact `BM_NYtraflite6d` (model 1951). Child 4 belongs to bone 4 on the overhead arm, about 5.74 m above the base. Child 5 belongs to bone 5 on the pole, about 2.56 m above the base. The mask indices are reversed. On `NYlamp6c` (model 1920), children 9 through 14 use bones 5 through 10. Compare the transformed geometry with the raster image. These indices are examples for inspection only.

Compare native geometry and reflections at the standalone `cj_telgrphpole_4` (model 1158) near `(-1472.25, 414.63, 18.77)`. Its detailed drawable has six meshes. Check that the post and hardware occlude wires behind them, the leaves retain cutouts and the lamp lights up at dusk without illuminating the whole post. Repeat on a breakable streetlight while crossing the 25 m close-object boundary.

## Vehicle lights

Run `python3 tools/dxr_editor.py view lenses` to isolate native vehicle lens emission in traced DXR samples before filtering and glass attenuation. SSR appears blue. Black DXR pixels include reconstructed samples and rays with no lens contribution. Use `inspect X Y` on the vehicle itself to read the gain and the channels referenced by its source vertices. Use `view off` to restore the normal view.

In lens view the helper collects channel masks and peak pixels on the first frame and every 12 rendered frames thereafter. It writes these samples to the UpscalerHelper log once the GPU finishes the frame. Regular profiling counters remain active between samples. Match the frame and vehicle owner before comparing masks. Each bit corresponds to a native dimmer channel. `bright` means a value above 1, `hit` marks candidate triangles, `visible` requires a texture and passes the LOD and housing checks, `powered` passes the material and vertex checks, and `textured` passes the texture and alpha checks. Bit 15 marks unknown channels. Only main reflection rays contribute. SSR skips, occlusion beyond the ray endpoint and missing geometry can all leave an empty hit mask.

For isolated channels the log also gives the native value, approximate peak radiance and a render pixel before glass and SSR resolve. Coordinates above 4095 are omitted. The material inspector reports `lens replays` for the whole frame. These are native vehicle draws added to the SSR history after the fog copy, with depth writes disabled.

Compare a close reflection of a stationary brake light, traffic signal or siren during a slow pan. A short screen hit uses the same replay correction as a fully visible traced endpoint. The environment map and a scene without the pre-fog texture keep the full emitted light. Repeat with sorted and direct reflection tracing.

## Exterior reflection sources

Use matching ASI and helper builds. Set `RayTracedEnvironment = 1` under `[REFLECTIONS]` to reuse the exterior paraboloid. The default is on. Set it to 0 for a comparison with the previous SSR and DXR path. The native map still supplies the sky on ray misses in both modes.

Run `python3 tools/dxr_editor.py view sources` or set `RayTracingDebugView = 6`. Use `view off` to return to normal rendering. The colours blend at boundaries as the SSR and DXR confidence changes.

| Colour | Reflection source |
| --- | --- |
| Blue | SSR |
| Red | Full DXR query or a foreground hit |
| Amber | Short foreground query followed by the environment |
| Green | Reprojected distant surface |
| Cyan | Open sky confirmed by the environment depth and previous frame |
| Dark grey | Reconstructed sample |

With `RayTracingRayCounters = 1` under `[DEBUG]`, the helper reports per-frame averages over 300 frames. Add sky and facade skips to count primary rays avoided. Bounded rays still count as primary rays. Compare identical camera paths, weather and settings, including reflection map update rate. Check the entire frame time as well as the DXR pass because packing and copying the map also costs time.

Check a camera cut and a move of more than one metre from the capture origin. Both should disable hit reuse and skip the moving-object height grid. A valid map remains available for sky shading. Compare vehicle candidate counts only on eligible frames, including debug view 6. With detail enabled, move a vehicle across a reflected ray as displaced pages replace its base mesh. The height grid must follow the selected pages through promotion and eviction, including packets with missing meshes or upload-only pins.

Vehicle paint uses foreground queries for environment fallback. Stable paint can reuse distant facades after depth, normal, motion and colour checks. At roughness below 0.10 only a confirmed sky miss can shorten the ray. Emissive lenses still use the original ray up to the nearest surface. The vehicle counters report bounded rays, including those that strike foreground objects. These rays still count as primary rays.

Opaque edges, steep depth changes, interiors, invalid capture matrices, missing INTZ and maps older than two frames keep ordinary tracing. The colour and depth copy is 256 × 256.

Adaptive tiled lighting tracks emitter visibility in a 16 × 16 screen grid. It records a subset of weak guide attempts and all successful samples. Eight observed misses can reduce weak proposals to one quarter of their original rate. Surviving samples carry reciprocal probability. Successful guides restore full local sampling on the next frame, subject to the global budget. Fast camera changes reset the grid. Compare signs coming into view and watch for increased noise in dim areas.

A single guided layer only needs a blocker before the light. The query ends at the first qualifying hit and respects alpha and surface placement tolerance (1 mm for controlled emitters, 3 cm for ordinary layers). A black single layer needs no visibility query. Multiple layers keep nearest-hit ordering, including black occluding layers. The cosine path still resolves transmission.

The sign sampling counters report how many world visibility queries followed guided emission rays and how many were avoided. Compare the surface GPU time with counters disabled after collecting these counts. A ray that reaches a light can still contribute zero if a wall blocks it. The game retains its original full-size map.

## Live editor

Toggle with Ctrl+Shift+F4. Aim the center mark at a light or object and press the middle mouse button or Enter. Picking ranks projected placement origins within 150 m, so a large building may be easier to select from farther away. The controls do not suspend gameplay.

| Key | Action |
| --- | --- |
| Tab | Switch between light and model selection |
| Numpad + / − | Adjust a light's intensity multiplier in steps of 0.25 |
| M | Cycle the surface family |
| H | Toggle model visibility |
| D | Toggle rain exclusion |
| B | Toggle removal of painted lighting |
| Insert | Save the selection into an editor-owned DXRZONE section |
| Backspace | Reload zones from disk, discarding unsaved edits |
| Ctrl+Shift+F10 | Reload zones and other live INI settings |

Saving uses zones 2–64 and a 0.5 m radius. Multiple fixtures in that radius share the change. Model selection operates on a placement, including the meshes attached to it. Moving a prop outside its zone releases the override. Use the existing external editor in dxr_editor.py to place extra area lights.

## Manual rules

Use DXRZONE1 through DXRZONE64 in the plugin INI. A positive Radius activates the sphere centered at X, Y, Z. Equal StartHour and EndHour select all hours. The interval 20 to 6 includes midnight. Model = -1 applies Gain to lights. CutLight optionally filters by a case-insensitive scene/light name when a named cutscene source was matched. A nonnegative Model selects a map model by index. The Family values are documented in the INI. Reserve Editor = 1 for the live editor.

RemoveBake estimates a local illumination factor from four neighbouring diffuse samples. It can flatten intentional broad colour changes. Use it selectively. The same key under DXRMATERIALS takes exact comma-separated texture names at startup.

### Close textures and PBR

Vehicle wheels use the fragment child matching each wheel bone. A model may share one drawable between corners or provide separate front and rear meshes. If no wheel geometry is available, a cylinder keeps contact and shadow coverage. Use the mesh and albedo views to check the wheel parts.

The adapter keeps native BC1–3 mip chains up to 2048×2048 in the close and detailed tiers and 1024×1024 elsewhere. The 8 MiB packet can carry a full 2048×2048 BC3 chain. Linear RGBA fallbacks are capped at 512, 256, 128 and 64 pixels per side. One oversized close decode may exceed the normal per-packet work allowance. A smaller source stays at its original size.

Outside LOD transitions, SurfaceFlags::FlakeFinish selects a coated pigment with object-space grain, a specular intensity channel selected by ReflectanceShift and linear gloss in alpha. Authored PBR overrides take precedence. Check a moving glossy panel close up and from a grazing angle. Grain should travel with the panel and fade before it becomes subpixel.

### Shared surface atlas

Set `SurfaceAtlas` under `[DXRMATERIALS]` and restart. Mode 1 adds detail to recognised textures. Mode 2 replaces their base colour for inspection. Mode 0 disables atlas matching and leaves explicit PBR overrides enabled.

| Surface | Inspection colour | Exact texture list | Dry roughness | Wet DXR roughness |
| --- | --- | --- | --- | --- |
| Asphalt | Blue | AtlasAsphalt | 0.82 | 0.32 |
| Concrete | Cyan | AtlasConcrete | 0.78 | 0.40 |
| Soil | Orange | AtlasSoil | 0.95 | 0.65 |
| Brick | Red | AtlasBrick | 0.84 | 0.48 |

The lists accept comma-separated base diffuse names and take precedence over name hints. `AtlasExclude` skips both. Explicit family and DXRPBR overrides have priority. Matching requires gta_default, gta_spec, gta_normal or gta_normal_spec. A single physical collision surface can cover several visual materials. The classifier uses render textures and leaves collision properties untouched.

Both renderers use the exact diffuse names in `source/includes/surface_catalog.hpp` before applying general name hints. INI entries override the catalog. The catalog is generated from [GTAIV-AutoPBR associations.json](https://github.com/xoxor4d/gta4-rtx-autopbr-mod/blob/d3e506f16eaa13a70a719b02f210ba73e345fa9b/mods/z_gta4rtx_autopbr/associations.json) and two additional observations of Alderney presets. The input supplies texture names. FusionFix assigns surface types. To refresh, run `python3 tools/surface_catalog.py /path/to/associations.json` with Python 3.10+ and review the sorted header diff. The game needs no external catalog or AutoPBR assets.

A single diffuse can use different packed specular maps. Deferred shaders use `specMapIntMask` (c73) and DXR reads the same parameter when collecting the mesh. On an atlas surface, a brighter selected channel reduces dry roughness by up to 0.04 in DXR and increases deferred gloss by up to 0.0125. DXR skips this variation on coarse rays, missing maps and masks without a unique unit channel. The inspector reports `atlas-spec-R/G/B` for the channels selected across the model. For example, inspect model 7316 in Alderney with the road and pavement in view. Check the actual sampler and c73 per draw when comparing channels.

Each 256-square procedural slice contains two slopes, roughness variation and relief. D3D9 binds a wrapping mip chain on s13. DXR uses a BGRA8 texture array on t21. The sampler uses projected UV gradients for anisotropic filtering and interpolates between mip levels when only distance is available. The helper shares one CPU copy between geometry relief and texture uploads. Both use four repeats per diffuse UV and fade detail between 12 and 28 metres. DXR skips the extra fetch for coarse rays. The deferred rain pass still uses its existing film and puddle model. The wet column applies to rebuilt ray hits.

Compare the same road, kerb and wall in regular view and DXR reflection albedo view (1). The material inspector reports atlas families present on the selected model. Check that lane markings, drainage grates and advertisements retain their original colours. Use mode 1 to compare the dry surface and wet film and inspect distant surfaces for shimmer.

### Individual overrides

Use sections `[DXRPBR1]` through `[DXRPBR64]` in the FusionFix INI. Set `Texture` to the exact base diffuse texture name, ignoring case, and restart. The prefix `pack:/` and extension `.dds` are optional. The shipped tyre rule sets only F0, preserving the original gloss map. Clear its Texture field to disable it. Leave any channel at -1 to keep its existing response. `Roughness` runs from smooth to rough with a minimum of 0.045. `Metallic` blends from dielectric (0) to metal (1), tinting reflections with the base colour and reducing diffuse light. `F0` sets dielectric reflectance at normal incidence from 0 to 1. A typical dielectric uses 0.04.

These settings affect DXR shading on non-emissive surfaces outside storefronts. DXR evaluates these materials with its own lighting even when the hit is visible on screen. Wetness and dirt still apply. The deferred path matches the diffuse texture on sampler zero for entity and fragment draws in the main G-buffer. The patch covers common opaque world, terrain and vehicle shaders. It converts roughness to the game’s gloss encoding and approximates metal reflectance with a scalar derived from the base colour. Only DXR supports coloured metal F0. Forward effects, separate character draws and unsupported shaders retain their original response. Use GGX Lighting for the deferred GGX highlights. SSR reads the resulting G-buffer.

## Checks for a packaged build

For animated buildings in Complete Edition, check the tower from (-261.72, 250.37, 14.09) facing southeast toward the garage. The nearby building query includes the separate animated pool. Model 17232 is the detailed tower, 17216 is its LOD, and 17006 supplies separate glass and fittings. In the mesh view check that the facade blocks the street behind it. In the lit view check that the record rotates independently near (-235.27, 242.09, 27.36). Move away and back to check the LOD transition and shadow coverage.

At night, hold the camera still near two headlights and a traffic signal. Check for fluctuations between actual lamp transitions.

1. Walk and drive across a building switch distance. Compare a storefront reflection with the native view. Inspect transition counts and watch for missing siblings under streaming pressure.
3. Pick one source and one model, change them, save each, reload and verify persistence. Check an overnight interval and replay a named cutscene twice.
4. Compare smoke and sparks in reflections with their native draws. Captured lit sprite batches use geometric billboard extents and procedural falloff. Dynamic buffers require a warm-up draw and a bounded streaming write. Other effects can still use light proxies. Set RayTracingParticleStreams to 0 under REFLECTIONS and restart to isolate buffer capture issues.
5. Check water impulses, wakes and the reflection of a moving vehicle. Inspect windows while strafing. The two targets track reflected hit depth separately from receiver depth.
6. Check the helper's opacity map log and the scene inspector. With recent headers and DXR 1.2 the helper can use uniform triangle indices. Coverage must agree through mip level two for both the shader shortcut and hardware micromaps. Mixed coverage uses shader evaluation. Compare foliage silhouettes, frame time and mesh rejection counts with a DXR 1.1 device.

## Isolating a draw in a live frame

The debug server accepts `draw_before` with `frame_capture`. For one pair, supply the pixel shader number and the current model hash from a previous capture. Example for the driver's glass in one vehicle

```json
{"cmd":"frame_capture","ps":"2EA","model":"34B7390F","draw_before":1,"draw_pictures":1,"stretch_pictures":0,"pictures":0,"constants":1,"probes":"0.440,0.430/0.650,0.360"}
```

Check that the two filenames end in `before-draw-N.bmp` and `after-draw-N.bmp` with the same draw number. Compare HDR probes in the log before judging the half-size previews. Each pair requires two synchronous readbacks. Keep captures separate from timings. Repeat without `draw_before` for one file per matching draw. Trigger a device reset mid-capture and verify the request reports an interruption and the next capture gets fresh targets.

## Storefront reflection visibility

Face the shop window with the OPEN and NO SMOKING signs near (-1069, 1014, 14). Inspect the building with `material_inspect` and capture `frame_capture` with `rtglass=1`. A reflective thin pane carries both the storefront and thin-glass bits. Check the first texel for the previous frame stamp and the rest of the RGBA16F texture for positive pane depths. A valid stamp alone only confirms that the dispatch ran.

Compare `[REFLECTIONS] RayTracedGlassBlend` at 0, 0.25 and 1. At 1, a matching frame stamp suppresses the native environment RGB even at a newly exposed edge. Look through the glass at signs and merchandise to check that the original opacity is intact. On a sky miss the helper returns pane depth and the same directional sky used on vehicle glass. An invalid frame stamp or a disabled helper must retain the native reflection.

In normal rendering the storefront target stores reflected linear HDR radiance in RGB and pane depth in A. The helper applies the two-interface reflectance once, including for sky misses. An uncoated clear sheet with IOR 1.5 reflects about 1/13 of the incident light head-on, increasing towards grazing angles. For a peak above 1, all three channels scale by the inverse square root of 1 + (peak − 1)/8. This retains differences between bright sources at high exposures. The deferred facade pass uses the same curve at full mask strength. Compare a stationary patch of the reflected street at both angles, away from direct sun glints and printed signs.

The forward shader adds this radiance after lighting the glass and lettering and before applying fog. It keeps the original inverse-alpha compensation. The OPEN storefront material has specular and reflection factors of 0.5 and 0.75. Their product sets the full-strength reference for this adapter. Materials with a lower product reduce the reflection proportionally. When comparing sunlit and shaded panes, check that the local light on the pane does not multiply the brightness of the reflected street again.

Repeat with `dxr_view` mode 7. Its alpha reports visible panes even if the secondary ray misses. Restore the original mode, pan along the frame and look for movement of reflected objects over the native environment. Car glass alone must leave the storefront texture empty. Compare the CPU and GPU instance lists with the same camera when testing changes to scene compaction.

## Headlight contour during camera turns

At night, stand in a headlight beam facing the vehicle with a wall running alongside it. The alley near (-943, 930, 14.5) reproduces this with a vehicle near (-941, 922, 13.4). Pan across the wall. Check that the beam fades smoothly and a sharp arc never tracks the camera. Compare `[PERFORMANCE] LightVolumeDepth` on and off, then repeat with `DepthBoundsLights` off. Keep the vehicle and its lights stationary.

For a capture with the camera inside the beam, check VS3 or VS6. Vertex b5 should be zero when the light reaches a clip plane, even with LightVolumeDepth on. Point the camera at a distant lamp wholly between both planes and check that b5 returns to one. Compare GPU time for the local lighting pass in both positions.

For local contact shadows, compare a nearby lamp, the edge of a vehicle and the player under an interior filler light. Check both the single and double ray ranges while moving across the screen. The march shares the light shader's original depth and world position with the shape tests. It advances in clip space and divides by W for each depth lookup. Check the player exclusion sphere and a wall within half a metre of the light, where the ray has no usable length.

## Road and wall flicker in the driver’s seat

Park near (-966, 901, 13.9) facing down the street with the left mirror visible at dusk. Keep Car Mirrors on and test with ReflectionsHalfRate at 1. Leave the camera still before panning. This check also works with DXR, SSR and antialiasing off.

Use repeated material_inspect samples on a patched part of the road and the base of a wall. Include even and odd scene frames. In this scene the overlays on nj02road_33, sw18_plazaglu and sw24glue should keep blend 1 5/6. A jump to 1 2/2 on alternate frames brightens them before the sun or windshield draws. Check a frame with no REFLECTION_MAP_COLOUR update as well as a frame with one. MIRROR_RT should still show additive lamp coronas with depth testing and no depth writes. Compare with ReflectionsHalfRate at 0 and restore the original value.

For a nearby lamp post, compare the packed normals on both sides of a vertical edge. Let the vehicle settle for two seconds with no camera input. The first-person log should now show a steady head offset in the parked car. Rotate the view, pull away, stop again and switch vehicles. Verify that steering, suspension motion and the mirror still follow the vehicle and that bike lean is unaffected.

## Reflection MSAA mip chain

On a build started with ReflectionMSAAQuality set to 2 or 4, compare reflections on a glossy car outside and at a garage entrance. Capture REFLECTION_MAP_COLOUR when updated. Expect one downsample per lower mip, including indoors. The source level should be the preceding mip and the RGB gain should be (level + 1) to the power −0.25. Verify the scene viewport and the first texture slot after the pass. Check a device reset and repeat with ReflectionMSAAQuality at 0 as a control.

## Windshield at the screen edge

From the driver’s seat, look across the A-pillar at a patterned facade or lettering. Turn the camera both ways so the same details enter and leave through the side window and the windshield. Compare a stationary view and a slow pan with FSR at 1920 × 1080. Repeat with SSRCarWindows off to isolate the forward glass reflection. SSR debug view 6 shows the view-angle weight in blue on participating panes. The car glass has its own screen-space trace even when the main SSR profiler row shows only resolve.

Capture motion with a fixed camera and jitter enabled. Static scenery should have exactly zero motion throughout the jitter sequence. A passing vehicle, animated pedestrians and moving grass should still write their own motion. Pan slowly and zoom to check that small changes in the unjittered camera projection restore background motion. Compare the standard depth and optional log-depth outputs with both camera paths.

Repeat the pan with native TAA and steady depth, especially with a thin foreground pole at the edge of the frame. Check for a double image of the pole and a delayed shift in depth of field. TAA and steady depth keep a newly visible pixel's own motion even when a nearer neighbour still has valid history. Compare the resolve cost on a uniform sky and a detailed street. When local TAA uses history on a stationary facade it needs just the central history sample. Check fractional pans in both directions for ringing or brightness steps near integer displacements. The full five-tap path is still present in both resolve shaders.

In the seat view, both faces of glass within the existing 2.5 m tint radius skip the screen trace. On a dry night compare the bright strip near the left A-pillar with SSRCarWindows on and off. Check that the tint and environment remain visible, then switch to an exterior camera and check passing windows. A neighbouring vehicle close enough to enter the radius can also be affected. Turn toward low sunlight and pan across a bright sign. The seat view scales the dry pane’s premultiplied colour and coverage together by 0.4, after the game divides its specular term by alpha. Check the same view with SSRCarWindows off to separate sky and sunlight from the screen trace. Repeat in rain to check that droplets still catch the light. Check mirror visibility through the rear window as well.

Dry glass uses the same angular term for the extra coverage of a screen hit and the DXR pane reflection. With IOR 1.5, F = 0.04 + 0.96 (1 − |N·V|)⁵ and the two interfaces reflect 2F/(1+F). Check about 7.7% at normal incidence and 13.1% at 60° before coverage. These are angular factors. The forward material retains its authored RGB gain, while DXR evaluates the reflected ray from the paint and applies texture absorption. Check dry windows and water drops separately.

## Vehicle glass reflected in paint

Face a parked car from just above the bonnet in first person. Keep a bright building or sky above its windscreen and compare the bonnet as the viewing angle changes. Repeat with moving traffic.

- With SSR and SSRCarWindows enabled, SSR debug view 3 marks hits on replayed glass in yellow. The placement report includes the number of successful glass replays. The ASI and the three forward vehglass shaders must come from the same package.
- With SSR off and RT Reflections on, the nearest vehicle pane can reflect one additional ray. Check the visible cabin through tinted glass, including when the background is sky.
- With both enabled, the replay blocks more distant opaque SSR hits but leaves DXR active. A valid DXR sample sees the pane from the paint. The camera replay fills missing reprojection coverage. Check the edges in motion and after cutting the camera, including windows on a different moving vehicle. Debug view 3 still marks the replay candidate in yellow before resolve.

With G-buffer normals enabled, both passes filter paint normals in world space before following the ray. Rotate the camera past a windscreen reflected in a bonnet. Check the four axial taps at a distance and the eight taps on nearby panels with fine reflections enabled. Cross the 12 m transition while watching the seam between the paint and trim.

Both paths limit pane intersections to five metres from the reflecting paint on nearby vehicles. Check `Vehicle glass replay` with **Ctrl+Shift+F10**. Local SSR requests a replay after a successful trace. The first marked window draw then allocates one render-size RGBA16F target. A cut, resize or switch from helper tracing can leave one frame without a matching replay. Watch for old window silhouettes during that transition. The helper can retain an earlier allocation for fallback. Switching off SSR or `SSRCarWindows` frees it.

## Reflection and water regression route

If only the current half-resolution water colour and normal targets fit, the helper logs `DXR water using spatial filtering only` once per allocation. Verify that reflections, waves and sun visibility for caustics continue without reading or swapping history. On a normal allocation, change RT water intensity with a visible wake. The old reflection should disappear on the first frame at the new setting and the wake should keep moving.

Follow a boat while dynamic resolution steps down and back up. Reset the screen-space accumulation at each size change, keeping the wake and foam attached to their world positions. Near wakes advance in 33 ms steps and swell in 100 ms steps. The CPU packs slopes when the field advances or shifts. Foam updates independently on new impulses. An inactive 96×96 grid uploads its 16-byte header. Two inactive grids therefore copy 32 bytes of wave data instead of 36,896. With a paused game clock, move the camera through whole grid cells on both axes. Wakes should stay aligned to the world and new rows should be clear.

Use normal gameplay rendering and compare the same camera, weather, time and resolution. Capture both a still and a moving sequence. The experimental scene view has a separate composition path. Use the complete package, including the updated WetGround shader and helper.

1. **Wet streets and vehicle glass.** Look along a flat, textured road in rain. Check the same puddle with SSR alone, DXR alone and both enabled. Look for holes on rough asphalt and reflections climbing walls. Repeat from the hood camera as another car crosses and turns. Follow its windows, brake lights and a scrolling sign in the paint. The geometric slope controls pooling. The material normal still affects reflections. Existing INIs override the new default of `WetPuddleRoughness = 0.04`.
2. **History.** Drive from a bright street into shadow, switch headlights, stop and cut the camera. Look for trails in diffuse light, flashes on glass and stale shadows. The sharp layer isolates selected emitter and pane contributions using the existing hit guides. Start with only sun shadows, local shadows or AO and check that the helper allocates no short lighting history. Enabling diffuse GI, emissive lighting or probes should allocate the pair once (3.9 MiB at 1280 × 800). Turning these effects off stops the writes. Existing allocations stay resident until the targets are retired so queued frames can finish. These optional targets together cost about 15.8 MiB at 1920 × 1080 before allocation alignment.
3. **Night lighting and fog.** Compare a quiet street with a dense intersection. Check fog in wet pavement, glass and water while rotating the camera. Record CPU frame time and GPU reflection and lighting times. At 64 or more lights the helper builds a tree each frame. Shaders use it outside the grid and in cells with more than 48 candidates. Reflected fog integrates one or two samples along the reflected segment. Check for changes at the grid boundary.
4. **Water.** Start, turn and stop a speedboat, then move the camera along the wake. Check foam decay, spray occlusion against the hull, camera cuts and frame time near several boats. Despawn the last boat and compare its remaining wake at 30 and 60 FPS. Trail impulses use a 100 ms game clock interval even with no active hulls. A jump over 500 ms or a clock rewind clears the simulation and water history. Compare a quay and a shallow beach with refraction and caustics on and off. Follow a moving reflection as it crosses a shadow or shallow bottom. Mixed samples must drop moving reflection history. Pan across a reflected sign over sky and solid geometry. When it fully obscures the background, the virtual image should follow the sign. Shore contact uses visible neighbours. Shallow breakers also use a bottom hit when available. Surf changes shading inside the water mask. Spray uses up to four clusters of six procedural drops per pixel. Follow a narrow reflected edge across all four sampling phases, including the last row and column at an odd render size. Traced pixels retain their own result. Other pixels interpolate along the missing axes only.

### Screen-space targets at 1280 × 800

Use a **render size** of 1280 × 800. Press **Ctrl+Shift+F10** after a few gameplay frames and read the allocation lines in the PostFx log. These are texture payloads before driver alignment. Shared scene colour, the final reflection, debug overlays and the helper have separate allocations.

| Log entry | Configuration | Expected MiB |
| --- | --- | ---: |
| SSR intermediates | SSR off, DXR reflections on | 0 |
| SSR intermediates | Half-size SSR with DXR, distance R16F / RGBA16F | 13.18 / 14.65 |
| SSR intermediates | Full-size SSR with DXR, distance R16F / RGBA16F | 43.95 / 49.80 |
| SSR intermediates | Full-size SSR alone, distance R16F / RGBA16F | 41.99 / 47.85 |
| Vehicle glass replay | Disabled / local SSR with a captured window | 0 / 7.81 |
| Contact shadows | Off / half / full, R16F | 0 / 3.91 / 7.81 |
| Contact shadows | Half / full, RGBA16F fallback | 15.625 / 31.25 |
| Indirect light | Off / half without history / half with history | 0 / 11.72 / 15.625 |
| Ambient occlusion | Off / half SAO / half GTAO, L8 | 0 / 5.69 / 6.65 |
| Screen clouds | Off / half / full | 0 / 7.81 / 31.25 |
| Skin scattering | Off / on | 0 / 15.625 |

For the D3D9 SSR rows use `RayTracedScreenEffects = 0`, half-size march depth, temporal accumulation, neighbour fill and smoothing. The helper can otherwise take over tracing. Check the logged distance format. Both formats preserve negative receiver markers, misses and positive ray distances in the red channel. A rejected mixed-format draw retries without distances for that frame and requests RGBA16F on the next local trace. Toggle full, half and off while looking at glass and wet paint. Check a camera cut and repeat at an odd internal size with FSR. Use **Ctrl+Shift+F11** for a separate trace of viewports, the temporal input and lighting. Its texture readbacks affect timings.

For D3D9 lighting and AO, set `RayTracedScreenEffects = 0` and use the default smoothing and temporal settings. Wait for scene history and a lit outdoor frame. After a reload, log again a few frames later to read the new allocation. A temporary handoff to DXR can keep previous textures available for fallback. Explicitly switching the host effect off frees its private textures.

When testing D3D9 allocation failures, reject each history allocation in turn for SSR, contact shadows, GI and GTAO. Check that the first failure leaves neither history resident, marks the frame invalid and keeps the current pass available. SSR also needs the distance target before it can allocate either history. Allow the next retry after two seconds, then verify that the first recovered frame seeds the pair without reading stale results.

- Compare `FusedLightingPasses = 1` and `0` in gameplay with both effects at half size. At `SSRSmoothing = 2` the fused filter reads five distinct points per input. Repeat with a fractional radius and an odd internal size. Inspect thin shadows across kerbs and moving cars. Debug views 7 and 10 select separate processing, so use them to diagnose contacts and GI history after comparing the fused result. View 8 shows GI.
- Switch `ContactShadowsHalfResolution` between 1 and 0, cut the camera and look for stale shadows. With `IndirectLightTemporal = 0` check GI memory outside debug view 10. The R16F contact path needs filtering and mixed bit depths across render targets.
- Compare AO off, SAO and GTAO. Check for five depth levels in SAO and four in half-size GTAO. With two R16F buffers in place of L8, add 0.49 MiB to either half-size figure. Switch `AmbientOcclusionHalfResolution` and `AmbientOcclusionBlurPasses` live. Check the horizon, railings against the sky and a moving vehicle after a camera cut. GTAO should seed history directly on its first frame.

Toggle skin scattering in debug view 9. The red mask should remain visible with the effect off. Approach a pedestrian under a headlight, then move away and check for abrupt changes on the face and hands. Change `CloudsHalfResolution` with **Ctrl+Shift+F10**, wait for the next fog pass and log again. Check the first clear frame and the following accumulated frames for stale clouds after a cut. With the car facing daylight, reseed with **Ctrl+Shift+F9** and verify one full DXR sky refresh before tiled updates resume. After a device reset check `cloud noise coverage` for managed or staged uploads and no pending retries.

### Final output at 1280 × 800

Use a **display size** of 1280 × 800 and check `Post buffers` with **Ctrl+Shift+F10**. Keep the display size fixed while changing the internal resolution. These buffers follow the output grid.

| Buffer | When allocated | Expected MiB |
| --- | --- | ---: |
| Color | FXAA, SMAA or local sharpening, RGBA8 / RGBA16F | 3.91 / 7.81 |
| SMAA edges and weights | SMAA only | 7.81 |
| Half-size blur pair | First depth of field or sun shaft pass | 3.91 |

Switch from SMAA to FXAA and then to FSR with sharpening disabled. Expect the SMAA pair to disappear first, then color. Repeat with sharpening enabled and toggle frame generation. The color buffer may stay allocated while sharpening is deferred. Check a moving car, fine railings and bright highlights with HDR on and off. Verify the HUD stays sharp and the scene remains visible after a resolution change. With SMAA and HDR, examine bright oblique lines against a dark background. The FP16 neighborhood pass should preserve highlight brightness by decoding the center and both neighbors before blending. In SDR check that only the final color blend uses sRGB sampling and writes.

Turn off both depth of field and sun shafts and close the map before checking that the blur pair is released. With either effect enabled the pair can stay allocated between cutscenes or overnight. Compare a sunset with and without shafts and check the first cutscene frame after an upscale mode change.

### D3D9 effect startup

The plugin packages the source and stock FXO bytecode for nine effects. CI compares the built ASI resources with the input files. Check `PostFx.Shaders` on first launch for embedded bytecode timings as each effect loads. Optional effects can load later. A compiler failure should log diagnostics without opening a dialog.

Change a compile-time setting such as `SSRSteps = 48` and restart twice. The first run should compile the custom variant if absent. The second should read it from `FusionFixShaderCache`. Only a matching `.fxcache` header, size and payload checksum allow a disk hit. Earlier raw `.fxo` files cannot supply a custom variant. Restore the default to check embedded loading again.

### Shader regression checks

- With SMAA enabled, compare narrow diagonal railings in both directions against the sky. Pan onto a flat wall and look for residual edges. In a capture, the edge pass clears its target before drawing. The weight pass writes RGBA over the whole target, including zero on empty pixels. CI checks the packaged weight shader for all four channels and rejects discard instructions.
- Move the camera close to a wall until the near plane shifts. Check AO and reflection history on a stationary surface behind it. Repeat in rain with a glossy hood over wet asphalt. The hood, road film and puddles should keep distinct reflection strengths as the wet mask changes.
- Look through gaps in a roof at distant buildings and night lights. Compare `HiZOcclusion = 1` with count-only mode `2`. Set `HiZOccluderCategories = 0` under `[PERFORMANCE]` and reload with Ctrl+Shift+F10 to skip the grid for all consumers, including lights. Restore the default mask `1` and check for a new grid. After a GPU stall, only the newest readable grid from each batch should reach the CPU culling code.
- Drive past a painted car at grazing angles. Check the reflected normal map as its mip level changes and verify that metallic grain stays attached to the panel. The compact driver fallback retains isotropic mip selection and omits the second normal sample and paint grain.
- In checkerboard mode, track a moving vehicle across a glossy surface with enhanced upscaler inputs enabled. Compare FSR and DLSS at a normal resolution and one with a partial 8 × 8 tile. Watch the right and bottom edges, thin wires and transparent particles. Check reflections for alternating trails.
- Inspect road markings at a shallow angle with and without bit 1 of `RayTracingPerfDisable`. With ray counters enabled, compare `DXR decals per frame`. The culled count should be zero with the bit set. Unknown bounds always trigger traversal. Repeat while crossing a grid boundary.
- Look through closed refractive surfaces toward both the sky and opaque objects. Check silhouettes, partial alpha cutouts, overlapping boundaries and total internal reflection. Check a camera cut and a rapid lighting change for stale radiance.

## Volumetric light

Enable `RayTracedVolumeFog = 1` under `[REFLECTIONS]`. Textured signs follow `RayTracedEmissive` and the GI master switch. The moving sun shadow field follows the game's cloud shadow settings. It samples the same deck as deferred lighting on an 8 × 8 grid covering the projected 96 m fog volume.

With the volume enabled, `[REFLECTIONS] RayTracedVolumeLightBoost` adds direct scattering from headlamps, streetlights, signs and sun shafts. The default is 2.0, the range is 0–5, and 0 restores the previous response. Use **Ctrl+Shift+F10** after editing the value. Check the volume flag, boost and aerial extinction in PostFx.log. The boost leaves background extinction and ambient illumination unchanged. It applies to the camera and reflected segments with visibility data. The legacy and low-memory paths keep the previous response.

Compare `RayTracingLegacyFog = 0` and `1` under `[DEBUG]` with **Ctrl+Shift+F10**. This switches between the new volume and the original strongest-lamp integrator independently of the performance mask. The new path uses about 14.1 MiB for two GPU histories. It rechecks visibility after resampling. Reflections interpolate the previous volume at four points and recompute scattering for their own direction. Outside the previous view, after a cut or near a flashing light, they use the original pressure-dependent direct estimate.

Check overlapping headlights and a flashing emergency vehicle passing a coloured sign. Look for lingering red or blue fog in windows and on wet roads. Cross a shadow boundary in daylight and turn towards the sun. Compare total GPU time at similar budget pressure and use bit 1024 to time fog on the direct queue. With ray counters enabled, `DXR volume cache per frame` reports accepted reflected samples out of all attempted lookups, fresh lamp reservoirs and merged candidates. A cache hit can improve lighting even when the previous budget would have skipped a shadow ray.

## Comparing light, glass and water

Use the ASI and helper from the same package. Set `RayTracingQualityDisable` in `[DEBUG]` and reload with **Ctrl+Shift+F10**. Start at zero and add values to disable individual changes. A change discards history. Let the camera settle before comparing. Use 127 to disable the first seven additions. Use 262016 to disable the next eleven, or 262143 for both groups. Use 1835008 for the three scene and lighting changes below, or 2097151 for all three groups. Use 266338304 for the seven optimizations after `d3828603`, 1879048192 for their three visual extensions, or 2145386496 for both. The whole mask is 2147483647. Some variants share storage, dispatch geometry and compiled shader code. Use the actual `d3828603` package for a build comparison.

| Value | Disabled feature | Comparison |
| --- | --- | --- |
| 1 | Indirect light returned to probes, reflections and fog | With GI and `RayTracedProbes = 1`, put a coloured surface beside a pale wall and move it out of view. Check bounce colour, leakage through the wall and persistence after a camera cut. |
| 2 | Sun transmission into reflected vehicle interiors and tint from the dominant local light | Look from a bonnet through a second car towards the sun. At night, move a tinted window between a lamp and a wall. |
| 4 | Close reflection priority, reduced paint bias, tighter hit distance filtering and crease rejection on smooth checker fills | Inspect wipers, mirrors, trim and paint for detachment or self-intersections while turning slowly. With checker sampling active, follow a bright sign across a bonnet crease and check for alternating highlights or holes. |
| 8 | Finite radius of the strongest local lamp | Compare shadows at the foot of a post and farther away. Check for shimmer with history active. |
| 16 | Additional fog scattering | With nonlegacy volume fog, compare sun shafts and overlapping headlamps. Check that flashing lights leave no trail. |
| 32 | Variable water film on reflected surfaces | Stop the rain and compare drying across pavement and moving paint. |
| 64 | Spreading tracks and additional blast foam | Turn a fast boat, then inspect the old trajectory and a nearby explosion. Compare from the same distance. |
| 128 | Static triangle lighting cache | Turn away from a matte building on a wet street. Check the reflected wall and shadows from passing traffic. |
| 256 | Shared SSR coverage and confident boundary skips | Enable tile classification and SSR. Slowly turn past a car window and a puddle edge. At 853 × 533 and 857 × 537 check the last column and row against the direct path, including a one-pixel tile at the border. |
| 512 | Additional 4 × 4 sampling | Use adaptive rays and tiles under budget pressure. Look at distant rough surfaces and silhouettes. |
| 1024 | Main TLAS compaction | Keep specialised TLAS and GPU gathering enabled. Compare main instance counts, TLAS time and trace time by shop windows and vehicle lights. |
| 2048 | Earlier use of distant parent meshes | Under effect pressure, turn past buildings just outside the original view. Allow the static scene to refresh. |
| 4096 | Second GI segment and extra neighbour | Use diffuse GI and reservoirs in a coloured alley. Check light leaking through walls as vehicles pass. |
| 8192 | Glossy and close diffuse transfer | Compare the pavement next to a glossy car in sunlight. |
| 16384 | Paired spotlight visibility on primary surfaces and in fog | Move an obstruction across one side of a paired beam. Check the road and nonlegacy volumetric fog. |
| 32768 | Two glass displacements and reflected tint | Look through both side windows from the bonnet and rotate the camera. |
| 65536 | Sun focusing by nearby curved vehicle glass | Check the ground behind a windshield in sunlight. Move the glass from 2.5 to 3 m along the beam and check that focusing fades into ordinary transmission. Flat panes and a side probe hitting a different vehicle should retain ordinary transmission. |
| 131072 | Material-specific wet response | Compare masonry, cloth, paint and metal during rain and drying. |
| 262144 | Stable dynamic and static slots, including gap filling | Compare `DXR scene slots`, `DXR TLAS packing`, metadata uploads and scene CPU time while driving. |
| 524288 | Full-packet TLAS updates, capacity retention and the relative compaction threshold | Compare `DXR TLAS decisions`, rebuilds, updates, build and trace time with traffic at the instance cap. |
| 1048576 | One-frame surface lighting reuse | Enable adaptive GI and ray counters in the normal view. Compare `lighting skips`, diffuse traversal and surface shading while panning past sunlit walls and moving shadows. |
| 2097152 | Variance-guided GI | Enable adaptive GI and inspect `DXR adaptive GI per frame`. Check convergence on a wall and near moving shadows. |
| 4194304 | World-space sun blockers | Move around a building corner. Compare `world sun hits` and total shadow rays. |
| 8388608 | Paired diffuse queues | Enable deferred traversal and sorting. Compare diffuse time on sparse and dense streets. Each group can sort its two 8 × 8 tiles independently. |
| 16777216 | Plain opaque material path | Compare dry roads and masonry in coarse reflections and diffuse hits. Wet surfaces and custom materials retain their own paths. |
| 33554432 | Shared GI receiver data | Compare the combined surface time, including traversal. Inspect `DXR prepared receivers` for the allocation size. |
| 67108864 | Additional light cluster culling | Sweep a spotlight across a corner and check for abrupt light boundaries. Compare the surface time on a busy night street. |
| 134217728 | Adaptive pose priorities and weighted bone matching | Compare `DXR dynamic BLAS` in crowds, especially moving actors reflected in shop windows. The log counts repeated palette records merged before dispatch and packets where unchanged poses avoided mapping the upload buffer. |
| 268435456 | Off-screen indirect return and contact AO | Enable GI, probes and AO. Check colour near a bright wall and contact under wheels. |
| 536870912 | Paint, glass and sky refinements | Compare SSR and DXR from the hood facing sunlit traffic. Watch the windscreen, roof highlights and cloud tile boundaries. |
| 1073741824 | Directional volume refinements | With volume light boost enabled, check shafts under a bridge and a post crossing one headlamp. |

The shadow grid stores 32768 additional triangle hints in a 128 KiB ring. Each hint must pass a current opaque triangle intersection. Prepared receivers store the camera-relative position, normal and original diffuse ray direction at full precision. They use 36 bytes per half-resolution cell, about 8.8 MiB at 1280 × 800 or 17.8 MiB at 1080p. Allocation failure or quality bit 33554432 restores receiver decoding and ray generation during shading. Measure with the switch both ways on bandwidth-limited GPUs. The adapter checks poses at each scene submission up to 32 m, every two source frames out to 55 m and every four beyond. Objects behind the camera past 32 m also use a four-frame period so that reflected animations and shadows can advance. A missed phase is serviced at the next available submission. Check a walking figure behind the camera in a window reflection. The pose filter compares all matrices referenced by nonzero vertex weights. Car deformation still uses the full palette.

With `CarCloudReflectionsHalfResolution = 0` in `[PERFORMANCE]` the exterior vehicle map draws clouds at its full viewport size. The DXR sky uses a 1536 × 1536 FP16 map (18 MiB) and updates one 512 × 512 tile per continuous frame. Set the switch to 1 for the previous half-size vehicle clouds and a 768 × 768 map (4.5 MiB) with 256 × 256 tiles. Both cycles take nine frames. Water keeps its own `CloudReflectionsHalfResolution` setting.

Check cloud edges on a stationary hood and during a slow turn with DXR both on and off. With the camera still, force rain and then lightning. Their cloud bases and coverage match but the tops move by 200 metres. Expect a full refresh on the next cloud draw, then tiled updates. Repeat with a gradual transition and check that normal interpolation keeps the tiled path. Check for a full refresh after camera cuts. Use **Ctrl+Shift+F10** after each change, then again after a few seconds in daylight. In `CloudReflections`, compare `exterior vehicle cloud march` for the same car and camera. It reports the last successful vehicle pass before upscaling, even if water drew last. The separate DXR size can fall back to 1024, 768 or 512. With FSR dynamic resolution active, compare the full and tiled update counts against render size changes during an uninterrupted shot. Only the screen-space accumulation should restart on a resize. Quality mask 536870912 still selects 512. The SSR composite filters premultiplied colour and transmittance together using surface gloss and the allocated texel size.

Turn off RT reflections, then re-enable them. Repeat with `SSRIntensity` set to zero and restored. The next main fog pass with either input disabled releases the DXR cloud map. A temporary zero game reflection scale skips updates while keeping the allocation. The first update when enabled should cover the full map. Compare GPU time for steady tiles and full refreshes separately. The larger map adds 13.5 MiB and covers four times as many pixels per update.

With Physical Sky active, check the horizon, sunset tint, cloud highlights and fog before and after a camera cut. In `PbrSky`, `side table used` means a 1 × 108 FP32 pass supplies the reference radiance for each row of the 192 × 108 view. That path evaluates 20,844 sky integrals per refresh, including the extra pass. The inline fallback evaluates 41,472. Measure GPU time separately. Repeat after changing haze to exercise the multiple-scattering table.

Pan across the edge of a reflected matte facade at 20–35 m and beyond 35 m. Partial coverage in the screen irradiance cache keeps the same weight when a triangle or distant lighting entry becomes available or expires. The cached local estimate excludes the screen contribution.

Hold sunlight and ambient colour constant while changing only the horizon or zenith colour, then vary the interior blend. Inspect distant glass beyond 42 m for alternating old and new colours. A change of quantized lighting state should refresh both halves of the glass, invalidate cached radiance and raise probe update priority. Repeat when the pre-fog colour input becomes unavailable.

With a fixed camera, change a lamp radius from 40 to 80 m. Cells covered by both radii must refresh even if the light list stays identical. Changing only volumetric scattering leaves the surface key intact. Repeat with a window fill and an unpaired emissive window. Changes to pane height, emission strength or UV mapping must refresh affected cells.

The triangle cache reserves 2 MiB for static matte hits. It keys samples by triangle, material, world cell, view, normal and local light state. Road entries expire after three frames and other entries after ten. The GPU can remove storefront-only and emission-only records from the main TLAS when dedicated lists cover them and at least 128 records and 1/16 of the list can be removed. The CPU still provides exact sizes. Main compaction uses an additional 1 MiB of descriptor storage. Tile coverage takes eight bytes per 8 × 8 tile.

The producer sends a dynamic prefix and a static range. The helper keeps a separate physical order. When actor counts change, it first probes the shifted static index and checks the mesh, owner and position key. It fills holes from upload-only placements and missing BLAS with live descriptors from the end. The descriptor and shader metadata use the same dense ID. The next packet still matches against the original permutation. A prefix-only update requires a dense dynamic range.

After warmup, an unpacked main TLAS with at least 4096 instances can retain one additional 128-entry block on contraction. Unused descriptors point at live geometry with a zero mask. Refits still require compatible layouts and identical descriptor counts. Replacements above 1/16 or changes above half the scene still force a rebuild, as do the existing drift and refit limits. The exact-count adapter workaround keeps sequential packing.

Compare `DXR TLAS decisions` with `DXR TLAS packing` on a streaming route. The packing line counts gaps encountered while processing input, tail entries moved, high-churn rebuilds on packets with gaps and successful updates using the extra capacity. A reused static range is not scanned again. Check for missing traffic, incorrect materials, stale shadows and mirror trails when vehicles leave and reenter view. Compare GPU traversal cost as well as TLAS time since refits can affect traversal quality.

Half-resolution lighting, shadow and water history use the previous frame's rotated sample positions. Reprojection rejects pixels outside the active image before mapping to the nearest valid grid edge. With odd dimensions the final pair of centres can be just one pixel apart. The nearest and bilinear lighting reads share that coordinate.

In a capture, compare two consecutive frames with tiled DXR reflections enabled. The helper binds previous colour and geometry at u2 and u4 and the current pair at u3 and u5. The resources exchange roles each frame. The first inactive frame clears the guide, motion and current pair. The second clears the other pair. Further inactive frames clear just the shared output. A camera cut, resize, gap or renewed activity restarts this sequence. Check for alternating brightness as a reflective object enters an empty tile and after a camera cut.

Pan slowly across a bright window at each screen edge. Reflection, glass, layer and lighting history require both the unjittered projection and the previous raster lookup to stay inside the active image. A sample just beyond the edge cannot become valid again through jitter.

A motion vector saturated to one viewport signals disocclusion. Reject it before jitter can move the lookup onto the opposite edge. A missing or malformed motion vector allows camera reprojection for temporal filtering. It cannot authorize skipping a lighting or building shadow trace, using a stationary screen hit or borrowing a vehicle reflection from the environment map.

Follow a moving vehicle through a band of shadow and compare it with a stationary wall while panning. Lighting history and local lamp selection use the previous camera depth within one pixel of agreement with receiver motion. Larger disagreement uses current depth as an estimate because the motion texture stores only XY. Motion along the view axis remains ambiguous. The larger of screen speed and drift from the camera projection controls temporal persistence. Skipping the entire lighting trace requires both projections to remain in bounds and agree within a pixel.

Stable lighting reuse starts at 12 m and normally ends at 35 m. Adaptive GI can reuse one phase out to 50 m for low-variance surfaces outside penumbrae. Both ranges stop a metre before lighting starts to fade in either frame, allowing for camera travel. At full pressure this caps reuse at 34 m while stationary and 31 m after moving 3 m at the same pressure. Compare slow and rapid motion past a lit wall at 30–40 m with lighting reuse disabled and enabled. A five-frame pattern selects one phase below 0.5 pressure and two nonconsecutive phases at or above 0.5. Adaptive sampling also admits a second phase at low pressure on converged patches away from penumbrae. Reprojection, local light and caster hashes, depth, normals, luminance and short-term variance must pass. Check for one-frame lag at shadow boundaries. Debug views disable this path.

With `RayTracedTargetMs = 0`, DXR starts at 60% of the target frame interval (3–12 ms). Reloading unrelated settings preserves the learned target. The controller discards both extremes of each 30-sample scene window and reduces the target above 104% load. With at least 15 valid helper timings in that window, it limits reductions to 90% of measured DXR cost during overload and 96% when stable. This keeps the helper able to shed work under load and stops further pressure increases near the frame target. Upward corrections are limited to 0.5 ms per window. Missing DXR timings leave the scene controller active with a 3 ms floor.

FSR dynamic resolution and adaptive effects use the same trimmed scene window. Check a resize under load. Earlier timestamps must drop out and the next sampling window should start after the 1.5 s cooldown. Retired game targets can be released as soon as the GPU query completes. A failed resize should log the target and stage in RenderScale, retain the previous size and continue collecting effect and DXR timings. Repeated failures should produce at most one warning per ten seconds.

With FSR below its maximum input size, reload an unrelated INI option via Ctrl+Shift+F10. Check that the scale stays put until another timing window justifies a change. Disable dynamic resolution immediately after a resize. The helper should keep the larger input allocation while the old targets retire, then switch to fixed input mode once the scene returns to its maximum size. Check the HUD, scene depth and a subsequent display mode reset.

Check a busy street followed by a quiet view over several windows. The RenderScale log reports scene time, DXR time, sample coverage and target for one window in ten. After resolution and effect quality recover, expect gradual recovery below 96% load and faster recovery below 89%, up to 85% of the frame interval (minimum 3 ms). A positive target holds the requested milliseconds fixed for timing comparisons. The helper still adjusts pressure against that target.

The extra GI segment uses one in eight eligible proposals below 0.75 pressure. A fresh segment requires a static hit. Below 0.5 pressure, a validated previous probe can supply incident light on an off-screen wall. Other paths require a reliable screen sample. Its direction and distance share one word with the geometry term. Reuse checks both endpoints. Glossy links and paired headlamp shadows run below 0.6 pressure. The second glass displacement and the beam area estimate run below 0.35. These are bounded approximations.

Enable `RayTracingRayCounters` for a diagnostic run. In `DXR reuse per frame`, surface counts show hits and attempts. SSR edge and stable tile skips count additional ray eliminations. GI links show successful reconnections and fresh extension attempts separately. They can come from different frames. Disable counters for timing.

The 16 × 16 × 8 probe grid uses 4 m spacing and two 144 × 128 RGBA16F atlases. Each cell has a tag, six directional lobes and two packed depth-moment texels. Updates write one atlas while readers use the previous completed atlas. The sample index retains the old row offset so compact storage preserves the ray sequence. Check history at wrapped cells and across camera cuts. Repeated diffuse bounces converge over frames. A change in nearby lamps or moving casters raises update priority within the wave budget. The main and reflected fog paths approximate multiple scattering using the previous light field and a wider solar phase function.

With surface lighting enabled and world reflections disabled, classification covers 16 × 16 pixels per group and stores one word per 2 × 2 lighting cell. At a maximum of 1920 × 1080 the buffer uses 2,073,600 bytes. With reflections it uses 8,294,400 bytes. Toggle reflections during dynamic scaling and check the last row and column at odd input sizes through all four phases. Compare the `classify` time with counters disabled. For a separate coverage check, the early exit counter includes pixels skipped by the compact dispatch.

The helper keeps the aggregate `resolve` interval for comparison. `DXR resolve GPU avg ms` splits it into queue join and setup, shader dispatch, and output transitions. These timestamps measure direct-queue intervals, including dependencies. Inspect the split before attributing a change to the shader. With bit 65536 clear, each half-resolution cell checks only its own nine taps for activity and bright outliers. Flashes still use full-resolution receivers.

For timing, turn off `RayTracingRayCounters` and the lens inspection view. Check `DXR active paths` in the helper log. Compare total time with `RayTracingPerfDisable` at 0 and 1024. The latter runs fog and probes on the direct queue, which makes the individual timestamps meaningful. Compare 32 with 0 for material and directional sorting, 128 for GPU compaction and 8 for blocker reuse. Keep the same resolution and adaptive pressure.

## Checking DXR world startup

With RayTracedReflectionsBlasBudget set to 0, compare the helper’s startup adapter line with RayTracing.Budget when the scene first connects. Both should report the same local memory budget to within one MiB, even with multiple GPUs. Later usage reports can change during play. The chosen BLAS budget stays fixed for this helper. The automatic limits are 512, 768, 1024 and 1536 MiB, with steps at 6500, 10000 and 14000 MiB of local budget. A missing query uses 1024 MiB. Check a manual override after restarting and verify the same value in the scene log.

The first successful upscale can occur before any DXR pipeline has finished compiling. In the helper log, compare each `DXR driver begin` with its corresponding `DXR driver end`. The rendering thread reports ready pipelines separately.

Compare the first launch of a new shader package with a second launch on the same driver. For a stalled stage, save the last `DXR PSO` line between the begin and end markers. `LoadComputePipeline` looks up a cached pipeline, `CreateComputePipelineState` builds one and `StorePipeline` adds it to the library. An unmatched begin marker identifies an outstanding call. It cannot establish the cause of a device loss by itself.

A normal reflection startup requests only `TraceSorted`. With bit 32 of `RayTracingPerfDisable` set it requests only `Trace`. Toggle the bit during play and check that `DXR active paths` switches the sorted hits flag once the new pipeline is ready. A working pipeline stays active during the switch. If the driver rejects `TraceSorted` on a healthy device the helper tries `Trace` before reducing quality. When the adapter name contains RADV, the primary reflection shader uses DirectTrace with the full material model, ordinary lamp lists and no material sorting. Bit 32 therefore has no effect on that path.

During warmup the game collects the helper response before it queues the dependent output copy. The helper checks GPU completion and postpones optional GPU instance gathering until the requested pipelines are ready. The `DXR startup GPU complete` line marks the return to normal submission. For stalls, retain both Upscaler and UpscalerHelper logs including UpscalerHelperPrevious if present.

Surface lighting starts after `ResolveLighting` and the requested surface pipelines are ready. Reflection timings may appear earlier. Check `DXR driver begin` and `DXR driver end` for creation times. `DXR surface GPU avg ms` measures execution in the following order.

1. `TraceDiffuseHits` records diffuse GI intersections and marks skipped receivers.
2. `TraceSunShadows` runs when sun shadows are on and solar intensity is positive. It records visibility, glass absorption and the random state after disk sampling.
3. `TraceLocalShadows` handles local lights, storefronts and lamp reservoirs. It preserves the sun hint in the shared blocker word. The pipeline can warm up before the first eligible lamp appears. A frame containing only emergency flashes and ordinary fills skips this dispatch. Flash shadows still run at full resolution in the resolve pass.
4. `ShadeLighting` evaluates the diffuse bounce, combines direct shadows with ambient occlusion and emission, and updates history. `NoBounceLighting` performs the same composition without diffuse GI when GI is off, the lighting history or hit buffer is unavailable, or a GI pipeline fails on a working device.

Each half-resolution cell reserves 32 bytes for diffuse hits at u24. Ordinary static triangle hits write and read five words. Dynamic geometry, rigid materials and flake finishes keep the full eight words for object-space shading and motion. The inline query reads bit zero of the instance contribution and forwards it in bit 20 of the temporary hit tag. Check a moving vehicle against a static wall with CPU and GPU instance gathering, including an LOD transition.

A second texture at u25 allows the next frame to reconnect stored paths. If the pair exceeds 160 MiB or only the first allocation succeeds on a healthy device, look for `DXR diffuse GI hits only`. This mode keeps the fresh bounce and temporal lighting filter, skips reservoir resampling and reconstructs receivers without the optional 36-byte cache. At 5120×2880 the single texture takes 112.5 MiB. Check the first frame and subsequent frames for coloured light near a bright wall, then switch GI off and back on. The single texture must remain bound to u24 across frames.

Compare tiled lighting resolve against the direct path on a sky or wall with no nearby lighting changes. An empty 3×3 footprint can keep the source colour without reconstructing depth. Check mirror borders, refractive surfaces, fog, local flashes, shoreline bounce and spray over both water and land. Each must still appear over empty footprints. Check the first newly lit frame after a dark interval for residual light.

The direct passes use separate full-precision scratch buffers. The sun pass uses 24 bytes per half-resolution cell at u39 and the local pass uses 32 at u40. A drawn fill linked to a resident, emissive storefront pane needs another 24 at u41 for the native fill and area estimate. At 1280×800 the allocations are 5.9, 7.8 and 5.9 MiB before alignment. Each buffer is allocated on demand and retained across toggles until the targets retire. If allocation fails on a healthy device, the affected shadow pass is disabled for the current size. Failure of u41 alone keeps visibility-only storefront shadows. The expanded UAV table changes the root signature, so allow for a cold pipeline cache on the first launch.

Two lamps are ranked directly. Only a third eligible lamp can require local reservoirs. Until then the helper skips the two R32 buffers (3.9 MiB total at 1280×800), their clears and the local history swap. Window and outdoor fills use their own visibility path and do not count toward three. After a gap, local sampling starts fresh while unrelated histories retain their normal validity checks.

Check the last tenth of each secondary lighting range in motion. Glossy GI transfer fades over 4.5–5 m from the receiver to the bounce. Lamp tint fades over 18–20 m from the receiver to the lamp for primary shadows and along the reflected ray for secondary hits. Sunlight tint inside reflected vehicles fades over 21.6–24 m along the reflected ray. Watch for sudden colour changes while crossing these distances in both directions.

Check a daylight glass shadow, local lamps at night and moving cars with both passes active. Check flash shadows with no other lamps, then add a third ordinary lamp, remove it and bring it back with fog active. Toggle diffuse GI and verify that shadows and AO continue with `NoBounceLighting`. Check the first frame after a camera cut and inspect the right and bottom edges at odd resolutions. Compare the total surface time at the same camera and resolution. The final shading time includes composition and history. For surface materials check for `DXR receiver materials allocated`.

For a short frame trace enable both `UpscalerTimingLog` and `RayTracingRayCounters` under `[DEBUG]`. Match the game's `game_id` and DXVK `copy_id` with the helper's `DX12 gpu_id`. The GPU record appears when its command allocator is reused after fence completion. Tracing is available with DXR or frame generation. In the Evaluate record, `scene_ms` covers the initial transitions and DXR work, and `refine_ms` times enhanced motion and mask preparation with its reflection barriers. A negative value means refinement was absent. Their sum with absent stages counted as zero should match `inputs_ms`. Add `upscale_ms`, any `prepare_ms` and `tail_ms` (final barriers and copies) to recover `evaluate_ms`. Compare the same camera path with enhanced inputs on and off. Manual generation writes a second record, `DX12 generate_id`, for the same frame on the direct or compute queue. Each queue has its own tick rate and clock calibration. Use `generate_ms` for the SDK dispatch and `tail_ms` for the following transitions and optional Wine copy. A reset dispatch seeds history. AMD swap-chain callbacks stay in the presentation summary. The wait span includes queue submission overhead and any transitions before the first timestamp. Negative wait or Prepare times mean the marker or pass was absent. The extra marker runs only for traced frames.

For a device loss, compare the game's failed copy operation and frame number with the helper's device status and any DRED messages. A pipeline failure logged after the game stopped can reflect an earlier device loss. A confirmed `VK_ERROR_DEVICE_LOST` stops helper retries and G-buffer callbacks for that DXVK session. A configuration retry alone does not establish device loss. To check for stalls when streaming grass, enable `GpuGrassLog` under `[DEBUG]` and compare the wrap count and maximum lock time while driving through areas with grass.

The DRED summary reports query status, the number of inspected command lists and incomplete lists. Check for a page fault address and the first unfinished operation. The scene log reports the latest completion observed before failure alongside the last submitted fence. A resource allocation returning `DXGI_ERROR_DEVICE_REMOVED` can be the first call to observe an earlier failure. If a `DXR driver begin` has no matching end, check the last `DXR PSO` entry for that shader. It identifies the last attempted operation on the driver library or device (`LoadComputePipeline`, `CreateComputePipelineState` or `StorePipeline`). A library miss followed by creation is expected after a shader change. An outstanding pipeline request alone does not establish the cause of the loss.

Use the ASI and helper together from one package (upscaler protocol 40). With only lighting enabled the helper defers reflection pipelines. Enable reflections during play to test their first use. DirectTrace and CompactTrace use base-level cutout filtering for secondary shadow segments to limit shader size. Primary lighting and reflected surface hits still use the projected texture footprint. Distant shadows select the active geometry LOD during a single traversal.

If the process exits with code 3 while creating `TraceSorted`, `Trace` or `DirectTrace`, the game can restart it once using CompactTrace for the session. Look for `DXR recovery` followed by `DXR startup GPU complete` and regular `DXR GPU` timings. This fallback reduces secondary lighting detail in reflections. It preserves primary lighting and shadows when startup succeeds. A prior startup retry consumes the same allowance. An unrelated startup crash or another failure can still leave the session running with upscaling alone. A running helper and a nonzero upscaler time are insufficient to establish that DXR is active.

### Scene reset and RT toggles

Switch the diagnostic view, edit a light on a stationary camera and trigger a building swap. If the scene publisher revokes history, the current upscaler and frame generation preparation should restart together. Local TAA must drop its old colour too. These changes do not require a scene drain. Streaming a texture that clears only the radiance cache should preserve temporal history.

Load a second world after driving through a dense area. Compare `DXR scene reset` with the matching `Slow Evaluate` frame. A reset with `deferred 1` transfers old geometry and textures to a background job after the queues drain. `DXR scene background release` reports its separate duration. Geometry and texture times in the reset line then measure only work left on the frame thread.

Open the pause menu with frame generation enabled, then return to gameplay. The helper keeps the context and skips Prepare during the menu. The first frame after the gap resets both Prepare and generation, with no interpolation across the menu. The game checks elapsed time since the previous generation request before Prepare and again after copying the finished inputs. A gap of 250 ms or more forces a reset even with consecutive scene IDs and timing logs disabled. A direct back buffer retry through a staging texture keeps the original timestamp. A late cut between Evaluate and Present can still force a reset. Check both AMD pacing and manual generation. The generation diagnostic counts 300 requests for interpolation. The AMD display summary counts 300 presentations including frames shown without interpolation. Their reporting windows can differ.

The helper starts measuring pair age on receipt of Evaluate. Split a stall between scene processing before Prepare (140 ms) and the generation allocator or swap chain wait (120 ms). The pair should expire even though the logged Prepare interval is shorter than 250 ms. A stall of 250 ms before Prepare should reset Prepare itself. After the generation allocator wait, a pair at least 250 ms old must reset the SDK. Manual presentation should skip the generated copy and show the rendered frame once, including with deferred generation. This counts as a reset and should leave the next consecutive frame eligible for interpolation. With `HelperPresent = 2` a pair aged 250 ms or more after waiting for the swap chain and command allocator uses the same slot for the rendered frame alone. The presentation log counts these as expired. Under Wine, check that a manual reset runs the SDK and completes the output fence while skipping the copy from the private UAV into the shared generated texture. The generated-frame debug view and a v40 host with the original zeroed mapping still require that copy. With AMD pacing the dispatch callback rechecks the age and requests a reset. Both paths must release the submitted textures before the next game copy.

With `HelperPresent = 2`, hide the helper during the latency or allocator wait. Repeat during the second wait of a generated pair. The cancelled copy must leave the swap chain untouched and release its textures in queue order. Resume on the same swap chain and check that the first new frame does not wait a second time for a latency slot already acquired by the cancelled job.

Compare `HelperPresent = 0` with `FrameGenerationDeferred` set to 0 and 1, then `HelperPresent = 1` in a borderless window on Windows. Check HUD text, moving shadows, bright headlights in rain and the full viewport after a cut. A failed manual copy should leave a single rendered presentation. With FSR Balanced, compare sharpening with dynamic resolution off and on at the same scale.

For a similarity check use `HelperPresent = 0` and `FrameGenerationDebug = 2`. Inspect the comparison over 100 moving frames. A copy of the preceding image should have a ratio near zero to that image. A simple blend should have a ratio near zero to the average. Check one 64 × 120 readback per sampled frame and no generated image comparison across a cut or gap. Disable the flag before measuring pacing because this diagnostic waits for GPU readback.

For manual presentation enable the corner marker and compare SDR and HDR with sharpening on. Delay the rendered partner until after the next pre-HUD capture. Once the generated partner is shown, its target should rotate into capture duty without an allocation or copy. Check that the late frame still excludes HUD text from sharpening and retains its own paper white. If both partners are still pending, the fallback sharpens without a HUD mask. Check the saved format in `Targets` against the swap chain. A refused in-scene Present should restore the original image, retry once at the end of the frame, then keep subsequent presentations there. With a missed Present hook, the old pair should be discarded. Capture the next draw after a flip and compare its primary and secondary targets, depth, viewport and scissor. A failed restore should log the failure, stop interpolation temporarily and leave the next pair to start from a reset.

Start with `HelperPresent = 0`, `FrameGenerationPacing = 2` and `FrameGenerationDebug = 8`. Check the reported presentation positions against the aim during a drive. Disable generation, then switch to helper presentation and drive again. GPU pacing logs and new D3D9 timestamp allocations should stop. Return to manual pacing and verify timing resumes. With debug logging off, pacing modes 0 and 1 should allocate no pacing queries. For `HelperPresent = 2`, compare a delay of zero and 0.5 across cuts and window changes. With manual helper pacing, the reported CPU gap includes the latency slot and allocator waits for the rendered frame. If those waits consume the target gap, the helper should submit the rendered frame immediately. Check a delay near 250 ms after preparation as well. The next pair should start with fresh cadence. These CPU intervals do not measure display scanout.

For manual GPU pacing with logging off, check that only disjoint and checkpoint queries are issued. With 128 timestamps ready, finding both presentation positions should read at most 15 checkpoint values. Switch between immediate and deferred generation and verify the rendered frame aim changes from 0.5 to 0.7 with default delays. Reload an unrelated setting and check that the smoothed target survives. After a device reset or long pause, check that no earlier samples enter the new average. A failed timestamp query should switch to draw counts for two seconds without flushing the GPU.

Manual presentation measures age from the game’s Evaluate request. Split a stall between HUD rendering (150 ms) and the generated copy or comparison readback (110 ms). Together they should expire the pair even when both individual waits are under 250 ms. With a manual deferred pair waiting, pause for at least 250 ms and resume into a moving camera. Check that the first draw and the end-of-frame retry both discard stale frames. Repeat with a stall while filling the waiting frame or inside the late EndScene. A successful EndScene still needs a matching BeginScene. With immediate pacing, force a stall while copying or sharpening the generated image. The game should present the saved rendered image once, with its own HUD mask and paper white. Verify that the current scene and bindings are restored without an extra Present or a two-second retry delay. With similarity diagnostics enabled, a stalled readback must leave the rendered frame on screen. After a device reset or interrupted camera sequence the first valid frame should seed fresh motion history. A normal dynamic render-size adjustment keeps the scene clock running.

Cycle console gamma through off, Xenon and Cell with frame generation enabled. In SDR check that gradients retain the screen-space dither, including the first frame after a resize. Turning gamma off in SDR should retire the output texture and stop the `Display output` profiler pass. In HDR check the FP16 output pass alone, with no 8-bit dither. Compare the completed frame and the pre-HUD draw at the same pixel coordinates for each mode. Inspect taillights, the sky near the sun and dark gradients in motion. Change paper white and peak brightness, then reload `[HDR] RollOffStart` at 0, 0.8 and 1. Check that the HUD stays stable in both presentation paths. With gamma or HDR active, expect one copy from the scene into the output scratch texture and one draw directly into the pre-HUD texture before the HUD appears. The display pass reuses the scratch texture after the HUD. A capture failure should log `The frame before the HUD could not be captured`. A failed display pass or a change of output settings between draws should log `Could not match pre-HUD color processing` once and skip interpolation for that frame.

When the effective output curve changes between two captured frames, both Prepare and generation should reset once. The scene upscaler keeps its history. Compare the manual dispatch and AMD callback at the same HDR brightness. Both should receive scRGB with an upper luminance limit matching the shader, at least paper white. In SDR the HDR sliders have no effect on the transfer. With a fixed camera, change the gamma while the scene is visible and check that interpolation never blends the old and new gamma curves.

With DXVK and helper presentation, look for `direct DXVK back buffer` on a matching single-sample surface. Add 16 to `FrameGenerationDebug`, reload with Ctrl+Shift+F10 and check for `staged D3D9 copy`. Compare HUD edges, clouds on car paint and bright highlights in SDR and HDR. Remove the flag and reload again. Repeat after a resize. MSAA, format conversion and D3D9on12 use the staged path. After returning to direct presentation, the staging target can be released as soon as its last GPU copy finishes. Switch from manual presentation to the helper and verify that the generated and saved targets disappear. Disable generation to release the pre-HUD target too. Repeat during a resize and confirm that the first manual pair after switching back uses fresh targets.

Walk the player through headlights with mesh and vehicle box shadows enabled. Check clothing, head and limbs during motion and the first frame after a cut. Switch between the reflection, glass, contact, indirect light and skin debug views during a resize, then return to normal rendering. Only views that use the overlay should retain its FP16 target (7.8 MiB at a 1280 × 800 render size).

With only RT shadows or fog active, verify that both game-side `DXR reflection targets` show 0.00 MiB and the lighting still updates. Enable RT reflections at a render size of 1280 × 800. Expect 7.81 MiB for the world and 1.95 MiB for storefronts. Reload `[REFLECTIONS] RayTracedGlassBlend = 0` and check that only the storefront target retires after the last copy. Restore the blend, resize, then toggle reflections while keeping RT lighting enabled. Check for fresh reflections and uninterrupted shadows after each change. Repeat with RT water alone.

Compare the helper's `DXR shared textures` line at the same maximum render size. Turning off world reflections while retaining sun shadows releases the shared world output, storefront output, SSR mask, environment map and pre-fog scene. This is about 20.0 MiB of shared texels at 1280 × 800 before allocation padding. The six full-size private RGBA16F reflection textures account for another 46.9 MiB if already allocated. Wine also uses private output copies. Check FSR with only reflections active in a scene without a lighting composite. Its two RG16F lighting histories can retire after 60 unlit evaluations.

For repeated configurations at the same dimensions, check `Configure after frame` in the game log. The changed mask compares requested flags before negotiation. Check bit 13 for water, 14 for omitted world reflections, 15 for omitted pre-fog colour and 16 for omitted material IDs. Walking away from water or switching screen-space coverage alone should leave the configuration intact.

With only `RayTracedWaterCaustics` enabled, compare a sunlit hull or quay with the same surface beside shaded water. Pan at swimmer height and from the deck. Check the transition at the waterline, the screen edge and the last row of an odd-sized target. The shimmer should follow the waves and fade with height. Dry pavement and flat water should gain no light. Repeat with water shadows on and verify that shallow underwater caustics still work.

The adapter supplies `Packet::WaterMap.eyeHeight` in metres above the raster guide plane after any grid update. Zero disables the above-water effect for older captures. Resolve projects receivers up to 2.4 m above the plane and within 24 m of the eye back onto visible water. It samples wave normals and reuses the current water pass's sun visibility. This uses no additional rays or render targets. Off-screen water cannot contribute, and occlusion between the water and the receiver is approximate.

In an Evaluate capture, check the secondary colour at t10. A valid pre-fog capture supplies it. With that input missing, t10 and t2 refer to the same HDR scene. The storefront path still requires a genuine pre-fog capture and the late ticker still samples t2.

With RT diffuse GI alone and SSR and SSGI off, inspect a parked car against the pavement, then drive past it. Check the paint outline for borrowed light and watch an on-screen bounce through fog. Toggle SSR and check that the bounce retains the same pre-fog source. In a capture, fog alone should need neither material IDs nor diffuse albedo. Water shadows, refraction and caustics without water reflections should not transfer the pre-fog scene to the helper.

Switch from FSR or DLAA to local TAA with all RT effects off. Resume gameplay and check for one `Local rendering` release in each log and a helper memory report. The game should present locally, with no helper image left over it. Switch back to the upscaler and check that generation starts with a reset. Repeat with native RT enabled. In that case the helper should keep the scene and switch to Native DXR without generating frames. Pausing by itself should keep the active configuration.

Toggle RT off and back on while FSR and frame generation stay enabled. Check `Configure teardown` for presentation, GPU queues, contexts and DXR time. `DXR scene shutdown` isolates removal of the scene itself. Expect synchronous release when a previous job is still running, the adapter budget is unknown or the headroom is below the old geometry, texture, attribute and pending release sizes plus 256 MiB. Compare peak local memory usage and the first few frames of the next scene as well as the reset duration.

For G-buffer depth, compare the same view at native resolution with temporal AA enabled and disabled. Look for `G-buffer end depth from motion` and `G-buffer end depth copy` in the SSR trace. Check depth on a flat wall away from jittered edges, then switch FSR scales and inspect wet roads and occlusion during camera cuts. In the profiler compare the sum of motion vectors and depth copy. The combined path should have no separate G-buffer depth copy.

For the shader changes, compare `classify` and `shading and history` on the same camera path with ray counters off. Inspect thin moving objects, reactive paint, camera cuts and partial tiles at odd resolutions. In a separate run with counters enabled, compare the number of confirmed camera hits, planar reuses and accepted GI links.

## Shader source map

`source/helper/dxrreflections.hlsl` declares the shared bindings and includes the pass implementations in dependency order. `compile_shaders.ps1` selects the entry points and variants. The following modules share the `dxr` prefix and `.hlsli` extension.

| Area | Modules |
| --- | --- |
| Flags, buffer layouts and sampling | `flags`, `instance`, `mis`, `textures` |
| Materials, emission and optical layers | `material`, `decal`, `emission`, `transmission`, `layers`, `media` |
| Lighting of secondary hits | `lights`, `direct`, `shading`, `radiance` |
| Receiver selection and reflections | `classify`, `gbuffer`, `trace`, `reflectionfilter` |
| Surface lighting | `lightinghistory`, `shadow`, `locallights`, `gi`, `lighting` |
| Probes, atmosphere, water and final composition | `probes`, `fog`, `volume`, `water`, `resolve` |

`upscaleinputs.hlsl` prepares the upscaler textures in a separate dispatch. For a missing smooth reflection, `FillReflection` chooses the nearest matching rigid hit among the rays that contributed colour. Until `Temporal` writes the new geometry, that pixel in the destination history holds the selected displacement or zero. `Temporal` exports previous minus current UV from the same projection it uses for static and rigid mirror hits. A moving object without a matching displacement exports zero confidence. Follow a car across wet paint with checkerboard and adaptive 2×2 sampling, then repeat with two vehicles crossing at different distances. Check the reflected contours for alternating trails in both rendered and generated frames. Sky motion uses direction only. For roughness below 0.25 the exported confidence falls linearly from one to zero. The upscaler inverts that ramp to recover the effective gloss of a coated receiver, retaining higher native gloss on mirrors. Check a lateral pan past a window for trails on the reflected building and stability of the frame around it. Camera cuts and debug views skip this export. Check railings, wires and the edges of the active render rectangle with enhanced motion enabled. A single foreground neighbour at a screen edge should never borrow a second vote from outside the frame. Follow a reflection along a sloping wet road. Small depth changes within the motion dilation tolerance should keep reflection motion active. A foreground edge or thin wire should retain its own motion. Pan a wire past a nearer object at the side of the screen and through a corner. Only visible neighbours vote on whether the wire is in front.

With enhanced FSR masks, pan a transparency edge across a highlight brightened or shadowed by DXR. The mask should follow the final HDR colour entering FSR, including while lighting history allocation is retrying. Without a lit composite the original scene still supplies the highlight.

Check a rapid camera roll and a slow bank with the forward direction held steady. A single rotation beyond 60 degrees around any axis should restart TAA, upscaling and frame generation. A gradual turn should keep history even if the total roll exceeds 60 degrees across many frames.

With FSR dynamic resolution, pan past a changing light while the render scale steps down and back up. The reactive mask compares consecutive lighting contributions in the previous active rectangle. It scales the unjittered position before adding the previous raster offset in pixels. Drive towards an illuminated wall and check the same lighting change while moving with a vehicle. The mask stores reciprocal view depth in its existing second channel. It corrects depth for camera movement when projected and measured motion agree within one current render pixel. Independent motion keeps the comparison in view space. Check the right and bottom edges for stale lighting from the allocation padding. Camera cuts and gaps in lit frames still discard the comparison.

When native DXR has no colour output or an SDK evaluation fails, matching render and display sizes allow a direct FP16 scene copy to the shared output. This bypasses the private Wine UAV and its copy. A smaller active image still needs the spatial shader, including after a dynamic resolution change. A native request for side outputs alone leaves the shared colour untouched. Check these transitions for black frames during initial scene setup.

For DLSS without DXR targets the host allows the helper to omit the shared R16F transparency mask via `OptionalReactive`. Older v40 hosts still get the handle. FSR and DXR keep the mask even when individual frames have no transparent pixels. The host checks the returned allocation before submitting a copy or setting `HasReactive`.

The helper reserves the upscaler and interpolation contexts and their shared textures before optional motion refinement. If either enhanced FSR mask is unavailable, the helper keeps refined motion for both passes and passes through the game's transparency mask when available. For either the FSR mask pair or the lighting history pair, an out-of-memory error starts retries after 2 seconds, doubling the interval up to 60 seconds. Each retry checks the local DXGI budget when available. Mask recovery delays lighting allocation to account for the new usage. Check for `Enhanced FSR masks restored` and `Lighting history restored` in the helper log. Only consecutive lit frames can compare lighting after recovery. Other allocation failures disable the affected pair until reconfiguration. If motion itself is unavailable both passes use the original motion vectors.

The helper logs local DXGI usage and budget with its 300-frame GPU averages. These samples cover the helper process only and can miss allocation peaks between reports. For AMD presentation, compare accepted generation requests with SDK callback dispatches. Successful dispatches, resets and failures are separate counts. They measure work submitted to the SDK and cannot confirm the number of frames actually displayed.

A failed interpolation preparation, AMD callback dispatch or generated output copy suspends interpolation for two seconds. Check that the rendered frame continues to appear and that the first successful interpolation after recovery resets history. A failure of Present itself still hands presentation back to the game. Compare menu entry, returning to gameplay and a camera cut with both helper pacing modes.

If the debug server still responds but frames have stopped, request a short CPU profile with `{"cmd":"cpu_profile","seconds":2,"rate":80,"threads":4,"spike_ms":0,"include_waits":1}`. The report lists the last known main and render thread IDs and includes their stacks even below the usual CPU threshold. Zero means that the corresponding frame callback has not run. A sleeping thread alone cannot distinguish a pause from a stalled frame. Compare both stacks with the last completed helper stage and the timestamps in the logs.

## Comparing DXR costs on one build

Use normal gameplay rendering. Keep the camera, resolution, graphics settings, traffic and weather as similar as possible. Let pipelines and histories warm up. In `[DEBUG]`, change `RayTracingPerfDisable` and reload with **Ctrl+Shift+F10**. Each active bit disables a path. Add the values to combine them. The default is 0. Use 27 to disable the first four paths, 2016 for the second batch, 6144 for the third batch, 57344 for the fourth batch, 458752 for the fifth batch, 3670016 for the sixth batch, 29360128 for the seventh batch, 234881024 for the eighth batch, 805306368 for the ninth batch, 1073741824 for texture slot reuse or 2147483647 for all selectable paths. These masks retain the common shader refactoring. Both runs share the same metadata layout and SSR fix.

| Value | Path disabled | Check in UpscalerHelper.log |
| --- | --- | --- |
| 1 | Empty glass, emitter and decal segment rejection and spatial grouping of local reflection sprites | Empty segments, `DXR decals per frame`, trace time and composite time with more than eight sprites |
| 2 | Compact glass and emitter TLAS | Subset counts, TLAS build and trace time |
| 4 | Reserved | Ignored in existing masks. |
| 8 | Sun, primary local light (including the reservoir sample), storefront and cross-frame secondary blocker reuse | Compare DXR sun segments, verified opaque blockers, traversals and surface time in daylight with local lights off to isolate sun reuse |
| 16 | Overlapping scene scans, sparse metadata spans and full-packet TLAS reuse | Scene CPU, allocator wait, upload KiB and TLAS counts |
| 32 | Reflection material queues and diffuse ray octant sorting within 8×8 tiles | To isolate diffuse sorting, compare surface time with diffuse GI and reservoirs enabled and reflections off. Compare trace time on wet roads for reflections. |
| 64 | Separate shadow TLAS | Shadow instance count, TLAS build and surface time |
| 128 | GPU descriptor gathering, including the shadow TLAS | GPU gather, scene CPU, upload KiB and build time |
| 256 | Second strongest local lamp blocker reuse | Verified blockers with bit 8 clear, especially at night |
| 512 | Shared 3D lamp masks and secondary shadow hints | Shared light grid, trace including grid build, surface and total |
| 1024 | Concurrent fog and probe updates | Async fog, async probes, total and resolve including the queue wait |
| 2048 | Reuse of subset block offsets, GPU lists and unchanged specialised TLAS | Subset reuse counts, instance upload KiB, scene CPU and TLAS time |
| 4096 | Sparse lamp masks, dense per-lamp masks in tree order, clustered primary selection and per-lamp shadow filtering in both orders | Trace including grid build, surface and total with bit 512 clear in a night scene with at least 64 lamps and more than 48 in one 24 m cell |
| 8192 | Fog lamp masks by cell and height, including empty slab rejection | Fog, trace for reflected air and total in a street with many lamps |
| 16384 | Verified lamp blockers and parallel sun segments along a fog column | Volume shadow segments and avoided traversals with ray counters on |
| 32768 | Hardware trilinear filtering of the fog volume | Resolve and total at native resolution |
| 65536 | Shared half-resolution lighting samples and tile activity checks | Resolve, total and p95 with surface lighting active. Check dark interiors, water edges and flashes. |
| 131072 | Selective reflection borders and shared decoded normals | Filter on glossy cars and wet asphalt |
| 262144 | Shared temporal samples and skipping unused neighbourhood statistics | Temporal on moving vehicles and after camera cuts |
| 524288 | Indexed matching of reordered instances and previous transforms | Scene CPU, game DXR.Publish scope and RayTracing transfer counts |
| 1048576 | Reuse of static visibility columns | Static visibility rebuilds and hits with bit 1 clear |
| 2097152 | Batched skinning, packed attribute uploads and combined vertex read states | Pose staging ranges, transitions avoided, GPU uploads and BLAS time |
| 4194304 | Reusable mesh membership, pose checks and static BLAS lookups | Compare DXR.Publish, scene CPU time and the instances stage on full packets with repeated meshes. With the optimization on, check the hit fraction in `DXR static mesh lookups`. |
| 8388608 | Per-buffer tracking of changed instance descriptors | Instance KiB in DXR scene upload per build, including subset lists |
| 16777216 | Reuse of emitter sampling data and partial triangle uploads | Compare full uploads with copies through the highest referenced triangle. Move from many signs to one, then none, and back across all frame slots. Check both fog and surface emission. |
| 33554432 | Skip diffuse proposal weights on emitter misses | Surface time near illuminated signs and on open streets |
| 67108864 | Skip initial clears of valid lighting cells | Surface time with nearby geometry filling the screen |
| 134217728 | Reuse matching lighting history taps and skip zero weights | Surface time with motion and at rest |
| 268435456 | Static row, slot and visibility reuse across full packets | Static visibility rebuilds and hits with bits 1 and 1048576 clear |
| 536870912 | Reuse of transformed emitter triangles | DXR emitter geometry rebuilds and full packets reused |
| 1073741824 | In-packet texture slot reuse | Game DXR.Publish time and texture slot hits in RayTracing.Transfers |

Compare 0 and 8 near a lit storefront with local shadows enabled. Move past a pillar in front of the window and check penumbra edges. The local shadow counters include segments to textured panes and window fills. A verified blocker saves one traversal. This switch also controls the two dominant lamp hints.

Compare 0 and 1073741824 on a route with repeated vehicles, storefronts and buildings. Use RayTracingSceneLog to check the full packet count and the fraction of texture requests satisfied by the packet cache when enabled. Approach and leave a detailed surface to check promotions, including vehicle lenses and paint. Both runs share the BLAS membership tracking and combined texture header reads.

Compare 0 and 805306368 on a busy street with animated signs. Keep the camera still while traffic changes, then move across several blocks. Check glass and sign visibility, scene CPU time and both reuse counters. Dynamic bounds update every packet. Sign brightness and animation still update independently of geometry. The paint lighting correction stays enabled in both runs.

Compare 0 and 234881024 with lighting history, diffuse GI and emissive lighting enabled. Use the same camera and compare surface time, diffuse traversal and total DXR p95 over several 300-frame samples at similar budget pressure. Check moving headlights, signs, water edges, distant silhouettes and the first frames after a camera cut. Both modes trace the diffuse emitter query before the guided query and combine fast history writes into one final store.

`DXR TLAS work` counts main TLAS updates avoided when only separate pane or emitter instances change, GPU gathers avoided for in-place pose refits, and shadow TLAS refits. Check these counters on a busy street with GPU gathering active. A compact main list excludes special-only instances. Thin surfaces and decal layers still participate in the main list. Shadow refits require a stable layout and a main TLAS refit, with a rebuild after at most 64 consecutive shadow refits. Quality bit 524288 disables shadow refits.

Compare 0 and 29360128 over the same drive, including a stop by illuminated signs and a transition to a street without signs. Check moving vehicles, pedestrians and light from signs after a camera cut and world reload. Descriptor uploads merge adjacent blocks of 64 records. Each frame buffer can skip a 52 KiB copy when its emitter data is current. The comparison retains version bookkeeping.

Compare 0 and 3670016 after startup on a busy street. Pass repeated vehicle models and animated pedestrians, turn the camera to reorder objects and cross several intersections. Check glass and moving headlight reflections. Static visibility is rebuilt when the static bounds or grid origin change. With bit 268435456 set, every full packet rebuilds it. Moving bounds are applied every frame. With RayTracingSceneLog enabled, compare successful remaps against attempts in the game log. Pose staging counts represent unused upload ranges removed. GPU copies of the normals still occur. Each mesh adopts the selected read state on its next pose update.

Compare 0 and 458752 at the same render resolution. Check bright window edges, water boundaries, checkerboard motion on the hood and the right and bottom edges at resolutions that are not multiples of eight. Look for seams every eight pixels. Include a mostly empty sky view to measure tile loading overhead. Both paths use one composite write per pixel and skip diffuse outlier statistics when neither GI nor emissive lighting needs them. These switches compare the sampling paths within the same shaders, so shared memory reservations remain in both modes.

For diffuse colour transfer, face the narrow wall between the window and the projecting red sign on sw10_temp1new near (-1082.7, 1013.2, 14.3). Compare a sunny frame with both GI paths disabled, SSGI alone, diffuse DXR alone and the full RT lighting group. Hold exposure and camera steady, let histories settle, and compare several frames using the same wall patch. The red channel should increase more than green on the wall facing the sign. Repeat on a neutral facade and look for isolated bright specks during a pan. The diffuse limiter uses the mean of peak and luminance for the incident light and the reservoir gain. Neutral highlights retain the original limit. The spatial and temporal outlier filters still use the peak channel.

For emissive noise, face the plaster wall beside the notices in the Westdyke hospital corridor. Compare the RT global illumination group off, emissive lighting alone, and the full group. Hold the camera still for several frames, pan past the notices, then stop. Compare the maximum per-pixel brightness change on the same plain wall patch and count pixels changing by more than 12 of 255 levels. Check for bright specks and lingering trails in both resolve paths. Also check that steady pools of light around real signs and windows remain visible. The spatial filter limits isolated positive peaks in both history lengths when neighbouring samples support a lower level.

Compare 0 and 57344 with volumetric fog active. Use 1024 and 58368 to time integration on the direct queue. Check daylight shadows under an overpass and headlight beams at night. Move up a ramp through the lamp height range and check sky edges while the adaptive budget changes. Both filter paths read the same 160 × 90 × 33 FP16 volume. The hardware sampler can round interpolation weights differently from the manual eight reads. Compare 0 and 32768 to isolate that difference. The fourth batch shares the new 3D resource layout even with all three switches off.

To isolate the third batch, compare 0 against 6144. Rotate the camera from a stationary car, then drive through traffic. Check that moving panes, headlights and their shadows track each car. A packet can reuse block offsets while transforms change. The GPU still gathers current transforms before rebuilding affected structures. For the lighting comparison, use a night scene with many lamps and look for changes in the brightest two lights and window shadows. The sparse grid skips empty blocks of 32 lights in submission order.

Check the active paths and specialised TLAS lines after warmup. Sorting requires the full reflection shader. The CPU maintains three counts per block of 64 descriptors for DXR build sizes. The GPU classifies and compacts instances in source order for at least 256 pane/emitter entries or a separate shadow TLAS. Subsets require 512 scene instances. Shadow acceleration requires at least one eighth of instances to be excluded by the world mask. Compare 64 against 192 to isolate descriptor gathering. The light grid requires at least eight lights and reflections or diffuse GI. Dense clusters expand overlapping tree leaves into per-lamp masks on the GPU. They keep depth-first order and fall back to the original tree walk outside the grid. Each cached triangle is tested against the current segment before skipping a hardware query. The shared grid keeps one sun and one lamp triangle per cell across frames while the grid stays aligned. Compare `DXR secondary shadow grid per frame` with bit 8 clear and set, bit 512 clear and primary shadows off to isolate temporal reuse. The counters include within-frame hits.

With `ReflectionsHalfRate=1` the host can reuse the previous environment transfer for the same capture. Check the DXVK or D3D9on12 input copies outdoors. A retained 256×256 FP16 map skips one 512 KiB copy while the helper still receives the current age and projection. Verify a fresh copy after a reset, reconfiguration or missing guide, even if the cached game capture is already one frame old.

When probes and world reflections share the environment map, the direct queue must transition it to shader read before signalling the compute queue. In a GPU capture check the game input wait, input barriers, ready signal, overlapping probe and reflection dispatches, compute completion wait and return to COMMON in that order. Compare with bit 1024 set. A discarded SDK frame must skip the input barriers along with the discarded DXR lists.

Fog can overlap on the compute queue when ray counters are off. In this mode the direct queue fog interval excludes integration. Any remaining wait appears in resolve. Use total frame time to evaluate overlap, including with frame generation active. Scene View bypasses the normal passes.

Check the logged mask first. Allow at least one full 300-frame window after warmup. Compare average GPU time, p95, budget pressure and game frame time. The traversal timer is included in surface time. Scene build costs are logged separately. Repeat with `RayTracingRayCounters = 1` to investigate query counts. Keep counters off for timing runs. Restore the mask to 0 afterwards.

Look across the hood at a sloping windscreen with a bright façade reflected in the glass. Pan slowly up and down and watch for horizontal steps that stick to screen rows. Repeat with DXR adaptive sampling under load, then with SSR alone. Compare the pane against the roof pillars and check that the rear window heater lines stay attached to the glass.

For SSR, compare the windshield contour on the hood at both SSR quality levels in still frames and motion. Check the glass against an opaque pillar, another car and empty sky. Debug view 3 shows forward glass hits in yellow. Camera cuts should drop invalid replay history.

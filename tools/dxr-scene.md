# DXR scene editing and validation

See the [independent camera lighting plan](dxr-lighting-plan.md) for implementation progress and validation.

Use the ASI and helper from the same package (scene protocol 51). The editor works while the game is collecting a DXR scene. Live scene edits affect DXR. Startup PBR rules also affect supported deferred materials.

See [RenderScene recording and offline replay](scene-replay.md) for recording a GTA IV sequence, opening it without the game and comparing material overrides.

See the [adapter coverage audit](dxr-adapter-audit.md) for a comparison with the GTA IV RTX Remix bridge, outstanding gaps and validation scenes.

## Independent camera sampling

In `[DEBUG]`, add these values for `RayTracingCameraSampling` in modes 21 and 22. The default is 95. Zero disables the six sampling features and keeps the new dispatch and cascade policies. Changing the mask invalidates camera history and starts a new timing window.

| Value | Effect | Full census counters |
| --- | --- | --- |
| 1 | Resample local lights on static rough nonmetallic receivers with NRD. Moving, glossy and foliage receivers retain their ranked lights. | `ris_primary` |
| 2 | Sample one ordinary light or shadowed fill on a diffuse continuation. PT reflections keep the dominant lamp and sample one additional shadowed lamp from the remaining ranks. | `ris_secondary` |
| 4 | In dense clusters draw six primary or three secondary candidates for enabled estimators. Sparse clusters keep their existing enumeration. | `tree_receivers`, `tree_draws` |
| 8 | Detect motion at shadow hits on static receivers. Refresh the affected samples and reject stale denoiser history. Requires direct history buffers. | `shadow_moving`, `shadow_refresh` |
| 16 | Reproject an opaque reflected endpoint on the sharp clearcoat layer. | `film_guides`, `film_reused` |
| 64 | With valid PT and NRD history, use Russian roulette for weak diffuse-to-diffuse second segments on static matte surfaces. Keep at least half the eligible samples in expectation and compensate surviving weights. | `pt_diffuse_eligible`, `pt_diffuse_skipped` |
| 128 | Keep intersection and lighting together for the second PT segment. | `second_ms` |
| 256 | Keep intersection and lighting together for clearcoat. Screen and world lighting reuse have separate switches. | `film_ms` |
| 512 | Trace the solar disk inside primary shading. | `direct_ms` |
| 1024 | Keep distant cascades active and allow simultaneous rebuilds. | `sun_mask`, `sun_dormant` |
| 2048 | Use full instance and texture hashes instead of static depth caster keys. | `sun_changed_keys`, `sun_rebuilt` |
| 4096 | Disable one-frame lighting reuse for reflected surfaces. | `film_world_candidates`, `film_world_hits` |
| 8192 | Keep intersection and shading together for both first-bounce lobes. | `diffuse_or_unified_ms`, `glossy_ms` |
| 16384 | Limit clearcoat history to the original 65,536 entries per generation. | `film_slots`, `film_collisions` |
| 32768 | Disable GI reservoirs while preserving direct history. | `gi_fresh`, `gi_above_legacy` |
| 65536 | Bypass diffuse world caching while preserving probes and reflected lighting. | `lookup`, `world_hits` |
| 131072 | Bypass the screen lookup for both diffuse and clearcoat. | `screen_hits`, `film_reuse` |
| 262144 | Disable bracketing and neighbour blending in diffuse cache lookups. | `interpolated`, `lookup` |
| 524288 | Check every ordinary reflected lamp in PT using the reference visibility test. | `glossy_queries`, `reflected_dominant`, `reflected_tail` |
| 1048576 | Use measured irradiance agreement and refresh local keys after interrupted lighting or occlusion. | `world_trusted`, `world_uncertain`, `world_changed` |
| 2097152 | Adapt spatial GI candidates using validated temporal variation. | `gi_taps`, `gi_reduced`, `gi_trace`, `gi_failed`, `gi_connected` |
| 4194304 | Broaden secondary PT highlights after a diffuse event. | `regularized_glossy` |
| 8388608 | Retest recent opaque blockers for sampled primary lamps. | `lamp_hint_test`, `lamp_hint_hit`, `lamp_hint_store`, `lamp_hint_expired` |
| 16777216 | Guide light-tree and sparse primary proposals using blocker history. | `lamp_pair`, `lamp_retry`, `lamp_discount` |
| 33554432 | Reduce spatial DI reads after repeated agreement with the fresh light tail. | `di_taps`, `di_accepted`, `di_reduced`, `di_remapped` |
| 67108864 | Adjust diffuse updates to GI variation on matte receivers. | `rate_full`, `rate_half`, `rate_quarter`, `rate_deferred` |
| 134217728 | Probe a second irradiance slot on misses within the same memory budget. | `world_second_probe`, `world_second_hit`, `world_second_write`, `world_sparse_hit`, `world_second_tag` |
| 268435456 | Use larger plane-restricted irradiance cells on broad distant hits. | `world_2m`, `world_4m`, `world_parent_test`, `world_parent_hit` |
| 536870912 | Use scrambled Sobol pairs for camera path segments and the primary solar disk. | `sobol_path`, `sobol_sun` |
| 1073741824 | Use vector blue noise for camera rays and the solar disk. Combine with Sobol for later segments. | `blue_path`, `blue_sun` |
| 2147483648 | Use original coplanar meshes for wide first glossy rays when detail pages are active. | `rough_parent_ray`, `detailed_glossy_ray` |

With 1048576 enabled the diffuse world cache tracks zero to seven levels of agreement. A fresh entry starts at one. Strong disagreement replaces the current estimate and forces another evaluation at the next visit. Only scores of two or higher can supply neighbour taps or replace a continuation. Four or higher allows one extra frame up to the seven-frame age limit. `world_trusted` counts exact matches with scores of four or higher, `world_uncertain` counts denied secondary reads and `world_changed` counts strong disagreement on refresh. Use the same camera target and profile flags for both runs.

With 2097152, three stable transitions between fresh GI observations allow one temporal and one spatial proposal. At camera load level 4 or higher, a zero variation score allows just the temporal proposal. Every fourth phase restores all four proposals. Missing history, cached lighting, large changes and saturated highlights keep the full search. Compare `gi_reduced` against eligible cells and `gi_failed` against `gi_trace`.

With 4194304, PT raises base roughness to at least 0.18 on segment two and 0.28 on segment three immediately after diffuse scattering. It preserves roughness up to 0.065, vehicle surfaces, flakes and coatings. The change is deliberately biased. Keep it off for reference renders.

With 8388608, sampled primary lighting can reuse a recent static opaque blocker for up to three subsequent frames. It requires direct history, NRD and direct sampling (bit 1). The shader intersects the current triangle with the current ray after reprojection and lamp remapping. It never caches a clear path. Maps keep priority. Compare `lamp_hint_hit` with `lamp_hint_test`, `primary_queries` and direct GPU time.

With 16777216, the same history guides primary sampling independently of the shadow shortcut. In a tree leaf each pair containing the previous blocked lamp uses probabilities 1/4 and 3/4 with inverse probability correction. Sparse enumeration reduces its RIS target to 1/4 and preserves actual attenuation. All selected lamps still need current visibility. Compare 95, 8388703, 16777311 and 25165919 to isolate both effects. Check `lamp_pair`, `lamp_retry`, `lamp_discount`, linear local lighting and total time.

With 33554432, the ranked primary light tail can skip three spatial DI reads after three temporal estimates agree with current power within 10%. This uses direct history and blocker tracking (bit 8). One quarter of phases always read the neighbours. Inspect `di_reduced`, `di_taps`, `di_accepted` and `di_remapped`. The final selected connection still tests current visibility. Sampled primary RIS has its own blocker history and does not use this DI tail.

With 67108864, compact NRD cameras use measured GI variation to schedule full, half or quarter updates on dry static matte geometry. This requires adaptive rays, direct history, moving shadow tracking and GI reservoirs. The experiment collects variation independently of 2097152. At camera load 6 or higher, Hybrid can defer one rotating owner update beyond 20 m only with stable lighting and valid same-pixel history. PT keeps that owner due. `rate_full`, `rate_half` and `rate_quarter` count schedule choices before overrides. `rate_deferred` counts actual owner holds. Compare total GPU cost as noisy areas can gain rays.

A first unsaturated observation keeps the rotating quarter schedule. Moderate measured variation requests half rate. A jump of at least six quarter stops, high variation, saturation or incompatible depth or normals requests full rate. `rate_first` counts first observations including saturation, `rate_jump` counts large changes and `rate_edge` counts rejected depth or normal matches. These describe decisions already counted in the schedule totals. Check moving shadows and disocclusions separately because they can override holds.

With 1048576, the 6 m grid also runs at PT level zero. A change in the local caster, animated atlas, light or static geometry hash bypasses persistent diffuse and film lighting for that tile. Count these bypasses with `world_transient` and `film_transient`. The first stable frame assigns a fresh key. The local bounds include pose refits and a 6 m guard. Long shadows can extend beyond it. Overlapping world tiles retain their keys when the camera grid scrolls.

With 134217728, a diffuse cache miss or an older estimate can probe a second address in the same bank. The alternate address includes a finer normal bin and the surface side. `world_second_tag` counts alternate hits when the primary key matched but the tag differed. The seven-frame age bound includes promotions. Compare successful second reads with their additional bandwidth. `world_sparse_hit` counts valid lookups whose most recent write predates the preceding frame.

With 268435456, broad footprints at distance can use 2 m or 4 m cells. Coarse entries include a geometric face and triangle key and always track confidence. Parent hits have their own counters. The existing interpolation bypass also disables parent lookup. Compare `world_2m`, `world_4m`, `world_parent_test` and `world_parent_hit` with illuminated patches on the same large triangle.

With 536870912, camera path segments and primary sun disks use distinct scrambled Sobol pairs. The shot and frame index control the sequence. `sobol_path` counts calls that generate path samples, excluding split shader reconstruction. `sobol_sun` counts primary solar disk samples.

With 1073741824, a 32×32×64 vector noise volume provides camera direction and primary sun pairs. The helper embeds the table and uploads one 2 KiB slice per enabled frame. Each dimension translates the tile and rotates its sample values per tile and cycle. Setting both 536870912 and 1073741824 uses blue noise for segment one and the primary sun, with Sobol for later segments. Compare sequences over several 64-frame cycles.

With 2147483648, the first rough glossy segment can use original geometry behind normal-only detail pages. The threshold is equivalent to roughness 0.5 for the sampled lobe. Displaced geometry, sharp film, primary rays and shadows retain their visibility rules. Use unsigned decimal masks for replay and INI comparisons. `rough_parent_ray` and `detailed_glossy_ray` count mask choices when the detailed path is available.

Compare 31 against 95 in the same PT recording. Check `second_jobs`, `second_ms`, total GPU time and temporal noise in indirect shadows. The first hit and glossy paths keep their original sampling. Bit 32 is reserved for offline reference frames.

Read the mask in `sampling` on a profiled DX12 frame or a benchmark CSV row. The first two counters measure receivers entering each estimator, including those with no surviving lamps. Compare actual visibility queries using `primary_queries`, `diffuse_queries` and `fill_queries`. Inspect night streets with windows, daylight moving shadows, and a rotating vehicle close to a bright sign. Use the [frozen PT reference](scene-replay.md#frozen-pt-reference) for stationary lighting checks.

### Measuring shadow work

In `caches.csv`, `world_hits_pct` includes hits scheduled for a fresh measurement. `world_saved_pct` subtracts those refreshes from hits before dividing by eligible diffuse endpoints. `screen_hits_pct` uses actual unfiltered terminal screen attempts. `endpoint_probe_hit_pct` counts visible matching probe addresses for matte and screen-reused endpoints, including black probes. These percentages have different denominators. Missing or zero denominators leave the rate blank.

`world_cache_bytes` records the allocated two-generation buffer (32 MiB diffuse plus 8 MiB film), even if a camera bypasses it. `bounce_p50_ms` and `bounce_p95_ms` cover first diffuse or unified, glossy, second and third passes together. Compare with and without reuse at matching settings to estimate savings. Probe updates on the direct and async queues can overlap. Keep those timings separate.

Use full census frames for work counts and separate unprofiled runs for frame time. `tools/dxr_audit.py` groups `caches.csv` by camera settings and load level. It also prints these groups for `--benchmarks`. Each source belongs to one of `static_lamp`, `moving_light` (including emergency lights), `window_light` or `other_light`. Counts cover all sources in each profiled frame, including lamps omitted from the periodic per-source log.

The `*_ns_per_map` columns divide summed refresh GPU time by all served lookups in that group. A lookup can resolve as blocked. This is amortized refresh work. It excludes sampling cost and cannot establish the cost of a ray. Lamp ratios require complete refresh timestamps and at least one map use. Check refresh counts and compare long recordings covering full refresh cycles. A short run can reuse a map entirely populated during warmup. Sun totals cover both static and moving cascades, including secondary lookups. Contact queries can still follow a successful sun lookup. `mesh_nee_lit_pct` counts usable emissive samples per traced triangle or rectangle proposal and excludes the sign-bounds fallback.

### Measuring split dispatches

Census frames split `final_post_ms` into optics and setup (`optics_setup_ms`), final composition (`composite_raster_ms`) and the remaining resource transitions and optional HDR passes. The first interval includes synchronization even without an optical dispatch. The helper logs the means for valid census samples in each window. Both timestamps work with multiple hit batches. Keep the parent interval when calculating total GPU time.

Use the same recording and compare 95 with 223 for PT continuation, 351 for clearcoat, 607 for solar visibility and 1119 for cascade scheduling. Compare 2143 for the old caster keys, 4191 without the reflected lighting cache and 8287 with inline first bounces. Use 9183 to keep all traces inline or 32735 to set the original comparison flags. Compare 32863, 65631, 131167, 262239 and 524383 separately to isolate the five diagnostics. Both inline and split second segments use the same broad matte rule. Both clearcoat shaders can reuse lighting on a queued film pass. Judge frame time on unprofiled runs and collect counters separately.

Read `split_mask` for the actual dispatches. Bit 1 selects the SIGMA solar queue, bit 2 the compact second PT segment and bit 4 the polished pixel list. Bits 8 and 16 select the first diffuse and glossy queues together. They require compact bounces and FastDiffuse. The solar queue can be empty without SIGMA. These paths reuse a scratch buffer of 48-byte packets (about 95 MiB at 1920 × 1080), capped at 192 MiB. The active rectangle selects up to eight batches aligned to eight camera rows. A 3840 × 2160 camera uses two batches. A smaller active rectangle can still use a single batch inside a larger output texture. The helper uses inline shading if the active image exceeds the batch limit, the shared allocation fails or indirect dispatch is unavailable. A failed split pipeline disables only its pass or the paired first lobes. Reference rendering stays inline. Surface hits and misses fill opposite ends of each queue. Each producer wave also groups its surface hits by material. The second segment extends the matte lighting path to broad, dry, static building surfaces.

Check `hit_batches`, `capacity_width`, `capacity_height`, `film_queue` and `film_slots` alongside the active size and `split_mask`. The film list is available on dry scenes. A multi-batch dispatch interleaves intersection and lighting. Its parent times remain valid and the five nested queue times and thread counts are blank. Each indirect row holds up to 256 groups of 64 lanes. The first glossy producer stores direction, cone, confidence and RNG state in the pixel's path slot. Its throughput uses the packet displacement fields unless the hit was refracted, in which case it uses the current FP16 specular signal until the consumer publishes the result.

Single-batch census rows include `sun_queue_ms` inside `direct_ms`, `second_intersect_ms` inside `second_ms` and `film_intersect_ms` inside `film_ms`. Each parent includes dispatch and synchronization overhead. With full profiling, `sun_threads`, `second_threads` and `film_threads` count launched compute threads where pipeline statistics are available. Compare them with `sun_queue`, `second_surface` plus `second_miss`, and `film_surface` plus `film_water` plus `film_sky`. The latter excludes `film_rejected`. Inspect `second_matte`, `film_reuse` and `film_material` for lighting work. The nested `first_diffuse_intersect_ms` and `first_glossy_intersect_ms` intervals include ray generation and partitioning. Compare the sum of hits and misses per lobe with `first_diffuse_threads` and `first_glossy_threads`. Skipped samples still write history.

Compare 95 with 16479 on a moving close-up of a coated surface. Each clearcoat history bank has 65,536, 131,072 or 262,144 slots depending on target capacity, with a fallback to the smallest size on allocation failure. The comparison switch limits addressing inside the same allocation. Check `film_slots`, then divide `film_collisions` (lost writes) and `film_reused` (accepted reads) separately by `film_guides`. Collisions affect later frames only. The clearcoat history is separate from the reflected lighting cache. In wet scenes `rain_queries` counts sky visibility rays for nonzero streak contributions.

For solar updates compare the five-bit masks `sun_changed_keys`, `sun_rotated` and `sun_late` with `sun_rebuilt`. The causes can overlap. A cascade one frame past its scheduled period refreshes its moving layer and retains valid static depth. Longer gaps still invalidate both.

The screen lookup for clearcoat reports rejection reasons from `film_bad_key` to `film_invalid`. `film_reuse` counts screen hits. On a screen miss the queued film shader resolves the material before checking a separate 8 MiB double-buffered cache. `film_world_hits` counts previous-frame radiance hits among `film_world_candidates`. The cache requires a dry, rough static building surface, matching material and triangle, quantized normal and view, a 6.25 cm cell and compatible local lighting. A hit cannot promote itself. Each pixel still evaluates its foreground glass, fog and Fresnel. Check textured walls in moving vehicle reflections and near moving shadows.

`tools/dxr_audit.py` reports clearcoat ratios, rain queries and per-cascade update counts in `caches.csv` for profiled runs. It writes `queues.csv` with joined logs and prints the queue breakdown with `--benchmarks`. It subtracts child time per frame before computing percentiles. The useful percentage measures jobs per launched thread. The two first-bounce rows separate rejected samples from dispatch padding when the matching counters are available. For raster primaries, compare `hiz_oversize` with `hiz_candidates` to see how often a projected box spans more than six cells along either axis and bypasses occlusion testing. For occupancy and register counts, optionally pass `--registers capture.csv` from the same GPU, build and run. Use the header `pipeline,source,vgpr,sgpr,scratch_bytes,occupancy_pct`, one row per pipeline, and leave unavailable metrics blank. Use the capture identifier as the source. Pipeline names are `ShadeQueuedSun` (Hybrid), `ShadePtSun` (PT), `TraceSolarQueue`, `IntersectSecond`, `ShadeSecond`, `IntersectRasterFilm`, `ResolveRasterFilm`, `IntersectFirstDiffuse`, `ShadeFirstDiffuse`, `IntersectFirstGlossy` and `ShadeFirstGlossy`.

## Live GTA IV geometry and material coverage

Set `RayTracingSceneLog = 1` under `[DEBUG]` and restart. Search the game log for `Coverage`. Each sample describes one full scene packet, at most once every three seconds. A stationary scene can reuse a previous packet indefinitely. Match the serial on the DX12 placement acknowledgement. If that packet was superseded before acknowledgement, use the next matched sample. The helper also reports `DXR coverage serial` on its own timer.

* Submitted counts instances admitted from the snapshot. World clipping counts static instances lost at the final snapshot limit. The earlier collector log covers unloaded models, LOD and rejected mesh layouts. Queued and pose-deferred instances can return on a later transfer. BLAS budget, oversized geometry and invalid records are separate causes.
* Smooth counts meshes with a usable NORMAL0 stream per submitted instance. The denominator excludes storefronts, decals and emissives. Skinned and dented counts break down dynamic coverage. Dynamic normal maps count assigned slots on posed geometry. Fallback lines include the D3D9 declaration type for unsupported, disabled or invalid streams. UV1 counts retained vehicle overlay coordinates.
* Diffuse counts assigned slots versus requested textures. Normal and specular maps report bound slots, requests after distance and eligibility checks, and source maps discovered by the adapter. These counts describe the submitted packet. View 16 depth agreement measures screen coverage separately.

Compare view 18 and then views 21/22 with `RayTracingVertexNormals = 1` (all eligible meshes), `2` (rigid only) and `0` (face normals) after separate restarts. Settings 2 and 0 also disable posed tangent frames and their normal maps. Look for continuous highlights on rounded rigid objects, stable silhouettes and unchanged UV1 overlays. For atlas profiles 1–4 inspect the relief direction on rotated facades. Check streaming and memory after crossing a block. Normals cost four bytes per source vertex and twelve bytes per triangle in the DX12 attribute buffer.

For dynamic coverage inspect elbows and shoulders during a walking animation, a moving car door and a dented panel under a streetlight. Pose updates transform bind normals by the weighted bone matrix or the local derivative of the displacement grid. Singular transforms fall back to face normals. Normal maps use tangent frames rebuilt from posed edges and UV0. Compare with setting 2 and monitor the BLAS budget. Dynamic meshes require extra bind and scratch space plus the posed corner and tangent streams. Bone updates still send only the palette.

## Sunlit vehicle paint

Stand between two cars with one body in direct sunlight. Watch its reflection in the other door while slowly turning until the lit body leaves the screen. Compare the same angle in shade and check both GGX settings. Visible hits still use the depth-tested scene colour. Hidden stock paint uses the deferred directional intensity, specular scale, ambient hemisphere and highlight settings with a DXR shadow ray. The specular mask and gloss are estimates from the traced material. Custom PBR materials keep their own response.

## Experimental full-frame scene view

Enable DXR reflections and wait for scene collection. Press **Ctrl+Shift+F2** in game to switch between the full scene and normal rendering. The shortcut works with the editor closed and the debug server disabled. It leaves the INI unchanged.

Alternatively, run `python3 tools/dxr_editor.py view scene` with the debug server connected, or set `RayTracingDebugView = 8` under `[DEBUG]` before launch. The regular image remains visible until the optional pipeline is ready. The helper logs `DXR primary scene view active` when it switches. Run `python3 tools/dxr_editor.py view off` to leave the view. Set the INI value back to 0 for subsequent launches.

One primary ray per render pixel traces the geometry currently in the acceleration structure. The shader uses captured materials, sun and local lighting, shadow rays, emissive surfaces, sprites and glass transmission. Missing geometry shows the sky or objects behind it. The scene radius, streaming budget and available LODs affect coverage.

This view replaces the HDR colour before upscaling. The game still runs its raster passes and supplies depth and motion for temporal reconstruction. The helper skips its usual reflection and screen lighting passes. It has no recursive reflections or multi-bounce GI. Expect higher GPU cost and possible noise. Use native resolution to inspect edges where raster depth and traced geometry disagree.

Visible water uses the current camera's water mask, depth and waves. The lit view traces the reflected scene and the refracted bed, blends them with Fresnel and attenuates the bed with distance. There is no SSR colour fill. Water outside the guide is absent, including water seen only in another reflection. The first switch may reconfigure shared textures if RT water was off.

### Full-frame diagnostics

Press **Ctrl+Shift+F1** to start with depth comparison or advance through the table. After texture coverage the cycle returns to the lit scene. **Ctrl+Shift+F2** exits any full-frame view. The command column gives the argument to `python3 tools/dxr_editor.py view`.

| Mode | Command | Display |
| --- | --- | --- |
| 9 | `depth` | Red for a raster surface with no opaque DXR hit, orange for a farther DXR hit, turquoise for a nearer or DXR-only hit, grey for agreement and black for empty space |
| 10 | `scene-albedo` | Shaded material base colour before lighting |
| 11 | `scene-normals` | World-space shading normals mapped to RGB, including the guide normals on water |
| 12 | `scene-surface` | Red for roughness, green for four times F0 and blue for dynamic geometry |
| 13 | `meshes` | One colour per resident triangle buffer offset. Instances share a colour and a reload can change it |
| 14 | `scene-textures` | Magenta for no diffuse slot, red for an empty slot, amber for 1–64 pixels on the longest side, green for 65–128, cyan for 129–256 and violet for 257–512 |

Depth comparison allows 5 cm or 0.5% of the camera distance, whichever is larger. Blue marks visible water in all diagnostics except normals. Compare depth with the mesh and texture views before concluding that a model is missing. LOD transitions, alpha cutouts, material differences and the DXR collection radius can also produce mismatches.

## Experimental DX12 raster and G-buffer

Enable DXR reflections first. **Ctrl+Shift+Alt+F2** enters mode 21 or exits the raster views. **Ctrl+Shift+F1** cycles within 15–23 while a raster view is selected. **Ctrl+Shift+F2** returns to normal from any raster view. The editor accepts `python3 tools/dxr_editor.py view raster` and the other names below. Alternatively set `RayTracingDebugView` in the INI and reload with **Ctrl+Shift+F10**.

| Mode | Command | Display |
| --- | --- | --- |
| 15 | `raster-static` | Direct lighting on static opaque meshes. Rejected cutouts leave holes in this diagnostic |
| 16 | `raster-depth` | Comparison with game depth, including moving meshes and cutout continuation |
| 17 | `raster-albedo` | Material colour |
| 18 | `raster-normals` | World-space shading normal |
| 19 | `raster-surface` | Roughness, metalness and four times specular F0 in RGB |
| 20 | `raster-motion` | Previous minus current UV in RG, mid-grey for zero. Blue marks dynamic surfaces |
| 21 | `raster` | Hybrid lighting with one sampled diffuse or glossy continuation |
| 22 | `path` | Experimental path tracing with up to three secondary segments, limited range and radiance clamping |
| 23 | `raster-reduced` | Mode 21 with fewer game-side screen passes |

To check rigid pickups, compare views 0, 16, 21 and 22 at the hospital first-aid kit near (-1322.28, 1268.28, 23.66). The case and handle should cover the green glow. Before the fix view 16 showed the silhouette as missing geometry. Model 2125 (0x3FC62578) has two meshes with 333 and 258 triangles. Both declare blend weights and indices. The adapter verifies the single identity root and the palette of each mesh, then checks all referenced vertices before using the ordinary object transform. Check that the case disappears after collection.

For a narrow UV chart, compare view 18 with view 22 from the same camera. On the Habanero grille the horizontal slats should carry the same normal pattern through the centre behind the badge. In the source mesh three U coordinates near 0.535 fall in one truncated half-float interval. The adapter uses two 16-bit normalized channels for float UV0 on vehicle mesh and extended plate draws when every referenced UV lies in the unit square. Tiled UVs keep the half-float path. Check both geometry detail settings and compare the side panels as well as the centre.

For dynamic licence plates, compare a stationary vehicle in views 0 and 22. Check each side of the model detail transition and two cars of the same model with different text. The adapter finds the extended plate material on the current vehicle and replays its native draw to the optional albedo layer. The plate and grille can share shader numbers. Only the plate opts in, and the camera checks depth before applying RGB. In `material_inspect`, `plate receivers` counts tagged placements on the selected vehicle. The draw and replay counters cover all vehicles in the current frame. The layer requires the host geometry pass and affects camera hits only.

Changing the need for retained vertex buffers restarts scene streaming. Wait for mesh residency to settle. For raster visibility the helper culls indexed draw packets on the GPU and uses ExecuteIndirect to draw a visibility buffer. Posed meshes reuse skinning output. A compute pass resolves material textures and normals, water coverage and, in lit hybrid views, pane transmission and the nearest vehicle pane reflection. Near-field parallax uses profile contrast as a height approximation. Only stable opaque surfaces accumulate indirect light. Dynamic geometry and water may be noisy.

In mode 16, grey means agreement within 5 cm or 0.5% of camera distance, whichever is larger. Red means missing geometry, orange farther, turquoise nearer, magenta helper-only geometry, blue water and black empty background. Search UpscalerHelper.log for `DX12 coverage mode` to compare pixel counts and submitted versus candidate draws. Check a stationary view, turn past a car and then cross a streaming boundary. Compare 21 and 23 with the same camera and resolution after warm-up.

Mode 16 samples up to 128×128 locations. At a disagreement with valid game depth it traces the same ray against the TLAS. In `DX12 depth probes` the subset matching the game is split into empty visibility pixels, the same triangle with inconsistent depth or rejection, and a different raster triangle. Compare with Hi-Z disabled to separate occlusion from other visibility problems. This diagnostic never changes the rendered hit.

Mode 16 also logs the nearest missing and farther samples as normalized screen coordinates, measured from the top left. Distance saturates at 163.82 m. With screen inputs enabled, modes 21–23 use game colour, depth and motion where the original opaque geometry is missing or closer. The comparison counters are collected before the repair. Native temporal processing still uses game guides. FSR and DLSS use the new depth and motion.

Mode 23 can skip game-side SSR, SSGI, contact shadows, the SSR cloud map and ambient occlusion. The helper confirms a submitted frame only after a recent completed sample at the same resolution and scene epoch matches at least 95% of the game depth samples. Water and sky are excluded. This initial threshold needs in-game calibration. Readback lags by a frame slot. Camera cuts and gaps restore the passes. Base RAGE rendering still supplies comparison depth, the water guide and fallback. The renderer covers the resident DXR scene and does not reproduce every game effect.

### Independent frame diagnostics

Views 21 and 22 collect 19 GPU intervals on the direct queue. Each group of 60 completed frames reports the range of frame numbers, median, nearest-rank p95, maximum and pass breakdown of the single slowest frame. The pass percentiles are independent. GPU time excludes scene submission, external upscaling and presentation. Asynchronous grid, probe, sky and fog intervals can overlap direct work.

In normal play, the renderer counts rays, diffuse endpoints, screen hits and world hits every frame. It enables the detailed census on frame indices divisible by 60. The helper prints separate timing means for instrumented and regular frames when both are available. Earlier builds shared four counter addresses with indirect draw and Hi-Z statistics. Discard those older hit rates and draw counts when comparing raster-primary captures.

Set `RayTracingRayCounters = 1` under `[DEBUG]` for short diagnostic runs. This records the full census on each independent frame, including a `DX12 frame=` line after fence completion and a `DX12 build_frame=` line on scene submissions. Match by scene epoch and frame number. Build time includes allocator wait. A repeated scene may have no build row. Return the switch to 0 for timing comparisons because GPU atomics and flushing the helper log add work.

| Measurement | Interpretation |
| --- | --- |
| Visibility | Submitted packets, first and late draws, Hi-Z rejects, solid and water pixels and alpha retraces. A TLAS primary frame can have zero draw packets. |
| Materials and layers | Solid camera pixels grouped by first matching material, cutout and decal inputs versus depth-tested coverage, native colours and effects. |
| Lighting | Candidate visits, non-fill and fill flags, sun and lamp maps, contact shadows, ranks, blocker reuse, transmission tests, probe interpolation and weighted fills. Light flags can overlap. |
| Diffuse cache | Screen rejection tests, eligible endpoints, exact reuse, interpolation, refreshes, writes and rejected table probes. A world hit includes an entry due for refresh. Table probes include neighbours. An occupied slot may be another writer for the same key. |
| Paths and denoising | Held and traced pixels, diffuse and glossy segments, later queues, water and film work, missing and repaired NRD inputs and invalid outputs. |
| Geometry | Per-build sample of selection, page requests, builds, LODs and source versus shown triangles in the completed covers. Feedback is the highest sampled use per mesh. Material groups use the first matching flag. The reduced count describes targets before residency and admission checks. |

Hybrid uses 6 m moving-caster tiles for diffuse lighting within the 24 m static geometry and light grid. The log reports changes only for comparable, aligned frames. Static shadow casters and PT retain the coarse key. A remote moving shadow can persist in indirect light until refresh. Check moving headlights, dark corners and doorway transitions. Close dry rough receivers can interpolate four probes. Selected diffuse endpoints sample one eligible occluded fill by power. Check for variance with multiple coloured lights and for seams near thin walls. Add `4194304` to `RayTracingRasterDisable` to disable the Hybrid GI group for comparison.

Only distant static Hybrid geometry without recent camera or glossy feedback uses the lower background detail priority and measured displacement. Inspect silhouette stability on turns. During native independent rendering, host depth is copied for imported layers and motion for cutouts. The host reactive mask is skipped. The Upscaler timing log counts these transfers and estimates skipped payload bytes.

### Per-frame audit

For a short live capture enable both `UpscalerTimingLog = 1` and `RayTracingRayCounters = 1` in `[DEBUG]`. Keep a single game session per log pair. Run the following from the repository root with the two log paths and an unused output directory.

```powershell
python tools/dxr_audit.py GTAIV.EFLC.FusionFix.Upscaler.log GTAIV.EFLC.FusionFix.UpscalerHelper.log --out street
```

`frames.csv` joins game and helper by exchange ID, verifies both fence values, then matches the camera by epoch and frame, and builds by packet serial as well. A build may be absent on a reused packet. The last few GPU records can be missing until their slots retire. Vulkan rows include copied texel bytes and a texture bitmask in protocol order. GPU clock conversions use milliseconds relative to the game's Evaluate entry. The DX12 calibration interval is the CPU cost of reading the clock pair. It is not a guaranteed error bound. Vulkan supplies its own maximum deviation in nanoseconds when available. Without calibration only raw ticks and local durations are available.

`dx_wait_span_ms` spans a diagnostic direct queue marker before the input fence through the first Evaluate timestamp. It includes submission gaps and instrumentation overhead. A negative value means no marker. The Evaluate interval overlaps the camera intervals. `present_ms` measures the runtime call on the render thread. A frame presented externally can have just a ready marker. `cpu_to_present_ms` starts at Evaluate and excludes earlier game work. None of these measure display latency.

The group prefixes are `architecture`, `prop`, `rigid`, `skinned` and `other`. GTA IV maps buildings, objects, vehicles and pedestrians to the first four groups. The most dynamic trait wins when flags overlap. The moving prefix is independent of the category. A moving building part can stay in architecture. Processed counts include pages and measure instance processing during a build, including unchanged entries visited by a full rebuild. The raster counters partition input packets into frustum rejects, Hi-Z rejects and submitted draws. Draw triangles precede clipping and pixel depth tests. A ray-only primary has no raster partition. Both primary paths report mesh hit pixels before host layers and water, including the resolved surface behind alpha cutouts.

`lights.csv` contains one row per local light on each 60th frame and extra rows for shadow cube refreshes. IDs are local to the frame. Use flags and pose to match sources. A candidate is a provisional exterior point fill before glass matching. Flag 32 marks a confirmed pane match. The legacy `window` event only counts non-fill branches. Use `window_range` and `window_lit` for primary window fills. A lit sample is a positive lighting connection before final compositing. Zero samples can result from sparse selection or cache hits. Blocker reuse counts as blocked without issuing a new query. The five query fields count the sun, primary local, diffuse, glossy and fill paths, excluding async probe work. The old `secondary_queries` field includes primary calls through the shared routine. `refresh_ms` covers the faces drawn for one lamp update. `receiver_empty` concerns occupied mesh bounds and only affects map admission.

### Camera comparison controls

Add these decimal bits to `RayTracingRasterDisable`. Use a fixed view and also compare camera motion, thin edges, interiors, vehicle paint and wet roads.

| Bit | Effect |
| --- | --- |
| 8388608 | Recompute static detail covers on every scene update |
| 16777216 | Use page-sensitive static lighting keys |
| 33554432 | Bypass the additional height masks, fill refinement and receiver checks |
| 67108864 | Use brightness and distance alone for eligible Hybrid cube maps |
| 134217728 | Restore the previous Hybrid matte update and cache policy |
| 268435456 | Disable the Hybrid budget for elevated emissive guides and the lower overflow priority of distant off-screen exterior fills |
| 536870912 | Pin admitted static covers for diagnosis until a view, residency or placement check fails. Leave 8388608 clear |
| 1073741824 | Keep the prior Hybrid split between the film pass and stochastic coating |

The new height masks use 4 m layers for lights and panes and 8 m layers for triangle proposals. Receivers outside the vertical range keep the original lists. Hybrid reserves at most four of 32 bounds and one eighth of triangle proposals for high or low emitters. This affects explicit sampling. Surface emission and reflected geometry remain available. PT retains the full proposal budget. Shadow feedback adjusts the two eligible lights using recent measured map reads, local shadow queries and refresh time. A source excluded from the atlas retains ray visibility. Disable bits 33554432 and 67108864 together to compare with the former atlas policy.

For FSR the host reactive pass may be skipped following an acknowledged independent frame. A sudden camera failure can leave one fallback frame without this optional mask. Set bit 32 to retain that work and other host screen passes during comparison.

### Independent DX12 camera in GTA IV

Use a matched ASI and helper. Enable DXR reflections and set the following under `[DEBUG]`. Reload with **Ctrl+Shift+F10**.

```ini
RayTracingDebugView = 21
RayTracingIndependentCamera = 1
```

View 21 uses hybrid lighting. View 22 uses the experimental path tracer. Look for `DXR primary scene view active (mode 21, independent 1)` or its mode 22 equivalent in the helper log. Set `RayTracingIndependentCamera = 0` to compare against the same view with screen inputs. Use view 0 to return to ordinary gameplay. The switch leaves the other modes unchanged.

The adapter sends mesh data, transforms, textures, materials, lights, camera and environment parameters. In these two modes it skips the original screen inputs except for optional camera layers described below. The renderer writes its own G-buffer, HDR colour, depth and motion. With RayTracingHardwarePrimary enabled, both independent cameras use indirect DX12 visibility draws and current-frame Hi-Z when enough draws are available. The adapter retains the extra indexed streams. Missing streams or unavailable visibility pipelines fall back to primary rays against the same TLAS as mode 8. The grid/material timing includes these fallback rays. Use 16 and 17 to inspect raster visibility separately. The camera skips depth-based repair and the screen water mask. The collector queries up to 64 local water heights per update and publishes a 64×64 grid of four-metre cells. The grid holds sea level and up to 15 additional heights. Primary and secondary rays check the intersected cell. Unknown cells and positions outside this 256 m square use sea level. Narrow banks and newly exposed cells can show incorrect coverage. Gaps and objects behind missing geometry can become visible. Inspect car silhouettes, fences and water at a fixed camera position before comparing GPU times.

After the helper confirms independent rendering, the adapter can skip native local light volume draws while still collecting all lamp submissions. The adapter keeps the native opaque pass by default to supply depth for grass, clouds and projected decals. With the host 3D pass enabled, the camera can use sky pixels from the existing HDR and depth inputs, including the main volumetric cloud pass. For upward ray misses, the renderer projects the direction into the same HDR sky. Outside the view or behind opaque pixels it checks the optional exterior hemisphere. All four filter taps must identify open sky. Missing sky data falls back to the procedural sky. On frames with deferred projector draws, the adapter reuses the diffuse and specular slots for premultiplied decals and resolved gloss. The camera checks the receiver depth before blending into the surface material. FusionFix grass uses an extra colour attachment on the original card draw. The normal slot carries the visible fragments with their colour and normal. The camera uses the host depth and motion for those fragments. These cards contribute to primary visibility only, with no secondary ray intersections or cast shadows. With `RayTracingSkipRage3D=1` these host layers are unavailable.

For geometry decals using `gta_decal_dirt`, the adapter supplies vertex colour and the RGB channel weights from `dirtDecalMask`. DXR multiplies the weighted texture sample by vertex alpha and rejects masks more than 0.5 mm behind the receiver along the ray. Ordinary projected markings keep their grazing-angle search range. To check both paths, compare the rug and wall poster in Roman's apartment in views 0, 17, 21 and 22, then check road markings from a low camera angle. The room's shadow layer should darken exposed floor and walls without covering the rug or poster.

Allow geometry detail to finish streaming before checking the poster. A shallow fold can curve behind the dirt layer even when all original triangles are in front. The detail builder preserves single-sided sheets with face normals within 10 degrees of their area-weighted average and a depth span up to 5 cm along that axis. Materials with an explicit relief profile retain their displacement.

### Independent Hybrid lighting

Independent Hybrid (21) uses the solar atlas for direct visibility. Interactive PT (22) can use it for secondary diffuse lighting while retaining traced camera and specular sun visibility. Reference frames bypass both sun and lamp maps. Each cascade has one stabilized projection and two separate tiles. The last 8% of each inner range blends into the next cascade.

| Distance | Static | Moving | Moving refresh interval |
| --- | ---: | ---: | ---: |
| 0–12 m | 2048² | 1536² | 1 frame |
| 12–40 m | 2048² | 1024² | 1 frame |
| 40–100 m | 1536² | 768² | 2 frames |
| 100–250 m | 1024² | 512² | 4 frames |
| 250–600 m | 512² | 256² | 8 frames |

The helper samples lookup counts every 60 frames. Levels 2 and 3 sleep after two samples below 64 lookups and wake at 256. Level 4 sleeps after two samples below 1024 and wakes at 4096. Lookups include blend requests to inactive levels. Outside resets the helper budgets one full distant static rebuild per frame, rotating priority. Deferred and sleeping projections use DXR until refreshed. Check `sun_deferred` for affected lookups and `sun_dormant` in the frame log or benchmark CSV for sleeping levels.

Static depth keys include only raster casters, their mesh, index count, transform, bounds and cutout tag. The extent test follows the light direction and accounts for scrolling. In the log and CSV, `sun_changed_keys` records changed caster sets on valid tiles, `sun_rebuilt` records full static updates and `sun_deferred_mask` records rebuilds waiting for budget. Each bit selects one level. Compare these masks on a stationary camera, while crossing a streaming boundary and when a building changes.

Static projections scroll in 32-texel increments. Scissored draws fill exposed strips. A changed caster set, sun rotation beyond the per-level threshold, camera cut or discontinuity forces a rebuild. The last three levels drop static bounds under 0.6 texels in diameter and use the game's streamed LODs. Coverage still depends on available geometry and the 120 m blocker search limit.

The PCSS filter estimates blocker distance with up to eight depth samples and uses up to eight extra disk samples for a penumbra up to ten texels in radius. The clear sun half-angle is about 0.266 degrees. Cloud broadening and ordinary lamp radii are approximations. The helper uses radii of 14 cm for spots, 22 cm for points and 8.5 cm for vehicle emitters. Solar taps correct depth for receiver slope. Grazing primary surfaces and mixed blocker searches use rays even when the four central taps agree. SIGMA filters the solar disk samples when available. A short ray checks contact within 65 cm on lit Hybrid primary receivers closer than 14 metres. Cutouts, cube seams, missing streams and points outside coverage use the existing DXR query. A failed atlas allocation or pipeline also keeps traced shadows.

Census frames report per-layer GPU time in `sun_cN_static_ms` and `sun_cN_moving_ms` for N from 0 to 4, plus lookup counts, `sun_edge_sigma`, `sun_pcss` and `lamp_pcss`. The latter two count filter invocations across layers. The frame log also contains a ten-bit refresh mask and static pixel counts. Probe timings split the update dispatch on census frames only. Detailed timings overlap the existing stage totals.

Independent Hybrid and interactive PT with hardware visibility share the stationary lamp atlas. Reference PT bypasses it. Moving lights, paired beams, window panes and emergency lights keep traced visibility. Eligible point fills use the same path as lamps. The helper allocates two 4096 × 7168 surfaces (R32_FLOAT and D32_FLOAT, 224 MiB combined before driver overhead), including the sun region. Each lamp cube has six faces.

| Camera distance on entry | Slots | Pixels per face | Outward transition |
| --- | ---: | ---: | --- |
| Below 24 m | 8 | 256 × 256 | 27 m |
| 24 to below 56 m | 24 | 128 × 128 | 62 m |
| 56 to below 96 m | 32 | 64 × 64 | 96 m |

Each frame can build one static cube and update one of eight separate 256 × 256 moving overlays. A changed lamp transform, radius, scene epoch, static footprint key, resolution tier or age of 240 frames invalidates a static cube. Posed bounds limit moving overlays to affected faces. Unavailable bounds require all faces. An unchanged moving overlay can last four frames, so a pose change with identical root transform can take up to three frames to appear. A missing static cube or dirty overlay face falls back to a visibility ray. The helper stores the binding in the GPU copy of stationary lights only. Window, cinematic and moving-light metadata stays intact.

For comparisons use the same recording with and without raster disable bit 1048576. Allow up to four frames per static bake under load. Check turns at each distance boundary, moving cars, fences, tree silhouettes and the sun cascade boundary. Compare total GPU time including map draws, direct and bounce passes. Inspect `lamp_256`, `lamp_128`, `lamp_64`, `lamp_overlays`, `lamp_static_faces`, `lamp_moving_faces` and `lamp_fallback_faces` in the frame CSV. The last metric counts affected faces without a current overlay. Per-light rows include `face_size`, `overlay` (one-based slot or zero) and `moving_faces`. The update count includes both static and moving jobs, even when they serve the same source.

Both independent cameras queue polished pixels during accumulation and reuse the retired water list. Hybrid can reuse the filtered lighting of a verified static matte triangle. Split interactive PT also requires a dry, rough dielectric and nearly parallel viewing directions. Its projection must match the face, depth and facing, and exclude coated surfaces and refracted paths. Other hits use material evaluation. The full-screen film dispatch remains available without indirect dispatch support.

The surface lighting grid adds a 48 × 48 × 16 m inner volume for scenes with at least 16 lights. Cells measure 1.5 × 1.5 × 2 m. The outer grid still handles distant hits and supplies blocker hints. Compare primary and secondary candidate counts, grid time and direct shading across a 24 m grid boundary. The sparse-light disable bit 4096 in the performance mask restores the coarse iterator.

### Independent camera GPU targets

The GTA IV adapter sets `[DEBUG]` values `RayTracingHybridBudgetMs = 20` and `RayTracingPathBudgetMs = 24` by default. Values 1 through 100 target milliseconds on the helper's direct GPU queue. A zero value disables that camera's feedback. The controls are independent of the reflection allowance. Recorded frames carry the value in the former reserved word following `Sampling`. Older zero-initialized recordings retain a zero target. Reference PT always bypasses the controller.

The controller compares completed GPU samples with their submitted target. At least six consecutive overruns are required to reduce work. Recovery requires 24 consecutive samples below 86% of target. The `camera_level` field runs from 0 to 8. The log also exposes that value divided by eight as `diffuse_pressure`. Level 8 can still exceed the target. Scene uploads, CPU work, presentation and external upscaling require additional time.

* At level 3 Hybrid keeps three solar cascades and PT keeps two. At level 5 PT traces all solar visibility and at level 6 Hybrid keeps two cascades. Sampling flag 1024 retains all cascades. Idle lamps with fewer than 512 observed shadow tests leave the atlas at level 3. The threshold rises to 2048 at level 6. Ray queries still count towards renewed admission. Static cube updates run every second or fourth frame under load. Moving overlays use alternate frames and redraw only dirty faces within the four-frame lifetime.
* Both cameras reduce the draw count for eligible light-tree proposals. Each draw retains its probability correction. `reduced_draws` counts receivers using smaller proposal sets.
* The diffuse cache tracks lamp influence and moving casters on a 6 m grid under load. It keeps static geometry changes at 24 m resolution. Spatial reuse requires recent samples with compatible lighting keys and normals. `spatial_irradiance` counts successful alternative tangent pairs. Interpolated samples never enter the cache.
* With RELAX and history, eligible dry matte pixels share one rotating sample per 2×2 cell from level 4 in Hybrid and level 6 beyond 8 m in PT. Check `quarter_skipped` for skipped jobs and `quarter_repaired` for diagonal diffuse taps. Axial reconstruction has separate counters. The primary G-buffer and direct lighting stay at camera resolution.
* Hybrid gradually replaces distant matte continuations with the analytic hemisphere. The transition ends at 84 m at level 5 and 48 m at level 8. `far_hemisphere` counts pixels that finish this transition. PT instead chooses one to three segments before shading. Check `short_path_one` and `short_path_two` against actual second and third queue counts. Short paths include terminal lighting, so the approximation can change colour bleed.

Compare stationary and moving shots around wet roads, thin glass, distant masonry, moving headlights and bright interior emitters. Inspect disocclusions for lag or flicker as load changes.

The per-frame CSV includes `lamp_maps`, `lamp_refreshes`, `film_queue` and `tlas_capacity`. Compare the latter with `placed` while traffic enters the frame. Stable unpacked world lists with at least 512 instances round capacity to 128 descriptors. Padding uses live geometry with a zero visibility mask. Compact lists keep their exact length. Count rebuilds alongside updates and check total traversal time for degraded refits.

### Clearcoat and sky checks

In views 21 and 22 the outer layer of smooth coated materials gets a full-resolution reflection in `ShadeRasterFilm` after denoising. `ResolveRasterOptics` handles projected mirror insets and closed media before `CompositeRaster` adds foreground glass, emission and atmosphere. The optics dispatch is skipped when both masks are empty. Check driver completion and pipeline readiness for all three stages on cold startup. Check a mirror behind glass, a foreground lamp, virtual motion and a view without optical surfaces. If the helper restarts without DXR, inspect `UpscalerHelperPrevious` for the last driver operation and `Upscaler` for the exit code. The base still uses stochastic transport and its usual filter. The independent layer fades into that transport between 30 and 45 metres and between coat roughness 0.065 and 0.10. The first sharp reflection and nearby glass can trace up to 192 metres within the scene range. Missing scene geometry cannot appear in these rays.

Inspect a polished panel facing windows and thin wires, then rotate the camera and move the vehicle. Check for broken lines at silhouettes, duplicate highlights and trails on the moving panel. Compare a dirty panel, a rough finish, foreground glass and water. At the same camera position compare the default experiment mask 114 with 122 (built-in filter instead of NRD). Compare GPU final/post time as well as bounce and frame time.

For exterior reflections, the adapter draws the game's volumetric cloud field with `RayClouds` over the native sky. The cloud march uses the same hemisphere origin and axes as DXR. Only the march transforms UVs, so half-resolution upsampling still follows the target texels. The HDR map keeps the sky exposure. Water and mirror cameras retain their perspective projection.

In daylight with visible clouds and `CloudReflections = 1`, capture `REFLECTION_MAP_COLOUR` during an update. With half-resolution clouds enabled, check the intermediate cloud target for nonzero radiance and transmission below one, then check the packed sky pixels (alpha −1) at matching directions. Compare the horizon, overhead clouds and a rotating camera. A bound hemisphere alone does not establish that it contains clouds.

In the helper log, `DX12 film` counts rays per frame. Upward misses are grouped by camera sky, hemisphere and procedural fallback. The last field counts frames with a supplied hemisphere in each 60-frame sample. With `RayTracedEnvironment = 0` the hemisphere count must be zero. Camera sky can still be available. Check the first exterior view after a cut and the transition indoors. Standalone replay has no live host layers.

### Near geometry and streaming

Use **RT Geometry Detail** in Graphics or `RayTracingGeometryDetail = 1` under `[REFLECTIONS]` to enable this experimental path in independent cameras 21 and 22. Switching it resets scene residency. Other producers opt in by including `DetailEpoch | RasterEpoch` in the scene epoch. The original mesh remains the root. The helper partitions it into connected groups of up to 48 faces and produces independently addressable pages of up to 128 KiB. Tier 0 retains the triangles, tier 1 adds narrow coplanar shading bands, and tier 2 adds cubic PN patches, constrained Loop edge points, convex edge rounding and small interior displacements from the four atlas relief channels. These amplitudes are estimates. Boundary edges stay fixed. Degenerate, nonmanifold and open edges get no bevel.

The initial scope is rigid, opaque geometry of at most 6,144 triangles and 65,536 vertices per input mesh. Deforming meshes, cutouts, emitters, transparent layers, imported PBR maps, damage weights and LOD fades retain their original geometry. There is no change to physical collisions. The camera and first glossy segment can use coplanar bands while diffuse rays and shadows use the parent. If the camera excludes a body part, reflections retain the world mask. Physically displaced covers go to every ray type to avoid self-intersections against a superseded parent.

The helper chooses page detail by projected error, recent GPU feedback and predicted camera travel. The feedback bitsets cover camera, glossy, diffuse and shadow hits. A collision can only affect priority. The scheduler favours recent camera hits and complete nearby meshes. Each placement chooses its own levels and reserves a complete cover. Matching content, page and level reuse one BLAS across placements and source IDs. Prebuild sizes replace initial estimates. When space is tight, older unused variants retire first after their compute fence completes. The CPU worker loads and constructs pages. Straight edges and faces with no relevant shape or shading change keep their original topology. A separate compute queue builds up to six page BLAS per packet. The helper only publishes complete covers after the build fence completes. A missing page keeps the previous ready variant or the original mesh. The extra BLAS and retained indexed streams share up to 10% of the world budget, capped at 64 MiB, and yield to base scene pressure. GPU attributes and scratch require additional memory.

Up to 64 of 256 ranked placements can request reductions. Their queue has 16 of 96 pending page slots. Each packet visits these requests first, allowing up to two layouts, four page requests and two BLAS attempts. Near refinement can take any remaining packet work within the overall limits of six layouts, twelve requests and six BLAS attempts. During static reuse, pending reductions are rechecked against current visibility and projected deviation. Reclaim protects recently requested variants for the twelve-tick selection interval unless base geometry is under pressure.

Both capture tools export `DX12 lod_frame` fields with a `lod_` prefix. Compare `lod_hold` with `lod_occluded` before interpreting a zero count. On reuse, the static scan covers only outstanding reduction candidates. Follow `lod_coarse_candidates`, `lod_coarse_ranked`, `lod_coarse_requests`, `lod_coarse_builds` and the three active reduction counts across frames. Layouts, page requests and BLAS attempts have different units. Per-stage limits, pending fences, failed pages, projected deviation checks, exhausted choices, expired tickets and evictions are recorded separately.

The raster cull pass reports visible, Hi-Z hidden and off-screen placements through the fenced readback. A visible child wins over a hidden sibling. With ray primaries the scheduler still uses distance, camera direction and ray hits. Hidden geometry stays available to reflections and shadow rays. Three whole-mesh reductions target 50%, 25% and 10% of source faces on eligible rigid static meshes of at least 32 faces, beyond 4 m and within the predicted 120 m range. The worker locks seams, open boundaries and sharp edges. It checks winding, UV drift and projected deviation. A mesh can stop before its target or retain the original. Reduced covers use one BLAS across all ray masks. Near refinement still operates within 36 m.

The adaptive error multiplier ranges from 1 to 4. Sustained pool occupancy above 85% or a loaded pool with a backlog or costly scene updates increases it. Sustained occupancy below 70% with spare time lowers it. The hard memory ceiling still applies. Read `DX12 lod_frame` in the helper log and compare [LOD sweeps](scene-replay.md#geometry-studies) before attributing frame time to geometry.

On Windows the worker stores content-keyed geometry under `%LOCALAPPDATA%/RenderScene/Geometry-v1`. The cache has 4,096 page slots, 512 source slots of up to 256 KiB and 512 sector lists. A 48 m sector can prefetch static geometry before the adapter encounters it again. The adapter still owns placement, material binding, visibility and destruction. A cache entry by itself cannot create an object. Missing or corrupt files are regenerated. Delete the directory with the helper stopped to measure a cold run.

Use **RT Geometry LOD** under **Graphics > Debug** or set `RayTracingGeometryDebug = 1` under `[DEBUG]` with geometry detail enabled. Gray marks the original surface and tier 0. Cyan marks tier 1. Tier 2 runs from yellow to red in 0.5 mm steps up to 5 mm. Green, blue and violet mark the half, quarter and tenth targets. This shows the maximum normal displacement per page, measured at generated vertices relative to each source triangle plane and scaled by the largest transform row length. Nonuniform transforms give an estimate. The overlay uses the primary hit, including through foreground glass.

The `Geometry pages` line reports placed pages per tier, original and replacement triangle counts for covered objects, the number of pages reaching 1 mm and peak displacement in mm. Waiting counts outstanding layouts and missing or in-flight pages in admitted covers. Tickets count outstanding CPU page requests. Deferred objects exceeded the page or instance budget.

For a comparison, drive the same route twice, then inspect a close wheel, concrete corner and road in grazing light. Check thin openings, UV seams, mirrors, fast turns and a teleport. In the helper log compare the `Geometry pages` visible, waiting, generated and disk counts with the GPU visibility, direct and bounce timings. Allow streaming to settle after a menu change.

For a visual check, look across a sunlit hood and curved windscreen, then move the car. Paint grain should stay on the panel. Inspect a nearby face in side lighting. Check the nose, brow and cheek as the head moves. The NRD path diffuses a fraction of the lighting across nearby skin pixels. Hair coverage should remain steady when stationary. Check a distant cloud against a building edge. Shoot a light wall, inspect `decal replays` in scene stats and move an object between the camera and the mark. Compare blood splashes with a spreading pool. Watch the wet highlight and check for residue after the pool disappears. Fire several bursts across a dark backdrop. Check `effect replays` and look for the orientation of narrow streaks, single flashes and particle meshes. The adapter replays these draws with their original depth test into a separate HDR layer and reuses the glass scene colour slot in the independent camera. Walk through grass and pause for several seconds to check placement and wind. Turn the camera past the edge of a grass patch.

Check headlight origins and turn signals on stationary and moving cars. For close vehicles, the adapter uses the component positions when available and keeps the submitted positions otherwise. Check front, rear and side glass on a nearby skinned vehicle within the live pose budget (up to eight vehicles within 35 m).

Once the helper submits an independent frame and a recent completed GPU sample contains solid pixels, the next matching frame can skip game SSR, SSGI, contact shadows, reflection clouds and AO. It can also skip the pre-fog history copy, reflection replays and water mask passes. The exterior reflection pass stays active when the independent camera requests the host hemisphere. Solid pixels confirm activity only. They give no estimate of scene completeness. The game still draws water and sky.

Camera cuts, missed acknowledgements and view or settings changes interrupt these skips. SSR waits for a successful history copy before resuming. An unexpected fallback can show a frame without the skipped effects. Set `RayTracingRasterDisable = 96` to keep all these passes running for comparison.

RAGE still renders the original scene. The bridge keeps its base inputs for fallback, upscaling and presentation. The switch does not remove shared texture allocations. While the camera pipelines are pending the helper clears applicable reflection outputs and uses the game's original image. Switching the active camera resets temporal history.

### Raster comparisons

Set `RayTracingRasterDisable` under `[DEBUG]` and reload with **Ctrl+Shift+F10**. Start at zero and add values to disable individual features. Changing this mask resets the raster history. Keep the chosen view in the INI when reloading.

| Value | Feature disabled | What to compare |
| --- | --- | --- |
| 1 | Current-frame Hi-Z | In 16 compare gaps and submitted draws in a dense street. Hi-Z needs 256 candidate draws. Large static opaque draws seed 8×8 and 32×32 tiles |
| 2 | Direct and indirect reservoir reuse | In 21/22 compare lamp shadows at night and indirect light around moving occluders. One rotating pixel per 2×2 block can reuse diffuse paths from the preceding frame and adjacent cells after ray visibility checks |
| 4 | Spatial filter | Compare noisy glossy and diffuse light and fog across object silhouettes. Stable opaque surfaces retain temporal accumulation |
| 8 | Static sample reuse, Hybrid diffuse budget and legacy path budget | Disable holding stationary secondary samples. Independent PT always allows three segments. The separate NRD checkerboard still applies to rough surfaces |
| 16 | Missing geometry repair | Compare unfilled gaps against mode 16 |
| 32 | SSR, SSGI, contact, cloud and RAGE shadow/reflection skips | In 23 and independent 21/22 keep these game passes running, including sun cascades, lamp shadow maps, water/env reflection maps and independent camera reflection captures |
| `RayTracingSkipRage3D=1` (`[DEBUG]`, live-reloadable) | Opt-in full RAGE 3D G-buffer bypass | When an independent DX12 camera (21/22) is confirmed active, drops `_DEFERRED_GBUFFER_*` 3D draws so only DX12 + 2D HUD render |
| 64 | AO skip | In 23 and independent 21/22 keep game AO running |
| 256 | Stationary history | Restore the strict jitter test even below 0.1 pixel of physical motion |
| 512 | Tile and multi-segment queues | Keep each secondary path on its original lane within the 16×8 group |
| 1024 | Endpoint cache | Rebuild terminal diffuse hits and disable filtered film hit reuse |
| 1048576 | Independent shadow maps | Trace local and solar shadows in both independent cameras |
| 2097152 | Clearcoat queue in both independent cameras and Hybrid hit reuse | Dispatch full-screen clearcoat and shade every hit |
| 4194304 | Hybrid material lighting | Restore the previous ambient split and stochastic glossy selection on rough materials |

For a comparison against the previous independent Hybrid settings use 7340032, then zero. Keep the camera, time, weather and hardware primary setting fixed. Allow at least two fresh 60-frame GPU windows after each change. Compare total frame time alongside the individual timers. The atlas can add draw work when many nearby casters move.

Hybrid uses one segment. Independent view 22 allows up to three segments regardless of budget, motion or distance. Misses, terminal surfaces and Russian roulette can end a path earlier. The legacy screen-input path retains its budget controller. With compaction, the first pass groups pixels by lobe, material and sampled direction. Each active wave reserves a contiguous run of continuations and groups them by lobe, surface finish and four direction regions. Subsequent indirect dispatches read their arguments directly and trace only surviving paths. The third segment reuses the first queue's storage. If the optional path buffers or pipelines are unavailable, mixed lengths use the original tile queue and fixed depths use the unified loop. Experiment bit 1 forces the tile queue for comparison. Disable bit 512 bypasses multi-segment queues.

The default `RayTracingRasterExperiments` mask is `114` (2 + 16 + 32 + 64). The logged mask includes the experiment bits shifted left by 11.

| Bit | Effect |
|---|---|
| 2 | Allocate 32 MiB for world-space irradiance and 8 MiB for reflected lighting and enable diffuse probes in independent views. Direct-only and terminal estimates have separate keys. Entries survive up to seven frames without a write. One quarter of keys refresh each frame. On broad diffuse hits, an empty cell can use two agreeing neighbours on the same mesh and tangent axis for up to two frames. Interpolated samples never populate the cache. Check the `world hits` counter and watch for light leaking through thin walls. |
| 4 | Disable volumetric cloud allocation and rendering on a cold start. |
| 8 | Disable NRD initialization and denoising. The spatial filter remains available. |
| 16 | Skip extra pane and emission queries on secondary diffuse rays in independent views. Compact first segments use specialized diffuse shaders. Later segments still select their lobe at runtime. |
| 32 | Enable albedo demodulation and the wider spatial filter when available. |
| 64 | Compact active paths into diffuse and glossy queues sharing four bytes per allocated pixel. Independent view 22 prepares the multi-segment path up front when queues are enabled. Its state and continuation index use 28 bytes per pixel up to 384 MiB. Water shares the 24-byte path state. |
| 128 | Request hardware primary visibility with retained mesh buffers. Both independent cameras (21 and 22) request these buffers by default with RayTracingHardwarePrimary=1. Clear this bit and set RayTracingHardwarePrimary=0 to compare against the TLAS primary. Unavailable indexed streams fall back to ray visibility for the whole frame. |
| 256 | Enable DX12 HDR post-processing, including bloom and tone mapping. |

Use `118` to disable clouds, `122` to disable NRD or `126` to disable both with the other defaults unchanged. Restart the helper to isolate resource creation. Live toggles keep previously allocated resources alive. The bounce log reports actual `clouds`, `NRD` and `compact` frame counts. NRD requires active compaction and spatial filtering. RELAX receives the first secondary distance for each lobe. A miss uses the ray limit. The history checks depth, normal, roughness, metallic and material family. The log includes wavefront frame counts and mean second and third segment counts over the window. In independent view 22 look for nonzero second and third segment counts in a scene with multiple scattering surfaces, even under sustained GPU load.

Water uses a separate GPU queue. A camera hit or a terminal secondary hit appends one job per affected pixel. The water pass runs after the final bounce and before accumulation. It preserves the first hit distance and the original diffuse or glossy channel. Water-enabled views allocate a four-byte job index per pixel. An independent view without wavefront storage also allocates the 24-byte path state. The buffers persist across live switches.

For a water check, compare a dry street, a shoreline reflected in glass and an underwater camera. Check foam, refraction, total internal reflection and the absence of stale highlights after leaving water. Compare masks 114 and 98 to isolate the fast diffuse path while keeping compaction enabled. Check the first segment timings and the total over the same 60 frames. Look for a cold start with no unified bounce shader when both compact queues are ready.

The direct light pass traces both apertures of a paired spotlight. It tests the two strongest lamps individually on static rough surfaces with history, and four on dynamic or glossy surfaces or without history, out to 55 m. The remaining lamps feed a fresh reservoir that can merge one temporal and three spatial candidates. The resulting lamp estimate competes with nearby emissive triangles for one visibility sample. Lamp and sun blocker hints are checked against the current ray and triangle. SIGMA still queries for closer blockers. Test a moving car crossing a streetlamp. Inspect sharp reflections at grazing angles and distant cutouts in fences. The material shader selects texture mips from ray width, incidence and triangle UV density. Smoke and glow use 64×64 screen bins and depth-sorted lists of up to 64 particles per 8×8 tile. Reflected sky updates every fourth frame and after lighting or camera changes.

Use disable mask 1792 to turn off static history, tile queues and the diffuse endpoint cache together. The independent camera adds internal bit 128 to the logged mask, giving 1920 for this comparison. After warm-up compare `DX12 bounce mode` and `DX12 GPU mode` over the same 60 frames. Held and traced count pixels per frame. Rays count continuation queries, excluding shadow and pane tests. The cache percentage uses final diffuse hits as its denominator.

The cache reuses the current frame's direct light on static matte surfaces after checking triangle identity, depth and facing. It shares existing buffers. Highlight intensity and shadow boundaries can differ slightly from full shading. Compare with bit 1024 alone at a sunlit wall and along a shadow edge.

The [CE room and building adapter](ce_interior_portals.md#building-swaps-and-the-independent-dxr-camera) filters exterior buildings for enclosed rooms in both independent cameras. In this case it also skips exterior fog and directional light, keeps drawn lamps and limits supplementary light submissions to the active room and emergency flashes.

Independent Hybrid blends 35% analytic ambient with 65% sampled diffuse continuation outdoors. As the interior blend rises, the analytic share grows to 65% and the sampled share falls to 35% for the camera bounce. It uses directional probe irradiance at matte endpoints and a broad environment reflection on rough uncoated static dielectrics. Wet roads, metals and coated materials retain traced reflections. Legacy Hybrid blends 65% analytic ambient with 35% sampled continuation. Directional lighting and shadow tests retain full weight. Path tracing supplements sampled indirect light with a bounded diffuse contribution from probes and the ambient hemisphere. On static rough opaque surfaces one pixel per 2×2 block always updates. The others can hold the prior signal when motion, depth and jitter keep the same sample valid. Compare `DX12 secondary pixels` held and traced counts with bit 8 on and off.

The independent camera uses four 16×16×8 probe grids at 0.5, 1, 4 and 16 m. The scheduled update budget averages up to 128, 256, 64 and 64 cells per frame respectively, plus newly exposed or invalidated cells. The finest grid slows updates fourfold in unchanged open space. At nearby walls a short ray checks at most one ambiguous contributing corner per interpolation. Compare `probe_visibility`, `probe_blocked` and the four per-grid GPU timings on both sides of a wall. Each directional lobe stores depth and squared depth for visibility. Static geometry changes invalidate nearby cells and dynamic casters affect the local lighting hash. Look for `DX12 GI changed cells` during streaming and camera cuts.

The GI representative visits the four pixels in checkerboard order. Temporal accumulation and RELAX/SIGMA or spatial filtering finish before the camera composites panes, fog, particles and underwater absorption. Rough surfaces use receiver motion. Smooth surfaces can also use the projected motion of a reflected object. RELAX shares one vector between signals, so the object correction is weighted by specular dominance.

RGBA8 uploads build a GPU mip chain with linear-light colour filtering for sRGB textures. Minified cutouts use fractional alpha coverage and normal-map variance increases effective roughness. Compressed textures retain their supplied levels. Check the edges of moving foliage and highlights while changing distance.

In the summary, visibility includes shadow maps and composition includes clearcoat. The separate `DX12 shadow maps` line and replay CSV isolate both costs. `DX12 Hybrid` reports feature activity and lamp refreshes over 60 frames. The GPU log reports primary shading under `direct`, secondary paths under `bounce`, and glass, emission, fog application and temporal accumulation under `composite`. For clustered lighting and asynchronous fog use the separate `RayTracingPerfDisable` values 512 and 1024. Search UpscalerHelper.log for `DX12 GPU mode`. Each line averages 60 samples on the direct queue. Only the legacy screen-input variant of mode 22 raises path pressure after six consecutive frames above twice the GPU allowance. The logged pressure is the current value at the end of the block. The legacy `fog wait` aggregate covers the join, clouds, fog, probes and billboard bins. `DX12 passes ms` separates those stages and reports classification, each bounce, water, accumulation and final composition with post-processing. The independent camera log also reports diffuse and glossy times under `DX12 first segment ms` and the mean water job count. The same line counts frames with water above a solid roof in `water overhead` and frames with active underwater absorption in `submerged`. A dry tunnel below a river should keep `submerged` at zero as the camera turns, including where the water grid switches between dry and wet cells. In open water, move the camera at least 5 cm below the surface to check absorption. Geometry above the waterline and moving objects are excluded from the roof test. The unified path charges the entire dispatch to the first field. The water interval is included once in the total and is separate from direct and bounce times. `DX12 async ms` reports averages for the overlapping compute frames using that queue's clock. These intervals overlap the direct queue and must stay out of the direct total. Total time covers the helper raster passes, excluding scene uploads, the original game passes, upscaling and presentation. Use frame time as well when comparing 21 and 23. `reduce 1` in coverage logs indicates eligibility. The skip masks still apply.

The packed G-buffer uses 40 bytes per allocated pixel. Including depth, motion, two histories for each lobe, two moment images and filter scratch gives 104 bytes per pixel. Direct light history adds 16 bytes, raster visibility with depth 20, and the distant horizon with depth 12. Wavefront path state and continuation indices require 28 bytes. The film and water passes reuse the path state and a four-byte job list. Endpoint indices use another four bytes. Half-resolution GI histories cost roughly 20 bytes per full-resolution pixel. NRD external textures account for 51 bytes per pixel before internal pools. Diagnostic output adds eight bytes only during the requested export.

The helper logs allocation sizes by group on a camera route change. NRD includes permanent and transient textures. Separate logs report scene buffers and the process's DXGI local usage and budget where available. Resource allocation sizes include alignment and can survive a mode switch. The group subtotals exclude retired allocations, uploads, geometry, acceleration structures and several other targets. Use the budget readings to check pressure during resize and mode changes.

## Wet reflections and animated signs

In the normal view at night, use the Burger Shot corner near (-198, 275, 14) during rain. Compare the neon in a puddle, on the surrounding wet film and on the car. Tilt the camera down until only the reflection remains. Check the cycling neon on model 17242 and the video wall on 17236. With `RayTracingSceneLog` enabled, the Signs log reports how many placements used their own animation tracks outside a captured draw. Changes in animation alone should leave the geometry revision intact.

For layered video walls, look up from (-234, 442, 14) towards (-229, 460, 32). Compare the green bottle and the yellow phone panel on model 17234 in modes 0 and 22. In the native draw, both use a shared 128 × 128 overlay tiled at roughly 128 texels per metre. The bottle artwork uses about 18 texels per metre. As the camera pulls back, the fine grid should fade before the lettering loses detail. Check for moving dark bands during slow pans and verify that the grid remains visible up close.

For scrolling LEDs, face the boards near (-269, 421, 39), then turn away while keeping a reflective surface in view. Check the ticker run and dot counts in the material inspector. Visible boards get first use of the column budget. Offscreen boards must still be submitted by the game and within the DXR scene radius.

## Moving aircraft

On Complete Edition, watch a low pass over Alderney near `(-1508, 324, 17)` in views 0 and 22. Locate the moving building with model hash `0xE63C5DAF` (model 2247) and follow one entity through the 320–600 m overlap between the horizon and the local scene. Check that the wings and nose move continuously against the sky, including with a stationary camera. Follow the aircraft beyond 600 m while still inside the far clip.

In a scene capture, each visible aircraft should have one current transform per owner across its rigid meshes in the dynamic prefix. Check that the static tail and horizon contain no copy of that aircraft. When the pool slot is freed, its previous handle must stop producing instances.

## Intact fragment props

DXR places each rigid child in the root drawable's bind pose. On Complete Edition, the child at `fragType+0xD4[i]` stores its drawable at `+0x90` and its skeleton index in the word at `+0x0E`. The game reads that word at `0x8DE966` and `0x8DE565` for the matrix and bone tables. The byte at `+0x0C` selects a bit at `0x5F8B3E`. Coinciding values can hide a binding error.

For a placement check, use an intact `BM_NYtraflite6d` (model 1951). Child 4 belongs to bone 4 on the overhead arm, about 5.74 m above the base. Child 5 belongs to bone 5 on the pole, about 2.56 m above the base. The mask indices are reversed. On `NYlamp6c` (model 1920), children 9 through 14 use bones 5 through 10. Compare the transformed geometry with the raster image. These indices are examples for inspection only.

Compare modes 0 and 22 at the standalone `cj_telgrphpole_4` (model 1158) near `(-1472.25, 414.63, 18.77)`. Its detailed drawable has six meshes. Check that the post and hardware occlude wires behind them, the leaves retain cutouts and the lamp lights up at dusk without illuminating the whole post. Repeat on a breakable streetlight while crossing the 25 m close-object boundary.

## Vehicle lights

Run `python3 tools/dxr_editor.py view lenses` to isolate native vehicle lens emission in traced DXR samples before filtering and glass attenuation. SSR appears blue. Black DXR pixels include reconstructed samples and rays with no lens contribution. Use `inspect X Y` on the vehicle itself to read the gain and the channels referenced by its source vertices. Use `view off` to restore the normal view.

In lens view the helper logs one sample every 12 rendered frames in the UpscalerHelper log. Match the frame and vehicle owner before comparing masks. Each bit corresponds to a native dimmer channel. `bright` means a value above 1, `hit` marks candidate triangles, `visible` requires a texture and passes the LOD and housing checks, `powered` passes the material and vertex checks, and `textured` passes the texture and alpha checks. Bit 15 marks unknown channels. Only main reflection rays contribute. SSR skips, occlusion beyond the ray endpoint and missing geometry can all leave an empty hit mask.

For isolated channels the log also gives the native value, approximate peak radiance and a render pixel before glass and SSR resolve. Coordinates above 4095 are omitted. The material inspector reports `lens replays` for the whole frame. These are native vehicle draws added to the SSR history after the fog copy, with depth writes disabled.

## Exterior reflection sources

Use matching ASI and helper builds with upscaler protocol 35. Set `RayTracedEnvironment = 1` under `[REFLECTIONS]` to reuse the exterior paraboloid. The default is on. Set it to 0 for a comparison with the previous SSR and DXR path. The native map still supplies the sky on ray misses in both modes.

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

Vehicle paint always traces foreground geometry. Stable paint can reuse distant facades after depth, normal, motion and colour checks. At roughness below 0.10 only a confirmed sky miss can shorten the ray. Emissive lenses still use the original ray up to the nearest surface. The vehicle counters report bounded rays, including those that strike foreground objects. These rays still count as primary rays.

Opaque edges, steep depth changes, interiors, invalid capture matrices, missing INTZ and maps older than two frames keep ordinary tracing. The colour and depth copy is 256 × 256.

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

Each 256-square procedural slice contains two slopes, roughness variation and relief. D3D9 binds a wrapping mip chain on s13. DXR stores the four slices together after the texture and opacity tables. Both use four repeats per diffuse UV and fade detail between 12 and 28 metres. DXR skips the extra fetch for coarse rays. The deferred rain pass still uses its existing film and puddle model. The wet column applies to rebuilt ray hits.

Compare the same road, kerb and wall in regular view and DXR albedo view (10). The material inspector reports atlas families present on the selected model. Check that lane markings, drainage grates and advertisements retain their original colours. Use mode 1 to compare the dry surface and wet film and inspect distant surfaces for shimmer.

### Individual overrides

Use sections `[DXRPBR1]` through `[DXRPBR64]` in the FusionFix INI. Set `Texture` to the exact base diffuse texture name, ignoring case, and restart. The prefix `pack:/` and extension `.dds` are optional. The shipped tyre rule sets only F0, preserving the original gloss map. Clear its Texture field to disable it. Leave any channel at -1 to keep its existing response. `Roughness` runs from smooth to rough with a minimum of 0.045. `Metallic` blends from dielectric (0) to metal (1), tinting reflections with the base colour and reducing diffuse light. `F0` sets dielectric reflectance at normal incidence from 0 to 1. A typical dielectric uses 0.04.

These settings affect DXR shading on non-emissive surfaces outside storefronts. DXR evaluates these materials with its own lighting even when the hit is visible on screen. Wetness and dirt still apply. The deferred path matches the diffuse texture on sampler zero for entity and fragment draws in the main G-buffer. The patch covers common opaque world, terrain and vehicle shaders. It converts roughness to the game’s gloss encoding and approximates metal reflectance with a scalar derived from the base colour. Only DXR supports coloured metal F0. Forward effects, separate character draws and unsupported shaders retain their original response. Use GGX Lighting for the deferred GGX highlights. SSR reads the resulting G-buffer.

## Checks for a packaged build

For animated buildings in Complete Edition, check the tower from (-261.72, 250.37, 14.09) facing southeast toward the garage. The nearby building query includes the separate animated pool. Model 17232 is the detailed tower, 17216 is its LOD, and 17006 supplies separate glass and fittings. In the mesh view check that the facade blocks the street behind it. In the lit view check that the record rotates independently near (-235.27, 242.09, 27.36). Move away and back to check the LOD transition and shadow coverage.

For camera and vehicle timing, use a chase camera at steady speed, then brake and turn. Compare the body and wheel positions in the depth and mesh views with the lit view. Watch the driver relative to the seat during braking and turns. The seated pose follows the current chassis while the head and arms should still move independently. The scene inspector reports cumulative `scene sync matched` and `fallback` counts. A match means the camera used the geometry and lights attached to its render list. After startup, look for a rising fallback count during motion. With `RayTracingSceneLog` enabled, the Lights log also prints the camera and draw-list frame numbers.

At night, hold the camera still near two headlights and a traffic signal. Check for fluctuations between actual lamp transitions. In the independent views, nearby traffic lights have priority during light list overflow. The renderer evaluates fixed sources at the submitted position each frame. Open a car door and check that interior light reaches the ground through the opening, with the floor blocking it below the car. The lit scene view sums secondary lights directly and tests visibility for the two brightest local lights. The reflection path keeps its original sampling budget.

1. Walk and drive across a building switch distance. Compare a storefront reflection with the native view. Inspect transition counts and watch for missing siblings under streaming pressure.
2. Check distant traffic by day and night. The independent camera reads CE vehicle and glow batches. The adapter reads the CPU geometry of the selected drawable even when the draw buffers are write-only. It checks the draw counts and skips missing CPU streams, meshes exceeding 64 triangles or 256 vertices and unavailable textures. Check the transition from visible pool vehicles to distant models at the game’s fade distance. Active headlight projections supply directional, depth-tested glows from 55 m. The adapter considers up to 160 visible vehicles and 384 glows after nearby effects. Check the `effects` line in `--scene-info` for daytime surface triangles. The placement report includes a `distant hooks` mask (1 vehicle batches, 2 glow batches) and cumulative counts for submitted batches, observed indexed draws, accessible textures, supported meshes and emitted objects. Emitted objects can still be hidden by depth or texture streaming. Set `RayTracingDistantTraffic = 0` under `[REFLECTIONS]` and restart to isolate this path. Check for light leaking through unloaded buildings.
3. Pick one source and one model, change them, save each, reload and verify persistence. Check an overnight interval and replay a named cutscene twice.
4. Compare smoke and sparks in reflections with their native draws. Captured lit sprite batches use geometric billboard extents and procedural falloff. Dynamic buffers require a warm-up draw and a bounded streaming write. Other effects can still use light proxies. Set RayTracingParticleStreams to 0 under REFLECTIONS and restart to isolate buffer capture issues.
5. Check water impulses, wakes and the reflection of a moving vehicle. Inspect windows while strafing. The two targets track reflected hit depth separately from receiver depth.
6. Check the helper's opacity map log and the scene inspector. With recent headers and DXR 1.2 the helper can use uniform triangle indices. Mixed coverage uses shader evaluation. Compare foliage silhouettes, frame time and mesh rejection counts with a DXR 1.1 device.

## Vehicle glass reflected in paint

Face a parked car from just above the bonnet in first person. Keep a bright building or sky above its windscreen and compare the bonnet as the viewing angle changes. Repeat with moving traffic.

- With SSR and SSRCarWindows enabled, SSR debug view 3 marks hits on replayed glass in yellow. The placement report includes the number of successful glass replays. The ASI and the three forward vehglass shaders must come from the same package.
- With SSR off and RT Reflections on, the nearest vehicle pane can reflect one additional ray. Check the visible cabin through tinted glass, including when the background is sky.
- With both enabled, the captured pane takes priority over a more distant opaque hit. Check the edges in motion and after cutting the camera. The SSR lookup estimates pane motion from the paint, which can differ between moving vehicles.

Both paths limit pane intersections to five metres from the reflecting paint on nearby vehicles. The SSR capture uses one full-size RGBA16F target allocated on demand.

## Reflection and water regression route

Use normal gameplay rendering and compare the same camera, weather, time and resolution. Capture both a still and a moving sequence. The experimental scene view has a separate composition path. Use the complete package, including the updated WetGround shader and helper.

1. **Wet streets and vehicle glass.** Look along a flat, textured road in rain. Check the same puddle with SSR alone, DXR alone and both enabled. Look for holes on rough asphalt and reflections climbing walls. Repeat from the hood camera as another car crosses and turns. Follow its windows, brake lights and a scrolling sign in the paint. The geometric slope controls pooling. The material normal still affects reflections. Existing INIs override the new default of `WetPuddleRoughness = 0.04`.
2. **History.** Drive from a bright street into shadow, switch headlights, stop and cut the camera. Look for trails in diffuse light, flashes on glass and stale shadows. The sharp layer isolates selected emitter and pane contributions using the existing hit guides. The diffuse estimate has a separate short history. These optional targets together cost about 15.8 MiB at 1920 × 1080 before allocation alignment.
3. **Night lighting and fog.** Compare a quiet street with a dense intersection. Check fog in wet pavement, glass and water while rotating the camera. Record CPU frame time and GPU reflection and lighting times. At 64 or more lights the helper builds a tree each frame. Shaders use it outside the grid and in cells with more than 48 candidates. Reflected fog integrates one or two samples along the reflected segment. Check for changes at the grid boundary.
4. **Water.** Start, turn and stop a speedboat, then move the camera along the wake. Check foam decay, spray occlusion against the hull, camera cuts and frame time near several boats. Compare a quay and a shallow beach with refraction and caustics on and off. Shore contact uses visible neighbours. Shallow breakers also use a bottom hit when available. Surf changes shading inside the water mask. Spray uses up to four clusters of six procedural drops per pixel.
5. **Translucent fabric.** Compare views 0 and 22 in the apartment near (-969.5, 891.1, 19.1), looking toward positive Y. Check the curtain (model 5659) and lampshade (2511). The folds should retain colour against the wall and the shade should soften the bulb behind it. Move across the lamp and check both faces. The glass bottle on the same table should still reflect its surroundings.
6. **Two-sided wallpaper.** In the same apartment near (-968.7, 887.9, 19.4), face the wall above the telephone beside the door. In view 22 move sideways past the lifted corner. Check that the stripes stay on the front, the underside keeps its own texture and the fold casts a contact shadow onto the plaster. Repeat with rasterized camera visibility. A single unpaired triangle must remain visible from behind.

## Volumetric light

Modes 21 and 22 with an independent camera extend atmospheric extinction beyond the 96 m local light volume. With Volumetric Fog enabled, they use the interpolated height profile from the timecycle. Otherwise they estimate distance haze from the scene and weather. Check the same skyline through a weather transition, including the silhouettes of distant vehicles. Host raster mode keeps its own fog pass. Archive format 7 includes the optional profile. Earlier captures default to zero.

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
| 4 | Close reflection priority, reduced paint bias and tighter hit distance filtering | Inspect wipers, mirrors, trim and paint for detachment or self-intersections while turning slowly. |
| 8 | Finite radius of the strongest local lamp | Compare shadows at the foot of a post and farther away. Check for shimmer with history active. |
| 16 | Additional fog scattering | With nonlegacy volume fog, compare sun shafts and overlapping headlamps. Check that flashing lights leave no trail. |
| 32 | Variable water film on reflected surfaces | Stop the rain and compare drying across pavement and moving paint. |
| 64 | Spreading tracks and additional blast foam | Turn a fast boat, then inspect the old trajectory and a nearby explosion. Compare from the same distance. |
| 128 | Static triangle lighting cache | Turn away from a matte building on a wet street. Check the reflected wall and shadows from passing traffic. |
| 256 | Shared SSR coverage and confident boundary skips | Enable tile classification and SSR. Slowly turn past a car window and a puddle edge. |
| 512 | Additional 4 × 4 sampling | Use adaptive rays and tiles under budget pressure. Look at distant rough surfaces and silhouettes. |
| 1024 | Main TLAS compaction | Keep specialised TLAS and GPU gathering enabled. Compare main instance counts, TLAS time and trace time by shop windows and vehicle lights. |
| 2048 | Earlier use of distant parent meshes | Under effect pressure, turn past buildings just outside the original view. Allow the static scene to refresh. |
| 4096 | Second GI segment and extra neighbour | Use diffuse GI and reservoirs in a coloured alley. Check light leaking through walls as vehicles pass. |
| 8192 | Glossy and close diffuse transfer | Compare the pavement next to a glossy car in sunlight. |
| 16384 | Independent headlamp visibility in fog | Move an obstruction across one side of a paired beam in nonlegacy volumetric fog. |
| 32768 | Two glass displacements and reflected tint | Look through both side windows from the bonnet and rotate the camera. |
| 65536 | Sun focusing by nearby curved vehicle glass | In bright sunlight check the ground behind a windshield. Flat panes should retain ordinary transmission. |
| 131072 | Material-specific wet response | Compare masonry, cloth, paint and metal during rain and drying. |
| 262144 | Stable dynamic and static slots | Compare `DXR scene slots`, metadata uploads and scene CPU time while driving. |
| 524288 | Full-packet TLAS updates and the relative compaction threshold | Compare `DXR TLAS decisions`, rebuilds, updates, build and trace time with traffic at the instance cap. |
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

The shadow grid stores 32768 additional triangle hints in a 128 KiB ring. Each hint must pass a current opaque triangle intersection. Prepared receivers use 24 bytes per half-resolution cell, about 11.9 MiB at 1080p. Allocation failure keeps the original decode path. Measure with the switch both ways on bandwidth-limited GPUs. The adapter checks poses at each scene submission up to 32 m, every two source frames out to 55 m and every four beyond. Objects behind the camera past 32 m also use a four-frame period so that reflected animations and shadows can advance. A missed phase is serviced at the next available submission. Check a walking figure behind the camera in a window reflection. The pose filter compares all matrices referenced by nonzero vertex weights. Car deformation still uses the full palette.

The cloud reflection map grows from 512 × 512 to 768 × 768 with a smaller allocation fallback. After a full refresh it updates one 256 × 256 tile per continuous frame. A cycle takes nine frames at the larger size. Check fast weather changes and camera cuts separately. The SSR composite filters premultiplied colour and transmittance together using surface gloss.

The triangle cache reserves 2 MiB for static matte hits. It keys samples by triangle, material, world cell, view, normal and local light state. Road entries expire after three frames and other entries after ten. The GPU can remove storefront-only and emission-only records from the main TLAS when dedicated lists cover them and at least 128 records and 1/16 of the list can be removed. The CPU still provides exact sizes. Main compaction uses an additional 1 MiB of descriptor storage. Tile coverage takes eight bytes per 8 × 8 tile.

The main TLAS keeps a dynamic prefix and a static range. A full packet can update it after warmup if the layout stays compatible and changes stay within the movement and replacement limits. Streaming and changes in instance count may still require a rebuild. The static range can retain its ordering even when a texture upload requires refreshing its metadata.

Stable lighting reuse covers receivers 12–35 m away. A five-frame pattern selects one phase below 0.5 pressure and two nonconsecutive phases at or above 0.5. Adaptive sampling also admits a second phase at low pressure on converged patches away from penumbrae. Reprojection, local light and caster hashes, depth, normals, luminance and short-term variance must pass. Check for one-frame lag at shadow boundaries. Debug views disable this path.

With `RayTracedTargetMs = 0`, the automatic controller removes the fastest and slowest samples from each 30-sample window. It reduces the target above 104% of frame time and restores it below 89% when resolution and effect quality have recovered. Compare the same camera path over several windows. A positive target holds the requested milliseconds fixed for timing comparisons. The helper still adjusts pressure against that target.

The extra GI segment uses one in eight eligible proposals below 0.75 pressure. A fresh segment requires a static hit. Below 0.5 pressure, a validated previous probe can supply incident light on an off-screen wall. Other paths require a reliable screen sample. Its direction and distance share one word with the geometry term. Reuse checks both endpoints. Glossy links and paired headlamp shadows run below 0.6 pressure. The second glass displacement and the beam area estimate run below 0.35. These are bounded approximations.

Enable `RayTracingRayCounters` for a diagnostic run. In `DXR reuse per frame`, surface counts show hits and attempts. Hybrid and stable tile skips count additional ray eliminations. GI links show successful reconnections and fresh extension attempts separately. They can come from different frames. Disable counters for timing.

Probe updates write a second 112 × 128 FP16 atlas. Readers use the previous completed atlas. Repeated diffuse bounces converge over frames. A change in nearby lamps or moving casters raises update priority within the wave budget. The main and reflected fog paths approximate multiple scattering using the previous light field and a wider solar phase function.

For timing, turn off `RayTracingRayCounters` and the lens inspection view. Check `DXR active paths` in the helper log. Compare total time with `RayTracingPerfDisable` at 0 and 1024. The latter runs fog and probes on the direct queue, which makes the individual timestamps meaningful. Compare 32 with 0 for material and directional sorting, 128 for GPU compaction and 8 for blocker reuse. Keep the same resolution and adaptive pressure.

## Checking DXR world startup

The first successful upscale can occur before any DXR pipeline has finished compiling. In the helper log, compare each `DXR driver begin` with its corresponding `DXR driver end`. The rendering thread reports ready pipelines separately. While an independent camera waits for pipelines on shared fences, `DX12 camera pending` samples the input and output fences about once a second after submission. Each pair shows completed and submitted values. Compare progress over several frames. An occasional lag at submission is normal. A successful response alone does not establish GPU completion. When the adapter name contains RADV, the primary reflection shader uses DirectTrace with the full material model, ordinary lamp lists and no material sorting. Bit 32 therefore has no effect on that path.

During warmup the game collects the helper response before it queues the dependent output copy. The helper checks GPU completion and postpones optional GPU instance gathering until the requested pipelines are ready. The `DXR startup GPU complete` line marks the return to normal submission. For stalls, retain both Upscaler and UpscalerHelper logs including UpscalerHelperPrevious if present.

## Comparing DXR costs on one build

Use normal gameplay rendering. Keep the camera, resolution, graphics settings, traffic and weather as similar as possible. Let pipelines and histories warm up. In `[DEBUG]`, change `RayTracingPerfDisable` and reload with **Ctrl+Shift+F10**. Each bit disables a path. Add the values to combine them. The default is 0. Use 31 to disable the first five paths, 2016 for the second batch, 6144 for the third batch, 57344 for the fourth batch, 458752 for the fifth batch, 3670016 for the sixth batch, 29360128 for the seventh batch, 234881024 for the eighth batch, 805306368 for the ninth batch, 1073741824 for texture slot reuse or 2147483647 for all thirty-one selectable paths. These masks retain the common shader refactoring. Both runs share the same metadata layout and SSR fix.

| Value | Path disabled | Check in UpscalerHelper.log |
| --- | --- | --- |
| 1 | Empty glass and emitter segment rejection and spatial grouping of local reflection sprites | Empty segments, trace time and composite time with more than eight sprites |
| 2 | Compact glass and emitter TLAS | Subset counts, TLAS build and trace time |
| 4 | Separate diffuse hit pass | Surface time including traversal, with diffuse GI and reservoirs active |
| 8 | Sun, primary local light (including the reservoir sample), storefront and cross-frame secondary blocker reuse | Compare DXR sun segments, verified opaque blockers, traversals and surface time in daylight with local lights off to isolate sun reuse |
| 16 | Overlapping scene scans, sparse metadata spans and full-packet TLAS reuse | Scene CPU, allocator wait, upload KiB and TLAS counts |
| 32 | Reflection material queues and diffuse ray octant sorting within 8×8 tiles | Compare surface time with diffuse GI and reservoirs active, bit 4 clear and reflections off to isolate diffuse sorting. Compare trace time on wet roads for reflections. |
| 64 | Separate shadow TLAS | Shadow instance count, TLAS build and surface time |
| 128 | GPU descriptor gathering, including the shadow TLAS | GPU gather, scene CPU, upload KiB and build time |
| 256 | Second strongest local lamp blocker reuse | Verified blockers with bit 8 clear, especially at night |
| 512 | Shared 3D lamp masks and secondary shadow hints | Shared light grid, trace including grid build, surface and total |
| 1024 | Concurrent fog and probe updates | Async fog, async probes, total and resolve including the queue wait |
| 2048 | Reuse of subset block offsets, GPU lists and unchanged specialised TLAS | Subset reuse counts, instance upload KiB, scene CPU and TLAS time |
| 4096 | Sparse lamp masks, dense per-lamp masks in tree order, clustered primary selection and emergency light word rejection | Trace including grid build, surface and total with bit 512 clear in a night scene with at least 64 lamps and more than 48 in one 24 m cell |
| 8192 | Fog lamp masks by cell and height, including empty slab rejection | Fog, trace for reflected air and total in a street with many lamps |
| 16384 | Verified lamp blockers and parallel sun segments along a fog column | Volume shadow segments and avoided traversals with ray counters on |
| 32768 | Hardware trilinear filtering of the fog volume | Resolve and total at native resolution |
| 65536 | Shared half-resolution lighting samples and tile activity checks | Resolve, total and p95 with surface lighting active. Check dark interiors, water edges and flashes. |
| 131072 | Selective reflection borders and shared decoded normals | Filter on glossy cars and wet asphalt |
| 262144 | Shared temporal samples and skipping unused neighbourhood statistics | Temporal on moving vehicles and after camera cuts |
| 524288 | Indexed matching of reordered instances and previous transforms | Scene CPU, game DXR.Publish scope and RayTracing transfer counts |
| 1048576 | Reuse of static visibility columns | Static visibility rebuilds and hits with bit 1 clear |
| 2097152 | Packed attribute uploads and combined vertex read states | Pose staging ranges, transitions avoided, GPU uploads and BLAS time |
| 4194304 | Reusable mesh membership and pose checks | DXR.Publish and scene CPU time with pedestrians and repeated meshes |
| 8388608 | Per-buffer tracking of changed instance descriptors | Instance KiB in DXR scene upload per build, including subset lists |
| 16777216 | Reuse of emitter sampling data in each frame buffer | Helper CPU time with a steady view and during sign changes |
| 33554432 | Skip diffuse proposal weights on emitter misses | Surface time near illuminated signs and on open streets |
| 67108864 | Skip initial clears of valid lighting cells | Surface time with nearby geometry filling the screen |
| 134217728 | Reuse matching lighting history taps and skip zero weights | Surface time with motion and at rest |
| 268435456 | Static visibility reuse across full packets | Static visibility rebuilds and hits with bits 1 and 1048576 clear |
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

With independent rendering and asynchronous fog, the lighting queue waits for grid, probe and sky updates before direct lighting. Secondary rays use the previous fog history while the compute queue integrates the current volume. The direct queue waits for the volume before water and final composition.

Compare 0 and 57344 with volumetric fog active. Use 1024 and 58368 to time integration on the direct queue. Check daylight shadows under an overpass and headlight beams at night. Move up a ramp through the lamp height range and check sky edges while the adaptive budget changes. Both filter paths read the same 160 × 90 × 33 FP16 volume. The hardware sampler can round interpolation weights differently from the manual eight reads. Compare 0 and 32768 to isolate that difference. The fourth batch shares the new 3D resource layout even with all three switches off.

To isolate the third batch, compare 0 against 6144. Rotate the camera from a stationary car, then drive through traffic. Check that moving panes, headlights and their shadows track each car. A packet can reuse block offsets while transforms change. The GPU still gathers current transforms before rebuilding affected structures. For the lighting comparison, use a night scene with many lamps and look for changes in the brightest two lights and window shadows. The sparse grid skips empty blocks of 32 lights in submission order.

Check the active paths and specialised TLAS lines after warmup. Sorting requires the full reflection shader. The CPU maintains three counts per block of 64 descriptors for DXR build sizes. The GPU classifies and compacts instances in source order for at least 256 pane/emitter entries or a separate shadow TLAS. Subsets require 512 scene instances. Shadow acceleration requires at least one eighth of instances to be excluded by the world mask. Compare 64 against 192 to isolate descriptor gathering. The light grid requires at least eight lights and reflections or diffuse GI. Dense clusters expand overlapping tree leaves into per-lamp masks on the GPU. They keep depth-first order and fall back to the original tree walk outside the grid. Each cached triangle is tested against the current segment before skipping a hardware query. The shared grid keeps one sun and one lamp triangle per cell across frames while the grid stays aligned. Compare `DXR secondary shadow grid per frame` with bit 8 clear and set, bit 512 clear and primary shadows off to isolate temporal reuse. The counters include within-frame hits.

Fog can overlap on the compute queue when ray counters are off. In this mode the direct queue fog interval excludes integration. Any remaining wait appears in resolve. Use total frame time to evaluate overlap, including with frame generation active. Scene View bypasses the normal passes.

Check the logged mask first. Allow at least one full 300-frame window after warmup. Compare average GPU time, p95, budget pressure and game frame time. The traversal timer is included in surface time. Scene build costs are logged separately. Repeat with `RayTracingRayCounters = 1` to investigate query counts. Keep counters off for timing runs. Restore the mask to 0 afterwards.

Look across the hood at a sloping windscreen with a bright façade reflected in the glass. Pan slowly up and down and watch for horizontal steps that stick to screen rows. Repeat with DXR adaptive sampling under load, then with SSR alone. Compare the pane against the roof pillars and check that the rear window heater lines stay attached to the glass.

For SSR, compare the windshield contour on the hood at both SSR quality levels in still frames and motion. Check the glass against an opaque pillar, another car and empty sky. Debug view 3 shows forward glass hits in yellow. Camera cuts should drop invalid replay history.

## Streaming checks for protocol 49

Run a drive across several blocks in view 22 and turn around at a busy junction. Keep a vehicle and a pedestrian in view during a rapid camera turn and during a building LOD change. In the debug scene log, match Coverage serials with the helper. A set awaiting BLAS acknowledgement pins its new meshes without drawing them. A retained set draws the complete previous geometry. When a live vehicle or unseated pedestrian loses all draws, its previous geometry can follow the owner for up to 30 frames. Removing the owner must clear that fallback immediately. Initial load can leave a whole object absent until its first complete set is ready. Check for persistent source, capacity, upload, pose or invalid reasons. Compare pinned counts before interpreting the difference between submitted and placed instances.

On Complete Edition, follow an unseated pedestrian beyond 100 m while its pool entry exists. The independent camera can use the native shared SLOD drawable up to 240 m. A driver must not become a standing passenger. At 250–325 m follow the transition to distant traffic, including night lights. Distant traffic shares local faces within a batch. It competes for the 2048 effect records with nearby particles and up to 384 reserved visible glows.

The adapter anticipates camera travel by up to 64 m and warms up to 24 candidates after visible geometry. Check horizon sectors during a continuous drive and a teleport. The packed horizon serial should remain stable when its geometry is identical. In a GPU capture check that the horizon keeps the same vertex and index buffer addresses. Each copy should omit unchanged prefixes and suffixes. A shorter draw with an identical prefix needs no copy.

# Independent camera lighting plan

Branch `dxr-independent-gbuffer` starts this work at `e9b90899`. Track Hybrid (21) and PT (22) separately. Keep the RenderScene core usable by standalone DX12 clients. Put game settings and data extraction in the adapter. Retain the AMD path and offline reference output.

## Progress and evidence

A checked item means the code is present. Record CI and visual or performance results in the validation log separately. Each implementation commit should update this file with the files, controls and measurements needed to resume the work. Keep unmeasured changes reversible.

- [x] **Baseline** at `e9b90899`. Separate GPU targets, rotating 2×2 diffuse sampling on compatible receivers, adaptive PT depth, light-tree budgets, partial moving shadow updates and local light invalidation. See [camera budgets](dxr-scene.md#independent-camera-gpu-targets).
- [x] **Measurement infrastructure** at the baseline. Fenced GPU pass times, census counters, linear channel exports, [standalone comparisons](scene-replay.md#compare-camera-budgets) and in-game logs.
- [ ] **Baseline validation** on a matched build. Record the adapter, driver, resolution, upscaler, scene hash, settings and camera path. The earlier `994b4cf5` captures describe other code and different views.

## Implementation queue

### 1. Radiance caching and confidence

- [x] 1a. Track agreement between actual irradiance measurements. Bound sample age, accelerate refresh after disagreement and protect early termination from unstable estimates. Separate terminal and direct-only entries. Count reuse, refresh, rejections and collisions.
- [x] 1b. Instrument retention across sparse visits. Provide two-choice storage and multiple normal bins for comparison with the current hashed 12.5 cm, 25 cm, 50 cm and 1 m levels. Add validated parent fallback and 2–4 m cells for distant, broad footprints. Reject opposite walls, thin partitions and incompatible illumination.
- [x] 1c. Separate persistent static lighting from moving sources, blockers and animated emissives. Invalidate affected regions, refresh on disocclusion and compare probes, screen hits and world hits per eligible lookup. Track cache memory and GPU time.

### 2. Adaptive sampling and multi-resolution GI

- [x] 2a. Estimate temporal variation from fresh observations, validate reprojected depth and normals and reset on motion, cuts and lighting changes. Feed the estimate to the GI candidate budget in stage 6.
- [x] 2b. Use variance, history length and confidence to choose full, half and quarter sampling rates. Protect disocclusions, sharp metals, coating, glass and moving shadows. Test one update per 8–16 pixels only on stable distant matte receivers. Bound the maximum interval between real observations.
- [x] 2c. Compare sample rates at equal frame cost, including NRD reconstruction. Allocate saved rays to noisy cells and retain the independent GPU controller as a global limit.

### 3. Direct lighting, NEE and visibility

- [x] 3a. Extend blocker history into a bounded visibility cache with stable lamp identity, receiver position and normal, caster and light revisions and explicit expiry. Retest moving shadows, panes, thin geometry and lights with changing footprints.
- [x] 3b. Use observed visibility in the existing light tree and NEE proposals. Retain a uniform probability floor, compensate proposal probabilities and test previously hidden lights after motion.
- [ ] 3c. Measure shadow work per useful map lookup. Compare direct shadow rays, temporal reuse and map refresh costs separately for the sun, static lamps, vehicle lights, windows and emissive triangles.

### 4. QMC and spatiotemporal blue noise

- [x] 4a. Provide switchable per-vertex R2 rotations, scrambled Sobol and vector STBN for comparison. Keep camera jitter independent. Match split, inline and replay dimensions.
- [ ] 4b. Evaluate diffuse directions, sun disks, area samples, ReSTIR neighbour offsets, roulette and checker phases independently. Check motion, static convergence and visible repetition after filtering.

### 5. Path length, Russian roulette and regularization

- [x] 5a. Introduce optional secondary roughness regularization after diffuse scattering. Preserve primary detail, smooth reflection chains and reference paths. Match BSDF sampling, evaluation and weights.
- [ ] 5b. Sweep compensated roulette thresholds and one-to-three segment budgets. Compare path throughput, termination reason, outliers, colour bleed and cost per surviving segment. Keep terminal illumination separate from direct-only continuation estimates.

### 6. Adaptive ReSTIR DI and GI

- [x] 6a. Reduce spatial GI candidates on validated, stable cells. Retain the temporal proposal and periodic full searches. Count candidates, reconnections and visibility failures.
- [x] 6b. Extend confidence to direct reservoirs, re-evaluate selection weights after light reordering and avoid redundant reconnection tests. Check correlation, ghosting and energy when traffic or emissive signs change.

### 7. Importance sampling and MIS

- [ ] 7a. Audit cosine, GGX VNDF, finite emitters and mesh NEE for matching PDFs, visibility range, lobe probabilities and delta cases. Include reflected emitters, glass, thin signs and tiny lamps. Compare integrated linear energy with a high-sample reference.
- [x] 7b. Evaluate additional BSDF and light proposals with compatible MIS weights. Check tree selection and reservoir normalization independently. Record fireflies and variance per millisecond.

### 8. Geometry, traversal and scheduling

- [x] 8a. Profile BLAS reuse, TLAS rebuild versus refit, alpha tests, opaque fast paths, residency and VRAM. Keep mid-stream compaction disabled during normal use given the recorded RDNA3 hangs. Investigate isolated offline/static compaction separately. DXR controls the internal BVH layout.
- [x] 8b. Extend per-ray LOD and masks. Preserve primary silhouettes, mirror geometry and nearby shadows. Test simpler geometry for rough hits and later diffuse segments without introducing light leaks.
- [ ] 8c. Measure Wavefront split versus inline traversal, launch padding, VGPR usage, occupancy and spills. Compare sorting by direction, material and lobe. Specialize common matte materials and retain a general fallback. Check multi-batch and high-resolution queues.

### 9. Path guiding

- [x] 9a. Prototype directional distributions in static diffuse cells with 8–16 sectors, confidence, ageing and invalidation. Mix with BSDF sampling using the combined PDF. Preserve exploration of dark directions.
- [ ] 9b. Evaluate narrow windows, tunnels, garages, underpasses, shop fronts and changing vehicle lights. Compare training time, memory, variance and response to lighting changes.

### 10. Multi-bounce ReSTIR PT

- [x] 10a. Store a bounded second diffuse vertex and validate complete connections, visibility, geometry factors and weights. Reject invalid tails after motion. Compare against fresh paths and existing single-vertex GI.
- [ ] 10b. Extend to rough glossy paths after measuring diffuse reuse. Evaluate memory, temporal correlation, bias and cost per accepted path. Keep a direct path to the existing integrator.

### 11. Reconstruction and optional neural methods

- [x] 11a. Tune RELAX diffuse/specular, SIGMA, fallback filtering and FSR inputs. Validate hit distances, reflected motion, roughness, demodulation, disocclusion and black versus missing samples.
- [x] 11b. Compare optional ray reconstruction backends with NRD using the same exported guides. Retain portable fallback and isolate backend-specific dependencies.
- [x] 11c. Evaluate neural radiance caching against the classical cache at equal memory and frame cost. Account for training, inference, resets, startup, portability and reference error before enabling any backend.

## Implementation notes

**1a** uses three sign bits in the nonnegative RGB halves of each world record. `dxrconfidence.hlsli` defines the packing, score and refresh policy. `dxrendpoint.hlsli` permits spatial reads and early termination only after agreement. Promotions preserve age and score. Neighbour filtering affects output only in this experiment. Compare sampling masks 95 and 1048671. Inspect `world_trusted`, `world_uncertain`, `world_changed`, `refresh`, `occupied`, `written`, `terminated` and total GPU time. The full sampling word now travels separately from runtime features inside the existing camera constant register. This keeps high bits available in replays, timing history and shaders.

**1c emitter invalidation** keeps animated atlas UV and strength changes in the 6 m irradiance grid used by budgeted cameras. Each active sign covers its radius plus the 16 m mesh NEE extent. The 24 m fallback continues to use the original sign hash. Check sign changes and shutdown against a static nearby lamp.

**1c history** extends the confidence comparison (1048671) to retain a 6 m tile key only across consecutive matching source, geometry and caster hashes. The CPU tracks two generations (32 KiB). Reuse the same 16 KiB GPU constant slice and preserve overlapping tiles during camera grid shifts. Compare traffic emerging from shadow and intermittent headlamps at a fixed camera level.

**1c blockers** use transformed bounds plus a 6 m border for the confidence experiment. Include the most recent deformation refit even when the instance transform is unchanged. Unknown bounds fall back to the origin and refit stamp. This local heuristic does not project long cast shadows. Measure CPU cost on crowds and traffic.

**1c transient regions** reserve key zero for tiles whose local inputs changed since the preceding frame. Keep the complete fresh lighting calculation on these tiles and bypass persistent diffuse and film reads and writes. The separation is spatial. Static lights inside a changing tile are also evaluated again. One stable transition restores admission with a new key. Check `world_transient`, `film_transient`, `world_saved_pct`, contention and cost against 95.

**1c diagnostics** report `world_saved_pct` excluding refreshes, `screen_hits_pct` and `endpoint_probe_hit_pct` over their own attempts in `dxr_audit.py`. Track allocated `world_cache_bytes`, inclusive bounce p50 and p95 and separate probe pass times. Use matched regular frames for final timing comparisons.

**2a and 6a** use the fourth FP16 component of the independent GI guide. `dxrendpoint.hlsli` measures fresh luminance before the world cache blends history and neighbours. A negative sentinel excludes cache-only results while retaining true black. `ResampleGi` in `dxrreflections.hlsl` stores a log luminance bin, smoothed squared change and history length only with a valid reservoir. Reprojection, normal, depth and path checks precede any reduction. Compare unjittered motion against a quarter pixel and keep the same cell across rotating corner ties. Compare sampling masks 95, 2097247 and 3145823 (with 1a). Inspect `gi_taps`, `gi_reduced`, `gi_trace`, `gi_failed` and `gi_connected` alongside noise, energy and time. This stage reduces candidate evaluation. Primary ray count is unchanged.

**5a** uses `PathRoughness` in `dxrflags.hlsli` before lobe selection in `dxrbsdf.hlsli`. `dxrpathqueue.hlsli` separates the output lobe from the preceding event for the third segment. Sampling mask 4194399 enables only this experiment on top of 95. Mask 7340127 combines 1a, 2a, 5a and 6a. Compare split and inline PT using `regularized_glossy`, second and third segment linear outputs and the high-sample reference. This trades highlight sharpness for reduced variance and can bias glossy transport.

**3a** covers sampled primary lamps in Hybrid and PT. `dxrdirect.hlsli` uses the empty direct reservoir slot (zero multiplicity) and the existing blocker key. Validate receiver history and the current lamp mapping, position and radius. Retest the current opaque triangle and transform on the exact finite segment. Clear paths, dynamic blockers, cutouts, panes and unsupported lamps fall back to normal shading. A cached hit expires after three reuses. Compare masks 95 and 8388703 with NRD, maps and a separate census. Check `lamp_hint_test`, `lamp_hint_hit`, `lamp_hint_store`, `lamp_hint_expired`, `primary_queries` and direct GPU time.

**3b** reuses the 3a record independently of the intersection shortcut. `dxrlightsample.hlsli` pairs adjacent active slots within a leaf. A pair with one recently occluded lamp uses probabilities 1/4 and 3/4, corrected by 2 and 2/3. Other pairs and odd tails keep their uniform draw. `dxrdirect.hlsli` discounts only the RIS target during sparse enumeration. Compare 95, 8388703 (3a), 16777311 (3b) and 25165919 (both). Monitor `lamp_pair`, `lamp_retry`, `lamp_discount` and linear local light energy after blocker removal.

**6b** uses two free bits for confidence in nonempty ranked DI reservoirs. `dxrdirect.hlsli` remaps temporal IDs and compares current proposal power to the fresh tail. After three agreements within 10%, `dxrgbuffer.hlsli` can skip spatial reads on stable receivers with motion tracking. Every fourth phase restores them. Visibility is still evaluated for the final connection. Compare 95 against 33554527. Inspect `di_taps`, `di_reduced`, `di_accepted`, `di_remapped` and energy in moving traffic.

**2b** adds a variable schedule in `dxrgbuffer.hlsli` for compact NRD cameras, using 2a measurements independently of candidate reduction. Keep PT owners due. Hybrid can defer a distant matte owner only after three stable transitions with same-pixel history. The schedule bounds that interval at eight frames and always overrides holds for detected moving shadows. Missing measurements retain the quarter schedule with an owner due. Compare 95 against 67108959 with fixed camera levels. Check `rate_full`, `rate_half`, `rate_quarter`, `rate_deferred`, actual jobs, NRD input validity and total GPU time. This can spend more rays in noisy regions.

**3c instrumentation** aggregates every fenced census in `dxrraster.inl` for static lamps, moving and emergency lights, windows and other sources. The camera log and replay CSV include map uses, queries, blocked and lit counts, refresh counts and GPU timestamps. `dxr_audit.py` relates refresh work to served map lookups and reports mesh NEE yield and hint acceptance. Collect matched captures before marking the measurement complete.

**1b storage** adds an optional second address to each one-million-entry irradiance bank. The second address includes the 16×16 octahedral normal bin and side. Count primary tag mismatches recovered in the second slot with `world_second_tag`. Read only the completed bank. Prefer a valid, younger match and choose the older victim on misses. The existing atomic claim drops concurrent collisions. Compare 95 against 134217823 using `world_second_probe`, `world_second_hit`, `world_second_write`, `world_sparse_hit`, `lookup`, `occupied` and GPU time. A sparse hit measures a gap between visits, independent of sample age.

**1b scale** adds 2 m and 4 m cells for static, dry, nearly planar matte hits at distances of at least 12 m and 14 m respectively. Key coarse entries by triangle, oriented face, plane, material, light revision and path type. Refresh until agreement and exclude coarse entries from early termination and neighbourhood blending. A miss can borrow a measured parent at most two frames old with score at least three. Keep the parent read-only. Compare 95, 268435551 and 402653279 (with two-choice placement). Check thin walls and shadow boundaries before adopting either policy.

**4a Sobol** uses the first eight dimensions in `dxrsampling.hlsli`. The CPU uploads one point per enabled frame. `CameraPair` uses a per-pixel digital scramble for the first three segments and solar disk. Both inline and split diffuse paths reuse the same pair. No camera jitter, probe or reference changes. Compare 95 against 536871007 on both cameras. Check dark interiors, wet reflections and periodic checker phases.

**4a vector noise** uses a deterministic 32×32×64 RG8 table optimized for both spatial and temporal neighbours, including strides 2, 4 and 8. The offline generator is `tools/make_camera_noise.mjs`. Build from the checked-in table. A single 2 KiB slice occupies the remaining space in the camera constant buffer. Compare 95 (R2), 536871007 (Sobol), 1073741919 (blue noise) and 1610612831 (blue noise on the first segment and solar disk with Sobol on later segments). Inspect tile boundaries, transitions across the 64-frame wrap, motion and filtered energy.

**4b controls** add an optional decimal domain mask after the sampling word in replay and benchmark commands. Compare 536871007:1 (diffuse), 536871007:2 (glossy) and 536871007:4 (sun). Plain masks keep all three. Check the fenced `sampling_domains` value. Unselected domains retain their original streams. A change resets history and timing windows.

**4b sequences** extend the point to 16 dimensions (64 bytes). Additional domain bits select primary local shadow disks (8), DI quadrants (16), GI spatial angles (32), both compensated roulette draws (64) and reversed checker traversal (128). The checker keeps coverage and parity independently of sampler choice. Sampled GI rotation stays anchored to the reservoir cell. The old RNG still advances for all replaced draws. Inspect sequence counters separately and compare over several 64-frame noise cycles. Measurement and visual review remain open.

**4b stability** adds a separate frozen-view run. After 128 warmup frames collect 128 linear luminance observations at one fixed pixel per 4×4 block. Check mean energy and RMS log-luminance differences at lags 1, 4, 8 and 64. Readback frames are excluded from GPU comparisons. A live camera sequence is still needed for ghosting and disocclusion.

**4b comparisons** use `pt_compare.py --mode 21` or `--mode 22` with `--budget 0 --stability`. The output separates timing, census and luminance runs. Compare plain 95 with 536871007:1, 1073741919:1 and 95:128 first. Repeat per domain where counters confirm the feature ran. See [replay commands](scene-replay.md#repeat-a-pt-or-hybrid-comparison).

**5b controls** in `archive.hpp`, `dxrflags.hlsli`, `dxrbsdf.hlsli` and `dxrgbuffer.hlsli` support [fixed PT depth and independent roulette floors](scene-replay.md#compare-pt-path-lengths-and-roulette). The helper chooses depth before terminal lighting and queue encoding. Surviving paths keep inverse-probability compensation. Policy changes reset camera history and budget windows. Compare 95:7:3 with 95:7:1 and 95:7:2, then vary one threshold at a time. Defaults and recorded frames are unchanged.

**5b census** counts continuation draws and shaded rays in `dxrbsdf.hlsli`, `dxrgbuffer.hlsli` and `dxrpathqueue.hlsli`. Fixed-depth replay omits unreachable wavefront dispatches and queries. Compare `paths.csv` trace counts, survival rates, weight bins, clipping and inclusive wavefront nanoseconds per trace. Require zero exit imbalance. Keep the instrumented times separate from ordinary frame times.

**5b colour** uses `pt_compare.py --budget 0 --channels beauty segment1 segment2 segment3` on a fixed replay frame. Use [a region on a nearby neutral receiver](scene-replay.md#repeat-a-pt-or-hybrid-comparison) to check RGB means and channel shares in `energy.csv`. The reference keeps its full path depth. `scenereplay.inl` now applies the requested GPU target to image exports too. A matched scene sweep and visual review remain open.

**7a densities** in `dxrmis.hlsli` share the cosine and guide balance for sign rectangles and overlapping mesh proposals. Test the integrated contribution as p times the cosine weight plus q times the guide factor. Terminal estimates retain their bounded single-proposal weight. In `dxrendpoint.hlsli` the matte terminal guide now uses the same diffuse reflectance as the full shader and the cache writer. Inspect a lit matte wall with and without a nearby guide, and compare the energy of the first and last segment.

**7a visibility** in `dxrreflections.hlsl` and `dxrgbuffer.hlsli` starts paired rays at the same bias and balances each sorted layer only within the common range. The 16 m guide can exceed the reduced cosine range or end before a long bounce. Preserve attenuation across the boundary. Clip guided layers at water and apply the 1 mm controlled-emitter blocker tolerance separately from the 3 cm sign tolerance. Check `guide_water_clip`, `guide_thin_block`, `guide_beyond` and `cosine_beyond` in census captures. Test stacked signs at 12 and 14 m under load, a thin opaque panel and a reflection through tinted glass. Air attenuation still uses the first visible layer.

**7a GGX** uses the direct minimum slope of 0.004 for non-delta VNDF transport in `dxrbsdf.hlsli`. `dxrmis.hlsli` evaluates the reflected density and the correlated Smith ratio after cancelling the grazing cosine. Mirror coats retain Fresnel and discrete lobe weights without the continuous density. The direct highlight ceiling and bounce radiance clamp remain deliberate differences. Compare `sun-specular`, `film`, `segment1` and `segment2` on smooth metal and coated paint at grazing angles.

**7a finite lights** in `dxrdirect.hlsli` and `dxrreflections.hlsl` replace the constant primary seed for editor rectangles, ellipses and cylinders. Each primary pixel uses a separate stream per light, even in reference mode. The sampled diffuse term joins the local NRD signal when available. Retain the artist-controlled strength and falloff. Include partially in-range sources and evaluate blockers and pane transmission along the sampled direction. Compare `local` with a finite source behind tinted glass, inspect the penumbra at 1 and 128 reference samples, and check `area_samples`, `area_trace` and `area_lit` separately from lamp shadow disks. The sampling domain bit is 8.

**7a reference** adds [paired emitter diagnostics](scene-replay.md#compare-emitter-estimators) before the per-segment radiance limit. Use `pt_compare.py` with `emitter-mis`, `emitter-cosine` and `emitter-glossy`. Check `emitter-reference.csv` at increasing sample counts on a matte wall near signs. The glossy output includes optical proxies and needs separate inspection. The diagnostic caps the first guide at the cosine range so both averages cover the same distances.

**8b** changes the inline and split first glossy ray masks in `dxrgbuffer.hlsli` when camera-only detail is present. Select the original mesh at a cone spread of at least 0.015 beyond the pixel cone. Displaced pages stay shared by both masks. Later diffuse rays already use the parent when available. Keep primary, sharp film, shadow and reference passes unchanged. Compare 95 against 2147483743 with detail enabled in both split and inline dispatches. If both detail counters are zero the recording did not exercise the change.

**7b proposals** uses replay-only study bits 1–8 in the existing domain register. Compare paired MIS, tree proposals and material RIS independently. Check scored_pair, material_offers, tree_draws and di_accepted against linear energy and temporal outliers. See [replay studies](scene-replay.md#replay-studies).

**2c and 8c** adds bounded wave-local redistribution in dxrgbuffer.hlsli and independent sort controls in dxrpathqueue.hlsli and the first-hit classifier. Each deferred owner funds at most one one-segment Hybrid update. Fixed queue capacities and dispatch arguments are unchanged. Compare study bits 16, 32, 64, 128 and 224 with [matched replay](scene-replay.md#replay-studies).

**9a** adds dxrguiding.hlsli and an opt-in 4 MiB suffix on the world buffer. The previous bank supplies a per-sector moving mean and bounded confidence. History expires after an unobserved frame or a revision change. Both camera paths invert the same mixture CDF. The independent emitter sample keeps its original partition weight. Only the sampled ray and continuation carry the inverse mixture correction.

**10a** adds a replay-only two-proposal diffuse tail reservoir in dxrtail.hlsli. Only fresh terminal vertices persist for the next frame. The first segment stays fresh, the second tests the previous point against current geometry and the selected light uses the matching connection transmission. Compare with and without GI reuse. Hold 10b until the diffuse study establishes energy error and cost per accepted path.

**8a** adds offline per-packet residency and TLAS statistics, shader alpha counters and an isolated compacted-size probe. No live BLAS moves. See [offline inspection](scene-replay.md#offline-blas-study). Also clear the 10a scratch tag before specular reprojection.

**11a** adds replay controls for responsive RELAX, SIGMA and SVGF, fallback selection, reflected motion and demodulation. The NRD bridge validates lengths and census separates measured black, virtual motion and refreshes. The standalone FSR input now derives vertical FOV from the archive.

**11b** adds native, state-restoring guide readback and tools/rr_compare.py for optional external reconstruction adapters. Preserve motion signs, physical hit distances and camera projection. NRD outputs stay outside the adapter manifest.

**11c** adds an optional online irradiance predictor in dxrnetwork.hlsli. It uses exactly the two existing irradiance banks and leaves the film region untouched. Each cell has 28 FP32 parameters and a key, tag, agreement counter and frame. Refresh every fourth frame or after disagreement. Use the train-only control to isolate learning work and keep the standard estimator as the baseline.

**Matched comparisons** adds tools/pt_suite.py and native startup, trajectory and converged-image exports. The [suite](scene-replay.md#run-the-lighting-plan) isolates 3c map and blocker work, 4b sequence domains, 5b depth and roulette, 7a reference channels, 8c sorting and traversal, 9b training and 10a second-vertex reuse. It records hashes and camera metadata, brackets each timing and separates motion, startup and census frames. These are capture tools. Leave measurement tasks open until their data and visual review are available.

**10b comparison** prepares rough glossy prefixes in dxrtail.hlsli with independent keys and retained VNDF sampling. The suite requires a measured diffuse acceptance before scheduling this case and otherwise records a skip. The shifted segment is diffuse only. No glossy measurement has run here.

**9b lighting archive** Added a deterministic three-shot route in `lightingstudy.hpp` and the scene viewer. Generate it with `--scene-demo lighting` and follow the [frame guide](scene-replay.md#start-without-game-assets). Camera cuts, motion and a moving light are separated for replay. Use recorded game paths for the remaining vehicle and traffic checks.

**4b motion error** Added bounded native trajectory exports to `scenereplay.inl` and [motion comparisons](scene-replay.md#compare-moving-images) in both runners. Reuse each source reference across variants, exclude history cuts and keep readback runs separate from timing. The measurements also apply to 9b and 10b.

**10a coarse masonry** The diffuse traversal omits finish maps. Match the coarse masonry roughness floor at both vertices in `dxrtail.hlsli` and keep the normal broad receiver threshold elsewhere. Store the target instance in the unused fourth word of the origin record to reject a different placement of the same BLAS. Mark matte walls in the lighting archive as masonry and set the glossy floor above the prefix cutoff.

**10b prerequisites** Require measured second-pass cost per accepted diffuse connection and paired linear errors on beauty and segment 2 in `pt_suite.py`. A positive counter alone cannot open the glossy study. Selection of a production policy remains a separate decision.

**7a guided emitter channels** Apply the cosine-to-sector density ratio before exporting either emitter diagnostic in `dxrgbuffer.hlsli`. The independently sampled mesh term already has its own MIS weight. The final camera estimate keeps its existing calculation. Include both controls in the PT guiding case.

**Live startup on ac88e761** The loaded plugin reported `ac88e76`. RX 7900 XT, RADV NAVI31, FSR 4.1.1 at 1920×1080 input and output, street facing an overpass at 16:49 (weather 0). The regular view had a 15.576 ms mean frame time, 15.548 ms median and 17.417 ms p95 over 60 frames. The separate 120-frame game GPU profile reported 15.67 ms. The camera was held in place at (-959.621, 896.583, 14.933). Mode 21 with hardware primary, experiment 114, disable 0, sampling 95 and target 20 ms stalled before any independent timing block. The last unmatched driver start was `CompositeRaster` (1,334,860 bytes). Frame 6153 remained stationary despite an OK response to Evaluate serial 6154. No GPU completion evidence or exact driver version was available. Mode 22 was not reached. Local captures are in `log/gta-test/ac88e761-live-1797665452881` in the main checkout.

**Startup mitigation** Separate optical surfaces from the composite shader in `dxrgbuffer.hlsli`, `dxrraster.inl` and `dxrreflections.hpp`. Reuse the finished primary owner word for exact optical reach and tag the intermediate HDR pixel in alpha. The split adds an FP16 store for optical colour and a foreground visibility check on eligible mirror guides. See [startup checks](dxr-scene.md#clearcoat-and-sky-checks). Compare the new driver timings and shared fence samples before attributing the stall to pipeline creation.

### Live measurements on e11e7822

The plugin reported `e11e782` on RX 7900 XT (RADV NAVI31), Wine, FSR 4.1.1 at 1920×1080 input and output. ResolveRasterOptics completed in 4.972 s and CompositeRaster in 14.746 s. During first activation the shared fences advanced through frames 4026–7294 for Hybrid and 7592–9037 for PT. Both modes became active with zero failed passes after about 55 s and 24 s respectively. The previous stall did not recur in this session. Its cause remains uncertain.

At 17:28 in weather 0 the camera stayed at (-959.847, 896.430, 14.458), rotation (-1.883, 0, 68.463). Traffic moved. Hardware primary was on, experiments 114, user disable 0, effective disable 495744, sampling 95 and perf 0. Camera pressure reached 1.00 in each measured independent window. Game times cover 60 frames. Camera times use the last complete 60-frame helper window per capture with one periodic census frame. All times are in ms.

| View | Game mean | Game p95 | Camera mean | Camera p95 | Direct | Bounce | Composite |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| Hybrid, target 20 | 33.260 | 35.063 | 27.759 | 29.206 | 4.655 | 9.003 | 8.038 |
| PT, target 24 | 36.198 | 38.318 | 31.435 | 32.869 | 3.436 | 14.133 | 8.376 |
| Hybrid repeat | 32.644 | 34.310 | 27.185 | 28.137 | 4.582 | 8.804 | 7.593 |
| Regular with DXR effects | 15.584 | 17.577 | — | — | — | — | — |

The parked car casts a stronger contact shadow in PT. Check the lower contrast on its wheels and headlights and the reduced haze on distant facades in both independent modes. Clearcoat alone took 3.765–4.258 ms inside composite. The second and third PT segments took 5.505 and 0.831 ms.

Separate full census at 17:37 covered 84 Hybrid frames (65 at level 8) and 89 PT frames (all at level 8).

- **3c** At level 8, amortized refresh costs were 0.279 ns per served sun lookup in Hybrid and 4.631/4.128 ns per static lamp lookup in Hybrid/PT. PT served no sun map lookups. Moving lights and windows need other scenes. Mesh NEE lit 0.41% and 0.57% of traced proposals respectively. Check linear contribution before changing the proposal distribution.
- **5b and 8c** Of 70,686,520 starting PT paths, 52.36% reached segment two and 2.10% reached segment three. Mean length was 1.5446 with zero exit discrepancy. The second queue had 97.70% useful invocations. Its median intersection cost was 1.026 ms and the remaining shading and synchronization cost 4.640 ms. Prioritize the latter in matched replay.
- **Screen reuse** Hybrid averaged 10.64 hits per 292,947 attempts and PT 4.48 per 127,196 across all levels. A separate 95 → 131167 → 95 run at 17:48 gave camera means of 27.874 → 29.232 → 28.787 ms in Hybrid and 32.586 → 32.323 → 33.223 ms in PT. Leave defaults unchanged given traffic variation and different responses by mode.

See `log/gta-test/e11e7822-live-1797667115971/report.md` in the main checkout for screenshots, windows and counters. The exact driver version, scene hash, identical traffic replay and temporal comparisons remain outstanding.

### Isolated sampling flags on e11e7822

Measured each bit 20–31 added to 95 in both modes. The order was 95, bits 26/20/27/28, 95, bits 21/25/23/24, 95, bits 29/30/22/31, 95. Each entry used one mask and 60 game frames after two completed GPU windows. The RX 7900 XT ran at 1920×1080 with FSR 4.1.1, experiments 114 and the default 20/24 ms targets. The camera faced (-1.669° yaw, 0.655° pitch) at (-1306.297, 1286.405, 22.486), 10:29 in weather 1. See `log/gta-test/e11e7822-live-1797667115971/isolated/report.md` in the main checkout. These measurements predate the following changes.

- **2b** Hybrid traced 721,168 bounce rays per frame with bit 26 versus 623,615 and 612,555 in the adjacent controls. Bit 20 alone reduced world hits to 13,100 versus 49,882 and 41,290. Keep the confidence checks until moving shadows and light leaks can be compared on identical input.
- **Separate level 8 census** In Hybrid, bit 26 raised mean rays from 617,891 to 716,695 with 124,120 full-rate decisions per frame. Bit 20 bypassed 39,910 lookups per frame in changing cells. The PT bit 23 timing outlier did not reproduce as increased ray work. The separate 49-frame census recorded zero blocker retests.
- **Timing variation** The four 95 controls ranged from 36.938 to 39.175 ms per game frame in Hybrid and 39.643 to 43.678 ms in PT. The final pass varied with traffic even at a fixed camera. Keep 95 as the default. Single runs cannot establish a speedup or a quality change.
- **2b follow-up** In `dxrconfidence.hlsli` distinguish a first measurement from a large luminance jump using zero-transition states of the existing FP16 guide. Start unsaturated observations at quarter rate on matched receivers. Keep full rate for jumps, saturation and high variation. Require three stable transitions for distant owner deferral. In `dxrgbuffer.hlsli` and `dxrflags.hlsli` count first observations, jumps and depth or normal mismatches. Compare 95 and 67108959 again on the next build. Check `rate_first`, `rate_jump`, `rate_edge`, traced rays, moving shadows, ghosting and p95.
- **Composition diagnostics** In `dxrreflections.hpp` and `dxrraster.inl` add two direct-queue census timestamps inside `final_post_ms`. Check [nested timings](dxr-scene.md#measuring-split-dispatches) with optics present and absent, HDR on and off, and multiple hit batches. Verify that the three intervals sum to the parent for the same census frames.

## Validation log

| Revision or stage | Code review | CI | In-game and replay |
| --- | --- | --- | --- |
| e9b90899 | Baseline recorded | Unverified here | Matched comparison pending |
| 1a | Static review and packing tests added | Pending | Compare abrupt lamp changes and persistent dark walls |
| 2a and 6a | Static review and variation tests added | Pending | Check the reduction rate, cuts, flicker, exposure changes and moving shadows |
| 5a | Static review and roughness tests added | Pending | Compare wet pavement, glossy cars, indirect hotspots and total energy |
| 3a | Static review and history packing tests added | Pending | Check disocclusion, traffic, lamp reorder, windows and thin fence shadows |
| 3b | Static review and conditional energy tests added | Pending | Compare small and dense clusters, lamp reorder, stale hints and GPU cost |
| 6b | Static review and DI confidence tests added | Pending | Compare motion, changing light support, correlation and ghosting |
| 2b | Static review and eight-frame coverage tests added | Pending | Check motion, cut edges, odd resolutions, PT glossy coverage and Hybrid holds |
| 3c instrumentation | Static review and shadow aggregation tests added | Pending | Map refresh cost and matched scene comparisons outstanding |
| 1c diagnostics | Census aggregation tests added to CI | Pending | Compare saved evaluations, pass cost and allocated memory |
| 1c blockers | Bounds, clipping and deformation tests added | Pending | Check rig motion, truck tails and CPU submission time |
| 1c transient regions | Admission, reset and zero-key tests added | Pending | Compare cache traffic and noise under moving lights |
| 1c history | Static review and re-entry and scrolling tests added | Pending | Measure sparse hits, disocclusion and camera grid boundaries |
| 1c emitters | Static review and atlas transition tests added | Pending | Check signage and reflected light at positive and zero camera levels |
| 1b storage | Static review and placement tests added | Pending | Compare retention, contention and memory traffic at equal capacity |
| 1b scale | Static review and parent eligibility tests added | Pending | Compare 2 m and 4 m use, parent hits and leaks on long walls |
| 4a Sobol | Static review and stratification tests added | Pending | Compare convergence and temporal noise against R2 at equal ray counts |
| 4a vector noise | Static review and addressing tests added | Pending | Compare spectra, flicker, tile repetition and GPU time at equal resolution |
| 4b controls | Mask parsing and rollback tests added | Pending | Compare isolated domains with identical recordings |
| 4b sequences | Extended stratification, address and checker tests | Pending | Inspect temporal stability, area shadows, GI and survival rates |
| 4b stability | Added lag, ring wrap, edge and reset tests | Pending | Compare static output and inspect recordings in motion |
| 4b comparisons | CSV, domain separation and temporal validation tests added | Pending | Compare separate Hybrid and PT runs at the same camera level |
| 5b controls | Added parsing, default probability, compensation and report isolation cases | Pending | Sweep depth and thresholds at fixed budget |
| 5b census | Added weighted pass costs, exit balance, partial and inline report tests | Pending | Check queue counts, exits and clipping against the reference |
| 5b colour | Added PFM orientation, tint, black region, size and invalid sample tests | Pending | Compare neutral walls, tunnel exits, shop lights and wet cars |
| 7a densities | Added triangle, rectangle, grazing, overlap and single-proposal tests | Pending | Compare matte terminal emission and coloured bounce energy |
| 7a visibility | Added overlap boundaries, layer mask ordering and tolerance cases | Pending | Compare stacked signs, thin occluders, glass and water |
| 7a GGX | Added grazing-angle PDF, reflection weight and direct transport identity checks | Pending | Inspect grazing highlights, coated mirrors and rough metal |
| 7a finite lights | Added pixel and emitter stream isolation and Sobol coverage checks | Pending | Compare reference convergence, near edges and coloured pane shadows |
| 7a reference | Added averaged emitter comparison, crop and zero-control cases | Pending | Measure matched integrated RGB, then inspect small lamps and glossy sources |
| 8b | Static review and unsigned mask and cone tests added | Pending | Compare silhouettes, reflections, leaks and traversal time with detail pages active |
| 7b proposals | Added normalization, parser and temporal moment cases | Pending | Collect equal-level energy, variance and spike rates |
| 2c and 8c | Static scheduling review and option cases | Pending | Check NRD error at equal cost, occupancy, spills and queue padding at 4K |
| 9a | Added sector normalization and storage checks | Pending | Measure warmup, stale directions, black regions and split agreement |
| 10a | Added geometry, normalization and mode isolation checks | Pending | Measure tail rejection, energy, motion and cost |
| 8a | Reviewed post-build flag order, readback fencing and scratch lifetime | Pending | Compare occupancy, refits and measured subset bytes on matched archives |
| 11a | Added projection cases and reviewed lobe validity | Pending | Compare motion edges, glossy detail, ghosting and exposure before choosing settings |
| 11b | Added signed plane comparison checks | Pending | Requires NRD and a compatible external adapter for a measured comparison |
| 11c | Added option, capacity and refresh checks | Pending | Measure startup, resets, compute time and reference error at equal memory and frame cost |
| Matched comparisons | Added series, option and baseline-drift cases | Pending | No matched DXR archive or hardware results available here |
| 10b comparison | Reviewed motion scratch bounds and added a diffuse evidence test | Pending | Await diffuse data before running the glossy case |
| 9b lighting archive | Added archive round-trip, cut, upload and light transition checks | Pending | Measure both modes and compare against game archives |
| 4b motion error | Added signed error, zero energy, dimensions and cut checks | Pending | Compare motion, repetition and recovery at matched camera levels |
| 10a coarse masonry | Added material threshold and archive flag checks | Pending | Verify nonzero diffuse storage and acceptance before glossy comparisons |
| 10b prerequisites | Added zero acceptance, invalid cost, missing channel and mismatched reference cases | Pending | Await matched diffuse work, timings and energy data |
| 7a guided emitter channels | Added sector and emitter weight identities and PT channel selection checks | Pending | Compare integrated energy with and without sector training on matched views |
| ac88e761 live | Confirmed plugin revision and matching request and response serials | Unchecked | Regular view measured. Hybrid stalled before first timing. PT unavailable |
| Optical split | Reviewed resource lifetime, dispatch order and guide conditions | Pending | Repeat cold startup on RADV, then compare panes, mirrors, fog and GPU cost |
| e11e7822 live | Confirmed plugin revision, fence progress and PT exit totals | Unchecked | Both modes ran on RADV. One fixed view measured. Optical comparisons and matched replay remain open |
| Isolated flags and GI scheduling | Added guide reset and census aggregation checks. Reviewed query offsets and fenced readback | Pending | 32 pre-change runs. Repeat GI timing and validate optics intervals on the next build |

For each change compare identical recordings with the feature disabled, enabled and disabled again. Include camera cuts, rapid movement, dense night traffic, daylight under a bridge, an interior with a bright opening, wet roads and glossy vehicles. Compare GPU median and p95 alongside game frame time. Separate census frames and report the active camera level. Inspect the budget and level range in `pt_compare.py` summaries before attributing a timing change to an experiment. The live comparison in `gta_test.py` checks all 32 sampling bits except the offline reference bit. Inspect linear reference error, temporal flicker, ghosting, leaks and missing highlights. An increase in cache hits alone does not establish a speedup.

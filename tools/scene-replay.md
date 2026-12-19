# RenderScene with GTA IV

The live adapter and the offline player use the same DX12 scene builder and raster camera. Use the same build for recording and playback. New recordings use little-endian FFSC format 8 with scene protocol 51. The bundled replay command also accepts format 7 with protocol 48, 49 or 50, format 6 with protocol 47, format 5 with protocol 46, format 4 with protocol 44 or 45, format 3 with protocol 43 and formats 1 and 2 with protocol 42. Format 1 lacks billboard and horizon data. Formats 1 and 2 lack water grids. Treat archives and material lists as trusted local debugging data. Recordings contain game meshes, textures, scene IDs and camera positions. Keep them local.

Format 8 saves the independent camera sampling mask on each frame. Older archives load with all five switches off. Use the final sampling argument to compare the same archived lights and poses across settings.

## Start without game assets

Run `python3 tools/scene_viewer.py`, select the matching helper and choose **Materials**, **Effects**, **Lighting** or **Transmission** from **Demo**. The viewer generates a temporary archive, reads its report and opens the last frame. To keep the archive, use fresh filenames in PowerShell.

```powershell
$helper = ".\GTAIV.EFLC.FusionFix.exe"
Start-Process -FilePath $helper -ArgumentList "--scene-demo materials study.ffscene" -Wait
Start-Process -FilePath $helper -ArgumentList "--scene-info study.ffscene study.txt" -Wait
Start-Process -FilePath $helper -ArgumentList "--scene-replay study.ffscene study.bmp 21 25 4" -Wait
```

Generation and inspection are CPU-only. For **Materials**, expect 25 frames at 1280×720, four instances, one moving instance and one local light per frame. Only frame 1 uploads geometry and a 64×64 checker texture. The camera moves 0.6 m to the right while the centre sphere moves 1 m towards the camera along −Y. Use **20 Motion** with **History** set to 1 or more on frame 13 to include the preceding transforms.

| Mesh ID | Surface | Roughness | Metallic |
| --- | --- | --- | --- |
| 1 | Left silver sphere | 0.12 | 1 |
| 2 | Moving red sphere | 0.28 | 0 |
| 3 | Right blue sphere | 0.76 | 0 |
| 4 | Tiled floor | 0.32 | 0 |

Compare modes 21 and 22 with **Pin A**. To isolate the cool light on the right, set **Local ×** to 0 and render again. To compare the two outer spheres with the same roughness, load a material list containing `surface 1 0.76 1 0.04`. The demo covers smooth vertex normals on the spheres, opaque PBR materials and rigid motion. Use a street recording for vehicle glass, paint and other game-specific features.

**Lighting** produces 192 frames at 1280×720. Use the same archive for both modes. The camera resets history on frames 1, 65 and 129. Each shot starts with 16 still frames, moves over 16 frames and holds the resulting view for another 32. The 36 static placements upload once. Camera movement and lighting changes require no mesh uploads.

| Frames | View | What to check |
| --- | --- | --- |
| 1–64 | Garage with a narrow daylight opening | Light leaks, colour bleed between opposite walls, convergence on matte surfaces |
| 65–128 | Tunnel to underpass | Cut recovery, disocclusion around pillars, changes in the dominant sky direction |
| 129–192 | Shop fronts at night | Glass, emissive signs, window fill, overlapping local lights and glossy floor |
| 161–184 | A moving paired spot crosses the shops | Compare the still camera before the beam, during motion and after switch-off at 185 |

```powershell
Start-Process -FilePath $helper -ArgumentList "--scene-demo lighting lighting.ffscene" -Wait
Start-Process -FilePath $helper -ArgumentList "--scene-replay lighting.ffscene garage.bmp 22 64 32" -Wait
```

For the [lighting suite](#run-the-lighting-plan), use frames 64, 128 and 176 for frozen comparisons and frame 192 with `--trajectory` for the whole path. Check which counters actually fire. The moving spot models a headlight pair without vehicle geometry or a verified owner. Use game captures for owner rejection, contact shadows, traffic, streaming and performance decisions.

**Effects** produces 17 frames with a fixed camera and one static floor. Only the first frame supplies geometry and instance bytes. A vertical white stripe moves right across a panel made of two textured triangles. The floor changes from cool to warm tiles on frame 9. In front of the panel, 96 additive sprites form three overlapping red, green and blue fans. The blue fan starts at the 65th sorted sprite. Missing blue or a missing panel can indicate a truncated tile list. Compare frames 1, 9 and 17 in view 21.

```powershell
Start-Process -FilePath $helper -ArgumentList "--scene-demo effects effects.ffscene" -Wait
Start-Process -FilePath $helper -ArgumentList "--scene-info effects.ffscene effects.txt" -Wait
Start-Process -FilePath $helper -ArgumentList "--scene-replay effects.ffscene effects.bmp 21 17 4" -Wait
```

**Transmission** uses five frames to show three white panels behind the camera reflected in a clear pane. Each outer panel has a smaller white inset at half opacity. On the left a blue filter separates the inset and the panel. On the right the filter sits beyond both sources. Compare views 21 and 22 with **History** set to 2. Only frame 1 uploads the four meshes, three textures and nine static instances.

| Frame | Left | Centre | Right |
| --- | --- | --- | --- |
| 1, 3, 4 and 5 | Blue panel with a lighter blue inset | White | Uniform white |
| 2 | Blue panel with a darker blue inset | Dark with an orange dot | White with a grey inset |

A white inset on the left indicates missing attenuation between the two sources. A blue cast on the right indicates that a filter behind both sources affected their light. On frame 2 the insets stop emitting and retain their texture coverage. The dark centre panel should hide a green flash behind it and leave an orange glow visible in front.

Below each outer panel two white glows overlap. The left pair should have a pale blue centre and a bluer halo. The right pair should stay neutral. Frames 1 and 3 submit the same sprites in opposite depth order. Compare those frames with **History** set to 0 to isolate ordering from temporal filtering.

Frames 4 and 5 replace each rear glow with 31 coincident sprites at 1/31 opacity. Each frame has 64 local sprites with the same combined brightness as the four sprites on frame 3. Frame 4 disables empty segment rejection and sprite grouping with performance bit 1. Frame 5 enables both. The report should show zero groups on frame 4 and eight groups on frame 5. Compare the glows with **History** set to 0 and the same view and exposure. Small differences in stochastic lighting can occur between frames.

```powershell
Start-Process -FilePath $helper -ArgumentList "--scene-demo transmission transmission.ffscene" -Wait
Start-Process -FilePath $helper -ArgumentList "--scene-replay transmission.ffscene off.bmp 21 2 1" -Wait
Start-Process -FilePath $helper -ArgumentList "--scene-replay transmission.ffscene on.bmp 22 3 2" -Wait
Start-Process -FilePath $helper -ArgumentList "--scene-replay transmission.ffscene direct.bmp 21 4 0" -Wait
Start-Process -FilePath $helper -ArgumentList "--scene-replay transmission.ffscene grouped.bmp 21 5 0" -Wait
```

## Compare GPU pass times

Run the same archive, view and frame on each build with a fresh CSV filename. The following pair compares the two traversal paths in the transmission study.

```powershell
Start-Process -FilePath $helper -ArgumentList "--scene-benchmark transmission.ffscene direct.csv 22 4" -Wait
Start-Process -FilePath $helper -ArgumentList "--scene-benchmark transmission.ffscene grouped.csv 22 5" -Wait
Import-Csv direct.csv,grouped.csv | Where-Object stat -eq p50 | Format-Table source,perf,total_ms,direct_ms,diffuse_or_unified_ms,glossy_ms
```

The optional view defaults to 21 and also accepts 22. The frame defaults to the last record. After restoring the archive the player holds geometry, lights, camera and jitter fixed. It advances the frame index and temporal history, discards the initial draw and 128 warmup frames to populate the stationary lamp cache and collect two solar cascade demand samples, then collects 60 completed frames. Each CSV contains samples, mean, median and nearest-rank p95 for total time and 19 direct queue intervals in milliseconds. Each percentile is computed independently. Disabled stages can still show timestamp overhead. A unified first bounce appears in `diffuse_or_unified_ms`. Missing or stale timestamps fail the run.

An optional sampling mask (any sum of distinct flags 1, 2, 4, 8, 16, 64, 128, 256, 512, 1024, 2048, 4096, 8192, 16384, 32768, 65536, 131072, 262144, 524288, 1048576, 2097152, 4194304, 8388608, 16777216, 33554432, 67108864, 134217728, 268435456, 536870912, 1073741824 and 2147483648) overrides the recorded setting for independent cameras. Specify the preceding arguments as well. Compare the same mode, frame and disable mask, first without the new paths, then with all six enabled. Use 31 against 95 to isolate diffuse PT roulette. Use a separate census run to see how often each path ran. For [split dispatch comparisons](dxr-scene.md#measuring-split-dispatches) compare 95 with 223, 351, 607, 1119, 2143, 4191, 8287 and 16479 separately. Use 32735 to activate the original comparison switches. The five cache and lighting diagnostics are independent. The frame limit does not apply to masks.

```powershell
Start-Process -FilePath $helper -ArgumentList "--scene-benchmark street.ffscene base.csv 22 180 0 0 1 0" -Wait
Start-Process -FilePath $helper -ArgumentList "--scene-benchmark street.ffscene sampled.csv 22 180 0 0 1 95" -Wait
Start-Process -FilePath $helper -ArgumentList "--scene-benchmark street.ffscene counts.csv 22 180 0 1 1 95" -Wait
```

For controlled A/B/A runs append a decimal raster disable mask, a census switch and a resubmission switch after the frame number. The mask replaces user bits while preserving the recorded camera and experiment bits. Supplying the mask defaults the census switch to 0 for normal sampling. Set it to 1 for full diagnostics. Resubmission 1 advances the packet serial with unchanged placements and resident poses, exercising detail selection and static reuse without replaying resource uploads. The benchmark still measures camera passes alone. Offline playback cannot reproduce GTA light admission, camera movement, bridge copies or presentation.

```powershell
Start-Process -FilePath $helper -ArgumentList "--scene-benchmark street.ffscene before.csv 22 180 25165824 0 1" -Wait
Start-Process -FilePath $helper -ArgumentList "--scene-benchmark street.ffscene stable.csv 22 180 0 0 1" -Wait
Start-Process -FilePath $helper -ArgumentList "--scene-benchmark street.ffscene repeat.csv 22 180 25165824 0 1" -Wait
python tools/dxr_audit.py --benchmarks before.csv stable.csv repeat.csv
```

Repeat with mask 536870912 to pin covers and 553648128 to pin covers with page-sensitive keys. Verify comparable page and triangle counts in the helper log. For a night Hybrid run use mode 21 and compare each [camera control](dxr-scene.md#camera-comparison-controls) separately. Keep the final comparison free of full profiling. The audit script separates census frames from regular frames.

The optional sampling argument to both replay and benchmark accepts a decimal mask followed by a colon and a second decimal mask for sampling domains. For example, `536871007:1` uses Sobol on diffuse rays alone. Domain bits 1, 2 and 4 select diffuse, glossy and primary sun samples. The default 7 preserves existing commands. Compare `sampling_domains` in the output CSV. The override belongs to the standalone camera and leaves the scene file unchanged.

Add 8 for primary ranked lamp disks, 16 for DI offsets, 32 for GI offsets or 64 for roulette before the second and third segments. These four options need Sobol or blue noise. With both, they use Sobol. Counts are named sequence_area, sequence_di, sequence_gi, sequence_short and sequence_long. The count for a disk includes samples where a shadow map later supplied visibility. Bit 128 independently reverses the order of the four checker positions while preserving parity, coverage and partial edge cells.

The CSV appends a `census` flag and 112 counters. Detailed events are populated on sampled frames, or every frame with the profile flag. The first four counters are available on every independent frame. A blank cell indicates an uncollected event or a timing summary row. See [independent frame diagnostics](dxr-scene.md#independent-frame-diagnostics) for interpretation.

These GPU intervals cover shadow maps through final postprocessing. They exclude scene uploads, CPU submission, presentation and external upscaling. This measures a stationary view. Use animated replay for motion quality. Integrations can read `Renderer::LastRasterTimings()` after fenced slot reuse. Check the sequence and source frame before accepting a new sample.

### Measure temporal stability

Use the benchmark arguments with `--scene-stability` for a separate, untimed readback run. For example, `--scene-stability street.ffscene stable.csv 22 180 0 0 1 536871007:1 0` freezes frame 180 and disables budget feedback. The helper holds camera jitter fixed, warms up for 128 frames, then samples the final native image for 128 frames. It measures one fixed position per 4×4 block including partial edges. `mean_luma` uses linear RGB. `log_rms_N` is the per-frame root mean square change in log2(1 + luminance) over N frames. Blank cells lack an earlier observation. Compare lags 1, 4, 8 and 64 together. A periodic artifact can produce an artificially low score at its own period. Stable brightness alone cannot establish accuracy. Use reference images and motion captures as well.

### Compare PT path lengths and roulette

Use `MASK:DOMAINS:DEPTH` or `MASK:DOMAINS:DEPTH:RR2:RR3` in mode 22. All fields are decimal. A depth of 1, 2 or 3 fixes the maximum number of traced segments after the camera surface. Zero keeps the adaptive choice. Other early exits can still shorten a path. Use `--budget 0` to hold the other load controls fixed.

RR2 and RR3 set minimum survival percentages. Zero keeps the default (50 and 12 respectively). RR2 accepts 25 through 100 and needs bit 64, history, NRD and an eligible weak, static diffuse path. RR3 accepts 10 through 90 or 100. The normal upper limit is 90%. Setting either floor to 100 disables rejection at that stage while preserving random draws. Specify both fields together and leave unreachable stages at zero.

```powershell
python tools/pt_compare.py $helper street.ffscene depth --budget 0 --base 95:7:3 --variants 95:7:1 95:7:2
python tools/pt_compare.py $helper street.ffscene roulette --budget 0 --base 95:7:3 --variants 95:7:3:25:0 95:7:3:100:0 95:7:3:0:25 95:7:3:0:100 95:7:3:100:100
```

Check `path_depth`, `rr_second` and `rr_third` in each sample. Zero means no override. Fixed depth changes the last vertex to full endpoint lighting, so removing one segment also changes the preceding vertex.

Read `paths.csv` alongside `summary.csv`. The path report uses only census frames and separates camera levels. First, second and third trace counts measure actual shaded rays including misses. Reach percentages use first traces as the denominator. Survival percentages use only eligible roulette draws, and remain blank without any draws. A surviving third draw can still fail BSDF sampling.

Each traced path should have one exit. `pt_exit_delta` subtracts all `pt_end_*` counts and both roulette rejections from the first trace count. A nonzero value needs investigation. The existing `zero_*` counters precede the first trace. Weight bins use incoming peak RGB throughput below 0.05 or above 1.0 across all segments. `pt_clipped` counts new contributions above their confidence-dependent radiance limit before the final path clamp and water resolve.

`pt_trace_*_ns` divides summed wavefront pass time by the matching number of traces, including launch, shading, rejection and queue overhead. Inline runs lack separate intervals. Use regular-frame times in `summary.csv` for performance decisions.

### Reconstruction adapters

Export native frames and compare externally installed adapters on one sequence.

```powershell
& $helper --scene-replay street.ffscene guides 22 9 8 - - 95 guides 0
python tools/rr_compare.py guides comparison --backend C:\adapters\reconstruct.exe
```

A new numbered subdirectory per source contains unpadded top-down DirectX planes. See `guides.csv` for DXGI format, dimensions, content jitter in pixels, projection, near/far and GI flags. Motion is previous UV minus current UV. Diffuse and specular input alpha carry hit lengths. View Z is linear, normals are world space and roughness is linear. Guide capture uses synchronous downloads and is unsuitable for benchmarking. Budget disk space for 75 bytes per pixel per frame.

Omit `--backend` to validate and fingerprint inputs only. Each explicitly supplied adapter receives an absolute input JSON path and a new output directory. Process frames in order, resetting history when GI bit 2 is clear. Return `<source>/diffuse.bin` and `specular.bin` as RGBA16F in RELAX input space, plus `shadow.bin` as R8 UNORM in SIGMA output space. The report compares RGB and shadow differences to the captured NRD outputs. Use a high-sample reference separately to evaluate accuracy. No vendor reconstruction implementation ships with this tool.

### Offline BLAS study

Run `$helper --scene-blas-study street.ffscene blas.csv 22 0 0` to count builds, refits, resident mesh classes and TLAS decisions across the recording. The last argument enables an isolated size query when set to 1. Use a separate run. Up to 64 new static opaque BLAS per packet request compacted sizes. The helper waits for the build fence and records the sums for that subset only. No acceleration structure is copied or replaced. Build flags and stalls change, so exclude size probes from timings. The camera census counts software alpha candidates and texture lookups independently of resident geometry classification.

### Replay studies

Append a decimal study word to a sampling selection with a plus sign. For example, compare `95`, `95+1`, `95+2` and `95+4` separately. Bit 1 uses the power heuristic for paired diffuse emitter samples. Bit 2 importance-samples adjacent tree slots with a 1/8 floor per member. Bit 4 adjusts the reservoir target with the receiver material. Bit 8 removes DI history candidates, so compare `94` with `94+8` with direct history available. Study flags are replay-only and combine by addition of distinct bits.

Study bit 16 spends deferred Hybrid owners on held half-rate pixels of the same wave. Compare `67108959` and `67108959+16` with NRD, adaptive GI reuse and a budget that reaches level 6. Check that `rate_reassigned` never exceeds `rate_deferred`. Bits 32, 64 and 128 disable sorting by direction, material and continuation lobe respectively. With 224, continuation waves append in lane order. Separate first-hit lobe queues remain mandatory. Inspect `queues.csv` by split mask and camera level. Attach per-variant hardware counters through `dxr_audit.py --registers`.

Compare `1048671` with `1048671+256` to train eight diffuse azimuth sectors on static buildings. Use an archive with world caching enabled. The additional 4 MiB holds two generations of 65,536 cells. Guided sampling starts after eight observations. The sampler retains half of the cosine density in every direction. Monitor `guide_observed`, `guide_trained` and `guide_sampled`. GI reservoir owners retain their cosine proposal. The PT guiding case exports both emitter controls. Compare their errors in `energy.csv` against the corresponding reference for each channel. Only the sampled BSDF direction gets the sector density correction. The independent mesh proposal keeps its own weight.

Compare `1048671:7:2` with `1048671:7:2+512` for a second diffuse vertex. Add 32768 to both masks for the control without first-vertex GI reuse. This uses the same optional 4 MiB as guiding and is mutually exclusive with it. The fresh prefix reaches the first bounce. The terminal connection rechecks the instance, triangle, lighting revision and visibility. Both diffuse vertices accept dry masonry down to roughness 0.67, the coarse material floor. Other materials retain the 0.72 threshold. Compare `tail_stored`, `tail_tested`, `tail_visible` and `tail_accepted`. Validation incurs an additional ray. The bounded Jacobian, material gates and rejection fallback can introduce bias.

Use `--cases glossy-prefix` to run the diffuse case first. The suite requires an accepted diffuse proposal, a finite positive second-pass time per acceptance, and matched linear beauty and segment 2 errors for the baseline and diffuse variant. These checks only establish that the comparison ran. Inspect the magnitude of the bias and cost before selecting a policy. The experimental bit 524288 requires bit 512. It permits a fresh rough GGX prefix followed by a resampled diffuse connection, with distinct proposal keys. It excludes primary coats, panes, moving objects and roughness below 0.45. Compare `glossy_tail_hit` and `glossy_tail_test` with the diffuse baseline and inspect the second segment for temporal bias.

Study bit 1024 shortens RELAX history, reduces its prepass radius and SIGMA stabilization, and bounds the SVGF history weight. Bit 2048 forces SVGF, 4096 omits reflected endpoint motion, and 8192 disables albedo demodulation. Compare 95 with 95+1024 and 95+2048 with 95+3072. Check bit 23 of `gi_mode` for actual NRD use. Compare black sample counts with missing lobes, invalid lengths and local disocclusions. Upscaled replays derive vertical FOV from the recorded projection.

Study 16384 replaces classical irradiance records with a small per-cell network (3 local coordinates, 4 ReLU units and 3 log irradiance outputs). Compare `1048671` with `1048671+16384` at the same camera target, then `1048671+49152` (train only). The extra flag 32768 suppresses prediction reuse. Each learned cell occupies eight classical slots in the same allocation. Direct-only and terminal lighting have distinct keys. Inspect `network_probe`, `network_train`, `network_reset`, `network_collision` and `network_reuse`. Rejections fall back to fresh evaluation. Compare cold-start, post-cut and converged error separately. No external runtime is needed.

With `--stability` the final running sample variance is averaged over fixed pixel locations in log2(1 + luminance). Count positive excursions above both two stops and six prior standard deviations after 16 observations. These are output spikes, including any temporal filter artefacts. Compare variance at equal time and inspect the variance × milliseconds product alongside the requested ratio. Time comes from separate uncensused runs at the same fixed camera level. Mixed levels leave time-normalized fields blank. See `census.csv` for aggregate work by level.

### Run the lighting plan

Use `pt_suite.py` with an archive containing independent cameras. Each invocation targets one mode, frame and budget. Run the same archive with mode 21 and 22 in separate directories. Short targeted runs are possible.

```powershell
python tools/pt_suite.py $helper street.ffscene pt-night --mode 22 --budget 0 --frame 180 --adapter $adapter --driver $driver --revision $commit --cases tail tail-fresh --trajectory
python tools/pt_suite.py $helper street.ffscene hybrid-night --mode 21 --budget 20 --frame 180 --adapter $adapter --driver $driver --revision $commit --cases adaptive redistribute
```

Omit `--cases` for the full mode-specific matrix. Use `--geometry` for residency and detail sweeps. The isolated `--size-queries` run is opt-in. Repeat on scenes covering the light transitions and interiors listed in [the plan](dxr-lighting-plan.md). A positive budget is required to exercise pressure-dependent paths. Check the actual census for nonzero work. A requested flag can be dormant on an unsupported camera or a scene without suitable surfaces.

The unified study disables compacted bounces with bit 65536. Compare with the fallback filter on both sides because unified tracing lacks separate NRD lobes. Bit 131072 selects general diffuse shading and 262144 disables hybrid shadow maps. Check the resulting GI and split masks.

`pt_compare.py --startup` retains the first frozen draw and the next 59 observations. `--trajectory` records each source through the specified frame. These use separate instrumented and ordinary runs. Read the actual census column and inspect history resets. The trajectory needs fixed dimensions and camera options so that every fenced slot is readable. `--converged` exports the first frozen sample after warmup. This keeps the image at the same phase as the benchmark. `pairs.csv` measures drift between adjacent baselines and reports a timing delta only for a common fixed level. The second-pass time per accepted tail includes all work in the pass.

### Compare moving images

Pass `--motion 8 --frame 188 --budget 0` to `pt_compare.py` or `pt_suite.py` for the last four moving beam frames and the first four dark frames of the lighting demo. Use `--frame 32` for camera motion in the garage. The helper draws the complete path, then exports only the requested window of 2–32 native RGB images. The final optional argument of `--scene-trajectory` after the budget selects this window. Image readback stalls the queue. Use separate `--trajectory` captures for timing.

For each source frame `motion.csv` compares filtered beauty against an independently averaged PT reference at that camera and lighting state. `residual_change_rmse` measures the RMS change of signed RGB error at fixed screen pixels. `residual_cosine` gives the normalized dot product of successive error images, blank for zero error. A persistent bias can have low change and high cosine. Read both alongside `rgb_rmse` and inspect the saved images. Pairs spanning a history reset are omitted. The comparison includes disocclusions and noise in the reference. Increase `--samples` to check sensitivity. At 720p each saved frame needs about 10.5 MiB per selection plus one shared reference per case. A region limits the comparison only.

### Compare camera budgets

For an independent camera, append a GPU target in milliseconds after the sampling mask on `--scene-benchmark`. Omitting the argument retains the recorded target. Zero disables the controller. Use the same recording and frame to compare [camera load levels](dxr-scene.md#independent-camera-gpu-targets).

```powershell
Start-Process -FilePath $helper -ArgumentList "--scene-benchmark street.ffscene hybrid-base.csv 21 180 0 0 1 95 0" -Wait
Start-Process -FilePath $helper -ArgumentList "--scene-benchmark street.ffscene hybrid-budget.csv 21 180 0 0 1 95 20" -Wait
Start-Process -FilePath $helper -ArgumentList "--scene-benchmark street.ffscene pt-base.csv 22 180 0 0 1 95 0" -Wait
Start-Process -FilePath $helper -ArgumentList "--scene-benchmark street.ffscene pt-budget.csv 22 180 0 0 1 95 24" -Wait
python tools/dxr_audit.py --benchmarks hybrid-base.csv hybrid-budget.csv pt-base.csv pt-budget.csv
```

Check `camera_budget_ms` and `camera_level` on individual samples. A changing level means the window includes adaptation. Use another full census run for event counts. Compare both median and p95 GPU times with the budget off and on. Verify frame pacing separately in the game.

### Repeat a PT or Hybrid comparison

```powershell
python tools/pt_compare.py $helper street.ffscene run-01 --frame 180 --variants 223 351 607 8287 --label "commit, adapter, driver"
python tools/pt_compare.py $helper street.ffscene run-02 --frame 180 --variants 32863 --channels beauty segment1 validity
python tools/pt_compare.py $helper street.ffscene run-03 --mode 22 --budget 0 --stability --variants 536871007:1 1073741919:1 95:128
python tools/pt_compare.py $helper street.ffscene run-04 --mode 21 --budget 0 --stability --variants 536871007:8 1073741919:8
python tools/pt_compare.py $helper street.ffscene run-05 --budget 0 --base 95:7:3 --variants 95:7:1 95:7:2 --channels beauty segment1 segment2 segment3 --region 320 180 128 96
```

The optional stability run produces one raw CSV per configuration and a separate `stability.csv` summary. Compare the pooled RMS and the p95 of per-frame changes. The script checks the effective sampling domains, GPU target and frame continuity. `--budget` applies to benchmarks, stability and image exports. The standalone `--scene-replay` command accepts a target in milliseconds after the channel name, including `beauty`. Omit the target to retain the recorded value. The reference always uses PT without budget feedback. Hybrid supports only the beauty export.

For each requested channel, `energy.csv` compares linear RGB with the matching averaged PT reference. By default it covers the full image. Use `--region X Y WIDTH HEIGHT` to isolate a wall near a coloured surface, with coordinates starting at the top left. `delta_*` subtracts the reference mean from the replay mean. `share_delta_*` compares the fraction of total RGB in each channel to help identify tint changes. This fraction is undefined for black images. Check RGB RMSE and the peak absolute error alongside these averages. The image is one replay frame. History, sparse sampling, filtering and the terminal lighting model can all affect the difference. A single comparison cannot establish estimator bias. The run manifest records both file hashes, the rectangle, channel list and reference sample count.

Use a new directory per run. Each variant gets A/B/A/B/A/B/A against the base (95 by default). The script checks the actual mask, dimensions and queue configuration across 60 samples per run. It excludes periodic census frames from the timing percentiles and collects one fully profiled run per mask separately. Compare the spread of repeated base measurements before interpreting changes in `summary.csv`. Keep `--resubmit 0` and `--resubmit 1` runs separate. Use `tools/dxr_audit.py --benchmarks` on the raw census CSVs for individual queues. Optional image exports use the selected frame with eight preceding frames, and a frozen reference with 128 samples by default.

## Import a static glTF scene

Choose **Open scene** and select a trusted local `.glb` or `.gltf`. The viewer runs `tools/import_gltf.py` in a separate Python process, then the matching helper writes a temporary archive. Import needs NumPy and Pillow. Existing recordings and **Demo** still work without those Python packages.

```sh
python3 -m pip install numpy "Pillow>=9.1"
python3 tools/scene_viewer.py garage.glb --helper /path/to/GTAIV.EFLC.FusionFix.exe
```

For a permanent archive, choose a new output name. Conversion itself needs no graphics device. The helper uses the same Wine setup as the viewer on Linux.

```sh
python3 tools/import_gltf.py garage.gltf garage.ffscene --helper /path/to/GTAIV.EFLC.FusionFix.exe
```

The importer uses the default scene or scene 0, converts Y-up to Z-up in metres and fits a new camera to the transformed bounds. **Use the last frame with History 0**. Earlier frames hold partial uploads for the same static model. Large primitives split into multiple mesh IDs. Use **Report** for the IDs and texture keys. For a first check compare **17 Albedo** and **19 Surface** before switching to **21 Hybrid** or **22 Path tracing**.

- Supported inputs include triangle lists, shared meshes, indexed or unindexed float positions, interleaved buffers, float or normalized unsigned UVs, local files below the model directory and base64 data URIs.
- Materials support `OPAQUE` and `MASK`. The importer combines base colour alpha and `alphaCutoff` into a binary mask after resizing. Hybrid and path tracing can trace through rejected pixels. Static mode 15 can show sky in those holes. Translucent `BLEND` materials are rejected.
- Base colour maps use sRGB. Normal and metallic-roughness maps use linear data. The shader multiplies roughness by green and metallic by blue, including when a material list changes the factors. The importer applies `normalTexture.scale`. The renderer interpolates float vertex normals when supplied and derives the tangent frame per triangle from UVs. Coarse rays can omit normal map detail.
- All maps on one primitive must share the same UV set and `KHR_texture_transform`. Offset, scale and rotation are baked into the UVs. PNG and JPEG images use the renderer's wrapping sampler. The first 64 variants fit within 512×512 and the next 320 within 256×256. Using one image with different thresholds or map roles can allocate multiple variants. Materials with data maps alone share a white base texture.
- Check **18 Normals** for smooth shading and **19 Surface** for roughness in red and metallic in green. In the report, `final material` lists the base, normal and packed metallic-roughness slots after the last upload. A zero slot indicates an absent map. The original `mesh` line describes the first appearance, which may precede texture uploads.
- `KHR_lights_punctual` supplies one directional and up to 256 point or spot lights. The importer sends RGB times intensity to the existing shader and uses four scene radii for an unspecified local range. Photometric matching is approximate. A default sun is added when no directional light exists. Adjust **Sun ×**, **Local ×** and **EV** as needed.
- Bake skins, morph targets and compressed meshes before export. Vertex colours, authored tangents, emission, occlusion, animation tracks and authored cameras are ignored. Sparse accessors and unsupported required extensions are rejected.
- The limit is 16,384 placements after splitting. Archive size, packet count and GPU geometry budgets still apply. The model may exceed the DXR memory budget even if conversion succeeds.

## Record a street

Install the full ASI and helper package. Enable DXR reflections and enter gameplay. Start with a stationary view, wait for the street to stream in, then pan past two vehicles. For a first recording use these settings under `[DEBUG]` and reload with **Ctrl+Shift+F10**.

```ini
RayTracingDebugView = 21
RayTracingRecordFrames = 240
```

With a connected debug server the equivalent commands are

```sh
python3 tools/dxr_editor.py view raster
python3 tools/dxr_editor.py record 240
```

The recording request works only in raster views 15–23. A new request restarts scene streaming so the first packet supplies a fresh resource baseline. Early frames may contain very little geometry. The limit is 600 scene frames or 2 GiB. If the scene resets or the 64 MiB disk queue fills, recording stops at the last complete prefix. The writer copies active data on the render thread, then computes checksums and writes in the background. Avoid performance comparisons while recording.

Look beside the helper log for `Scene-*.ffscene`. The log line `Scene recording complete` gives the actual frame count and path. A zero count means the file is unfinished. To stop early or rearm, set `RayTracingRecordFrames = 0` and reload, or run `python3 tools/dxr_editor.py record 0`. Allow a game frame to apply the change before starting another capture. Restore view 0 to exit. If a positive INI value remains enabled, entering the raster views again can start another recording.

## View without GTA IV

Use Python 3 with Tk. Select the matching 64-bit helper executable and the recording. The example uses paths relative to the project root.

```sh
python3 tools/scene_viewer.py street.ffscene --helper /path/to/GTAIV.EFLC.FusionFix.exe
```

Windows runs the helper directly. On Linux use the same Wine prefix and VKD3D-Proton runtime as the game, with the normal Wine Z drive mapping. The viewer inherits `WINEPREFIX` and accepts `--wine /path/to/wine`. Rendering requires DXR 1.1. The report command does not create a graphics device.

The viewer selects the last frame initially. Use **Frame**, **History** and **Render** to reproduce a particular camera. History is the number of preceding frames to shade for temporal reuse. Zero still restores all preceding geometry and texture uploads. For repeated edits to one frame with zero history and no material overrides, the viewer keeps the helper and GPU scene alive where pipe input is available. Each edit starts from the original camera and lights with temporal history cleared. Changing frames, enabling history or using **Materials** replays the archive from the beginning. Long sequences and initial pipeline creation can take time. **Report** saves asset IDs and per-frame camera and lighting data.

### Compare sunlight on a car

1. Choose **21 Hybrid** and press **Render**. Click **Pin A** once the frame appears.
2. Set **Sun ×** to 0 to isolate the contribution of sunlight, or change **Azimuth °** to 90 to rotate the sun. Press **Enter** to render B.
3. Drag the divider with the left mouse button. A appears on the left and B on the right. Right-click a window or highlight to inspect the same area in both images at 1:1. Right-click again to fit. Comparison requires matching source dimensions.
4. **Save BMP** exports the full current image B, independent of the divider and zoom. **Clear A** releases the reference. **Reset** restores recorded settings and removes material overrides.

**Save view** and **Load view** use the following text format. The example moves the camera half a metre right, turns it five degrees right and rotates the sun by 90 degrees.

```text
# right forward up yaw pitch
camera 0.5 0 0 5 0
# sun azimuth ambient local fog
lighting 1 90 1 1 1
exposure 0
# optional: upscale <off|auto|fsr|dlss> <native|quality|balanced|performance|ultra> [sharpness]
# upscale auto quality 0.2
```

Offsets are relative to each recorded camera before rotation, up to 100 metres per axis. Positive yaw turns right (±180°) and positive pitch looks up (±90°). Moving outside the captured area can reveal missing geometry. Sun azimuth rotates around world Z (±180°). Multipliers range from 0 to 16, with 1 preserving the recorded value. Local affects the light array. Exposure ranges from −8 to +8 EV before tone mapping in modes 15, 21 and 22. The optional `upscale` line renders the DX12 camera at the quality preset's internal resolution with Halton jitter and upscales to the archive resolution using `RenderScene::DX12::Upscaler` (FSR or DLSS). Omitted lines use recorded values, zero exposure adjustment and native 1:1 rendering.

### Command line

For direct use from PowerShell, choose new output names. The helper leaves existing files untouched and writes a sibling log with an extra `.log` extension. Wait for the process to finish before reading the output.

```powershell
$helper = ".\GTAIV.EFLC.FusionFix.exe"
Start-Process -FilePath $helper -ArgumentList "--scene-info street.ffscene report.txt" -Wait
Start-Process -FilePath $helper -ArgumentList "--scene-replay street.ffscene hybrid.bmp 21 0 8" -Wait
Start-Process -FilePath $helper -ArgumentList "--scene-replay street.ffscene path.bmp 22 120 4 materials.txt" -Wait
Start-Process -FilePath $helper -ArgumentList "--scene-replay street.ffscene relit.bmp 21 120 0 - view.txt" -Wait
```

The replay arguments are input, output BMP, optional view (default 21), one-based frame (0 selects the last), history length (default 0), optional material list and optional view settings file. Use `-` to skip the material list when passing view settings. Exit status 0 indicates success. Supported views are 15 static, 17 albedo, 18 normals, 19 surface, 20 motion, 21 hybrid and 22 path tracing.

The archive contains game-provided scene data, including lights, poses, camera transforms, effects and uploaded textures. Format 2 stores particle billboards every frame and replaces the far horizon mesh when its serial changes. Check both counts with `--scene-info`. Format 3 adds the 64×64 water grid with 4 m spacing. Format 4 adds a second 64×64 grid with 1 m spacing. Scene inspection reports height and cell counts for both. Empty detail cells use the coarse grid. Views 21 and 22 use sea level where coverage is unknown. Archives exclude shared screen textures, the screen water mask, original colour and depth, projected decals, cutout coverage, UI, upscaling and presentation. Replay shades the sky from the environment settings. Sky can show through missing geometry. Comparison view 16 and reduced-pass view 23 require the game. The BMP uses fixed tone mapping for lit views and a display gamma curve. Renderer timings here include a different workload from live gameplay. Verify performance and final appearance in the game.

## Material experiments

Save a UTF-8 text file without a BOM. Replace the illustrative hexadecimal IDs with entries from the report.

```text
# Mesh ID, roughness, metallic, specular F0
surface 0123456789abcdef 0.22 0.95 0.04
# Mesh ID, base roughness, metallic, specular F0, clearcoat roughness
coat 0123456789abcdee 0.32 0.85 0.04 0.06
# Texture content key, original width, original height, relative raw file
texture 67aabbcc00112233 256 256 paint.rgba
```

Use a filename without spaces for pixel data. Imported mask replacements should use alpha values of 0 or 255. The file must contain exactly width × height × 4 bytes in RGBA order with the original colour-space convention. The replacement preserves slot dimensions and participates in opacity-map generation. Colour and texture keys use the original bytes. Slots can be reused during streaming. A mesh override applies to all its non-emissive instances. Each scalar is in [0,1]. An override replaces any previous procedural material profile. The original archive is never modified.

## Geometry studies

```powershell
Start-Process -FilePath $helper -ArgumentList "--scene-lod-sweep street.ffscene lod.csv 22 180 30" -Wait
Start-Process -FilePath $helper -ArgumentList "--scene-geometry street.ffscene meshes.csv 22 180 2" -Wait
```

Both commands restore the archive up to the selected frame and resubmit the same placements and pose. They enable independent camera geometry detail. Mode defaults to 21, frame 0 selects the last frame. Use a fresh CSV path. Both require DXR.

The sweep starts at the original mesh (scale 0), then measures relative error multipliers 1, 2, 4, 8, 16, 32, 16, 8, 4, 2, 1. Each step discards 24 warmup draws. The last argument chooses 1 to 600 measured draws per step, default 30. Group samples by step and compare median and p95 of `camera_gpu_ms` and `build_cpu_ms` separately. The former sums camera GPU intervals. The latter measures CPU scene submission including waits. Neither measures present time. Check pending loads, BLAS builds and TLAS decisions before comparing the two directions. Triangle columns cover placements using page replacements. Scale zero has no replacements.

The inspector's last argument selects a fixed multiplier from 1 to 32, default 1. It writes one row per producer placement after warmup. Mesh ID, owner, transform translation, source channel flags, texture slot, approximate visibility and hit priority identify the instance. Page counts and resident variants are separate. Shared byte sizes repeat across placements. Hit priorities run from 0 for no feedback through shadow, diffuse and glossy to 4 for camera. A missing raster report counts as unknown.

## Frozen PT reference

```powershell
Start-Process -FilePath $helper -ArgumentList "--scene-reference street.ffscene reference.bmp 128 180" -Wait
Start-Process -FilePath $helper -ArgumentList "--scene-replay street.ffscene original.bmp 22 180 8 - - 0" -Wait
Start-Process -FilePath $helper -ArgumentList "--scene-replay street.ffscene sampled.bmp 22 180 8 - - 31" -Wait
```

The two replay commands use eight preceding frames, default materials and settings, and sampling masks 0 and 31. They require a recorded independent camera.

The optional reference sample count defaults to 64 and accepts 1 through 600. Frame 0 or an omitted frame selects the last record. Choose a new output file. The helper restores preceding uploads, freezes the selected placements and camera jitter, and advances the path seed per sample. It averages linear HDR values in double precision before applying exposure, tone mapping and gamma once.

This comparison uses the independent mode 22 camera, up to three continuation segments, full local lamp visibility checks, no Russian roulette, no NRD and no reuse of prior camera samples. Each sample needs a GPU readback. The reference keeps the renderer's material approximations, submitted light list, radiance limits and atmosphere. The camera retains the mode 22 ambient floor. Without probe history this floor uses the ambient hemisphere alone, so differences from a warmed interactive frame can include probe lighting. Use it to inspect light leakage, missing shadows and changes in average brightness. Motion artifacts still need a live sequence.

### Linear PT exports

Use a lowercase `.pfm` extension for a linear RGB export from the half-float target. Files use bottom-up rows of little-endian 32-bit floats. The exporter maps negative and nonfinite half values to zero, skips the BMP display transform and averages reference samples before writing. A beauty export includes any camera post effects enabled in the recording. Keep those settings consistent.

```powershell
Start-Process -FilePath $helper -ArgumentList "--scene-replay street.ffscene beauty.pfm 22 180 8 - - 95" -Wait
Start-Process -FilePath $helper -ArgumentList "--scene-replay street.ffscene highlight.pfm 22 180 8 - - 95 sun-specular" -Wait
Start-Process -FilePath $helper -ArgumentList "--scene-reference street.ffscene ref-highlight.pfm 256 180 sun-specular" -Wait
```

An optional channel after the sampling mask in replay or after the frame number in reference mode selects one diagnostic at native resolution in mode 22. The channel occupies the offline diffuse guide slot. The images represent different stages and cannot be summed to reconstruct beauty.

| Channel | Value |
| --- | --- |
| `sun-diffuse`, `sun-specular` | Front-lit primary solar lobes with inline, mapped or resolved SIGMA visibility |
| `local` | Primary lamp and emitter contribution before denoising |
| `emitter-mis`, `emitter-cosine` | First diffuse segment emission with both proposals or just the unweighted cosine draw. Both include path throughput, pane tint and air before the segment clamp |
| `emitter-glossy` | First glossy segment emission including visible apertures and sprites, excluding separately resolved film |
| `segment1`, `segment2`, `segment3` | Weighted contribution of each traced segment after its local radiance limit, before separate water shading and temporal filtering |
| `film`, `glass` | Sharp clearcoat and front glass contributions before final composition |
| `medium`, `fill` | Camera air in-scattering and PT ambient floor with any probe contribution |
| `material` | Roughness, metallic, scalar specular in RGB after wet material evaluation |
| `validity` | Usable diffuse, usable glossy, moving-shadow refresh in RGB. A measured zero counts as usable. Unified shading uses the first channel for both lobes. |

### Compare emitter estimators

```powershell
python tools/pt_compare.py $helper street.ffscene signs --frame 180 --budget 0 --samples 512 --variants 8287 --channels emitter-mis emitter-cosine emitter-glossy
```

The two diffuse channels produce `emitter-reference.csv` comparing the averaged MIS image against the averaged cosine control. Use a matte receiver with a large, visible emitter first. Both averages include zero when the path chose a glossy lobe. The compact replay reconstructs lobes separately, so use the paired reference averages for the energy check. `rgb_sum_ratio` divides summed linear RGB by the cosine sum. A zero denominator leaves the ratio undefined. Check individual channels and increase samples before interpreting a discrepancy, especially near tiny lamps. The MIS diagnostic limits the first guide to the cosine range. Ordinary rendering also admits guide-only layers up to 16 m if the cosine ray is shorter. The glossy output is a separate visual check.

## Adapter boundary

The public C++20 headers live in `source/includes/renderer/`. They have no Windows API or game process dependency.

- `scene.hpp` defines the versioned packet, mesh flags, texture tiers, instance data, camera, environment, lights and optional effects.
- `acceleration.hpp` exposes `AccelerationOptions::Read(frame)` and `options.Apply(frame)` for world compaction, stable instance order, TLAS updates and weighted pose comparison. The defaults enable all four. An optional `PoseCadence` lets a producer stagger palette updates. Always send the initial pose. For each resident mesh pass its last submitted source frame to `Due` and update that stamp only when sending a palette. The default cadence sends every pose.
- `writer.hpp` provides a full-frame writer, mesh and pose serialization and texture validation. GTA IV retains its own admission policy and uses the shared mesh serializer.
- `emission.hpp` provides `EmissionControl::Bind(instance, row)` and `EmissionControl::Set(frame, row, gains, fallback)`. Bind an emissive instance to a one-based row (1–64). Use a textured mesh with UVs and vertex colours. Vertex alpha selects one of 15 gains (byte values 0–14), RGB is the tint, and texture alpha is coverage. Store the material multiplier as float bits in `Reserved`. A negative multiplier selects the row fallback. The adapter can animate gains with each frame without changing geometry. Return values signal invalid rows or gains.
- `sprites.hpp` supplies reflection proxies in world space. Call `ReflectionSprites::Clear(frame)` when replacing a list. Use `Add(frame, sprite)` for a radial glow, pass both half extents for an elliptical billboard or pass zero extents and a positive pull distance for a flash. Positive opacity is additive and negative opacity selects alpha blending. Use `AddDistant(frame, sprite)` for a distant glow after setting the camera. The lists hold 64 local and 128 distant sprites. Rebuild the direction masks with `Reindex(frame)` after moving the eye manually. `ViewSequence` handles this automatically. The renderer keeps the nearest two sprite hits separate and combines more distant hits into one weighted layer. Primary camera billboards use `Writer::Effect` independently.
- `materials.hpp` applies overrides to private packets before the GPU scene consumes them. `SetCoatedSurface` sets `MaterialTraits::Clearcoat` and encodes the film roughness separately from the base layer. The five high bits of `Reserved` carry the film code for profile-free coated PBR instances. Code zero uses the default film. Codes 1 through 31 map linearly from zero to one with a shader minimum of 0.035.
- For textured `Clearcoat` instances, use `PackCoating(strength, maxRoughness, saturation, edgeRed, edgeGreen, edgeBlue)` and `SetCoating(instance, finish, coverage)`. Strength and saturation range from 0 to 2, the roughness ceiling and optional coverage from 0 to 1, and each additive edge tint channel from 0 to 0.155. Coverage scales the film strength. Zero strength explicitly disables the film. Leaving `Reserved` at zero keeps the implicit film. Explicit PBR, emissive, overlay and thin glass materials retain their own override data. Resubmit instances when the finish changes.
- `water.hpp` provides `WaterSampler` for adapters with a height query. Keep two samplers per scene and call `Update` with the world centre, destination grid, time in milliseconds, spacing, query budget and a callable `bool(float x, float y, float& z)`. Use 4 m for `WaterMap` and 1 m for `NearWaterMap`. Each grid has a separate height table. Cell codes are 0 for unknown, 255 for dry land or a one-based level index. An adapter with its own water data can populate either grid directly.
- `view.hpp` provides `ViewSequence::Perspective` for a new camera facing +Y with Z up. Set the history flag before calling it on consecutive frames. It also adjusts the camera and lighting and tracks the preceding edited projection for motion reprojection.
- `archive.hpp` provides `Archive::Output` and `Archive::Reader`. Open a seekable binary file, call `Begin`, pass each mutable `Encode` result to `Append`, then call `Finish` and close the file. Check each return value. Only producer-owned data is recorded. For formats 1–4, pass the originating adapter's `LegacyUpgrade` callback to the reader. It receives the validated older frame and the count of replaced instances, which can be zero. The bundled helper supplies this callback automatically. Format 5 stores the material inputs directly.

See `source/helper/materialstudy.hpp`, `source/helper/effectstudy.hpp` and `source/helper/transmissionstudy.hpp` for complete producers using only the public C++20 headers. All three accept a file and a value-initialized packet and have no GPU or game dependencies.

Include `renderer/writer.hpp` for the producer API. Use `RenderScene::MaterialTraits` for classification. `StaticArchitecture` and `StaticProp` describe the static world. `DynamicRigid`, `DynamicSkinned` and `ArticulatedPart` describe motion. Use `LightFlags::MovingSource` for a light attached to a moving owner. The GTA IV transport retains its original source names. The numeric flags and packet layout are unchanged.

For an animated dot display, assign `DisplayStyle(rows, red, green, blue, projectOnWalls)` to `frame.Tickers.LensReplayMask` together with any low three replay bits. Each column holds one to eight rows. Linear emission channels range from 0 to 10.625 in steps of 1/24. Invalid arguments return zero. Projection onto nearby walls is off by default. The GTA IV replay adapter supplies a five-row orange style for untagged legacy displays.

Call `instance.SetCameraVisible(false)` after setting the RGB tint to omit a solid placement from camera rays and the indexed visibility pass. It still casts shadows and appears in reflections and indirect lighting. Other placements of the same mesh keep their own visibility. Bit 24 in `AlbedoRgb8` stores the exclusion, so zero-initialized instances are visible. Submit the updated instance on view changes, including when its transform is stationary.

Use `instance.SetPlanarReflector(true)` for a static or moving mirror inset. Supply a triangle mesh in local XY within [-1,1], with transform columns for its half-width, half-height, unit front normal and centre. A separate solid backing supplies visible depth. Place the inset a few millimetres in front of it. The renderer projects the bounds of visible mirror placements, intersects the visible polygon and traces one reflected scene ray. The inset itself casts no shadow.

Call `instance.SetVertexTint(true)` to multiply diffuse textures by interpolated vertex RGB from `HasColors`. With `SurfaceFlags::SecondUV`, store U and V in bits 0–9 and 10–19 as round(256 × coordinate + 512) clamped to 0–1023. Store the RGB components as four bits each starting at bits 20, 24 and 28. Without secondary coordinates, use the standard RGBA8 stream.

Call `instance.SetEmitterCover(true)` on a rigid housing that should reveal a controlled emitter recessed by up to 16 cm. Assign both instances the same nonzero owner. The cover flag uses bit 25 of `AlbedoRgb8`. Other solid surfaces occlude controlled emitters with a 1 mm tolerance for coincident geometry.

Use `SetPaneOptics(instance, thicknessMetres, indexOfRefraction)` on a `ThinGlass` instance before placement. The optional override stores 1 to 65535 micrometres and an index from 1 through 4 at 0.001 precision. It returns false for invalid ranges, overlays, emitters and surfaces already using the PBR override word. The reference tint thickness is 5 mm for dynamic rigid sheets and 12 mm otherwise. The default index is 1.5.

For a watertight solid, set `ThinGlass` and call `SetClosedMedium(instance, ior, priority, transmission)`. The last argument defaults to white and replaces the low 24 colour bits with linear RGB transmission over one metre in 0xBBGGRR order. IOR ranges from 1 through 4. Use distinct priorities from 0 through 255 for overlapping solids. Higher values win. Each instance must describe one closed boundary with consistent winding. Supply ordinary window sheets with `SetPaneOptics`. See [transport and limits](renderer-transport.md) for the supported paths.

Allocate one value-initialized `RenderScene::Packet` on the heap per stream. Use `RenderScene::Writer::Begin(epoch, frameIndex)` and populate the returned frame. Supply the camera in a Z-up world with metre units, row-major matrices, column-vector multiplication, translation-free projection and inverse, near and far clip planes, jitter in pixels, sky colours and light parameters. Set a new epoch on a world reset and resend all resources. The budget is fixed for the session.

New streams use `CameraProfile::Standalone` by default. This enables independent camera inputs and the shared `CameraProfile::Standard` options for compacted tracing, fast diffuse shading, world caching and demodulation. Path tracing uses continuation queues when available. Pass `CameraProfile::StandaloneSvgf` as the third argument of `Writer::Begin` to skip NRD, or supply an explicit option mask. Updates retain the current mask. Replaying a recording preserves its saved options.

Give each moving instance a stable nonzero `Owner` and keep its mesh ID across updates. The renderer uses the previous transform and captures local vertex motion on GPU pose refits. New instances and discontinuities start without pose history. Glass alpha controls the covered area for both transmission and reflection.

For rigid or dynamic meshes set `GeometryFlags::HasNormals` and supply `MeshView::normals` as one object-space `PackOctNormal` word per vertex. The writer serializes this stream after optional UVs and colors. It takes precedence over legacy PBR normals and can coexist with secondary UVs. Dynamic meshes use bind normals before the skin stream. Set `GeometryFlags::Tangents` with UVs to rebuild tangent frames from the posed triangles. Palette-only updates must omit `HasNormals` and reuse the resident streams.

For a custom PBR material, combine `SurfaceFlags::Pbr` and `SurfaceFlags::PbrMaps` on the instance. Use the low and high 16 bits of `MaterialSlots` for tangent normal and metallic-roughness slots respectively. A normal map needs `GeometryFlags::Tangents` and UVs. Both map types need a nonzero diffuse texture slot. With these surface flags the optional `GeometryFlags::HasColors` stream stores one `PackOctNormal` word per vertex in object space. This stream also works on untextured smooth meshes. Use a matching helper when replaying new materials.

Submit model-space float3 positions, uint32 triangle indices and optional packed half2 UVs through `Mesh`. Use stable IDs and send a full dynamic mesh before any palette-only update. Repeated palette updates for one mesh in a packet resolve to the last pose. A matching update after a new mesh in the same packet supplies its initial pose. Keep its vertex count, palette length and deformation mode consistent with the bind data. Use `Texture` for one-based RGBA8 texture slots. Add moving instances before static instances with `Place`. Each instance needs its mesh ID and object-to-world 3×4 transform. Add local lights with `Illuminate` and per-frame camera effects with `Effect`. Check every return value. Defer excess uploads and read mesh admission feedback in the packet after submission. `Publish(view, history)` advances the serial numbers. It does not provide synchronization across threads or processes.

For a stable scene call `Writer::BeginUpdate(index)` on the acknowledged packet. A null result means that there is no ready baseline. The writer retains the camera, environment, instance array and slot assignments and clears lights, billboard count and upload lengths. Resubmit lights and effects and append changed texture contents with `Texture`. Use `UpdateTransform(index, meshId, owner, matrix)` to move an existing instance. The writer checks the dynamic prefix, mesh and owner before copying the row-major 3×4 matrix. Use `SetEmission` to animate a bound gain row. Reflected sprites persist across updates. Call `ClearSprites` before replacing them with `ReflectedSprite` and `DistantSprite` after camera setup. Only palette refits are accepted by `Mesh` in this mode. Keep the epoch, budget, instance order, material bindings and static tail unchanged. Call `Publish` as usual. The archive stores the dynamic prefix and fresh uploads. The `texture delta bytes` line in `--scene-info` distinguishes these updates from full packets. Use `Begin` for membership or binding changes.

The DX12 entry point is `RenderScene::DX12::Renderer<Slots>` in `source/helper/renderer_dx12.hpp`. It owns the acceleration structures, pass state, shader pipelines and temporal resources. Use one instance per device and direct queue. Set the adapter IDs, call `Update` on a published packet and record `Render` on the same direct queue. For a standalone camera pass `Targets{width,height,hdrUav}` without `ScreenInputs`. The HDR texture must be a single-sample RGBA16F UAV in unordered-access state. The result also exposes the renderer's depth and motion textures. Transition them for reading and restore them before the next render.

A host can optionally supply camera layers on `Targets`. Provide `layerDepth` (R32F standard device depth, sky at 1) with any of the following inputs.

- `background` carries RGBA16F HDR sky colour.
- `decalLayer` carries BGRA8 UNORM premultiplied diffuse colour and coverage. Instances with `SetCameraAlbedo(true)` also accept nonzero RGB at zero coverage as opaque albedo at matching depth. Clear the layer to transparent black before writing these materials, then draw projected decals. Optional `decalGloss` supplies the resolved gloss in the green channel of BGRA8 UNORM.
- `effectLayer` contains premultiplied RGBA16F HDR colour and coverage of transparent draws already tested against host depth. Set bit 2 of `Billboard::Flags` on corresponding fallback sprites to avoid drawing them twice. Archives retain these billboards and omit the screen layer.
- `coverageLayer` carries BGRA8 UNORM cutouts for primary visibility. Pack square-root RGB as RGB565 with red in the high five bits, then store the low byte in R and the high byte in G. Reserve code zero for uncovered pixels. Store the octahedral world normal remapped to [0,1] in BA. Optional `layerMotion` supplies previous UV minus current UV as RG16F.

Match the camera projection, jitter and viewport. Use single-sample 2D textures in non-pixel shader resource state and keep them alive through GPU completion. Leave the pointers null to render entirely from the scene. The optional `SurfaceFlags::FlakeFinish` material uses object-space grain, gloss from alpha and a reflectance channel selected by `ReflectanceShift`. Use `GlossInAlpha` without flakes for other specular maps with this channel layout. LOD transition coverage owns the upper sixteen surface bits during fades.

Protocol 48 adds an optional exponential height fog profile and a mask for distant sprites in `FrameData`. Use `ReflectionSprites::AddDistant(frame, sprite, true)` when a separate camera billboard represents the same source. Set `HeightFog` to the sea-level extinction per metre, height falloff per metre, opacity exponent and camera altitude scale. Zero extinction disables the profile. The independent camera uses `SkyHorizonColor` for scattering. Set `BillboardFlags::Atmospheric` for additive effects that should be attenuated with distance. Older captures keep their original local fog volume.

For opaque materials that share one texture between matte and polished surfaces, protocol 48 supports `Instance::SetMaskedFinish(low, high, peakF0, roughnessScale)`. Set the specular slot and `WeightedSpecular` weights first. The weighted intensity selects the finish across the specified interval, with texture alpha controlling gloss. The helper packs four UNORM8 values into `Reserved` and tags bit 29 of `AlbedoRgb8`. Keep the weights in `Tint` during LOD transitions. Explicit PBR settings take priority.

Protocol 47 adds world-space effect triangles and rotated sprites to the per-frame billboard stream. Use a bounding sphere and `BillboardFlags::Triangle` with three centre-relative offsets, binary16 UV pairs and RGBA8 colours. The alpha comparison mask selects less, equal and greater outcomes against the reference byte. A zero mask disables the test. `Multiply` filters the underlying colour. Use `Premultiplied` when the source already includes alpha weighting in RGB. Quads accept a rotation in radians. Use `RequireTexture` to hide an effect until the texture slot exists. Use `SurfaceLighting` together with `Triangle` and `Lit` for diffuse shading from the face normal and atmospheric fog. The renderer sorts camera effects by centre depth along the view axis. Source order breaks ties. Each tile can reference all 2048 entries in a frame. They are absent from shadow and secondary rays. Format 6 stores these fields, and the reader zero-extends the previous 64-byte records. The `effects` line in `--scene-info` reports what reached each frame.

Use `WaterContact::HullShape` for a moving hull with a known half width in centimetres and aft and forward lengths in decimetres. The forward axis is column 1 of the object transform. Set `WaterZ` and a stable nonzero `Owner`. One source per owner deposits a wake. A plain `Hull` uses the previous velocity-based estimate.

Optional inputs introduced in protocol 46 are part of each frame, including frames that reuse geometry.

- `FrameData::Materials.Normals` describes up to four normal swizzles. A one-based index starting at `SurfaceFlags::NormalLayoutShift` selects a rule. The shader takes X from `XBelow` when the sample dotted with `Mask` is at most `Threshold`, otherwise from `XAbove`. Set both indices equal for a fixed swizzle. Zero selects RG. Screen normals default to RGB UNORM. A positive `ChannelScale` enables fractional refinement from alpha.
- The upper seven surface bits encode an optional tangent slope scale. Code zero uses the default. For codes 1–127 the scale is `(code - 1) / 32`. `WeightedSpecular` uses the RGB bytes of `Instance::Tint` as UNORM weights for the specular sample and the alpha byte as a square-root encoded gloss exponent. The shader multiplies the decoded gloss exponent by texture alpha before converting to roughness. Protocol 48 supports RGB weights up to 8. Use `SpecularWeights::Pack(r,g,b)` for the low 24 bits of `Tint` and pass the returned exponent to `Instance::SetSpecularWeightExponent`. Bits 30–31 of `AlbedoRgb8` select the RGB multiplier 1, 2, 4 or 8. Zero preserves the original scale. Leave the tint flag clear when using this encoding. Explicit PBR maps take priority.
- `CutoutReference` controls alpha cutoffs for four card families. Unset values fall back to `CutoutDefault` or 0.5. Zero jitter keeps coverage deterministic. The screen coverage layer accepts a separate family, roughness and specular response.
- `SurfaceFlags::TintNeutral` applies the base colour only to bright neutral texels. `LightFlags::WrappedFill` and `OccludeFill` select the diffuse lobe and independent-camera visibility test separately.
- The optional `LightFlags::AsymmetricBeam` projects a cut-off pattern on horizontal spots. OR `LightFlags::Volume(radiusFraction, gain)` into a light's flags for additional scattering within its existing range. The radius is relative to the source radius. The gain is additive and falls to zero at that radius. Zero keeps normal atmospheric scattering. These fields do not affect direct illumination.
- `Fx.Rain[0..2]` stores retained surface films. `Fx.Rain[3]` controls current precipitation, including airborne streaks and ripple impacts. Keep it zero for a wet scene after rain stops.
- For emissive-only geometry, put a one-based index in the low 13 bits of `MaterialSlots` and set `EmissionBandCount` to the number of active definitions (up to 16). Project the triangle UV centroid onto `Axis` and keep values in `[Lower, Upper)`. Equal bounds disable the entire band. `SolidEmission` uses linear `SolidColour` in place of a texture. Change the low four bits of `Revision` when appearance changes to invalidate reflected history. Index zero leaves emission unrestricted.

Give all controlled emitter parts sharing one row a stable nonzero `Owner` for hybrid reflection history. The renderer matches the set of resident materials independently of draw order and row index. Replacing an assigned texture invalidates that source. Duplicate matches and mixed owners disable history for the affected rows. A recessed emitter and its housing must both use `MaterialTraits::DynamicRigid` and share an owner to allow a hit behind the housing.

The host owns synchronization and presentation. Keep the packet alive through rendering and feedback. Submit the recorded list even for a pending pipeline, then retry after the frame slot is safe. Call `ConfirmSubmission` after successful submission and `InvalidateHistory` when discarding a frame. Drain the queue before `Release`. The live GTA IV transport lives in `source/helper/gtaivscene.hpp` and `source/includes/raytracing_scene_protocol.hpp`. See [the in-game camera switch](dxr-scene.md#independent-dx12-camera-in-gta-iv).

GTA IV still supplies extraction, entity classification, streaming priorities and game-specific effects. The current shader ABI includes optional vehicle paint, signals, animated signs and damage fields. Leave these extensions zero for a basic scene. Other games and alternative graphics backends have not been verified.

### Placement changes and small mesh instances

Protocol 50 adds `GeometryFlags::UnitUV` for `HasUvs` uploads. It stores U in the low 16 bits and V in the high 16 bits as UNORM. The stride stays at four bytes. Omit the flag for half-float coordinates and palette-only updates. The helper uses the same encoding for tangent reconstruction, opacity, material sampling and derived geometry pages. The auxiliary stream is unchanged.

Protocol 49 reserves contact code 255 for Instance::SetResidencyOnly(). A full packet can pin meshes across several uploads before exposing all placements in a set. Use PlacementSets in renderer/residency.hpp with a generation-aware identity. Submit the new membership after the helper acknowledges every mesh. Motion-only packets require unchanged membership.

For camera effects, write local triangles with BillboardFlags::MeshFace, then place the shared range with BillboardFlags::MeshInstance. Colors[0] and Colors[1] are the first record and face count (1–64). Corners[].Offset holds three orthonormal local axes in world space. Position and Radius must bound every transformed vertex. The helper remaps references after texture filtering and depth sorting. The closest nontransparent face supplies the sample. This path provides camera visibility only.

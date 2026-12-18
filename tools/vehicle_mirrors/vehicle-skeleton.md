# Vehicle skeletons and DXR lens placement

## Data sources

The December 14 capture used Habanero (model 121, hash 34B7390F). The on-disk survey covered 195 loose WFT resources including props and 135 WFT resources in vehicles.img. It found 289 resources with the lens effect, 164 distinct internal names, 888 lens geometries across LODs, and 133,770 lens vertices. The survey follows the root drawable. Detached fragment meshes and wheels are separate draws.

## From geometry to a posed vertex

1. Follow model info +8 to frag type, then +0xB4 to the root drawable. Its +0x0C points to skeleton data and +0x40 through +0x4C to LOD lists. The on-disk RSC5 vertex buffer's physical stream is at +0x18. Some replacement buffers leave +8 zero. Runtime buffers use the engine's resolved pointers.
2. Each geometry has a local palette at +0x38 with a 16-bit count at +0x3E. A palette index maps to a skeleton index. A bone tag at +0x16 is a separate identifier. Never reuse a palette from a different geometry, LOD or model version.
3. For the surveyed lens meshes, the vertex stride is 52. Position starts at 0, weights at 12, blend indices at 16, normal at 20, colour at 32 and UV0 at 36. The captured declaration uses D3DCOLOR for both weights and indices. The lens VS uses X, byte 18 of the vertex. All surveyed weights were 00 00 FF 00, so the existing weighted decoder selected the same bone. The colour alpha at byte 35 selects the dimmer independently. An out-of-range channel occurs on a Bati2 variant.
4. Follow CVehicle +0xDC4 to frag instance, +0x64 to cache entry, +0x160 to crSkeleton. Its +4 references skeleton data, +0x10 holds the count and +0x14 the world matrix array with stride 0x40. The +0x0C array used by the wheel path has a different stride (0x50).
5. Skeleton data contains the bone array at +0, optional inverse bind rotations at +0x0C, local bind matrices at +0x10 and a 16-bit count at +0x14. Bone records have stride 0xE0. Name, parent pointer, local position and model bind position are at +0, +0x10, +0x20 and +0x60. Of the 289 lens resources, 144 omit inverse rotations. All 144 have identity local bind rotations. The live Habanero also omits that table.
6. For row vectors the posed point is (p - bindPosition) × inverseBindRotation × worldRotation + worldPosition. Remove the chassis transform before GPU skinning in model space. Apply the same current entity placement to articulated and rigid BLAS instances. Only vertices influenced by joints moving relative to the chassis require an articulated mesh. The wheel proxy and paint damage grid have independent paths.

## Live Habanero

The file has 56 bones. The running model has 58, including platelight and platelight_2 under bumper_r at indices 26 and 27. The live drawable and the vehicle instance referenced the same skeleton data. The live high-detail lens draw had 206 triangles. All 12 palette entries resolved to the expected names.

| Part | Parent | File indices | Live indices | Palette slots | Channels |
|---|---|---|---|---|---|
| Headlights | chassis | 26,27 | 28,29 | 10,11 | 1,2 |
| Tail lights | boot | 4,5 | 4,5 | 0,1 | 3,4 |
| Front indicators | chassis | 30,31 | 32,33 | 2,3 | 5,6 |
| Rear indicators | chassis | 32,33 | 34,35 | 4,5 | 7,8 |
| Brake lights | chassis | 34,35 | 36,37 | 8,9 | 9,10 |
| Reverse lights | boot | 6,7 | 6,7 | 6,7 | 12,13 |

Channels are model-dependent. FXT has no separate 9/10 pair on LOD 0. Its channels 3 and 4 reached 15 in the live inspector. Channel 11 can feed a centre brake lamp. Some materials also use 0 and 14 for extras. Read all 15 native VS registers from c208 through c222. Multipliers control radiance. Lens geometry, UVs and texture coverage control the shape.

## Hidden vehicle extras

The Cognoscenti (model 100, hash 86FE0B60) has two ribbons crossing the hood and windscreen. In the loose model, 104 triangles in a 2,842-triangle mesh use only `extra_5`. The remaining 2,738 triangles have no weights on that bone. The bone index is 43 on disk and 45 in the captured live skeleton.

On the ordinary traffic vehicle all nine linear coefficients of `extra_5` were zero. Its translation matched the chassis at (-908.22852, 889.34064, 13.30873). Copying the chassis transform onto the extra exposed both ribbons. Preserve that collapsed pose on numbered extras, including when all other parts are rigid. Compare the same camera in views 0, 21 and 22 with a nearby posed vehicle. A valid nonzero transform keeps the accessory visible.

## Native dimmers and material gain

On Complete Edition (PE timestamp `0x63D3E735`), follow `CVehicle + 0x34` to the draw handler, then `+0x04` to `CCustomShaderEffectVehicle`. The 15 floats at `+0x90..+0xC8` are packed with stride 4. The vertex shader sees the same sequence in the X components of c208 through c222. Copy the full block on the game thread. The effect pointer can change as a pool slot is reused.

In the December 14 capture of the pre-fix build, the same stopped car kept channels 9 and 10 at 15 in memory. DXR packets 14654, 14743, 14811 and 14870 contained zeros for both channels despite a valid lens texture and a 3.5 material multiplier. The row changed from 6 to 5 to 4 as traffic moved. Compare by entity and model across packets. In packet 25377 a car behind the camera had channels 1 through 4 at 12 in memory and zero in the packet. These reads are asynchronous. Avoid inferring missing channels from a snapshot with every row empty during publication.

Frame 12565, pixel shader 0x29F, showed three draws of model 0xC703DB5F at one placement. The 122, 160 and 325 triangle draws used c72 values 3.5, 0.8 and 1.5. The vehicle supplies the 15 channels. Each lens instance supplies its own material gain in `Reserved`. Use the observed draw gain only when that parameter is unavailable.

## Remaining limits

The observed Habanero had its tailgate shut and matching matrices for the 12 lens slots. An omitted skeleton explains missing articulation but cannot account for all intermittent loss in that pose. Its rear indicator vertices span 5.42 cm vertically on LOD 0. At 30 m this subtends about 0.0018 radians. The optional rough-ray path can displace a sample by up to 0.0035 radians at coat roughness 0.10. This comparison alone does not establish a miss. View 7 includes only traced samples. A black pixel can also mean SSR coverage, a skipped sample, occlusion, or an inactive channel. A full diagnosis needs the reflected vehicle, its channel values and ray hit information for the same pixel and frame.

# GTA IV Complete Edition interior visibility and shadow priority

Static analysis against the CE image in a full dump (PE timestamp `0x63D3E735`) and FusionFix `270fa52e`. All executable addresses below are **preferred VAs**. For a live image add the module base minus `0x400000`. The two dumps had different bases. Pointers read from a dump are already relocated.

## Reading the graph

| Data | CE layout | Evidence |
| --- | --- | --- |
| Interior pool | Pointer at `0x12FB214`. Pool offsets 0, 4, 8, 12 hold storage, flag array, capacity and stride. Observed stride `0x160`. Exclude flags with bit 7 set. | `0xBA71F0`, `0x9D38A0` |
| Identity | Handle = (slot << 8) + generation byte. Check both parts. A ped stores an instance pointer at +0xB0 and room at +0xB8. | `0xBA720A` and `0x9D38AC` |
| MLO | Signed model index at instance +0x2E. Load model info from `0x1295CD8 + 4 * index`, then the descriptor pointer at info +0x70. | `0xA8EE10` |
| Counts and bases | Descriptor +8 and +0xC hold room and portal counts. +0x18 and +0x1C hold first room and portal indices. | `0xA8EAD0`, `0xB226E0`, `0xB22680`, dump |
| Room | `*0x1045798 + 0x60 * (firstRoom + room)`. +4 is the number of portal references, +0x10 the first reference, +0x40 the room key. | `0xA8EAA0`, `0xA8EB10`, dump |
| Portal reference | Signed 16-bit local portal index at `0x16556D8 + 2 * (firstReference + ordinal)`. This base is inline. | `0xA8EB2E` |
| Portal definition | `*0x104578C + 0x60 * (firstPortal + localIndex)`. Room indices at +0x40 and +0x44. Flags byte at +0x4C. | `0xA8EE10`, `0xA8F7D0` |
| Portal instance | `*(instance + 0x80) + 0x60 * localIndex`. Four world-space XYZ points at 16-byte intervals. Check localIndex against the count at instance +0x84. | `0xA8EB40`, dump |
| Room entities | When byte +0x73 is set, room records start at `*(instance + 0xE4)`, stride `0xA0`. Offset 0 points to entity pointers and +4 holds a 16-bit count. | `0xA8EA70`, `0xA8EAF0` |

The room graph exists even when room entities are unloaded. In the October 12 dump only five of 455 allocated instances had byte +0x73 set. The 455 instances referenced 98 descriptors. Across the instances there were 981 room records and 1,101 portals. All 2,202 room references were in range and the referring room matched a portal endpoint. Every room zero had key `0xE69E4C84`, the lowercase game hash of `limbo`. Preserve its edges. Treat `-1` and `0x3F` as special values before indexing.

## What the camera traverses

- The calls at `0xA87EE8` and `0xD68C4A` pass the view context's +0x30 and +0x38 to `0x9E1840`, which stores the interior pointer and room at `0x12B41A4` and `0x103B110`. A separate pair at context +0x78 and +0x7C changes during traversal. A player's room alone cannot describe this traversal.
- `0xA111B0` dispatches by view mode. One path at `0xA10E50` iterates all rooms. The recursive path at `0xA10470` reads the current room, processes entities and loops over that room's portals. The main view comparison at `0xA104D1` uses the pointer at `0x1601088`.
- At `0xA1082B` portal flag 0x04 skips this path. The oriented quad from `0xA8EB40` goes through a side test at `0xB22B30` and clipping at `0xA0DAD0`. The latter combines four vertex outcodes. A special path can continue after clipping fails. At `0xA10C3A` it passes depth 11. Counting every entry as direct camera visibility would include this fallback.
- `0xA8E640` returns the opposite room. Normal recursion at `0xA10C56` changes and restores the current room. Reaching zero can trigger another interior lookup via `0xA8F750` (flag 0x02) and `0xC259A0`. Do not assume that zero ends traversal.
- Runtime portal +0x50 is a temporary traversal stamp. `0xA8EE60` reads it, `0xA91190` writes it, and `0xA10BFB` clears it on unwind. A second traversal at `0xA10C70` also uses the field. Sampling it after traversal loses visits. Neither this field nor the static flags establish whether a physical door is open.

## Where lights enter the decision

`0xABD0AB` calls `0xA0FE70` unless the light flags intersect 0x280. This check accepts a positive interior handle with a room other than -1 or 0x3F, including zero. Otherwise it consults `0xA0FB40`, which tests bit 3 of the current room's byte +0x52. This stage does not check adjacency to the camera. Earlier entity culling can still prevent a light from being submitted. `0x5B8697` and `0x5B869D` write CLightSource +0x68 and +0x6C. In the dump 20 of 103 render lights had valid handles, all in limbo with no shadow key. They give no evidence of shadow slot waste.

In `source/nightshadows/ShadowAllocationRuntime.inl`, InteriorLightsFirst compares the interior handle and requires a positive light room, suitable range, view volume and game origin. In `NativeShadowContinuity42.hpp`, RoomLight precedes Gain. That ordering can override an in-view caster. LampsBehindWalls is a separate collision probe with different eligibility.

### Reproducible case to investigate

The historical SlotTrace at frame 4215824 shows game light 19acf4d0 in room 3 winning by room_light over 19ace902 in room 1. The earlier entry for the latter reports an in-view ped. At frame 4216374 the trace explicitly records 19ace902 with an in-view ped blocked by 19ace900 with no gain, both in room 1. Splitting priority by room alone would leave the latter case unchanged.

The trace handle 13061 and positions match slot 51, generation 5, model hash 0x305B66AE in the October 12 dump. The trace and dump are separate observations. The handle is not portable across sessions.

```text
1  ---- portal 0 ----  2  ---- portal 2 ----  3  ---- portal 1 ----  0 (limbo)
       Y = 884.02             Z = 17.78              Y = 893.43
```

Portal 2 spans X -963.06 to -960.75 and Y 883.14 to 889.80. A lower-level lamp may reach through it. The historical trace lacks a camera room and clipped portal results, so it cannot establish that the winning lamp was hidden.

## Recording a doorway

Enable `NightShadowsPortalLog = 1` under `[DEBUG]` and restart with `SlotAllocation = 2` and `LampViewPriority = 1`. This also enables the slot log. Check `GTAIV.EFLC.FusionFix.NightShadows.SlotTrace.log` for `S portals install=enabled`. Stand at the doorway, turn away, then look across the vertical opening. Mark each view with Ctrl+Shift+F7 or F12. Allow a few more frames and a second for flushing.

The three CE probes record the main view only. At `0xA104EB` the room passed the depth and instance checks. At `0xA10A4C` AL holds the clip result. At `0xA10E5D` the engine enters the all-room path. No probe changes priority. Read `S portals f=` by game frame, since reports arrive two to three frames later. Unchanged reports repeat every 60 frames. A gap can also mean no relevant activity or missed frames.

- `camera=handle:room` starts a root. `visit=handle:room@depth` records a visit. `from=` and `clip=` use the source handle, room and #ordinal **within that room**, not the MLO portal index. Clip success alone does not establish a visit.
- `lamp=key,handle:room,state` covers observed interior lamps. Origin 0 is game, 1 model light, 2 corona, 3 headlight and 4 tail light. Slot -1 means no selected slot. Compare raw and final gain, caster and the existing + and W lines. Check for a winning lamp with no gain and a losing in-view caster.
- `visited` includes roots and ordinary recursive visits. `fallback` means only special visits at depth 11 or higher. `unseen` means traversal was recorded for that interior without a visit to this room. None proves whether light reaches the camera. Keep `all`, `limbo`, `special` and `unknown` separate.
- Only compare frames with one selection and complete data. Multiple selections retain the last lamp list. A failed read or overflow (128 events or 64 lamps) sets `incomplete=true`. Missing traversal for a lamp's interior yields unknown. Never infer invisibility from missing records.

For DXR, `source/raytracingscene.ixx` retains static instances across frames and updates the candidate set by bounds, distance and LOD. Camera-hidden rooms can still contribute to reflections, indirect lighting and shadow rays. Measure room membership and admitted mesh cost first. Camera visibility alone is insufficient for excluding geometry.

## Building swaps and the independent DXR camera

In CE, `SWAP_NEAREST_BUILDING_MODEL` reaches the lookup at `0xA07950`. The replacement at `0xA0D3B0` updates the model index at entity +0x2E in place. The recorder at `0x948480` maintains 25 triples of 32-bit entity address, active model and original model at `0x11D9110`. Reverting the swap clears the entity address. The recorder skips some placements and has finite capacity. The adapter uses changes to this table to trigger an early static refresh. It still samples the live building pool and retains the periodic refresh. The LOD parent is at +0x4C. A changed family gets a fresh placement key to prevent a pending mesh upload from restoring the previous facade.

Two saves at Roman's apartment showed the same building and parent addresses with model pairs 19515/20935 and 19514/20934. The latter pair appeared in the swap table, with the original pair in its third column. The burnt exterior's opaque mesh crossed the apartment. Disabling that exterior alone exposed the chair and window. The model numbers are observations from this installation.

For independent views 21 and 22, require a fully blended interior, matching camera and player context, a live pool entry and loaded room geometry. From the eye, compare each door in the current room against each exit to limbo. Keep the exterior for every direct exit. For indirect routes, keep overlapping openings unless both complete quads lie outside the same padded camera plane. Enter this hidden state at 65 cm beyond the plane and release it at 25 cm. This allows geometry to return before the opening enters the view. Test a slow turn near the bedroom door as well as a fast turn toward the stairs. In the closed case skip static non-animated buildings with the exterior sentinel at +0x48 before LOD grouping and skyline selection. A valid interior handle still includes limbo geometry such as the apartment walls. This test assumes openings are represented in the portal graph. The exterior can still contribute indirectly through reflections and bounced light in the unculled scene.

To verify a change, compare the room, the stairwell and the street in both saves. Check the RayTracing Interior log on each transition and wait for geometry detail to settle. Room 1 connects through room 2 to limbo. Room 2 has a direct exit, so the city should return there. Reloading a save can change both the pool slot and generation.

#!/usr/bin/env python3
# Writes world_ssr_occlusion.patch: the ambient occlusion leaves alone what SSR found (source/ssrocclusion.ixx).
#
# deferred_lighting PS1-4 (the sun with and without cascades, and the ambient pass at night) multiply the reflection by
# the G-buffer's occlusion (GBuffer2.z: the vertex colour's sky exposure times the screen space AO written into it).
# That is right for the game's parabolic map, which holds only the sky and knows nothing of the corner it is seen
# from; but where SSR found the scene in the reflection, the occluder is already in it, and the occlusion darkened it
# twice: puddles along walls, car paint and shop windows in shaded streets reflected the street darker than it is.
# Here the occlusion fades out by SSR's weight (r10.w): ao + (1 - ao) x weight x c155.x.
# c155 = occlusion strength, scene reflection floor, wall gloss end, inverse fade width. c196 supplies WindowFinish.
#
# Usage: world_ssr_occlusion.py <FusionShaders checkout with the other patches applied>
# Commit that state first; the patch is the diff this script leaves (git diff).
import re
import sys
from pathlib import Path

ROOT = Path(sys.argv[1]) / 'win32_30_nv8' / 'deferred_lighting'
TAG = 'FusionFix world_ssr_occlusion.patch'
SHADERS = [f'deferred_lightingPS{i}.asm' for i in (1, 2, 3, 4)]

DEF = f'    def c192, 1, 0, 0.15, 0.125 // {TAG}: one, zero, vertical limit, window Fresnel and highlight adjustment\n'


def block(ao):
    return f'''\
      // --- {TAG}: the occlusion ({ao}) fades out where SSR found the scene (r10.w), the occluder already in it
      add r11.w, c192.x, -{ao}
      mul r11.w, r11.w, r10.w
      mul r11.w, r11.w, c155.x
      add r11.w, r11.w, {ao}
'''


def patch(path):
    lines = path.read_text().splitlines(keepends=True)
    if any(TAG in l for l in lines):
        return
    blend = [i for i, l in enumerate(lines) if re.match(r'\s*mad r0\.[xyzw], r11\.w, r10\.w, r0\.[xyzw]', l)]
    if len(blend) != 1:
        sys.exit(f'{path.name}: expected one SSR horizon blend, found {len(blend)}')
    target = None
    for i in range(blend[0] + 1, blend[0] + 6):
        m = re.match(r'(\s*)mul (\S+), (r[1-9][0-9]*\.z), (\S+)\s*$', lines[i])  # not r0.z, the horizon fade
        if m:
            target = (i, m)
            break
    if not target:
        sys.exit(f'{path.name}: no multiply by the occlusion after the SSR blend')
    i, m = target
    ao = m.group(3)
    lines[i] = f'{m.group(1)}mul {m.group(2)}, r11.w, {m.group(4)} // {TAG}: was {ao}\n'
    if not re.match(r'\s*mul \S+, \S+, c39\.w\s*$', lines[i + 1]):
        sys.exit(f'{path.name}: missing reflection scale')
    del lines[i + 1]
    lines.insert(i, block(ao))
    j = blend[0] - 5
    source = re.match(r'\s*add r11.xyz, r10, -(r\d+)\s*$', lines[j])
    if not source:
        sys.exit(f'{path.name}: missing SSR blend')
    sky = source.group(1)
    fresnel = 'r0.x' if sky == 'r2' else 'r1.x'
    if not any(line.strip().startswith(f'mad {fresnel}, {fresnel}, c') for line in lines[:j]):
        sys.exit(f'{path.name}: missing environment Fresnel')
    lines[j] = f"""\
      // --- {TAG}: only the sky map goes dark in tunnels
      mul {sky}.xyz, {sky}, c39.w
      // Fade only the unoccluded sky on rough walls. Keep grazing reflections and scene hits.
      add r11.w, {fresnel}, -c192.x
      mad r11.w, r11.w, r26.z, c192.x
      mul {sky}.xyz, {sky}, r11.w
      mov r11.w, c39.w
      max r11.w, r11.w, c155.y
      mad r11.xyz, r10, r11.w, -{sky}
"""
    lines[j + 1] += f'''\
      // Square-root roll-off keeps bright sky and scene reflections distinct before direct sun.
      if_gt r26.y, c192.y
        // Lower the facade Fresnel from 0.25 to 0.15625 head on, keeping unity at grazing.
        mad r11.y, {fresnel}, c192.w, -c192.w
        mad {fresnel}, r11.y, r26.y, {fresnel}
        max r11.x, {sky}.x, {sky}.y
        max r11.x, r11.x, {sky}.z
        mad r11.x, r11.x, c192.w, -c192.w
        max r11.x, r11.x, c192.y
        mad r11.x, r11.x, r26.y, c192.x
        rsq r11.x, r11.x
        mul {sky}.xyz, {sky}, r11.x
      endif
'''
    # r26.x holds the material tag. The other components are free until
    # skin lighting, including across the GGX sun subroutine.
    spec, normal = ('r4', 'r2') if sky != 'r2' else ('r3', 'r1')
    sample = [k for k, line in enumerate(lines[:j]) if line.strip() == f'texld {spec}, v0, s2']
    if len(sample) != 1:
        sys.exit(f'{path.name}: expected one specular G-buffer sample')
    lines[sample[0]] += f'''\
      // WindowFinish in c196. Test raw gloss before the lighting pass decodes it.
      add r26.y, {spec}.x, -c196.y
      mul_sat r26.y, r26.y, c196.z
      add r26.z, {spec}.y, -c196.x
      cmp r26.y, r26.z, r26.y, c192.y
      add r26.z, {spec}.y, -c196.w
      add r26.w, {normal}_abs.z, -c192.z
      max r26.z, r26.z, r26.w
      cmp r26.y, r26.z, c192.y, r26.y
      cmp r26.y, -r26.x, r26.y, c192.y // untagged facade only
      // Feather the wall mask by gloss and slope. A disabled finish has c196.w = 0.
      add r26.z, c155.z, -{spec}.y
      min r26.z, r26.z, -r26.w
      min r26.z, r26.z, c196.w
      mul_sat r26.z, r26.z, c155.w
      cmp r26.z, -r26.x, r26.z, c192.y
'''
    last_def = max(j for j, l in enumerate(lines) if l.strip().startswith('def c'))
    lines.insert(last_def + 1, DEF)
    path.write_text(''.join(lines))


def main():
    for name in SHADERS:
        patch(ROOT / name)


if __name__ == '__main__':
    main()

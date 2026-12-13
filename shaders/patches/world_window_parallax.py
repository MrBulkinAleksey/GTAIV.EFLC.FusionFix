"""Generate world_window_parallax.patch from the pinned FusionShaders checkout.

Usage: python world_window_parallax.py <FusionShaders> > world_window_parallax.patch
The game draws the same pane in deferred and additive passes. Move only diffuse RGB
on both, keeping the alpha test, normal map and environment reflection on the glass.
"""
from difflib import unified_diff
import subprocess
import sys

# Unlit passes lack gWorld and gViewInverse. Recover a camera-relative position
# from clip xyw using the lengths of the WVP columns (rigid or uniform scale).
# The derivative projection below is invariant under rotation and sign reversal.
POSITION = """    // FusionFix window parallax: supply view-space position to unlit glass
    mov r6.xyw, c8
    mul r7.xyw, r6, r6
    mov r6.xyw, c9
    mad r7.xyw, r6, r6, r7
    mov r6.xyw, c10
    mad r7.xyw, r6, r6, r7
    max r7.xy, r7, c31.x
    rsq r6.x, r7.x
    rsq r6.y, r7.y
    max r7.w, r7.w, c31.x
    rsq r6.z, r7.w
    rcp r6.z, r6.z
    mul r6.xy, r6, r6.z
    mul o3.xy, r0, r6
    mov o3.z, r0.w
"""

# Project a short step along the viewing ray into the surface, then express
# the step in UV using the dual basis of the position derivatives. Bounded
# displacement avoids the singularity of an infinite plane at grazing angles.
# c180 = depth (m), UV cap, one, determinant floor. c181 = distance fade,
# UV border fade and alpha disagreement rejection. Do not shift mip gradients.
PARALLAX = """    // FusionFix window parallax: projected ray step in the original UV chart
    dsx r10.xyz, v2
    dsy r11.xyz, v2
    dsx r12.xy, v0
    dsy r13.xy, v0
    if_gt c180.x, c180.w
      crs r14.xyz, r10, r11
      dp3 r14.w, r14, r14
      max r14.w, r14.w, c180.w
      rcp r14.w, r14.w
      crs r15.xyz, v2, r11
      dp3 r16.x, r15, r14
      crs r15.xyz, r10, v2
      dp3 r16.y, r15, r14
      mul r16.xy, r16, r14.w
      mul r15.xy, r12, r16.x
      mad r15.xy, r13, r16.y, r15
      dp3 r16.z, v2, v2
      max r16.z, r16.z, c180.w
      rsq r16.w, r16.z
      mul r16.z, r16.z, r16.w
      mad_sat r16.z, -r16.z, c181.x, c181.y
      mul r16.w, r16.w, c180.x
      mul r15.xy, r15, r16.w
      // Bound the offset without changing its direction, pin UV tile borders.
      max r16.x, r15_abs.x, r15_abs.y
      max r16.x, r16.x, c180.y
      rcp r16.x, r16.x
      mul r16.x, r16.x, c180.y
      frc r17.xy, v0
      add r17.zw, c180.z, -r17.xyxy
      min r17.xy, r17, r17.zwzw
      min r17.x, r17.x, r17.y
      mul_sat r17.x, r17.x, c181.z
      mul r16.x, r16.x, r17.x
      mul r16.x, r16.x, r16.z
      mad r15.xy, r15, r16.x, v0
      texldd r18, r15, s0, r12, r13
      add r18.w, r18.w, -BASE.w
      mul r18.w, r18_abs.w, c181.w
      add_sat r18.w, c180.z, -r18.w
      lrp BASE.xyz, r18.w, r18, BASE
    endif
"""


def edit(src, stage, num):
    if stage == 'VS':
        return (src.replace('    vs_3_0\n', '    vs_3_0\n    def c31, 1e-12, 0, 0, 0\n')
                .replace('    dcl_color o2\n', '    dcl_color o2\n    dcl_texcoord3 o3.xyz\n')
                .replace('    add r0, r0, c11\n', '    add r0, r0, c11\n' + POSITION))
    if num in (1, 2, 9, 10):
        src = src.replace('    dcl_color v1\n', '    dcl_color v1\n    dcl_texcoord3 v2.xyz\n')
    src = src.replace('    dcl_texcoord v0.xy\n',
                      '    def c181, 0.05, 1.5, 20, 6\n    dcl_texcoord v0.xy\n')
    base = 'r1' if num in (3, 4) else 'r0'
    # Leave the first three instructions intact for zz_aerial_perspective.
    anchor = '    nrm r2.xyz, r1\n' if num in (7, 8) else f'    texld {base}, v0, s0\n'
    return src.replace(anchor, anchor + PARALLAX.replace('BASE', base), 1)


for effect in ('gta_glass_emissive', 'gta_glass_emissivenight'):
    for stage, variants in [('VS', (2, 3, 11)), ('PS', (1, 2, 3, 4, 7, 8, 9, 10))]:
        for num in variants:
            path = f'win32_30_nv8/{effect}/{effect}{stage}{num}.asm'
            src = subprocess.check_output(['git', '-C', sys.argv[1], 'show', 'HEAD:' + path], text=True)
            out = edit(src, stage, num)
            print(f'diff --git a/{path} b/{path}')
            sys.stdout.writelines(unified_diff(src.splitlines(True), out.splitlines(True),
                                              'a/' + path, 'b/' + path, n=1))

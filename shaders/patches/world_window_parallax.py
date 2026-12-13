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
# c180 = depth (m), mode, one, determinant floor. c181 = distance fade,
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
      rsq r20.y, r14.w
      mul r14.w, r20.y, r20.y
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
      mul r15.xy, r15, r16.w
      mul r15.xy, r15, c180.x
      frc r17.xy, v0
      add r17.zw, c180.z, -r17.xyxy
      min r18.xy, r17, r17.zwzw
      min r18.x, r18.x, r18.y
      if_gt c180.y, c180.z
        // Room depth is perpendicular to the pane. Convert the view-ray
        // step by 1/abs(N.V), limiting the stretch at grazing angles.
        dp3 r20.x, v2, r14
        mul r20.x, r20_abs.x, r20.y
        mul r20.x, r20.x, r16.w
        max r20.x, r20.x, c182.y
        rcp r20.x, r20.x
        mul r15.xy, r15, r20.x
        // Distance to the first of four sides in units of room depth.
        // A ray reaching t=1 first hits the back wall.
        cmp r20.xy, r15, r17.zwzw, r17
        max r21.xy, r15_abs, c182.z
        rcp r21.x, r21.x
        rcp r21.y, r21.y
        mul r20.xy, r20, r21
        min_sat r20.z, r20.x, r20.y
        mad_sat r21.xy, r15, r20.z, r17
        // Fold the outer strips of this UV tile onto the four sides.
        // All five faces agree at their seams. Keep a small filter inset.
        add r22.xy, r21, -c182.w
        mad r22.z, -r20.z, c183.x, c183.y
        mad r22.xy, r22, r22.z, c182.w
        add r15.xy, v0, -r17
        add r15.xy, r15, r22
        // On the back wall darken edges, on the sides darken corners
        // and the ceiling/floor junction. Fade to a common corner value.
        add r21.zw, c180.z, -r21.xyxy
        min r21.xy, r21, r21.zwzw
        mul_sat r21.xy, r21, c183.z
        mul r22.x, r21.x, r21.y
        max r22.y, r21.x, r21.y
        add r20.w, r20.x, -r20.y
        cmp r22.z, r20.w, c184.x, c184.y
        mad r22.y, r22.y, r22.z, c184.z
        mul r22.x, r22.x, c184.w
        add r22.x, r22.x, c183.w
        add_sat r22.w, c180.z, -r20.z
        mul_sat r22.w, r22.w, c183.z
        lrp r21.z, r22.w, r22.y, r22.x
        mul_sat r18.x, r18.x, c181.z
        mul r21.w, r18.x, r16.z
      else
        // Single plane, bounded without changing the UV direction.
        max r16.x, r15_abs.x, r15_abs.y
        max r16.x, r16.x, c182.x
        rcp r16.x, r16.x
        mul r16.x, r16.x, c182.x
        mul_sat r18.x, r18.x, c181.z
        mul r16.x, r16.x, r18.x
        mul r16.x, r16.x, r16.z
        mad r15.xy, r15, r16.x, v0
        mov r21.zw, c180.z
      endif
      texldd r18, r15, s0, r12, r13
      mul r18.xyz, r18, r21.z
      add r18.w, r18.w, -BASE.w
      mul r18.w, r18_abs.w, c181.w
      add_sat r18.w, c180.z, -r18.w
      mul r18.w, r18.w, r21.w
      // SM3 LRP cannot overwrite its third input. The tile scratch is free here.
      lrp r17.xyz, r18.w, r18, BASE
      mov BASE.xyz, r17
    endif
"""


def edit(src, stage, num):
    if stage == 'VS':
        return (src.replace('    vs_3_0\n', '    vs_3_0\n    def c31, 1e-12, 0, 0, 0\n')
                .replace('    dcl_color o2\n', '    dcl_color o2\n    dcl_texcoord3 o3.xyz\n')
                .replace('    add r0, r0, c11\n', '    add r0, r0, c11\n' + POSITION))
    if num in (1, 2, 9, 10):
        src = src.replace('    dcl_color v1\n', '    dcl_color v1\n    dcl_texcoord3 v2.xyz\n')
    src = src.replace('    dcl_texcoord v0.xy\n', """    def c181, 0.05, 1.5, 20, 6
    def c182, 0.035, 0.16, 0.000001, 0.5
    def c183, 0.24, 0.994, 12, 0.76
    def c184, 0.23, 0.33, 0.46, 0.24
    dcl_texcoord v0.xy
""")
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

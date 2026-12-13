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

# c161..164 contain pairs of 10-bit UV rectangles. A point between the
# opposite corners has (p-lo)*(p-hi) <= 0 on both axes. Empty entries are
# zero and can match only the tile origin, which is stationary anyway.
def select_panes():
    code = []
    for reg in range(161, 165):
        code.append(f"""          frc r25, c{reg}
          add r24, c{reg}, -r25
          mul r24, r24, c151.y
""")
        for box, dest, prev in [('r24', 'r27', 'r26'), ('r25', 'r26', 'r27')]:
            code.append(f"""          add r23, r17.xyxy, -{box}
          mul r28.xy, r23, r23.zwzw
          max r28.z, r28.x, r28.y
          cmp {dest}, -r28.z, {box}, {prev}
""")
    return ''.join(code)


# Project a short step along the viewing ray into the surface, then express
# the step in UV using the dual basis of the position derivatives. Bounded
# displacement avoids the singularity of an infinite plane at grazing angles.
# c180 = depth (m), mode, one, determinant floor. c181 = distance fade,
# UV border fade and alpha disagreement rejection. Mode 2 treats a UV tile
# as a pane. Estimate its shorter dimension from the surface gradients of
# U and V. This works with rotated/mirrored UVs and needs no tangent input.
# Mode 4 keeps the pane mask but can project a whole row onto one rear wall.
# c157..160 = common opening, divider centres, radii, tile-space light xy/gain/join
# c185 = depth fraction, soft UV travel limit, minimum cosine, one
# c186 = border colour footprint, tile inset, blur offset, zero
# c187 = frame probes in UV, contrast floor, contrast ramp
# c188 = luminance and contact shading strength
# c189 = detail strength, emission gradient scale, quarter, maximum luma change
PARALLAX = """    // FusionFix window parallax: projected ray step in the original UV chart
    dsx r10.xyz, v2
    dsy r11.xyz, v2
    dsx r12.xy, v0
    dsy r13.xy, v0
    mov r29.xy, r12
    mov r30.xy, r13
    mov r29.z, c189.x
    mov r29.w, c189.y
    if_gt r29.z, c186.w
      mul r29.xy, r12, c189.y
      mul r30.xy, r13, c189.y
      // Match the unshifted frame and the rear layer in the forward pass.
      if_gt c180.z, r29.w
        texldd r23, v0, s0, r29, r30
        mov BASE.xyz, r23
      endif
    endif
    mov r22.w, c186.w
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
      frc r17.xy, v0
      add r17.zw, c180.z, -r17.xyxy
      min r18.xy, r17, r17.zwzw
      min r18.x, r18.x, r18.y
      if_gt c180.y, c180.z
        // Local pane coordinates for projection, original UVs for all lookups.
        add r31.xy, v0, -r17
        mov r31.zw, c180.z
        mov r28.xy, c180.z
        mov r19, c185
        mov r28.w, c180.y
        if_gt r28.w, c151.x
          mov r26, c186.w
PANE_SELECTION          if_gt r28.w, c151.z
            mov r19.x, c156.x
            mov r19.z, c160.w
            if_gt r19.z, c186.w
              // Keep the glass mask in its original pane even though the
              // projected ray can now pass behind a frame into the next pane.
              add r23.xy, r17, -r26
              add r24.xy, r26.zwzw, -r17
              min r23.xy, r23, r24
              min_sat r19.w, r23.x, r23.y
              mov r26, c157
            endif
          endif
          add r31.xy, r31, r26
          add r31.zw, r26, -r26.xyxy
          max r31.zw, r31, c151.y
          rcp r28.x, r31.z
          rcp r28.y, r31.w
          add r17.xy, r17, -r26
          mul_sat r17.xy, r17, r28
          add r17.zw, c180.z, -r17.xyxy
          min r18.xy, r17, r17.zwzw
          min r18.x, r18.x, r18.y
          // Zero bounds mean a frame or no detection. Never move those pixels.
          mul_sat r28.z, r26.z, c181.z
          mul r18.x, r18.x, r28.z
          min r18.x, r18.x, r19.w
          mul r15.xy, r15, r28
        endif
        // |grad U| = |dPdx*dUdy - dPdy*dUdx| / |dPdx x dPdy|.
        mul r23.xyz, r10, r13.x
        mad r23.xyz, -r11, r12.x, r23
        mul r24.xyz, r10, r13.y
        mad r24.xyz, -r11, r12.y, r24
        dp3 r23.x, r23, r23
        dp3 r23.y, r24, r24
        mul r23.xy, r23, r28
        mul r23.xy, r23, r28
        max r23.x, r23.x, r23.y
        mul r23.x, r23.x, r14.w
        max r23.x, r23.x, c182.z
        rsq r23.x, r23.x
        mul r23.x, r23.x, r19.x
        min r23.x, r23.x, c180.x
        dp3 r20.x, v2, r14
        mul r20.x, r20_abs.x, r20.y
        if_gt r28.w, c151.z
          // The rear plane is parallel to the glass. Its intersection is
          // UV + projected eye-to-glass displacement * depth / plane distance.
          // This ratio is constant across the pane. Let the box clip the ray
          // instead of compressing each pixel differently with view angle.
          max r20.x, r20.x, c182.x
          rcp r20.x, r20.x
          mul r20.x, r20.x, r23.x
          mul r15.xy, r15, r20.x
          // The same affine projection expands a screen pixel on the rear
          // photograph. Match both mip selection and sharpening to it.
          add r20.x, r20.x, c180.z
          mul r20.x, r20.x, c183.y
          mul r29.xy, r29, r20.x
          mul r30.xy, r30, r20.x
          mul r12.xy, r12, r20.x
          mul r13.xy, r13, r20.x
          // Keep the original frame stationary with a narrow edge blend.
          // A broad crossfade superimposes a second copy of the interior.
          mul r18.x, r18.x, c151.w
        else
          // Retain the soft travel limit for the original room modes.
          mul r15.xy, r15, r16.w
          mul r20.x, r20.x, r16.w
          max r20.x, r20.x, c185.z
          mul r15.xy, r15, r23.x
          mul r23.xy, r15, r15
          add r23.x, r23.x, r23.y
          mul r20.x, r20.x, r19.y
          mad r23.x, r20.x, r20.x, r23.x
          rsq r23.x, r23.x
          mul r23.x, r23.x, r19.y
          mul r15.xy, r15, r23.x
        endif
        // Distance to the first of four sides in units of room depth.
        // A ray reaching t=1 first hits the back wall.
        cmp r20.xy, r15, r17.zwzw, r17
        max r21.xy, r15_abs, c182.z
        rcp r21.x, r21.x
        rcp r21.y, r21.y
        mul r20.xy, r20, r21
        min_sat r20.z, r20.x, r20.y
        mad_sat r21.xy, r15, r20.z, r17
        // Keep the rear photograph almost full size. The four returns
        // use low-frequency edge colour, with a wider inset for filtering.
        add r22.xy, r21, -c182.w
        mul r22.xy, r22, c183.y
        add r22.xy, r22, c182.w
        max r23.xy, r21, c186.y
        mov r23.z, c185.w
        add r23.z, r23.z, -c186.y
        min r23.xy, r23, r23.z
        if_gt r28.w, c151.z
          // Sample the nearest clear texel instead of projecting a second
          // moving copy of a painted mullion onto the back wall.
          add r24, r22.x, -c158
          add r25, -r24_abs, c159
          max r25, r25, c186.w
          cmp r26, r24, r25, -r25
          dp4 r24.x, r26, c180.z
          add_sat r22.x, r22.x, r24.x
          // Light falls off from the bright region of the original tile.
          // Evaluate at the wall intersection, before folding the edge UVs.
          mad r24.xy, r21, r31.zwzw, r31
          frc r24.xy, r24
          add r24.xy, r24, -c160
          mul r24.xy, r24, r24
          add r24.x, r24.x, r24.y
          mov r24.y, c180.z
          mad_sat r24.x, -r24.x, c156.z, r24.y
          mul r24.x, r24.x, r24.x
          mad r19.z, r24.x, c160.z, r24.y
          // The old edge sample was constant along the depth axis. Run a
          // blurred strip of the photo into each return, widening towards
          // the viewer. Keep all four corners continuous.
          add_sat r24.x, c180.z, -r20.z
          mul r24.x, r24.x, c156.w
          lrp r25.xy, r24.x, c182.w, r23
          mov r23.xy, r25
        endif
        mad r15.xy, r22, r31.zwzw, r31
        mad r23.xy, r23, r31.zwzw, r31
        // Preserve the vertical hit coordinate to distinguish floor and ceiling.
        mov r19.y, r21.y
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
        if_gt r28.w, c151.z
          // Softer ceiling, brighter floor. Fade the difference at corners
          // and into the back wall. Concentrate the light on the returns.
          add r24.x, r19.y, -c182.w
          mul r24.x, r24.x, r21.x
          mul r24.x, r24.x, r22.w
          mad r24.x, r24.x, c156.y, r21.z
          lrp r24.y, r22.w, r19.z, c180.z
          mul_sat r21.z, r24.x, r24.y
        endif
        // Darken the reveal at the glass, fading back to the original
        // pixels right on the tile boundary.
        mul_sat r18.x, r18.x, c181.z
        add r24.x, c180.z, -r18.x
        mul r24.x, r24.x, c188.w
        add r24.x, c185.w, -r24.x
        mul r21.z, r21.z, r24.x
        mul r21.w, r18.x, r16.z
        if_lt r28.w, c151.x
          // Test both mullions and transoms. A dark line stays dark along
          // its axis and has brighter neighbours on both sides across it.
          min r28.xy, r17, r17.zwzw
          min r28.xy, r28, c187
          add r24.x, v0.x, -r28.x
          mov r24.y, v0.y
          add r25.x, v0.x, r28.x
          mov r25.y, v0.y
          texldd r26, r24, s0, r29, r30
          texldd r27, r25, s0, r29, r30
          dp3 r24.x, r26, c188
          dp3 r24.y, r27, c188
          min r24.z, r24.x, r24.y
          max r28.z, r24.x, r24.y
          mov r25.x, v0.x
          add r25.y, v0.y, -r28.y
          texldd r26, r25, s0, r29, r30
          add r25.y, v0.y, r28.y
          texldd r27, r25, s0, r29, r30
          dp3 r24.x, r26, c188
          dp3 r24.y, r27, c188
          dp3 r24.w, BASE, c188
          min r28.w, r24.x, r24.y
          max r24.x, r24.x, r24.y
          max r24.x, r24.x, r24.w
          max r28.z, r28.z, r24.w
          add r28.w, r28.w, -r28.z
          add r24.z, r24.z, -r24.x
          max r24.z, r24.z, r28.w
          add r24.z, r24.z, -c187.z
          mul_sat r24.z, r24.z, c187.w
          mad r21.w, -r24.z, r21.w, r21.w
        endif
        texldd r18, r15, s0, r29, r30
        if_gt r22.w, c186.w
          // Broad mip footprint and two inset taps for single-mip textures.
          mov r24.xy, c186.xwww
          mov r25.xy, c186.wxxx
          mul r24.xy, r24, r31.zwzw
          mul r25.xy, r25, r31.zwzw
          mad r26.xy, r31.zwzw, c186.z, r23
          mad r27.xy, -r31.zwzw, c186.z, r23
          texldd r10, r26, s0, r24, r25
          texldd r11, r27, s0, r24, r25
          add r26.xyz, r10, r11
          mul r26.xyz, r26, c182.w
          lrp r27.xyz, r22.w, r26, r18
          mov r18.xyz, r27
        endif
      else
        // Single plane, bounded without changing the UV direction.
        mul r15.xy, r15, r16.w
        mul r15.xy, r15, c180.x
        max r16.x, r15_abs.x, r15_abs.y
        max r16.x, r16.x, c182.x
        rcp r16.x, r16.x
        mul r16.x, r16.x, c182.x
        mul_sat r18.x, r18.x, c181.z
        mul r16.x, r16.x, r18.x
        mul r16.x, r16.x, r16.z
        mad r15.xy, r15, r16.x, v0
        mov r21.zw, c180.z
        texldd r18, r15, s0, r29, r30
      endif
    else
      mov r15.xy, v0
      mov r21.zw, c180.z
      mov r18, BASE
    endif
    // One screen pixel on each side in the same UV chart. Keep the
    // broad side-wall filter, emissive multiplier and original coverage.
    add_sat r23.w, c180.z, -r22.w
    mul r23.w, r23.w, r29.z
    if_gt r23.w, c186.w
      add r23.xy, r15, r12
      add r24.xy, r15, -r12
      add r25.xy, r15, r13
      add r26.xy, r15, -r13
      texldd r10, r23, s0, r29, r30
      texldd r11, r24, s0, r29, r30
      texldd r27, r25, s0, r29, r30
      texldd r28, r26, s0, r29, r30
      add r10, r10, r11
      add r27, r27, r28
      add r10, r10, r27
      mad r11, -r10, c189.z, r18
      dp3 r23.x, r11, c188
      mul r23.x, r23.x, r23.w
      // Limit halos near blown highlights, dark frames and cutouts.
      dp3 r23.y, r18, c188
      add r23.z, c180.z, -r23.y
      min r23.y, r23.y, r23.z
      mul r23.y, r23.y, c189.z
      min r23.y, r23.y, c189.w
      max r23.x, r23.x, -r23.y
      min r23.x, r23.x, r23.y
      mul r23.z, r11_abs.w, c181.w
      add_sat r23.z, c180.z, -r23.z
      mad_sat r18.xyz, r23.x, r23.z, r18
    endif
    if_gt c180.x, c180.w
      mul r18.xyz, r18, r21.z
      add r18.w, r18.w, -BASE.w
      mul r18.w, r18_abs.w, c181.w
      add_sat r18.w, c180.z, -r18.w
      mul r18.w, r18.w, r21.w
      // SM3 LRP cannot overwrite its third input. The tile scratch is free here.
      lrp r17.xyz, r18.w, r18, BASE
      mov BASE.xyz, r17
    else
      mov BASE.xyz, r18
    endif
"""


def edit(src, stage, num):
    if stage == 'VS':
        return (src.replace('    vs_3_0\n', '    vs_3_0\n    def c31, 1e-12, 0, 0, 0\n')
                .replace('    dcl_color o2\n', '    dcl_color o2\n    dcl_texcoord3 o3.xyz\n')
                .replace('    add r0, r0, c11\n', '    add r0, r0, c11\n' + POSITION))
    if num in (1, 2, 9, 10):
        src = src.replace('    dcl_color v1\n', '    dcl_color v1\n    dcl_texcoord3 v2.xyz\n')
    src = src.replace('    dcl_texcoord v0.xy\n', """    def c151, 2.5, 0.0009765625, 3.5, 4
    def c156, 0.32, 0.40, 2.0, 0.48
    def c181, 0.05, 1.5, 20, 6
    def c182, 0.035, 0.16, 0.000001, 0.5
    def c183, 0.24, 0.96, 12, 0.70
    def c184, 0.23, 0.33, 0.46, 0.30
    def c185, 0.38, 0.23, 0.35, 1
    def c186, 0.0625, 0.075, 0.024, 0
    def c187, 0.021, 0.036, 0.035, 9
    def c188, 0.299, 0.587, 0.114, 0.35
    dcl_texcoord v0.xy
""")
    base = 'r1' if num in (3, 4) else 'r0'
    # Leave the first three instructions intact for zz_aerial_perspective.
    anchor = '    nrm r2.xyz, r1\n' if num in (7, 8) else f'    texld {base}, v0, s0\n'
    return src.replace(anchor, anchor + PARALLAX.replace('PANE_SELECTION', select_panes()).replace('BASE', base), 1)


for effect in ('gta_glass_emissive', 'gta_glass_emissivenight'):
    for stage, variants in [('VS', (2, 3, 11)), ('PS', (1, 2, 3, 4, 7, 8, 9, 10))]:
        for num in variants:
            path = f'win32_30_nv8/{effect}/{effect}{stage}{num}.asm'
            src = subprocess.check_output(['git', '-C', sys.argv[1], 'show', 'HEAD:' + path], text=True)
            out = edit(src, stage, num)
            print(f'diff --git a/{path} b/{path}')
            sys.stdout.writelines(unified_diff(src.splitlines(True), out.splitlines(True),
                                              'a/' + path, 'b/' + path, n=1))

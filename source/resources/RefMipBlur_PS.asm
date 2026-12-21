// c206.x = 1, z = source mip, w = fourth-root gain for this level.
    ps_3_0
    dcl_texcoord v0.xy
    dcl_2d s0
    mov r0.xy, v0
    mov r0.zw, c206.xxzz
    texldl r0, r0, s0
    mul oC0.xyz, r0, c206.w
    mov oC0.w, c206.x

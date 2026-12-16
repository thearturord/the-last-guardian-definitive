// SPDX-License-Identifier: GPL-2.0-or-later
// GENERATED (C8 native leaves, ViewConstants): RenderDev_UpdateViewConstants 0x01c90e20 (5,625 bytes, 961 instructions) from out/eboot.elf by an
// instruction-level translation (one statement per instruction, every float operation one IEEE single operation in the instruction's operand order,
// lanes and VEX upper-zeroing as the hardware). Included by native_zpass_gen.cpp inside C8VcBody (its register model: y, rax..r15, zf, cf; helpers
// ld / st / ld32 / st32 / ld64 / st64 / G / F / fop / flt; update). Do not edit by hand: regenerate (the translator is described in
// native plan/c8/c8q-view-constants-leaf.md).
    // 0x1c90e20 push   %rbp (frame)
    // 0x1c90e21 mov    %rsp,%rbp (frame)
    // 0x1c90e24 and    $0xffffffffffffffe0,%rsp (frame)
    // 0x1c90e28 sub    $0x140,%rsp (frame)
    // 0x1c90e2f mov    %rdx,%r11
    r11 = rdx;
    // 0x1c90e32 lea    0x190(%rdx),%r9
    r9 = (rdx + 0x190ull);
    // 0x1c90e39 lea    0x40(%rdx),%rax
    rax = (rdx + 0x40ull);
    // 0x1c90e3d vmovss %xmm0,0xdc(%rsp)
    st32((rsp + 0xdcull), y[0][0]);
    // 0x1c90e46 mov    %rdi,%r10
    r10 = rdi;
    // 0x1c90e49 lea    0x1d0(%rdx),%r8
    r8 = (rdx + 0x1d0ull);
    // 0x1c90e50 vmovups 0x86e848(%rip),%ymm14
    { V8 T{}; ld(T, G(0x24ff6a0), 8); y[14] = T; }
    // 0x1c90e58 sub    $0xffffffffffffff80,%r11
    r11 -= 0xffffffffffffff80ull;
    // 0x1c90e5c test   %cl,%cl
    zf = (rcx & rcx & 0xffull) == 0;
    // 0x1c90e5e cmovne %r9,%rax
    if (!zf) rax = r9;
    // 0x1c90e62 cmovne %r8,%r11
    if (!zf) r11 = r8;
    // 0x1c90e66 vmovups (%rax),%ymm0
    { V8 T{}; ld(T, (rax), 8); y[0] = T; }
    // 0x1c90e6a vmovups 0x20(%rax),%ymm1
    { V8 T{}; ld(T, (rax + 0x20ull), 8); y[1] = T; }
    // 0x1c90e6f vmovaps %ymm14,0xe0(%rsp)
    st(y[14], (rsp + 0xe0ull), 8);
    // 0x1c90e78 vmovups %ymm1,0x30(%r10)
    st(y[1], (r10 + 0x30ull), 8);
    // 0x1c90e7e vmovups %ymm0,0x10(%r10)
    st(y[0], (r10 + 0x10ull), 8);
    // 0x1c90e84 vmovups (%rdx),%ymm0
    { V8 T{}; ld(T, (rdx), 8); y[0] = T; }
    // 0x1c90e88 vmovups 0x20(%rdx),%ymm1
    { V8 T{}; ld(T, (rdx + 0x20ull), 8); y[1] = T; }
    // 0x1c90e8d vmovups %ymm1,0x70(%r10)
    st(y[1], (r10 + 0x70ull), 8);
    // 0x1c90e93 vmovups %ymm0,0x50(%r10)
    st(y[0], (r10 + 0x50ull), 8);
    // 0x1c90e99 vmovups (%r11),%ymm0
    { V8 T{}; ld(T, (r11), 8); y[0] = T; }
    // 0x1c90e9e vmovups 0x20(%r11),%ymm1
    { V8 T{}; ld(T, (r11 + 0x20ull), 8); y[1] = T; }
    // 0x1c90ea4 vmovups %ymm1,0xb0(%r10)
    st(y[1], (r10 + 0xb0ull), 8);
    // 0x1c90ead vmovups %ymm0,0x90(%r10)
    st(y[0], (r10 + 0x90ull), 8);
    // 0x1c90eb6 vmovss 0x88(%rdx),%xmm2
    { V8 T{}; T[0] = ld32((rdx + 0x88ull)); y[2] = T; }
    // 0x1c90ebe vmovss 0x9c(%rdx),%xmm6
    { V8 T{}; T[0] = ld32((rdx + 0x9cull)); y[6] = T; }
    // 0x1c90ec6 vmovss 0x8c(%rdx),%xmm7
    { V8 T{}; T[0] = ld32((rdx + 0x8cull)); y[7] = T; }
    // 0x1c90ece vmovss 0x98(%rdx),%xmm3
    { V8 T{}; T[0] = ld32((rdx + 0x98ull)); y[3] = T; }
    // 0x1c90ed6 vmovss 0xa8(%rdx),%xmm4
    { V8 T{}; T[0] = ld32((rdx + 0xa8ull)); y[4] = T; }
    // 0x1c90ede vmovss 0xbc(%rdx),%xmm12
    { V8 T{}; T[0] = ld32((rdx + 0xbcull)); y[12] = T; }
    // 0x1c90ee6 vmovss 0xa0(%rdx),%xmm13
    { V8 T{}; T[0] = ld32((rdx + 0xa0ull)); y[13] = T; }
    // 0x1c90eee vmulss %xmm2,%xmm6,%xmm0
    { const V8 S = y[2]; V8 T = y[6]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[0] = T; }
    // 0x1c90ef2 vmulss %xmm7,%xmm3,%xmm1
    { const V8 S = y[7]; V8 T = y[3]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[1] = T; }
    // 0x1c90ef6 vmovss %xmm2,0xd8(%rsp)
    st32((rsp + 0xd8ull), y[2][0]);
    // 0x1c90eff vmovss %xmm7,0xc4(%rsp)
    st32((rsp + 0xc4ull), y[7][0]);
    // 0x1c90f08 vmovss %xmm3,0xd4(%rsp)
    st32((rsp + 0xd4ull), y[3][0]);
    // 0x1c90f11 vmovss %xmm6,0xc8(%rsp)
    st32((rsp + 0xc8ull), y[6][0]);
    // 0x1c90f1a vmovss %xmm4,0xd0(%rsp)
    st32((rsp + 0xd0ull), y[4][0]);
    // 0x1c90f23 vsubss %xmm1,%xmm0,%xmm10
    { const V8 S = y[1]; V8 T = y[0]; T[0] = fop(T[0], S[0], '-'); for (int i = 4; i < 8; ++i) T[i] = 0; y[10] = T; }
    // 0x1c90f27 vmovss 0xac(%rdx),%xmm0
    { V8 T{}; T[0] = ld32((rdx + 0xacull)); y[0] = T; }
    // 0x1c90f2f vmulss %xmm7,%xmm4,%xmm1
    { const V8 S = y[7]; V8 T = y[4]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[1] = T; }
    // 0x1c90f33 vmovaps %xmm10,0x80(%rsp)
    st(y[10], (rsp + 0x80ull), 4);
    // 0x1c90f3c vmulss %xmm2,%xmm0,%xmm5
    { const V8 S = y[2]; V8 T = y[0]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[5] = T; }
    // 0x1c90f40 vmulss %xmm2,%xmm12,%xmm2
    { const V8 S = y[2]; V8 T = y[12]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[2] = T; }
    // 0x1c90f44 vmovss %xmm0,0xb0(%rsp)
    st32((rsp + 0xb0ull), y[0][0]);
    // 0x1c90f4d vsubss %xmm1,%xmm5,%xmm11
    { const V8 S = y[1]; V8 T = y[5]; T[0] = fop(T[0], S[0], '-'); for (int i = 4; i < 8; ++i) T[i] = 0; y[11] = T; }
    // 0x1c90f51 vmovss 0xb8(%rdx),%xmm5
    { V8 T{}; T[0] = ld32((rdx + 0xb8ull)); y[5] = T; }
    // 0x1c90f59 vmovaps %xmm11,0x60(%rsp)
    st(y[11], (rsp + 0x60ull), 4);
    // 0x1c90f5f vmulss %xmm7,%xmm5,%xmm1
    { const V8 S = y[7]; V8 T = y[5]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[1] = T; }
    // 0x1c90f63 vmulss %xmm3,%xmm0,%xmm7
    { const V8 S = y[3]; V8 T = y[0]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[7] = T; }
    // 0x1c90f67 vmulss %xmm3,%xmm12,%xmm3
    { const V8 S = y[3]; V8 T = y[12]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[3] = T; }
    // 0x1c90f6b vmovss %xmm5,0xcc(%rsp)
    st32((rsp + 0xccull), y[5][0]);
    // 0x1c90f74 vsubss %xmm1,%xmm2,%xmm1
    { const V8 S = y[1]; V8 T = y[2]; T[0] = fop(T[0], S[0], '-'); for (int i = 4; i < 8; ++i) T[i] = 0; y[1] = T; }
    // 0x1c90f78 vmulss %xmm6,%xmm4,%xmm2
    { const V8 S = y[6]; V8 T = y[4]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[2] = T; }
    // 0x1c90f7c vsubss %xmm2,%xmm7,%xmm8
    { const V8 S = y[2]; V8 T = y[7]; T[0] = fop(T[0], S[0], '-'); for (int i = 4; i < 8; ++i) T[i] = 0; y[8] = T; }
    // 0x1c90f80 vmulss %xmm6,%xmm5,%xmm2
    { const V8 S = y[6]; V8 T = y[5]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[2] = T; }
    // 0x1c90f84 vmovss 0xb4(%rdx),%xmm6
    { V8 T{}; T[0] = ld32((rdx + 0xb4ull)); y[6] = T; }
    // 0x1c90f8c vmovss 0x94(%rdx),%xmm7
    { V8 T{}; T[0] = ld32((rdx + 0x94ull)); y[7] = T; }
    // 0x1c90f94 vsubss %xmm2,%xmm3,%xmm15
    { const V8 S = y[2]; V8 T = y[3]; T[0] = fop(T[0], S[0], '-'); for (int i = 4; i < 8; ++i) T[i] = 0; y[15] = T; }
    // 0x1c90f98 vmulss %xmm0,%xmm5,%xmm3
    { const V8 S = y[0]; V8 T = y[5]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[3] = T; }
    // 0x1c90f9c vmulss %xmm4,%xmm12,%xmm2
    { const V8 S = y[4]; V8 T = y[12]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[2] = T; }
    // 0x1c90fa0 vmovss 0x84(%rdx),%xmm5
    { V8 T{}; T[0] = ld32((rdx + 0x84ull)); y[5] = T; }
    // 0x1c90fa8 vsubss %xmm3,%xmm2,%xmm9
    { const V8 S = y[3]; V8 T = y[2]; T[0] = fop(T[0], S[0], '-'); for (int i = 4; i < 8; ++i) T[i] = 0; y[9] = T; }
    // 0x1c90fac vinsertps $0x10,%xmm5,%xmm6,%xmm2
    { const u32 x = y[5][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[6][i]; T[1] = x;  y[2] = T; }
    // 0x1c90fb2 vinsertps $0x10,%xmm9,%xmm8,%xmm3
    { const u32 x = y[9][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[8][i]; T[1] = x;  y[3] = T; }
    // 0x1c90fb8 vinsertps $0x10,%xmm11,%xmm9,%xmm0
    { const u32 x = y[11][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[9][i]; T[1] = x;  y[0] = T; }
    // 0x1c90fbe vinsertps $0x20,%xmm5,%xmm2,%xmm2
    { const u32 x = y[5][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[2][i]; T[2] = x;  y[2] = T; }
    // 0x1c90fc4 vinsertps $0x20,%xmm15,%xmm3,%xmm3
    { const u32 x = y[15][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[3][i]; T[2] = x;  y[3] = T; }
    // 0x1c90fca vinsertps $0x20,%xmm10,%xmm0,%xmm0
    { const u32 x = y[10][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[0][i]; T[2] = x;  y[0] = T; }
    // 0x1c90fd0 vinsertps $0x30,%xmm5,%xmm2,%xmm2
    { const u32 x = y[5][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[2][i]; T[3] = x;  y[2] = T; }
    // 0x1c90fd6 vinsertps $0x30,%xmm8,%xmm3,%xmm3
    { const u32 x = y[8][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[3][i]; T[3] = x;  y[3] = T; }
    // 0x1c90fdc vinsertps $0x30,%xmm10,%xmm0,%xmm0
    { const u32 x = y[10][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[0][i]; T[3] = x;  y[0] = T; }
    // 0x1c90fe2 vmovss 0xb0(%rdx),%xmm10
    { V8 T{}; T[0] = ld32((rdx + 0xb0ull)); y[10] = T; }
    // 0x1c90fea vmulps %xmm3,%xmm2,%xmm2
    { const V8 S = y[3]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = fop(y[2][i], S[i], '*'); y[2] = T; }
    // 0x1c90fee vinsertps $0x10,%xmm1,%xmm15,%xmm3
    { const u32 x = y[1][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[15][i]; T[1] = x;  y[3] = T; }
    // 0x1c90ff4 vinsertps $0x20,%xmm1,%xmm3,%xmm1
    { const u32 x = y[1][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[3][i]; T[2] = x;  y[1] = T; }
    // 0x1c90ffa vinsertps $0x10,%xmm6,%xmm7,%xmm3
    { const u32 x = y[6][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[7][i]; T[1] = x;  y[3] = T; }
    // 0x1c91000 vinsertps $0x20,%xmm6,%xmm3,%xmm4
    { const u32 x = y[6][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[3][i]; T[2] = x;  y[4] = T; }
    // 0x1c91006 vmovss 0xa4(%rdx),%xmm3
    { V8 T{}; T[0] = ld32((rdx + 0xa4ull)); y[3] = T; }
    // 0x1c9100e vinsertps $0x30,%xmm11,%xmm1,%xmm1
    { const u32 x = y[11][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[1][i]; T[3] = x;  y[1] = T; }
    // 0x1c91014 vmovss 0x90(%rdx),%xmm11
    { V8 T{}; T[0] = ld32((rdx + 0x90ull)); y[11] = T; }
    // 0x1c9101c vmovaps %xmm1,0x30(%rsp)
    st(y[1], (rsp + 0x30ull), 4);
    // 0x1c91022 vinsertps $0x30,%xmm3,%xmm4,%xmm4
    { const u32 x = y[3][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[4][i]; T[3] = x;  y[4] = T; }
    // 0x1c91028 vmulps %xmm0,%xmm4,%xmm0
    { const V8 S = y[0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = fop(y[4][i], S[i], '*'); y[0] = T; }
    // 0x1c9102c vinsertps $0x10,%xmm3,%xmm3,%xmm4
    { const u32 x = y[3][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[3][i]; T[1] = x;  y[4] = T; }
    // 0x1c91032 vinsertps $0x20,%xmm7,%xmm4,%xmm4
    { const u32 x = y[7][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[4][i]; T[2] = x;  y[4] = T; }
    // 0x1c91038 vinsertps $0x30,%xmm7,%xmm4,%xmm4
    { const u32 x = y[7][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[4][i]; T[3] = x;  y[4] = T; }
    // 0x1c9103e vmulps %xmm1,%xmm4,%xmm1
    { const V8 S = y[1]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = fop(y[4][i], S[i], '*'); y[1] = T; }
    // 0x1c91042 vsubps %xmm1,%xmm0,%xmm0
    { const V8 S = y[1]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = fop(y[0][i], S[i], '-'); y[0] = T; }
    // 0x1c91046 vaddps %xmm2,%xmm0,%xmm0
    { const V8 S = y[2]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = fop(y[0][i], S[i], '+'); y[0] = T; }
    // 0x1c9104a vinsertps $0x10,%xmm10,%xmm13,%xmm2
    { const u32 x = y[10][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[13][i]; T[1] = x;  y[2] = T; }
    // 0x1c91050 vpermilpd $0x1,%xmm0,%xmm1
    { V8 T{}; for (int q = 0; q < 2; ++q) { const int k = (q & 2) + (1 >> q & 1); T[2 * q] = y[0][2 * k]; T[2 * q + 1] = y[0][2 * k + 1]; } y[1] = T; }
    // 0x1c91056 vmovaps %ymm0,0x40(%rsp)
    st(y[0], (rsp + 0x40ull), 8);
    // 0x1c9105c vmulps %xmm2,%xmm1,%xmm2
    { const V8 S = y[2]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = fop(y[1][i], S[i], '*'); y[2] = T; }
    // 0x1c91060 vmovss 0x80(%rdx),%xmm1
    { V8 T{}; T[0] = ld32((rdx + 0x80ull)); y[1] = T; }
    // 0x1c91068 vinsertps $0x10,%xmm11,%xmm1,%xmm4
    { const u32 x = y[11][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[1][i]; T[1] = x;  y[4] = T; }
    // 0x1c9106e vmulps %xmm4,%xmm0,%xmm4
    { const V8 S = y[4]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = fop(y[0][i], S[i], '*'); y[4] = T; }
    // 0x1c91072 vaddps %xmm4,%xmm2,%xmm4
    { const V8 S = y[4]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = fop(y[2][i], S[i], '+'); y[4] = T; }
    // 0x1c91076 vmovshdup %xmm4,%xmm0
    { V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[4][i | 1]; y[0] = T; }
    // 0x1c9107a vsubss %xmm0,%xmm4,%xmm2
    { const V8 S = y[0]; V8 T = y[4]; T[0] = fop(T[0], S[0], '-'); for (int i = 4; i < 8; ++i) T[i] = 0; y[2] = T; }
    // 0x1c9107e vsubss %xmm4,%xmm0,%xmm0
    { const V8 S = y[4]; V8 T = y[0]; T[0] = fop(T[0], S[0], '-'); for (int i = 4; i < 8; ++i) T[i] = 0; y[0] = T; }
    // 0x1c91082 vxorps %xmm4,%xmm4,%xmm4
    { const V8 S = y[4]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[4][i] ^ S[i]; y[4] = T; }
    // 0x1c91086 vcmpltss %xmm2,%xmm4,%xmm4
    { V8 T = y[4]; T[0] = flt(y[4][0], y[2][0]) ? 0xffffffffu : 0u; for (int i = 4; i < 8; ++i) T[i] = 0; y[4] = T; }
    // 0x1c9108b vblendvps %xmm4,%xmm2,%xmm0,%xmm0
    { V8 T{}; for (int i = 0; i < 4; ++i) T[i] = (y[4][i] >> 31) ? y[2][i] : y[0][i]; y[0] = T; }
    // 0x1c91091 vucomiss 0x860507(%rip),%xmm0
    { const float A = F(y[0][0]), B = F(ld32(G(0x24f15a0))); const bool un = A != A || B != B; zf = un || A == B; cf = un || A < B; }
    // 0x1c91099 vmovups 0x86e61f(%rip),%ymm0
    { V8 T{}; ld(T, G(0x24ff6c0), 8); y[0] = T; }
    // 0x1c910a1 vmovaps %ymm0,0x100(%rsp)
    st(y[0], (rsp + 0x100ull), 8);
    // 0x1c910aa jbe    0x1c913c3
    if (cf || zf) goto L_1c913c3;
    // 0x1c910b0 vmulss %xmm1,%xmm7,%xmm0
    { const V8 S = y[1]; V8 T = y[7]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[0] = T; }
    // 0x1c910b4 vmulss %xmm11,%xmm5,%xmm4
    { const V8 S = y[11]; V8 T = y[5]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[4] = T; }
    // 0x1c910b9 vsubss %xmm4,%xmm0,%xmm0
    { const V8 S = y[4]; V8 T = y[0]; T[0] = fop(T[0], S[0], '-'); for (int i = 4; i < 8; ++i) T[i] = 0; y[0] = T; }
    // 0x1c910bd vmulss %xmm5,%xmm13,%xmm4
    { const V8 S = y[5]; V8 T = y[13]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[4] = T; }
    // 0x1c910c1 vmovss %xmm0,0x2c(%rsp)
    st32((rsp + 0x2cull), y[0][0]);
    // 0x1c910c7 vmulss %xmm1,%xmm3,%xmm0
    { const V8 S = y[1]; V8 T = y[3]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[0] = T; }
    // 0x1c910cb vsubss %xmm4,%xmm0,%xmm0
    { const V8 S = y[4]; V8 T = y[0]; T[0] = fop(T[0], S[0], '-'); for (int i = 4; i < 8; ++i) T[i] = 0; y[0] = T; }
    // 0x1c910cf vmulss %xmm1,%xmm6,%xmm4
    { const V8 S = y[1]; V8 T = y[6]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[4] = T; }
    // 0x1c910d3 vmovss %xmm0,0x28(%rsp)
    st32((rsp + 0x28ull), y[0][0]);
    // 0x1c910d9 vmulss %xmm5,%xmm10,%xmm0
    { const V8 S = y[5]; V8 T = y[10]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[0] = T; }
    // 0x1c910dd vsubss %xmm0,%xmm4,%xmm0
    { const V8 S = y[0]; V8 T = y[4]; T[0] = fop(T[0], S[0], '-'); for (int i = 4; i < 8; ++i) T[i] = 0; y[0] = T; }
    // 0x1c910e1 vmulss %xmm7,%xmm13,%xmm4
    { const V8 S = y[7]; V8 T = y[13]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[4] = T; }
    // 0x1c910e5 vmovss %xmm0,0x24(%rsp)
    st32((rsp + 0x24ull), y[0][0]);
    // 0x1c910eb vmulss %xmm3,%xmm11,%xmm0
    { const V8 S = y[3]; V8 T = y[11]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[0] = T; }
    // 0x1c910ef vmulss %xmm3,%xmm10,%xmm3
    { const V8 S = y[3]; V8 T = y[10]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[3] = T; }
    // 0x1c910f3 vsubss %xmm4,%xmm0,%xmm5
    { const V8 S = y[4]; V8 T = y[0]; T[0] = fop(T[0], S[0], '-'); for (int i = 4; i < 8; ++i) T[i] = 0; y[5] = T; }
    // 0x1c910f7 vmulss %xmm7,%xmm10,%xmm0
    { const V8 S = y[7]; V8 T = y[10]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[0] = T; }
    // 0x1c910fb vmulss %xmm6,%xmm11,%xmm4
    { const V8 S = y[6]; V8 T = y[11]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[4] = T; }
    // 0x1c910ff vsubss %xmm0,%xmm4,%xmm4
    { const V8 S = y[0]; V8 T = y[4]; T[0] = fop(T[0], S[0], '-'); for (int i = 4; i < 8; ++i) T[i] = 0; y[4] = T; }
    // 0x1c91103 vmulss %xmm6,%xmm13,%xmm0
    { const V8 S = y[6]; V8 T = y[13]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[0] = T; }
    // 0x1c91107 vsubss %xmm3,%xmm0,%xmm6
    { const V8 S = y[3]; V8 T = y[0]; T[0] = fop(T[0], S[0], '-'); for (int i = 4; i < 8; ++i) T[i] = 0; y[6] = T; }
    // 0x1c9110b vmovss 0x860491(%rip),%xmm0
    { V8 T{}; T[0] = ld32(G(0x24f15a4)); y[0] = T; }
    // 0x1c91113 vmovaps 0x80(%rsp),%xmm3
    { V8 T{}; ld(T, (rsp + 0x80ull), 4); y[3] = T; }
    // 0x1c9111c vdivss %xmm2,%xmm0,%xmm14
    { const V8 S = y[2]; V8 T = y[0]; T[0] = fop(T[0], S[0], '/'); for (int i = 4; i < 8; ++i) T[i] = 0; y[14] = T; }
    // 0x1c91120 vinsertps $0x10,%xmm1,%xmm11,%xmm0
    { const u32 x = y[1][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[11][i]; T[1] = x;  y[0] = T; }
    // 0x1c91126 vinsertps $0x10,0x60(%rsp),%xmm8,%xmm2
    { const u32 x = ld32((rsp + 0x60ull)); V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[8][i]; T[1] = x;  y[2] = T; }
    // 0x1c9112e vinsertps $0x20,%xmm1,%xmm0,%xmm0
    { const u32 x = y[1][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[0][i]; T[2] = x;  y[0] = T; }
    // 0x1c91134 vinsertps $0x30,%xmm1,%xmm0,%xmm0
    { const u32 x = y[1][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[0][i]; T[3] = x;  y[0] = T; }
    // 0x1c9113a vinsertps $0x10,%xmm9,%xmm9,%xmm1
    { const u32 x = y[9][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[9][i]; T[1] = x;  y[1] = T; }
    // 0x1c91140 vmovss 0xb0(%rsp),%xmm9
    { V8 T{}; T[0] = ld32((rsp + 0xb0ull)); y[9] = T; }
    // 0x1c91149 vinsertps $0x20,%xmm15,%xmm1,%xmm1
    { const u32 x = y[15][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[1][i]; T[2] = x;  y[1] = T; }
    // 0x1c9114f vmovaps %xmm5,%xmm15
    { V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[5][i]; y[15] = T; }
    // 0x1c91153 vmovss 0x28(%rsp),%xmm5
    { V8 T{}; T[0] = ld32((rsp + 0x28ull)); y[5] = T; }
    // 0x1c91159 vinsertps $0x30,%xmm8,%xmm1,%xmm1
    { const u32 x = y[8][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[1][i]; T[3] = x;  y[1] = T; }
    // 0x1c9115f vmovaps %xmm4,%xmm8
    { V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[4][i]; y[8] = T; }
    // 0x1c91163 vmovaps %xmm15,%xmm4
    { V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[15][i]; y[4] = T; }
    // 0x1c91167 vmulps %xmm1,%xmm0,%xmm0
    { const V8 S = y[1]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = fop(y[0][i], S[i], '*'); y[0] = T; }
    // 0x1c9116b vinsertps $0x10,%xmm13,%xmm13,%xmm1
    { const u32 x = y[13][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[13][i]; T[1] = x;  y[1] = T; }
    // 0x1c91171 vinsertps $0x20,%xmm11,%xmm1,%xmm1
    { const u32 x = y[11][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[1][i]; T[2] = x;  y[1] = T; }
    // 0x1c91177 vinsertps $0x20,%xmm3,%xmm2,%xmm2
    { const u32 x = y[3][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[2][i]; T[2] = x;  y[2] = T; }
    // 0x1c9117d vinsertps $0x30,%xmm11,%xmm1,%xmm1
    { const u32 x = y[11][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[1][i]; T[3] = x;  y[1] = T; }
    // 0x1c91183 vmulps 0x30(%rsp),%xmm1,%xmm1
    { V8 S{}; ld(S, (rsp + 0x30ull), 4); V8 T{}; for (int i = 0; i < 4; ++i) T[i] = fop(y[1][i], S[i], '*'); y[1] = T; }
    // 0x1c91189 vinsertps $0x30,%xmm3,%xmm2,%xmm2
    { const u32 x = y[3][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[2][i]; T[3] = x;  y[2] = T; }
    // 0x1c9118f vmovss 0x24(%rsp),%xmm11
    { V8 T{}; T[0] = ld32((rsp + 0x24ull)); y[11] = T; }
    // 0x1c91195 vsubps %xmm1,%xmm0,%xmm0
    { const V8 S = y[1]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = fop(y[0][i], S[i], '-'); y[0] = T; }
    // 0x1c91199 vinsertps $0x10,%xmm10,%xmm10,%xmm1
    { const u32 x = y[10][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[10][i]; T[1] = x;  y[1] = T; }
    // 0x1c9119f vinsertps $0x20,%xmm10,%xmm1,%xmm1
    { const u32 x = y[10][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[1][i]; T[2] = x;  y[1] = T; }
    // 0x1c911a5 vmovss 0xc8(%rsp),%xmm10
    { V8 T{}; T[0] = ld32((rsp + 0xc8ull)); y[10] = T; }
    // 0x1c911ae vinsertps $0x30,%xmm13,%xmm1,%xmm1
    { const u32 x = y[13][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[1][i]; T[3] = x;  y[1] = T; }
    // 0x1c911b4 vxorps 0x892f54(%rip),%xmm14,%xmm13
    { V8 S{}; ld(S, G(0x2524110), 4); V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[14][i] ^ S[i]; y[13] = T; }
    // 0x1c911bc vmulps %xmm2,%xmm1,%xmm1
    { const V8 S = y[2]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = fop(y[1][i], S[i], '*'); y[1] = T; }
    // 0x1c911c0 vaddps %xmm1,%xmm0,%xmm0
    { const V8 S = y[1]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = fop(y[0][i], S[i], '+'); y[0] = T; }
    // 0x1c911c4 vinsertps $0x10,%xmm13,%xmm14,%xmm1
    { const u32 x = y[13][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[14][i]; T[1] = x;  y[1] = T; }
    // 0x1c911ca vblendps $0xf,%ymm1,%ymm14,%ymm1
    { const V8 S = y[1]; V8 T{}; for (int i = 0; i < 8; ++i) T[i] = (15 >> i & 1) ? S[i] : y[14][i]; y[1] = T; }
    // 0x1c911d0 vinsertps $0x20,%xmm14,%xmm1,%xmm2
    { const u32 x = y[14][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[1][i]; T[2] = x;  y[2] = T; }
    // 0x1c911d6 vblendps $0xf,%ymm2,%ymm1,%ymm1
    { const V8 S = y[2]; V8 T{}; for (int i = 0; i < 8; ++i) T[i] = (15 >> i & 1) ? S[i] : y[1][i]; y[1] = T; }
    // 0x1c911dc vinsertps $0x30,%xmm13,%xmm1,%xmm2
    { const u32 x = y[13][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[1][i]; T[3] = x;  y[2] = T; }
    // 0x1c911e2 vblendps $0xf,%ymm2,%ymm1,%ymm1
    { const V8 S = y[2]; V8 T{}; for (int i = 0; i < 8; ++i) T[i] = (15 >> i & 1) ? S[i] : y[1][i]; y[1] = T; }
    // 0x1c911e8 vextractf128 $0x1,%ymm1,%xmm2
    { V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[1][4 + i]; y[2] = T; }
    // 0x1c911ee vblendps $0x1,%xmm13,%xmm2,%xmm2
    { const V8 S = y[13]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = (1 >> i & 1) ? S[i] : y[2][i]; y[2] = T; }
    // 0x1c911f4 vinsertf128 $0x1,%xmm2,%ymm1,%ymm1
    { V8 T = y[1]; for (int i = 0; i < 4; ++i) T[4 + i] = y[2][i]; y[1] = T; }
    // 0x1c911fa vinsertps $0x10,%xmm14,%xmm2,%xmm2
    { const u32 x = y[14][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[2][i]; T[1] = x;  y[2] = T; }
    // 0x1c91200 vinsertf128 $0x1,%xmm2,%ymm1,%ymm1
    { V8 T = y[1]; for (int i = 0; i < 4; ++i) T[4 + i] = y[2][i]; y[1] = T; }
    // 0x1c91206 vinsertps $0x20,%xmm13,%xmm2,%xmm2
    { const u32 x = y[13][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[2][i]; T[2] = x;  y[2] = T; }
    // 0x1c9120c vinsertf128 $0x1,%xmm2,%ymm1,%ymm1
    { V8 T = y[1]; for (int i = 0; i < 4; ++i) T[4 + i] = y[2][i]; y[1] = T; }
    // 0x1c91212 vinsertps $0x30,%xmm14,%xmm2,%xmm2
    { const u32 x = y[14][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[2][i]; T[3] = x;  y[2] = T; }
    // 0x1c91218 vinsertf128 $0x1,%xmm2,%ymm1,%ymm1
    { V8 T = y[1]; for (int i = 0; i < 4; ++i) T[4 + i] = y[2][i]; y[1] = T; }
    // 0x1c9121e vmovaps 0x40(%rsp),%ymm2
    { V8 T{}; ld(T, (rsp + 0x40ull), 8); y[2] = T; }
    // 0x1c91224 vinsertf128 $0x1,%xmm0,%ymm2,%ymm0
    { V8 T = y[2]; for (int i = 0; i < 4; ++i) T[4 + i] = y[0][i]; y[0] = T; }
    // 0x1c9122a vmulss %xmm12,%xmm5,%xmm2
    { const V8 S = y[12]; V8 T = y[5]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[2] = T; }
    // 0x1c9122f vmulps %ymm0,%ymm1,%ymm0
    { const V8 S = y[0]; V8 T{}; for (int i = 0; i < 8; ++i) T[i] = fop(y[1][i], S[i], '*'); y[0] = T; }
    // 0x1c91233 vmulss %xmm12,%xmm15,%xmm1
    { const V8 S = y[12]; V8 T = y[15]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[1] = T; }
    // 0x1c91238 vmovaps %ymm0,0x80(%rsp)
    st(y[0], (rsp + 0x80ull), 8);
    // 0x1c91241 vmulss %xmm10,%xmm6,%xmm0
    { const V8 S = y[10]; V8 T = y[6]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[0] = T; }
    // 0x1c91246 vaddss %xmm1,%xmm0,%xmm0
    { const V8 S = y[1]; V8 T = y[0]; T[0] = fop(T[0], S[0], '+'); for (int i = 4; i < 8; ++i) T[i] = 0; y[0] = T; }
    // 0x1c9124a vmulss %xmm9,%xmm8,%xmm1
    { const V8 S = y[9]; V8 T = y[8]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[1] = T; }
    // 0x1c9124f vsubss %xmm1,%xmm0,%xmm0
    { const V8 S = y[1]; V8 T = y[0]; T[0] = fop(T[0], S[0], '-'); for (int i = 4; i < 8; ++i) T[i] = 0; y[0] = T; }
    // 0x1c91253 vmovaps %xmm0,0x60(%rsp)
    st(y[0], (rsp + 0x60ull), 4);
    // 0x1c91259 vmovss 0xc4(%rsp),%xmm0
    { V8 T{}; T[0] = ld32((rsp + 0xc4ull)); y[0] = T; }
    // 0x1c91262 vmulss %xmm0,%xmm6,%xmm1
    { const V8 S = y[0]; V8 T = y[6]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[1] = T; }
    // 0x1c91266 vmulss %xmm0,%xmm8,%xmm3
    { const V8 S = y[0]; V8 T = y[8]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[3] = T; }
    // 0x1c9126a vaddss %xmm2,%xmm1,%xmm1
    { const V8 S = y[2]; V8 T = y[1]; T[0] = fop(T[0], S[0], '+'); for (int i = 4; i < 8; ++i) T[i] = 0; y[1] = T; }
    // 0x1c9126e vmulss %xmm9,%xmm11,%xmm2
    { const V8 S = y[9]; V8 T = y[11]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[2] = T; }
    // 0x1c91273 vsubss %xmm2,%xmm1,%xmm1
    { const V8 S = y[2]; V8 T = y[1]; T[0] = fop(T[0], S[0], '-'); for (int i = 4; i < 8; ++i) T[i] = 0; y[1] = T; }
    // 0x1c91277 vmovaps %xmm1,0x30(%rsp)
    st(y[1], (rsp + 0x30ull), 4);
    // 0x1c9127d vmovss 0x2c(%rsp),%xmm1
    { V8 T{}; T[0] = ld32((rsp + 0x2cull)); y[1] = T; }
    // 0x1c91283 vmulss %xmm12,%xmm1,%xmm2
    { const V8 S = y[12]; V8 T = y[1]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[2] = T; }
    // 0x1c91288 vmovaps %xmm1,%xmm15
    { V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[1][i]; y[15] = T; }
    // 0x1c9128c vaddss %xmm2,%xmm3,%xmm2
    { const V8 S = y[2]; V8 T = y[3]; T[0] = fop(T[0], S[0], '+'); for (int i = 4; i < 8; ++i) T[i] = 0; y[2] = T; }
    // 0x1c91290 vmulss %xmm10,%xmm11,%xmm3
    { const V8 S = y[10]; V8 T = y[11]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[3] = T; }
    // 0x1c91295 vsubss %xmm3,%xmm2,%xmm2
    { const V8 S = y[3]; V8 T = y[2]; T[0] = fop(T[0], S[0], '-'); for (int i = 4; i < 8; ++i) T[i] = 0; y[2] = T; }
    // 0x1c91299 vmulss %xmm9,%xmm1,%xmm3
    { const V8 S = y[9]; V8 T = y[1]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[3] = T; }
    // 0x1c9129e vmovss 0xd4(%rsp),%xmm1
    { V8 T{}; T[0] = ld32((rsp + 0xd4ull)); y[1] = T; }
    // 0x1c912a7 vmovaps %xmm4,%xmm9
    { V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[4][i]; y[9] = T; }
    // 0x1c912ab vmovaps %xmm2,0x40(%rsp)
    st(y[2], (rsp + 0x40ull), 4);
    // 0x1c912b1 vmulss %xmm0,%xmm4,%xmm2
    { const V8 S = y[0]; V8 T = y[4]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[2] = T; }
    // 0x1c912b5 vmovss 0xcc(%rsp),%xmm0
    { V8 T{}; T[0] = ld32((rsp + 0xccull)); y[0] = T; }
    // 0x1c912be vaddss %xmm3,%xmm2,%xmm2
    { const V8 S = y[3]; V8 T = y[2]; T[0] = fop(T[0], S[0], '+'); for (int i = 4; i < 8; ++i) T[i] = 0; y[2] = T; }
    // 0x1c912c2 vmulss %xmm10,%xmm5,%xmm3
    { const V8 S = y[10]; V8 T = y[5]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[3] = T; }
    // 0x1c912c7 vsubss %xmm3,%xmm2,%xmm12
    { const V8 S = y[3]; V8 T = y[2]; T[0] = fop(T[0], S[0], '-'); for (int i = 4; i < 8; ++i) T[i] = 0; y[12] = T; }
    // 0x1c912cb vmovss 0xd0(%rsp),%xmm2
    { V8 T{}; T[0] = ld32((rsp + 0xd0ull)); y[2] = T; }
    // 0x1c912d4 vmulss %xmm0,%xmm4,%xmm7
    { const V8 S = y[0]; V8 T = y[4]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[7] = T; }
    // 0x1c912d8 vmulss %xmm1,%xmm6,%xmm3
    { const V8 S = y[1]; V8 T = y[6]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[3] = T; }
    // 0x1c912dc vmovss 0xd8(%rsp),%xmm4
    { V8 T{}; T[0] = ld32((rsp + 0xd8ull)); y[4] = T; }
    // 0x1c912e5 vaddss %xmm7,%xmm3,%xmm3
    { const V8 S = y[7]; V8 T = y[3]; T[0] = fop(T[0], S[0], '+'); for (int i = 4; i < 8; ++i) T[i] = 0; y[3] = T; }
    // 0x1c912e9 vmulss %xmm2,%xmm8,%xmm7
    { const V8 S = y[2]; V8 T = y[8]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[7] = T; }
    // 0x1c912ed vmulss %xmm4,%xmm6,%xmm6
    { const V8 S = y[4]; V8 T = y[6]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[6] = T; }
    // 0x1c912f1 vsubss %xmm7,%xmm3,%xmm3
    { const V8 S = y[7]; V8 T = y[3]; T[0] = fop(T[0], S[0], '-'); for (int i = 4; i < 8; ++i) T[i] = 0; y[3] = T; }
    // 0x1c912f5 vmulss %xmm0,%xmm5,%xmm7
    { const V8 S = y[0]; V8 T = y[5]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[7] = T; }
    // 0x1c912f9 vmulss %xmm0,%xmm15,%xmm0
    { const V8 S = y[0]; V8 T = y[15]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[0] = T; }
    // 0x1c912fd vaddss %xmm7,%xmm6,%xmm6
    { const V8 S = y[7]; V8 T = y[6]; T[0] = fop(T[0], S[0], '+'); for (int i = 4; i < 8; ++i) T[i] = 0; y[6] = T; }
    // 0x1c91301 vmulss %xmm2,%xmm11,%xmm7
    { const V8 S = y[2]; V8 T = y[11]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[7] = T; }
    // 0x1c91305 vsubss %xmm7,%xmm6,%xmm10
    { const V8 S = y[7]; V8 T = y[6]; T[0] = fop(T[0], S[0], '-'); for (int i = 4; i < 8; ++i) T[i] = 0; y[10] = T; }
    // 0x1c91309 vmulss %xmm4,%xmm8,%xmm7
    { const V8 S = y[4]; V8 T = y[8]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[7] = T; }
    // 0x1c9130d vmulss %xmm4,%xmm9,%xmm8
    { const V8 S = y[4]; V8 T = y[9]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[8] = T; }
    // 0x1c91311 vmulss %xmm1,%xmm5,%xmm4
    { const V8 S = y[1]; V8 T = y[5]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[4] = T; }
    // 0x1c91315 vmulss %xmm2,%xmm15,%xmm6
    { const V8 S = y[2]; V8 T = y[15]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[6] = T; }
    // 0x1c91319 vaddss %xmm0,%xmm7,%xmm0
    { const V8 S = y[0]; V8 T = y[7]; T[0] = fop(T[0], S[0], '+'); for (int i = 4; i < 8; ++i) T[i] = 0; y[0] = T; }
    // 0x1c9131d vmulss %xmm1,%xmm11,%xmm7
    { const V8 S = y[1]; V8 T = y[11]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[7] = T; }
    // 0x1c91321 vinsertps $0x10,0x30(%rsp),%xmm14,%xmm1
    { const u32 x = ld32((rsp + 0x30ull)); V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[14][i]; T[1] = x;  y[1] = T; }
    // 0x1c91329 vaddss %xmm6,%xmm8,%xmm6
    { const V8 S = y[6]; V8 T = y[8]; T[0] = fop(T[0], S[0], '+'); for (int i = 4; i < 8; ++i) T[i] = 0; y[6] = T; }
    // 0x1c9132d vsubss %xmm4,%xmm6,%xmm4
    { const V8 S = y[4]; V8 T = y[6]; T[0] = fop(T[0], S[0], '-'); for (int i = 4; i < 8; ++i) T[i] = 0; y[4] = T; }
    // 0x1c91331 vsubss %xmm7,%xmm0,%xmm0
    { const V8 S = y[7]; V8 T = y[0]; T[0] = fop(T[0], S[0], '-'); for (int i = 4; i < 8; ++i) T[i] = 0; y[0] = T; }
    // 0x1c91335 vblendps $0xf,%ymm1,%ymm14,%ymm1
    { const V8 S = y[1]; V8 T{}; for (int i = 0; i < 8; ++i) T[i] = (15 >> i & 1) ? S[i] : y[14][i]; y[1] = T; }
    // 0x1c9133b vinsertps $0x20,%xmm14,%xmm1,%xmm6
    { const u32 x = y[14][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[1][i]; T[2] = x;  y[6] = T; }
    // 0x1c91341 vblendps $0xf,%ymm6,%ymm1,%ymm1
    { const V8 S = y[6]; V8 T{}; for (int i = 0; i < 8; ++i) T[i] = (15 >> i & 1) ? S[i] : y[1][i]; y[1] = T; }
    // 0x1c91347 vinsertps $0x30,%xmm12,%xmm1,%xmm2
    { const u32 x = y[12][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[1][i]; T[3] = x;  y[2] = T; }
    // 0x1c9134d vblendps $0xf,%ymm2,%ymm1,%ymm1
    { const V8 S = y[2]; V8 T{}; for (int i = 0; i < 8; ++i) T[i] = (15 >> i & 1) ? S[i] : y[1][i]; y[1] = T; }
    // 0x1c91353 vextractf128 $0x1,%ymm1,%xmm2
    { V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[1][4 + i]; y[2] = T; }
    // 0x1c91359 vblendps $0x1,%xmm3,%xmm2,%xmm2
    { const V8 S = y[3]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = (1 >> i & 1) ? S[i] : y[2][i]; y[2] = T; }
    // 0x1c9135f vinsertf128 $0x1,%xmm2,%ymm1,%ymm1
    { V8 T = y[1]; for (int i = 0; i < 4; ++i) T[4 + i] = y[2][i]; y[1] = T; }
    // 0x1c91365 vinsertps $0x10,%xmm14,%xmm2,%xmm2
    { const u32 x = y[14][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[2][i]; T[1] = x;  y[2] = T; }
    // 0x1c9136b vinsertf128 $0x1,%xmm2,%ymm1,%ymm1
    { V8 T = y[1]; for (int i = 0; i < 4; ++i) T[4 + i] = y[2][i]; y[1] = T; }
    // 0x1c91371 vinsertps $0x20,%xmm0,%xmm2,%xmm0
    { const u32 x = y[0][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[2][i]; T[2] = x;  y[0] = T; }
    // 0x1c91377 vpermilps $0x20,%xmm13,%xmm2
    { V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[13][(i & 4) + (32 >> (2 * (i & 3)) & 3)]; y[2] = T; }
    // 0x1c9137d vblendps $0x1,0x60(%rsp),%xmm2,%xmm2
    { V8 S{}; ld(S, (rsp + 0x60ull), 4); V8 T{}; for (int i = 0; i < 4; ++i) T[i] = (1 >> i & 1) ? S[i] : y[2][i]; y[2] = T; }
    // 0x1c91385 vinsertf128 $0x1,%xmm0,%ymm1,%ymm1
    { V8 T = y[1]; for (int i = 0; i < 4; ++i) T[4 + i] = y[0][i]; y[1] = T; }
    // 0x1c9138b vinsertps $0x30,%xmm14,%xmm0,%xmm0
    { const u32 x = y[14][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[0][i]; T[3] = x;  y[0] = T; }
    // 0x1c91391 vinsertf128 $0x1,%xmm0,%ymm1,%ymm0
    { V8 T = y[1]; for (int i = 0; i < 4; ++i) T[4 + i] = y[0][i]; y[0] = T; }
    // 0x1c91397 vmovddup %xmm13,%xmm1
    { V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[13][(i & 4) | (i & 1)]; y[1] = T; }
    // 0x1c9139c vinsertps $0x20,0x40(%rsp),%xmm2,%xmm2
    { const u32 x = ld32((rsp + 0x40ull)); V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[2][i]; T[2] = x;  y[2] = T; }
    // 0x1c913a4 vinsertps $0x10,%xmm10,%xmm1,%xmm1
    { const u32 x = y[10][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[1][i]; T[1] = x;  y[1] = T; }
    // 0x1c913aa vinsertps $0x30,%xmm4,%xmm1,%xmm1
    { const u32 x = y[4][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[1][i]; T[3] = x;  y[1] = T; }
    // 0x1c913b0 vinsertf128 $0x1,%xmm1,%ymm2,%ymm1
    { V8 T = y[2]; for (int i = 0; i < 4; ++i) T[4 + i] = y[1][i]; y[1] = T; }
    // 0x1c913b6 vmulps %ymm1,%ymm0,%ymm14
    { const V8 S = y[1]; V8 T{}; for (int i = 0; i < 8; ++i) T[i] = fop(y[0][i], S[i], '*'); y[14] = T; }
    // 0x1c913ba vmovaps 0x80(%rsp),%ymm0
    { V8 T{}; ld(T, (rsp + 0x80ull), 8); y[0] = T; }
L_1c913c3:;
    // 0x1c913c3 vmovups %ymm0,0xd0(%r10)
    st(y[0], (r10 + 0xd0ull), 8);
    // 0x1c913cc vmovups %ymm14,0xf0(%r10)
    st(y[14], (r10 + 0xf0ull), 8);
    // 0x1c913d5 vmovss 0x48(%rdx),%xmm2
    { V8 T{}; T[0] = ld32((rdx + 0x48ull)); y[2] = T; }
    // 0x1c913da vmovss 0x5c(%rdx),%xmm6
    { V8 T{}; T[0] = ld32((rdx + 0x5cull)); y[6] = T; }
    // 0x1c913df vmovss 0x4c(%rdx),%xmm7
    { V8 T{}; T[0] = ld32((rdx + 0x4cull)); y[7] = T; }
    // 0x1c913e4 vmovss 0x58(%rdx),%xmm3
    { V8 T{}; T[0] = ld32((rdx + 0x58ull)); y[3] = T; }
    // 0x1c913e9 vmovss 0x68(%rdx),%xmm4
    { V8 T{}; T[0] = ld32((rdx + 0x68ull)); y[4] = T; }
    // 0x1c913ee vmovss 0x7c(%rdx),%xmm13
    { V8 T{}; T[0] = ld32((rdx + 0x7cull)); y[13] = T; }
    // 0x1c913f3 vmovss 0x60(%rdx),%xmm12
    { V8 T{}; T[0] = ld32((rdx + 0x60ull)); y[12] = T; }
    // 0x1c913f8 vmovss 0x50(%rdx),%xmm11
    { V8 T{}; T[0] = ld32((rdx + 0x50ull)); y[11] = T; }
    // 0x1c913fd vmulss %xmm2,%xmm6,%xmm0
    { const V8 S = y[2]; V8 T = y[6]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[0] = T; }
    // 0x1c91401 vmulss %xmm7,%xmm3,%xmm1
    { const V8 S = y[7]; V8 T = y[3]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[1] = T; }
    // 0x1c91405 vmovss %xmm2,0xd8(%rsp)
    st32((rsp + 0xd8ull), y[2][0]);
    // 0x1c9140e vmovss %xmm7,0xc4(%rsp)
    st32((rsp + 0xc4ull), y[7][0]);
    // 0x1c91417 vmovss %xmm3,0xd4(%rsp)
    st32((rsp + 0xd4ull), y[3][0]);
    // 0x1c91420 vmovss %xmm6,0xc8(%rsp)
    st32((rsp + 0xc8ull), y[6][0]);
    // 0x1c91429 vmovss %xmm4,0xd0(%rsp)
    st32((rsp + 0xd0ull), y[4][0]);
    // 0x1c91432 vsubss %xmm1,%xmm0,%xmm8
    { const V8 S = y[1]; V8 T = y[0]; T[0] = fop(T[0], S[0], '-'); for (int i = 4; i < 8; ++i) T[i] = 0; y[8] = T; }
    // 0x1c91436 vmovss 0x6c(%rdx),%xmm0
    { V8 T{}; T[0] = ld32((rdx + 0x6cull)); y[0] = T; }
    // 0x1c9143b vmulss %xmm7,%xmm4,%xmm1
    { const V8 S = y[7]; V8 T = y[4]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[1] = T; }
    // 0x1c9143f vmovaps %xmm8,0x80(%rsp)
    st(y[8], (rsp + 0x80ull), 4);
    // 0x1c91448 vmulss %xmm2,%xmm0,%xmm5
    { const V8 S = y[2]; V8 T = y[0]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[5] = T; }
    // 0x1c9144c vmulss %xmm2,%xmm13,%xmm2
    { const V8 S = y[2]; V8 T = y[13]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[2] = T; }
    // 0x1c91450 vmovss %xmm0,0xb0(%rsp)
    st32((rsp + 0xb0ull), y[0][0]);
    // 0x1c91459 vsubss %xmm1,%xmm5,%xmm10
    { const V8 S = y[1]; V8 T = y[5]; T[0] = fop(T[0], S[0], '-'); for (int i = 4; i < 8; ++i) T[i] = 0; y[10] = T; }
    // 0x1c9145d vmovss 0x78(%rdx),%xmm5
    { V8 T{}; T[0] = ld32((rdx + 0x78ull)); y[5] = T; }
    // 0x1c91462 vmovaps %xmm10,0x60(%rsp)
    st(y[10], (rsp + 0x60ull), 4);
    // 0x1c91468 vmulss %xmm7,%xmm5,%xmm1
    { const V8 S = y[7]; V8 T = y[5]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[1] = T; }
    // 0x1c9146c vmulss %xmm3,%xmm0,%xmm7
    { const V8 S = y[3]; V8 T = y[0]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[7] = T; }
    // 0x1c91470 vmovss %xmm5,0xcc(%rsp)
    st32((rsp + 0xccull), y[5][0]);
    // 0x1c91479 vsubss %xmm1,%xmm2,%xmm1
    { const V8 S = y[1]; V8 T = y[2]; T[0] = fop(T[0], S[0], '-'); for (int i = 4; i < 8; ++i) T[i] = 0; y[1] = T; }
    // 0x1c9147d vmulss %xmm6,%xmm4,%xmm2
    { const V8 S = y[6]; V8 T = y[4]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[2] = T; }
    // 0x1c91481 vsubss %xmm2,%xmm7,%xmm14
    { const V8 S = y[2]; V8 T = y[7]; T[0] = fop(T[0], S[0], '-'); for (int i = 4; i < 8; ++i) T[i] = 0; y[14] = T; }
    // 0x1c91485 vmulss %xmm3,%xmm13,%xmm2
    { const V8 S = y[3]; V8 T = y[13]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[2] = T; }
    // 0x1c91489 vmulss %xmm6,%xmm5,%xmm3
    { const V8 S = y[6]; V8 T = y[5]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[3] = T; }
    // 0x1c9148d vmovss 0x74(%rdx),%xmm6
    { V8 T{}; T[0] = ld32((rdx + 0x74ull)); y[6] = T; }
    // 0x1c91492 vmovss 0x54(%rdx),%xmm7
    { V8 T{}; T[0] = ld32((rdx + 0x54ull)); y[7] = T; }
    // 0x1c91497 vsubss %xmm3,%xmm2,%xmm15
    { const V8 S = y[3]; V8 T = y[2]; T[0] = fop(T[0], S[0], '-'); for (int i = 4; i < 8; ++i) T[i] = 0; y[15] = T; }
    // 0x1c9149b vmulss %xmm4,%xmm13,%xmm2
    { const V8 S = y[4]; V8 T = y[13]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[2] = T; }
    // 0x1c9149f vmulss %xmm0,%xmm5,%xmm3
    { const V8 S = y[0]; V8 T = y[5]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[3] = T; }
    // 0x1c914a3 vsubss %xmm3,%xmm2,%xmm9
    { const V8 S = y[3]; V8 T = y[2]; T[0] = fop(T[0], S[0], '-'); for (int i = 4; i < 8; ++i) T[i] = 0; y[9] = T; }
    // 0x1c914a7 vmovss 0x44(%rdx),%xmm3
    { V8 T{}; T[0] = ld32((rdx + 0x44ull)); y[3] = T; }
    // 0x1c914ac vinsertps $0x10,%xmm9,%xmm14,%xmm5
    { const u32 x = y[9][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[14][i]; T[1] = x;  y[5] = T; }
    // 0x1c914b2 vinsertps $0x10,%xmm10,%xmm9,%xmm0
    { const u32 x = y[10][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[9][i]; T[1] = x;  y[0] = T; }
    // 0x1c914b8 vinsertps $0x20,%xmm15,%xmm5,%xmm5
    { const u32 x = y[15][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[5][i]; T[2] = x;  y[5] = T; }
    // 0x1c914be vinsertps $0x20,%xmm8,%xmm0,%xmm0
    { const u32 x = y[8][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[0][i]; T[2] = x;  y[0] = T; }
    // 0x1c914c4 vinsertps $0x10,%xmm3,%xmm6,%xmm2
    { const u32 x = y[3][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[6][i]; T[1] = x;  y[2] = T; }
    // 0x1c914ca vinsertps $0x30,%xmm14,%xmm5,%xmm5
    { const u32 x = y[14][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[5][i]; T[3] = x;  y[5] = T; }
    // 0x1c914d0 vinsertps $0x30,%xmm8,%xmm0,%xmm0
    { const u32 x = y[8][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[0][i]; T[3] = x;  y[0] = T; }
    // 0x1c914d6 vmovups 0x86e1c2(%rip),%ymm8
    { V8 T{}; ld(T, G(0x24ff6a0), 8); y[8] = T; }
    // 0x1c914de vinsertps $0x20,%xmm3,%xmm2,%xmm2
    { const u32 x = y[3][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[2][i]; T[2] = x;  y[2] = T; }
    // 0x1c914e4 vinsertps $0x30,%xmm3,%xmm2,%xmm2
    { const u32 x = y[3][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[2][i]; T[3] = x;  y[2] = T; }
    // 0x1c914ea vmulps %xmm5,%xmm2,%xmm2
    { const V8 S = y[5]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = fop(y[2][i], S[i], '*'); y[2] = T; }
    // 0x1c914ee vinsertps $0x10,%xmm1,%xmm15,%xmm5
    { const u32 x = y[1][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[15][i]; T[1] = x;  y[5] = T; }
    // 0x1c914f4 vinsertps $0x20,%xmm1,%xmm5,%xmm1
    { const u32 x = y[1][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[5][i]; T[2] = x;  y[1] = T; }
    // 0x1c914fa vinsertps $0x10,%xmm6,%xmm7,%xmm5
    { const u32 x = y[6][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[7][i]; T[1] = x;  y[5] = T; }
    // 0x1c91500 vinsertps $0x20,%xmm6,%xmm5,%xmm4
    { const u32 x = y[6][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[5][i]; T[2] = x;  y[4] = T; }
    // 0x1c91506 vmovss 0x64(%rdx),%xmm5
    { V8 T{}; T[0] = ld32((rdx + 0x64ull)); y[5] = T; }
    // 0x1c9150b vinsertps $0x30,%xmm10,%xmm1,%xmm1
    { const u32 x = y[10][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[1][i]; T[3] = x;  y[1] = T; }
    // 0x1c91511 vmovss 0x70(%rdx),%xmm10
    { V8 T{}; T[0] = ld32((rdx + 0x70ull)); y[10] = T; }
    // 0x1c91516 vmovaps %xmm1,0x30(%rsp)
    st(y[1], (rsp + 0x30ull), 4);
    // 0x1c9151c vinsertps $0x30,%xmm5,%xmm4,%xmm4
    { const u32 x = y[5][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[4][i]; T[3] = x;  y[4] = T; }
    // 0x1c91522 vmulps %xmm0,%xmm4,%xmm0
    { const V8 S = y[0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = fop(y[4][i], S[i], '*'); y[0] = T; }
    // 0x1c91526 vinsertps $0x10,%xmm5,%xmm5,%xmm4
    { const u32 x = y[5][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[5][i]; T[1] = x;  y[4] = T; }
    // 0x1c9152c vinsertps $0x20,%xmm7,%xmm4,%xmm4
    { const u32 x = y[7][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[4][i]; T[2] = x;  y[4] = T; }
    // 0x1c91532 vinsertps $0x30,%xmm7,%xmm4,%xmm4
    { const u32 x = y[7][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[4][i]; T[3] = x;  y[4] = T; }
    // 0x1c91538 vmulps %xmm1,%xmm4,%xmm1
    { const V8 S = y[1]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = fop(y[4][i], S[i], '*'); y[1] = T; }
    // 0x1c9153c vsubps %xmm1,%xmm0,%xmm0
    { const V8 S = y[1]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = fop(y[0][i], S[i], '-'); y[0] = T; }
    // 0x1c91540 vaddps %xmm2,%xmm0,%xmm0
    { const V8 S = y[2]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = fop(y[0][i], S[i], '+'); y[0] = T; }
    // 0x1c91544 vinsertps $0x10,%xmm10,%xmm12,%xmm2
    { const u32 x = y[10][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[12][i]; T[1] = x;  y[2] = T; }
    // 0x1c9154a vpermilpd $0x1,%xmm0,%xmm1
    { V8 T{}; for (int q = 0; q < 2; ++q) { const int k = (q & 2) + (1 >> q & 1); T[2 * q] = y[0][2 * k]; T[2 * q + 1] = y[0][2 * k + 1]; } y[1] = T; }
    // 0x1c91550 vmovaps %ymm0,0x40(%rsp)
    st(y[0], (rsp + 0x40ull), 8);
    // 0x1c91556 vmulps %xmm2,%xmm1,%xmm2
    { const V8 S = y[2]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = fop(y[1][i], S[i], '*'); y[2] = T; }
    // 0x1c9155a vmovss 0x40(%rdx),%xmm1
    { V8 T{}; T[0] = ld32((rdx + 0x40ull)); y[1] = T; }
    // 0x1c9155f vinsertps $0x10,%xmm11,%xmm1,%xmm4
    { const u32 x = y[11][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[1][i]; T[1] = x;  y[4] = T; }
    // 0x1c91565 vmulps %xmm4,%xmm0,%xmm4
    { const V8 S = y[4]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = fop(y[0][i], S[i], '*'); y[4] = T; }
    // 0x1c91569 vaddps %xmm4,%xmm2,%xmm4
    { const V8 S = y[4]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = fop(y[2][i], S[i], '+'); y[4] = T; }
    // 0x1c9156d vmovshdup %xmm4,%xmm0
    { V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[4][i | 1]; y[0] = T; }
    // 0x1c91571 vsubss %xmm0,%xmm4,%xmm2
    { const V8 S = y[0]; V8 T = y[4]; T[0] = fop(T[0], S[0], '-'); for (int i = 4; i < 8; ++i) T[i] = 0; y[2] = T; }
    // 0x1c91575 vsubss %xmm4,%xmm0,%xmm0
    { const V8 S = y[4]; V8 T = y[0]; T[0] = fop(T[0], S[0], '-'); for (int i = 4; i < 8; ++i) T[i] = 0; y[0] = T; }
    // 0x1c91579 vxorps %xmm4,%xmm4,%xmm4
    { const V8 S = y[4]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[4][i] ^ S[i]; y[4] = T; }
    // 0x1c9157d vcmpltss %xmm2,%xmm4,%xmm4
    { V8 T = y[4]; T[0] = flt(y[4][0], y[2][0]) ? 0xffffffffu : 0u; for (int i = 4; i < 8; ++i) T[i] = 0; y[4] = T; }
    // 0x1c91582 vblendvps %xmm4,%xmm2,%xmm0,%xmm0
    { V8 T{}; for (int i = 0; i < 4; ++i) T[i] = (y[4][i] >> 31) ? y[2][i] : y[0][i]; y[0] = T; }
    // 0x1c91588 vucomiss 0x860010(%rip),%xmm0
    { const float A = F(y[0][0]), B = F(ld32(G(0x24f15a0))); const bool un = A != A || B != B; zf = un || A == B; cf = un || A < B; }
    // 0x1c91590 vmovups 0x86e128(%rip),%ymm0
    { V8 T{}; ld(T, G(0x24ff6c0), 8); y[0] = T; }
    // 0x1c91598 jbe    0x1c918b9
    if (cf || zf) goto L_1c918b9;
    // 0x1c9159e vmulss %xmm1,%xmm7,%xmm0
    { const V8 S = y[1]; V8 T = y[7]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[0] = T; }
    // 0x1c915a2 vmulss %xmm11,%xmm3,%xmm4
    { const V8 S = y[11]; V8 T = y[3]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[4] = T; }
    // 0x1c915a7 vsubss %xmm4,%xmm0,%xmm0
    { const V8 S = y[4]; V8 T = y[0]; T[0] = fop(T[0], S[0], '-'); for (int i = 4; i < 8; ++i) T[i] = 0; y[0] = T; }
    // 0x1c915ab vmulss %xmm3,%xmm12,%xmm4
    { const V8 S = y[3]; V8 T = y[12]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[4] = T; }
    // 0x1c915af vmovss %xmm0,0x2c(%rsp)
    st32((rsp + 0x2cull), y[0][0]);
    // 0x1c915b5 vmulss %xmm1,%xmm5,%xmm0
    { const V8 S = y[1]; V8 T = y[5]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[0] = T; }
    // 0x1c915b9 vsubss %xmm4,%xmm0,%xmm0
    { const V8 S = y[4]; V8 T = y[0]; T[0] = fop(T[0], S[0], '-'); for (int i = 4; i < 8; ++i) T[i] = 0; y[0] = T; }
    // 0x1c915bd vmovss %xmm0,0x28(%rsp)
    st32((rsp + 0x28ull), y[0][0]);
    // 0x1c915c3 vmulss %xmm3,%xmm10,%xmm0
    { const V8 S = y[3]; V8 T = y[10]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[0] = T; }
    // 0x1c915c7 vmulss %xmm1,%xmm6,%xmm3
    { const V8 S = y[1]; V8 T = y[6]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[3] = T; }
    // 0x1c915cb vsubss %xmm0,%xmm3,%xmm0
    { const V8 S = y[0]; V8 T = y[3]; T[0] = fop(T[0], S[0], '-'); for (int i = 4; i < 8; ++i) T[i] = 0; y[0] = T; }
    // 0x1c915cf vmulss %xmm7,%xmm12,%xmm3
    { const V8 S = y[7]; V8 T = y[12]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[3] = T; }
    // 0x1c915d3 vmovss %xmm0,0x24(%rsp)
    st32((rsp + 0x24ull), y[0][0]);
    // 0x1c915d9 vmulss %xmm5,%xmm11,%xmm0
    { const V8 S = y[5]; V8 T = y[11]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[0] = T; }
    // 0x1c915dd vsubss %xmm3,%xmm0,%xmm0
    { const V8 S = y[3]; V8 T = y[0]; T[0] = fop(T[0], S[0], '-'); for (int i = 4; i < 8; ++i) T[i] = 0; y[0] = T; }
    // 0x1c915e1 vmulss %xmm6,%xmm11,%xmm3
    { const V8 S = y[6]; V8 T = y[11]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[3] = T; }
    // 0x1c915e5 vmovss %xmm0,0x20(%rsp)
    st32((rsp + 0x20ull), y[0][0]);
    // 0x1c915eb vmulss %xmm7,%xmm10,%xmm0
    { const V8 S = y[7]; V8 T = y[10]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[0] = T; }
    // 0x1c915ef vmovss 0xc4(%rsp),%xmm7
    { V8 T{}; T[0] = ld32((rsp + 0xc4ull)); y[7] = T; }
    // 0x1c915f8 vsubss %xmm0,%xmm3,%xmm4
    { const V8 S = y[0]; V8 T = y[3]; T[0] = fop(T[0], S[0], '-'); for (int i = 4; i < 8; ++i) T[i] = 0; y[4] = T; }
    // 0x1c915fc vmulss %xmm5,%xmm10,%xmm3
    { const V8 S = y[5]; V8 T = y[10]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[3] = T; }
    // 0x1c91600 vmulss %xmm6,%xmm12,%xmm0
    { const V8 S = y[6]; V8 T = y[12]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[0] = T; }
    // 0x1c91604 vmovss 0xcc(%rsp),%xmm5
    { V8 T{}; T[0] = ld32((rsp + 0xccull)); y[5] = T; }
    // 0x1c9160d vsubss %xmm3,%xmm0,%xmm6
    { const V8 S = y[3]; V8 T = y[0]; T[0] = fop(T[0], S[0], '-'); for (int i = 4; i < 8; ++i) T[i] = 0; y[6] = T; }
    // 0x1c91611 vmovss 0x85ff8b(%rip),%xmm0
    { V8 T{}; T[0] = ld32(G(0x24f15a4)); y[0] = T; }
    // 0x1c91619 vmovaps 0x80(%rsp),%xmm3
    { V8 T{}; ld(T, (rsp + 0x80ull), 4); y[3] = T; }
    // 0x1c91622 vdivss %xmm2,%xmm0,%xmm8
    { const V8 S = y[2]; V8 T = y[0]; T[0] = fop(T[0], S[0], '/'); for (int i = 4; i < 8; ++i) T[i] = 0; y[8] = T; }
    // 0x1c91626 vinsertps $0x10,%xmm1,%xmm11,%xmm0
    { const u32 x = y[1][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[11][i]; T[1] = x;  y[0] = T; }
    // 0x1c9162c vinsertps $0x10,0x60(%rsp),%xmm14,%xmm2
    { const u32 x = ld32((rsp + 0x60ull)); V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[14][i]; T[1] = x;  y[2] = T; }
    // 0x1c91634 vinsertps $0x20,%xmm1,%xmm0,%xmm0
    { const u32 x = y[1][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[0][i]; T[2] = x;  y[0] = T; }
    // 0x1c9163a vinsertps $0x30,%xmm1,%xmm0,%xmm0
    { const u32 x = y[1][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[0][i]; T[3] = x;  y[0] = T; }
    // 0x1c91640 vinsertps $0x10,%xmm9,%xmm9,%xmm1
    { const u32 x = y[9][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[9][i]; T[1] = x;  y[1] = T; }
    // 0x1c91646 vmovaps %xmm4,%xmm9
    { V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[4][i]; y[9] = T; }
    // 0x1c9164a vinsertps $0x20,%xmm15,%xmm1,%xmm1
    { const u32 x = y[15][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[1][i]; T[2] = x;  y[1] = T; }
    // 0x1c91650 vmovss 0x20(%rsp),%xmm15
    { V8 T{}; T[0] = ld32((rsp + 0x20ull)); y[15] = T; }
    // 0x1c91656 vinsertps $0x30,%xmm14,%xmm1,%xmm1
    { const u32 x = y[14][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[1][i]; T[3] = x;  y[1] = T; }
    // 0x1c9165c vmulps %xmm1,%xmm0,%xmm0
    { const V8 S = y[1]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = fop(y[0][i], S[i], '*'); y[0] = T; }
    // 0x1c91660 vinsertps $0x10,%xmm12,%xmm12,%xmm1
    { const u32 x = y[12][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[12][i]; T[1] = x;  y[1] = T; }
    // 0x1c91666 vinsertps $0x20,%xmm11,%xmm1,%xmm1
    { const u32 x = y[11][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[1][i]; T[2] = x;  y[1] = T; }
    // 0x1c9166c vinsertps $0x20,%xmm3,%xmm2,%xmm2
    { const u32 x = y[3][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[2][i]; T[2] = x;  y[2] = T; }
    // 0x1c91672 vinsertps $0x30,%xmm11,%xmm1,%xmm1
    { const u32 x = y[11][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[1][i]; T[3] = x;  y[1] = T; }
    // 0x1c91678 vmulps 0x30(%rsp),%xmm1,%xmm1
    { V8 S{}; ld(S, (rsp + 0x30ull), 4); V8 T{}; for (int i = 0; i < 4; ++i) T[i] = fop(y[1][i], S[i], '*'); y[1] = T; }
    // 0x1c9167e vinsertps $0x30,%xmm3,%xmm2,%xmm2
    { const u32 x = y[3][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[2][i]; T[3] = x;  y[2] = T; }
    // 0x1c91684 vmovss 0xc8(%rsp),%xmm11
    { V8 T{}; T[0] = ld32((rsp + 0xc8ull)); y[11] = T; }
    // 0x1c9168d vsubps %xmm1,%xmm0,%xmm0
    { const V8 S = y[1]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = fop(y[0][i], S[i], '-'); y[0] = T; }
    // 0x1c91691 vinsertps $0x10,%xmm10,%xmm10,%xmm1
    { const u32 x = y[10][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[10][i]; T[1] = x;  y[1] = T; }
    // 0x1c91697 vinsertps $0x20,%xmm10,%xmm1,%xmm1
    { const u32 x = y[10][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[1][i]; T[2] = x;  y[1] = T; }
    // 0x1c9169d vmovss 0xb0(%rsp),%xmm10
    { V8 T{}; T[0] = ld32((rsp + 0xb0ull)); y[10] = T; }
    // 0x1c916a6 vxorps 0x892a62(%rip),%xmm8,%xmm14
    { V8 S{}; ld(S, G(0x2524110), 4); V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[8][i] ^ S[i]; y[14] = T; }
    // 0x1c916ae vinsertps $0x30,%xmm12,%xmm1,%xmm1
    { const u32 x = y[12][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[1][i]; T[3] = x;  y[1] = T; }
    // 0x1c916b4 vmovss 0x24(%rsp),%xmm12
    { V8 T{}; T[0] = ld32((rsp + 0x24ull)); y[12] = T; }
    // 0x1c916ba vmulps %xmm2,%xmm1,%xmm1
    { const V8 S = y[2]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = fop(y[1][i], S[i], '*'); y[1] = T; }
    // 0x1c916be vaddps %xmm1,%xmm0,%xmm0
    { const V8 S = y[1]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = fop(y[0][i], S[i], '+'); y[0] = T; }
    // 0x1c916c2 vmovaps 0x40(%rsp),%ymm1
    { V8 T{}; ld(T, (rsp + 0x40ull), 8); y[1] = T; }
    // 0x1c916c8 vinsertps $0x10,%xmm14,%xmm8,%xmm2
    { const u32 x = y[14][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[8][i]; T[1] = x;  y[2] = T; }
    // 0x1c916ce vinsertf128 $0x1,%xmm0,%ymm1,%ymm0
    { V8 T = y[1]; for (int i = 0; i < 4; ++i) T[4 + i] = y[0][i]; y[0] = T; }
    // 0x1c916d4 vmovss 0x28(%rsp),%xmm1
    { V8 T{}; T[0] = ld32((rsp + 0x28ull)); y[1] = T; }
    // 0x1c916da vblendps $0xf,%ymm2,%ymm8,%ymm2
    { const V8 S = y[2]; V8 T{}; for (int i = 0; i < 8; ++i) T[i] = (15 >> i & 1) ? S[i] : y[8][i]; y[2] = T; }
    // 0x1c916e0 vinsertps $0x20,%xmm8,%xmm2,%xmm3
    { const u32 x = y[8][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[2][i]; T[2] = x;  y[3] = T; }
    // 0x1c916e6 vblendps $0xf,%ymm3,%ymm2,%ymm2
    { const V8 S = y[3]; V8 T{}; for (int i = 0; i < 8; ++i) T[i] = (15 >> i & 1) ? S[i] : y[2][i]; y[2] = T; }
    // 0x1c916ec vinsertps $0x30,%xmm14,%xmm2,%xmm3
    { const u32 x = y[14][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[2][i]; T[3] = x;  y[3] = T; }
    // 0x1c916f2 vblendps $0xf,%ymm3,%ymm2,%ymm2
    { const V8 S = y[3]; V8 T{}; for (int i = 0; i < 8; ++i) T[i] = (15 >> i & 1) ? S[i] : y[2][i]; y[2] = T; }
    // 0x1c916f8 vextractf128 $0x1,%ymm2,%xmm3
    { V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[2][4 + i]; y[3] = T; }
    // 0x1c916fe vblendps $0x1,%xmm14,%xmm3,%xmm3
    { const V8 S = y[14]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = (1 >> i & 1) ? S[i] : y[3][i]; y[3] = T; }
    // 0x1c91704 vinsertf128 $0x1,%xmm3,%ymm2,%ymm2
    { V8 T = y[2]; for (int i = 0; i < 4; ++i) T[4 + i] = y[3][i]; y[2] = T; }
    // 0x1c9170a vinsertps $0x10,%xmm8,%xmm3,%xmm3
    { const u32 x = y[8][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[3][i]; T[1] = x;  y[3] = T; }
    // 0x1c91710 vinsertf128 $0x1,%xmm3,%ymm2,%ymm2
    { V8 T = y[2]; for (int i = 0; i < 4; ++i) T[4 + i] = y[3][i]; y[2] = T; }
    // 0x1c91716 vinsertps $0x20,%xmm14,%xmm3,%xmm3
    { const u32 x = y[14][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[3][i]; T[2] = x;  y[3] = T; }
    // 0x1c9171c vinsertf128 $0x1,%xmm3,%ymm2,%ymm2
    { V8 T = y[2]; for (int i = 0; i < 4; ++i) T[4 + i] = y[3][i]; y[2] = T; }
    // 0x1c91722 vinsertps $0x30,%xmm8,%xmm3,%xmm3
    { const u32 x = y[8][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[3][i]; T[3] = x;  y[3] = T; }
    // 0x1c91728 vinsertf128 $0x1,%xmm3,%ymm2,%ymm2
    { V8 T = y[2]; for (int i = 0; i < 4; ++i) T[4 + i] = y[3][i]; y[2] = T; }
    // 0x1c9172e vmulss %xmm7,%xmm9,%xmm3
    { const V8 S = y[7]; V8 T = y[9]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[3] = T; }
    // 0x1c91732 vmulps %ymm0,%ymm2,%ymm0
    { const V8 S = y[0]; V8 T{}; for (int i = 0; i < 8; ++i) T[i] = fop(y[2][i], S[i], '*'); y[0] = T; }
    // 0x1c91736 vmulss %xmm13,%xmm15,%xmm2
    { const V8 S = y[13]; V8 T = y[15]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[2] = T; }
    // 0x1c9173b vmovaps %ymm0,0x80(%rsp)
    st(y[0], (rsp + 0x80ull), 8);
    // 0x1c91744 vmulss %xmm11,%xmm6,%xmm0
    { const V8 S = y[11]; V8 T = y[6]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[0] = T; }
    // 0x1c91749 vaddss %xmm2,%xmm0,%xmm0
    { const V8 S = y[2]; V8 T = y[0]; T[0] = fop(T[0], S[0], '+'); for (int i = 4; i < 8; ++i) T[i] = 0; y[0] = T; }
    // 0x1c9174d vmulss %xmm10,%xmm9,%xmm2
    { const V8 S = y[10]; V8 T = y[9]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[2] = T; }
    // 0x1c91752 vsubss %xmm2,%xmm0,%xmm0
    { const V8 S = y[2]; V8 T = y[0]; T[0] = fop(T[0], S[0], '-'); for (int i = 4; i < 8; ++i) T[i] = 0; y[0] = T; }
    // 0x1c91756 vmulss %xmm13,%xmm1,%xmm2
    { const V8 S = y[13]; V8 T = y[1]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[2] = T; }
    // 0x1c9175b vmovaps %xmm0,0x60(%rsp)
    st(y[0], (rsp + 0x60ull), 4);
    // 0x1c91761 vmulss %xmm7,%xmm6,%xmm0
    { const V8 S = y[7]; V8 T = y[6]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[0] = T; }
    // 0x1c91765 vaddss %xmm2,%xmm0,%xmm0
    { const V8 S = y[2]; V8 T = y[0]; T[0] = fop(T[0], S[0], '+'); for (int i = 4; i < 8; ++i) T[i] = 0; y[0] = T; }
    // 0x1c91769 vmulss %xmm10,%xmm12,%xmm2
    { const V8 S = y[10]; V8 T = y[12]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[2] = T; }
    // 0x1c9176e vsubss %xmm2,%xmm0,%xmm0
    { const V8 S = y[2]; V8 T = y[0]; T[0] = fop(T[0], S[0], '-'); for (int i = 4; i < 8; ++i) T[i] = 0; y[0] = T; }
    // 0x1c91772 vmovaps %xmm0,0x30(%rsp)
    st(y[0], (rsp + 0x30ull), 4);
    // 0x1c91778 vmovss 0x2c(%rsp),%xmm0
    { V8 T{}; T[0] = ld32((rsp + 0x2cull)); y[0] = T; }
    // 0x1c9177e vmulss %xmm13,%xmm0,%xmm2
    { const V8 S = y[13]; V8 T = y[0]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[2] = T; }
    // 0x1c91783 vmulss %xmm10,%xmm0,%xmm4
    { const V8 S = y[10]; V8 T = y[0]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[4] = T; }
    // 0x1c91788 vaddss %xmm2,%xmm3,%xmm2
    { const V8 S = y[2]; V8 T = y[3]; T[0] = fop(T[0], S[0], '+'); for (int i = 4; i < 8; ++i) T[i] = 0; y[2] = T; }
    // 0x1c9178c vmulss %xmm11,%xmm12,%xmm3
    { const V8 S = y[11]; V8 T = y[12]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[3] = T; }
    // 0x1c91791 vsubss %xmm3,%xmm2,%xmm2
    { const V8 S = y[3]; V8 T = y[2]; T[0] = fop(T[0], S[0], '-'); for (int i = 4; i < 8; ++i) T[i] = 0; y[2] = T; }
    // 0x1c91795 vmovaps %xmm15,%xmm3
    { V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[15][i]; y[3] = T; }
    // 0x1c91799 vmovaps %xmm0,%xmm15
    { V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[0][i]; y[15] = T; }
    // 0x1c9179d vmovss 0xd4(%rsp),%xmm0
    { V8 T{}; T[0] = ld32((rsp + 0xd4ull)); y[0] = T; }
    // 0x1c917a6 vmovaps %xmm3,%xmm10
    { V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[3][i]; y[10] = T; }
    // 0x1c917aa vmovaps %xmm2,0x40(%rsp)
    st(y[2], (rsp + 0x40ull), 4);
    // 0x1c917b0 vmulss %xmm7,%xmm3,%xmm2
    { const V8 S = y[7]; V8 T = y[3]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[2] = T; }
    // 0x1c917b4 vmulss %xmm5,%xmm3,%xmm7
    { const V8 S = y[5]; V8 T = y[3]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[7] = T; }
    // 0x1c917b8 vmovss 0xd8(%rsp),%xmm3
    { V8 T{}; T[0] = ld32((rsp + 0xd8ull)); y[3] = T; }
    // 0x1c917c1 vaddss %xmm4,%xmm2,%xmm2
    { const V8 S = y[4]; V8 T = y[2]; T[0] = fop(T[0], S[0], '+'); for (int i = 4; i < 8; ++i) T[i] = 0; y[2] = T; }
    // 0x1c917c5 vmulss %xmm11,%xmm1,%xmm4
    { const V8 S = y[11]; V8 T = y[1]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[4] = T; }
    // 0x1c917ca vsubss %xmm4,%xmm2,%xmm13
    { const V8 S = y[4]; V8 T = y[2]; T[0] = fop(T[0], S[0], '-'); for (int i = 4; i < 8; ++i) T[i] = 0; y[13] = T; }
    // 0x1c917ce vmovss 0xd0(%rsp),%xmm2
    { V8 T{}; T[0] = ld32((rsp + 0xd0ull)); y[2] = T; }
    // 0x1c917d7 vmulss %xmm0,%xmm6,%xmm4
    { const V8 S = y[0]; V8 T = y[6]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[4] = T; }
    // 0x1c917db vmulss %xmm3,%xmm6,%xmm6
    { const V8 S = y[3]; V8 T = y[6]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[6] = T; }
    // 0x1c917df vaddss %xmm7,%xmm4,%xmm4
    { const V8 S = y[7]; V8 T = y[4]; T[0] = fop(T[0], S[0], '+'); for (int i = 4; i < 8; ++i) T[i] = 0; y[4] = T; }
    // 0x1c917e3 vmulss %xmm2,%xmm9,%xmm7
    { const V8 S = y[2]; V8 T = y[9]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[7] = T; }
    // 0x1c917e7 vsubss %xmm7,%xmm4,%xmm4
    { const V8 S = y[7]; V8 T = y[4]; T[0] = fop(T[0], S[0], '-'); for (int i = 4; i < 8; ++i) T[i] = 0; y[4] = T; }
    // 0x1c917eb vmulss %xmm5,%xmm1,%xmm7
    { const V8 S = y[5]; V8 T = y[1]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[7] = T; }
    // 0x1c917ef vmulss %xmm5,%xmm15,%xmm5
    { const V8 S = y[5]; V8 T = y[15]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[5] = T; }
    // 0x1c917f3 vaddss %xmm7,%xmm6,%xmm6
    { const V8 S = y[7]; V8 T = y[6]; T[0] = fop(T[0], S[0], '+'); for (int i = 4; i < 8; ++i) T[i] = 0; y[6] = T; }
    // 0x1c917f7 vmulss %xmm2,%xmm12,%xmm7
    { const V8 S = y[2]; V8 T = y[12]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[7] = T; }
    // 0x1c917fb vsubss %xmm7,%xmm6,%xmm11
    { const V8 S = y[7]; V8 T = y[6]; T[0] = fop(T[0], S[0], '-'); for (int i = 4; i < 8; ++i) T[i] = 0; y[11] = T; }
    // 0x1c917ff vmulss %xmm3,%xmm9,%xmm7
    { const V8 S = y[3]; V8 T = y[9]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[7] = T; }
    // 0x1c91803 vmulss %xmm3,%xmm10,%xmm9
    { const V8 S = y[3]; V8 T = y[10]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[9] = T; }
    // 0x1c91807 vmulss %xmm0,%xmm1,%xmm3
    { const V8 S = y[0]; V8 T = y[1]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[3] = T; }
    // 0x1c9180b vmulss %xmm2,%xmm15,%xmm6
    { const V8 S = y[2]; V8 T = y[15]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[6] = T; }
    // 0x1c9180f vpermilps $0x20,%xmm14,%xmm1
    { V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[14][(i & 4) + (32 >> (2 * (i & 3)) & 3)]; y[1] = T; }
    // 0x1c91815 vblendps $0x1,0x60(%rsp),%xmm1,%xmm1
    { V8 S{}; ld(S, (rsp + 0x60ull), 4); V8 T{}; for (int i = 0; i < 4; ++i) T[i] = (1 >> i & 1) ? S[i] : y[1][i]; y[1] = T; }
    // 0x1c9181d vaddss %xmm5,%xmm7,%xmm5
    { const V8 S = y[5]; V8 T = y[7]; T[0] = fop(T[0], S[0], '+'); for (int i = 4; i < 8; ++i) T[i] = 0; y[5] = T; }
    // 0x1c91821 vmulss %xmm0,%xmm12,%xmm7
    { const V8 S = y[0]; V8 T = y[12]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[7] = T; }
    // 0x1c91825 vinsertps $0x10,0x30(%rsp),%xmm8,%xmm0
    { const u32 x = ld32((rsp + 0x30ull)); V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[8][i]; T[1] = x;  y[0] = T; }
    // 0x1c9182d vaddss %xmm6,%xmm9,%xmm6
    { const V8 S = y[6]; V8 T = y[9]; T[0] = fop(T[0], S[0], '+'); for (int i = 4; i < 8; ++i) T[i] = 0; y[6] = T; }
    // 0x1c91831 vinsertps $0x20,0x40(%rsp),%xmm1,%xmm1
    { const u32 x = ld32((rsp + 0x40ull)); V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[1][i]; T[2] = x;  y[1] = T; }
    // 0x1c91839 vsubss %xmm3,%xmm6,%xmm3
    { const V8 S = y[3]; V8 T = y[6]; T[0] = fop(T[0], S[0], '-'); for (int i = 4; i < 8; ++i) T[i] = 0; y[3] = T; }
    // 0x1c9183d vsubss %xmm7,%xmm5,%xmm5
    { const V8 S = y[7]; V8 T = y[5]; T[0] = fop(T[0], S[0], '-'); for (int i = 4; i < 8; ++i) T[i] = 0; y[5] = T; }
    // 0x1c91841 vblendps $0xf,%ymm0,%ymm8,%ymm0
    { const V8 S = y[0]; V8 T{}; for (int i = 0; i < 8; ++i) T[i] = (15 >> i & 1) ? S[i] : y[8][i]; y[0] = T; }
    // 0x1c91847 vinsertps $0x20,%xmm8,%xmm0,%xmm6
    { const u32 x = y[8][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[0][i]; T[2] = x;  y[6] = T; }
    // 0x1c9184d vblendps $0xf,%ymm6,%ymm0,%ymm0
    { const V8 S = y[6]; V8 T{}; for (int i = 0; i < 8; ++i) T[i] = (15 >> i & 1) ? S[i] : y[0][i]; y[0] = T; }
    // 0x1c91853 vinsertps $0x30,%xmm13,%xmm0,%xmm2
    { const u32 x = y[13][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[0][i]; T[3] = x;  y[2] = T; }
    // 0x1c91859 vblendps $0xf,%ymm2,%ymm0,%ymm0
    { const V8 S = y[2]; V8 T{}; for (int i = 0; i < 8; ++i) T[i] = (15 >> i & 1) ? S[i] : y[0][i]; y[0] = T; }
    // 0x1c9185f vextractf128 $0x1,%ymm0,%xmm2
    { V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[0][4 + i]; y[2] = T; }
    // 0x1c91865 vblendps $0x1,%xmm4,%xmm2,%xmm2
    { const V8 S = y[4]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = (1 >> i & 1) ? S[i] : y[2][i]; y[2] = T; }
    // 0x1c9186b vinsertf128 $0x1,%xmm2,%ymm0,%ymm0
    { V8 T = y[0]; for (int i = 0; i < 4; ++i) T[4 + i] = y[2][i]; y[0] = T; }
    // 0x1c91871 vinsertps $0x10,%xmm8,%xmm2,%xmm2
    { const u32 x = y[8][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[2][i]; T[1] = x;  y[2] = T; }
    // 0x1c91877 vinsertf128 $0x1,%xmm2,%ymm0,%ymm0
    { V8 T = y[0]; for (int i = 0; i < 4; ++i) T[4 + i] = y[2][i]; y[0] = T; }
    // 0x1c9187d vinsertps $0x20,%xmm5,%xmm2,%xmm2
    { const u32 x = y[5][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[2][i]; T[2] = x;  y[2] = T; }
    // 0x1c91883 vinsertf128 $0x1,%xmm2,%ymm0,%ymm0
    { V8 T = y[0]; for (int i = 0; i < 4; ++i) T[4 + i] = y[2][i]; y[0] = T; }
    // 0x1c91889 vinsertps $0x30,%xmm8,%xmm2,%xmm2
    { const u32 x = y[8][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[2][i]; T[3] = x;  y[2] = T; }
    // 0x1c9188f vinsertf128 $0x1,%xmm2,%ymm0,%ymm0
    { V8 T = y[0]; for (int i = 0; i < 4; ++i) T[4 + i] = y[2][i]; y[0] = T; }
    // 0x1c91895 vmovddup %xmm14,%xmm2
    { V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[14][(i & 4) | (i & 1)]; y[2] = T; }
    // 0x1c9189a vinsertps $0x10,%xmm11,%xmm2,%xmm2
    { const u32 x = y[11][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[2][i]; T[1] = x;  y[2] = T; }
    // 0x1c918a0 vinsertps $0x30,%xmm3,%xmm2,%xmm2
    { const u32 x = y[3][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[2][i]; T[3] = x;  y[2] = T; }
    // 0x1c918a6 vinsertf128 $0x1,%xmm2,%ymm1,%ymm1
    { V8 T = y[1]; for (int i = 0; i < 4; ++i) T[4 + i] = y[2][i]; y[1] = T; }
    // 0x1c918ac vmulps %ymm1,%ymm0,%ymm8
    { const V8 S = y[1]; V8 T{}; for (int i = 0; i < 8; ++i) T[i] = fop(y[0][i], S[i], '*'); y[8] = T; }
    // 0x1c918b0 vmovaps 0x80(%rsp),%ymm0
    { V8 T{}; ld(T, (rsp + 0x80ull), 8); y[0] = T; }
L_1c918b9:;
    // 0x1c918b9 vmovups %ymm0,0x110(%r10)
    st(y[0], (r10 + 0x110ull), 8);
    // 0x1c918c2 vmovups %ymm8,0x130(%r10)
    st(y[8], (r10 + 0x130ull), 8);
    // 0x1c918cb vmovups 0xc0(%rdx),%ymm0
    { V8 T{}; ld(T, (rdx + 0xc0ull), 8); y[0] = T; }
    // 0x1c918d3 vmovups 0xe0(%rdx),%ymm1
    { V8 T{}; ld(T, (rdx + 0xe0ull), 8); y[1] = T; }
    // 0x1c918db vmovups %ymm1,0x1d0(%r10)
    st(y[1], (r10 + 0x1d0ull), 8);
    // 0x1c918e4 vmovups %ymm0,0x1b0(%r10)
    st(y[0], (r10 + 0x1b0ull), 8);
    // 0x1c918ed vmovss 0xdc(%rdx),%xmm4
    { V8 T{}; T[0] = ld32((rdx + 0xdcull)); y[4] = T; }
    // 0x1c918f5 vmovss 0xc8(%rdx),%xmm10
    { V8 T{}; T[0] = ld32((rdx + 0xc8ull)); y[10] = T; }
    // 0x1c918fd vmovss 0xcc(%rdx),%xmm2
    { V8 T{}; T[0] = ld32((rdx + 0xccull)); y[2] = T; }
    // 0x1c91905 vmovss 0xd8(%rdx),%xmm3
    { V8 T{}; T[0] = ld32((rdx + 0xd8ull)); y[3] = T; }
    // 0x1c9190d vmovss 0xec(%rdx),%xmm7
    { V8 T{}; T[0] = ld32((rdx + 0xecull)); y[7] = T; }
    // 0x1c91915 vmovss 0xe8(%rdx),%xmm5
    { V8 T{}; T[0] = ld32((rdx + 0xe8ull)); y[5] = T; }
    // 0x1c9191d vmovss 0xf8(%rdx),%xmm6
    { V8 T{}; T[0] = ld32((rdx + 0xf8ull)); y[6] = T; }
    // 0x1c91925 vmovss 0xfc(%rdx),%xmm11
    { V8 T{}; T[0] = ld32((rdx + 0xfcull)); y[11] = T; }
    // 0x1c9192d vmovss 0xe0(%rdx),%xmm12
    { V8 T{}; T[0] = ld32((rdx + 0xe0ull)); y[12] = T; }
    // 0x1c91935 vmulss %xmm10,%xmm4,%xmm0
    { const V8 S = y[10]; V8 T = y[4]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[0] = T; }
    // 0x1c9193a vmulss %xmm2,%xmm3,%xmm1
    { const V8 S = y[2]; V8 T = y[3]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[1] = T; }
    // 0x1c9193e vmovss %xmm2,0xc8(%rsp)
    st32((rsp + 0xc8ull), y[2][0]);
    // 0x1c91947 vmovss %xmm4,0xcc(%rsp)
    st32((rsp + 0xccull), y[4][0]);
    // 0x1c91950 vmovss %xmm5,0xd4(%rsp)
    st32((rsp + 0xd4ull), y[5][0]);
    // 0x1c91959 vmovss %xmm6,0xd0(%rsp)
    st32((rsp + 0xd0ull), y[6][0]);
    // 0x1c91962 vmovss %xmm7,0xc4(%rsp)
    st32((rsp + 0xc4ull), y[7][0]);
    // 0x1c9196b vmovss %xmm3,0xd8(%rsp)
    st32((rsp + 0xd8ull), y[3][0]);
    // 0x1c91974 vsubss %xmm1,%xmm0,%xmm8
    { const V8 S = y[1]; V8 T = y[0]; T[0] = fop(T[0], S[0], '-'); for (int i = 4; i < 8; ++i) T[i] = 0; y[8] = T; }
    // 0x1c91978 vmulss %xmm10,%xmm7,%xmm0
    { const V8 S = y[10]; V8 T = y[7]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[0] = T; }
    // 0x1c9197d vmulss %xmm2,%xmm5,%xmm1
    { const V8 S = y[2]; V8 T = y[5]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[1] = T; }
    // 0x1c91981 vsubss %xmm1,%xmm0,%xmm9
    { const V8 S = y[1]; V8 T = y[0]; T[0] = fop(T[0], S[0], '-'); for (int i = 4; i < 8; ++i) T[i] = 0; y[9] = T; }
    // 0x1c91985 vmulss %xmm2,%xmm6,%xmm1
    { const V8 S = y[2]; V8 T = y[6]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[1] = T; }
    // 0x1c91989 vmulss %xmm10,%xmm11,%xmm0
    { const V8 S = y[10]; V8 T = y[11]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[0] = T; }
    // 0x1c9198e vmulss %xmm4,%xmm5,%xmm2
    { const V8 S = y[4]; V8 T = y[5]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[2] = T; }
    // 0x1c91992 vmulss %xmm4,%xmm6,%xmm4
    { const V8 S = y[4]; V8 T = y[6]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[4] = T; }
    // 0x1c91996 vmovaps %xmm8,0xb0(%rsp)
    st(y[8], (rsp + 0xb0ull), 4);
    // 0x1c9199f vsubss %xmm1,%xmm0,%xmm1
    { const V8 S = y[1]; V8 T = y[0]; T[0] = fop(T[0], S[0], '-'); for (int i = 4; i < 8; ++i) T[i] = 0; y[1] = T; }
    // 0x1c919a3 vmulss %xmm3,%xmm7,%xmm0
    { const V8 S = y[3]; V8 T = y[7]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[0] = T; }
    // 0x1c919a7 vmovaps %xmm9,0x80(%rsp)
    st(y[9], (rsp + 0x80ull), 4);
    // 0x1c919b0 vsubss %xmm2,%xmm0,%xmm13
    { const V8 S = y[2]; V8 T = y[0]; T[0] = fop(T[0], S[0], '-'); for (int i = 4; i < 8; ++i) T[i] = 0; y[13] = T; }
    // 0x1c919b4 vmulss %xmm3,%xmm11,%xmm2
    { const V8 S = y[3]; V8 T = y[11]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[2] = T; }
    // 0x1c919b8 vsubss %xmm4,%xmm2,%xmm14
    { const V8 S = y[4]; V8 T = y[2]; T[0] = fop(T[0], S[0], '-'); for (int i = 4; i < 8; ++i) T[i] = 0; y[14] = T; }
    // 0x1c919bc vmulss %xmm7,%xmm6,%xmm4
    { const V8 S = y[7]; V8 T = y[6]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[4] = T; }
    // 0x1c919c0 vmulss %xmm5,%xmm11,%xmm2
    { const V8 S = y[5]; V8 T = y[11]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[2] = T; }
    // 0x1c919c4 vmovss 0xc4(%rdx),%xmm6
    { V8 T{}; T[0] = ld32((rdx + 0xc4ull)); y[6] = T; }
    // 0x1c919cc vmovss 0xf4(%rdx),%xmm5
    { V8 T{}; T[0] = ld32((rdx + 0xf4ull)); y[5] = T; }
    // 0x1c919d4 vmovss 0xd4(%rdx),%xmm7
    { V8 T{}; T[0] = ld32((rdx + 0xd4ull)); y[7] = T; }
    // 0x1c919dc vsubss %xmm4,%xmm2,%xmm15
    { const V8 S = y[4]; V8 T = y[2]; T[0] = fop(T[0], S[0], '-'); for (int i = 4; i < 8; ++i) T[i] = 0; y[15] = T; }
    // 0x1c919e0 vinsertps $0x10,%xmm6,%xmm5,%xmm2
    { const u32 x = y[6][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[5][i]; T[1] = x;  y[2] = T; }
    // 0x1c919e6 vinsertps $0x10,%xmm15,%xmm13,%xmm4
    { const u32 x = y[15][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[13][i]; T[1] = x;  y[4] = T; }
    // 0x1c919ec vinsertps $0x10,%xmm9,%xmm15,%xmm0
    { const u32 x = y[9][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[15][i]; T[1] = x;  y[0] = T; }
    // 0x1c919f2 vinsertps $0x20,%xmm6,%xmm2,%xmm2
    { const u32 x = y[6][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[2][i]; T[2] = x;  y[2] = T; }
    // 0x1c919f8 vinsertps $0x20,%xmm14,%xmm4,%xmm4
    { const u32 x = y[14][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[4][i]; T[2] = x;  y[4] = T; }
    // 0x1c919fe vinsertps $0x20,%xmm8,%xmm0,%xmm0
    { const u32 x = y[8][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[0][i]; T[2] = x;  y[0] = T; }
    // 0x1c91a04 vinsertps $0x30,%xmm6,%xmm2,%xmm2
    { const u32 x = y[6][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[2][i]; T[3] = x;  y[2] = T; }
    // 0x1c91a0a vinsertps $0x30,%xmm13,%xmm4,%xmm4
    { const u32 x = y[13][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[4][i]; T[3] = x;  y[4] = T; }
    // 0x1c91a10 vinsertps $0x30,%xmm8,%xmm0,%xmm0
    { const u32 x = y[8][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[0][i]; T[3] = x;  y[0] = T; }
    // 0x1c91a16 vmovss 0xd0(%rdx),%xmm8
    { V8 T{}; T[0] = ld32((rdx + 0xd0ull)); y[8] = T; }
    // 0x1c91a1e vmulps %xmm4,%xmm2,%xmm2
    { const V8 S = y[4]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = fop(y[2][i], S[i], '*'); y[2] = T; }
    // 0x1c91a22 vinsertps $0x10,%xmm1,%xmm14,%xmm4
    { const u32 x = y[1][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[14][i]; T[1] = x;  y[4] = T; }
    // 0x1c91a28 vinsertps $0x20,%xmm1,%xmm4,%xmm1
    { const u32 x = y[1][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[4][i]; T[2] = x;  y[1] = T; }
    // 0x1c91a2e vinsertps $0x10,%xmm5,%xmm7,%xmm4
    { const u32 x = y[5][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[7][i]; T[1] = x;  y[4] = T; }
    // 0x1c91a34 vinsertps $0x20,%xmm5,%xmm4,%xmm3
    { const u32 x = y[5][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[4][i]; T[2] = x;  y[3] = T; }
    // 0x1c91a3a vmovss 0xe4(%rdx),%xmm4
    { V8 T{}; T[0] = ld32((rdx + 0xe4ull)); y[4] = T; }
    // 0x1c91a42 vinsertps $0x30,%xmm9,%xmm1,%xmm1
    { const u32 x = y[9][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[1][i]; T[3] = x;  y[1] = T; }
    // 0x1c91a48 vmovss 0xf0(%rdx),%xmm9
    { V8 T{}; T[0] = ld32((rdx + 0xf0ull)); y[9] = T; }
    // 0x1c91a50 vmovaps %xmm1,0x40(%rsp)
    st(y[1], (rsp + 0x40ull), 4);
    // 0x1c91a56 vinsertps $0x30,%xmm4,%xmm3,%xmm3
    { const u32 x = y[4][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[3][i]; T[3] = x;  y[3] = T; }
    // 0x1c91a5c vmulps %xmm0,%xmm3,%xmm0
    { const V8 S = y[0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = fop(y[3][i], S[i], '*'); y[0] = T; }
    // 0x1c91a60 vinsertps $0x10,%xmm4,%xmm4,%xmm3
    { const u32 x = y[4][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[4][i]; T[1] = x;  y[3] = T; }
    // 0x1c91a66 vinsertps $0x20,%xmm7,%xmm3,%xmm3
    { const u32 x = y[7][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[3][i]; T[2] = x;  y[3] = T; }
    // 0x1c91a6c vinsertps $0x30,%xmm7,%xmm3,%xmm3
    { const u32 x = y[7][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[3][i]; T[3] = x;  y[3] = T; }
    // 0x1c91a72 vmulps %xmm1,%xmm3,%xmm1
    { const V8 S = y[1]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = fop(y[3][i], S[i], '*'); y[1] = T; }
    // 0x1c91a76 vsubps %xmm1,%xmm0,%xmm0
    { const V8 S = y[1]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = fop(y[0][i], S[i], '-'); y[0] = T; }
    // 0x1c91a7a vaddps %xmm2,%xmm0,%xmm0
    { const V8 S = y[2]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = fop(y[0][i], S[i], '+'); y[0] = T; }
    // 0x1c91a7e vinsertps $0x10,%xmm9,%xmm12,%xmm2
    { const u32 x = y[9][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[12][i]; T[1] = x;  y[2] = T; }
    // 0x1c91a84 vpermilpd $0x1,%xmm0,%xmm1
    { V8 T{}; for (int q = 0; q < 2; ++q) { const int k = (q & 2) + (1 >> q & 1); T[2 * q] = y[0][2 * k]; T[2 * q + 1] = y[0][2 * k + 1]; } y[1] = T; }
    // 0x1c91a8a vmovaps %ymm0,0x60(%rsp)
    st(y[0], (rsp + 0x60ull), 8);
    // 0x1c91a90 vmulps %xmm2,%xmm1,%xmm2
    { const V8 S = y[2]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = fop(y[1][i], S[i], '*'); y[2] = T; }
    // 0x1c91a94 vmovss 0xc0(%rdx),%xmm1
    { V8 T{}; T[0] = ld32((rdx + 0xc0ull)); y[1] = T; }
    // 0x1c91a9c vinsertps $0x10,%xmm8,%xmm1,%xmm3
    { const u32 x = y[8][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[1][i]; T[1] = x;  y[3] = T; }
    // 0x1c91aa2 vmulps %xmm3,%xmm0,%xmm3
    { const V8 S = y[3]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = fop(y[0][i], S[i], '*'); y[3] = T; }
    // 0x1c91aa6 vaddps %xmm3,%xmm2,%xmm3
    { const V8 S = y[3]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = fop(y[2][i], S[i], '+'); y[3] = T; }
    // 0x1c91aaa vmovshdup %xmm3,%xmm0
    { V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[3][i | 1]; y[0] = T; }
    // 0x1c91aae vsubss %xmm0,%xmm3,%xmm2
    { const V8 S = y[0]; V8 T = y[3]; T[0] = fop(T[0], S[0], '-'); for (int i = 4; i < 8; ++i) T[i] = 0; y[2] = T; }
    // 0x1c91ab2 vsubss %xmm3,%xmm0,%xmm0
    { const V8 S = y[3]; V8 T = y[0]; T[0] = fop(T[0], S[0], '-'); for (int i = 4; i < 8; ++i) T[i] = 0; y[0] = T; }
    // 0x1c91ab6 vxorps %xmm3,%xmm3,%xmm3
    { const V8 S = y[3]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[3][i] ^ S[i]; y[3] = T; }
    // 0x1c91aba vcmpltss %xmm2,%xmm3,%xmm3
    { V8 T = y[3]; T[0] = flt(y[3][0], y[2][0]) ? 0xffffffffu : 0u; for (int i = 4; i < 8; ++i) T[i] = 0; y[3] = T; }
    // 0x1c91abf vblendvps %xmm3,%xmm2,%xmm0,%xmm0
    { V8 T{}; for (int i = 0; i < 4; ++i) T[i] = (y[3][i] >> 31) ? y[2][i] : y[0][i]; y[0] = T; }
    // 0x1c91ac5 vucomiss 0x85fad3(%rip),%xmm0
    { const float A = F(y[0][0]), B = F(ld32(G(0x24f15a0))); const bool un = A != A || B != B; zf = un || A == B; cf = un || A < B; }
    // 0x1c91acd jbe    0x1c91e03
    if (cf || zf) goto L_1c91e03;
    // 0x1c91ad3 vmulss %xmm1,%xmm7,%xmm0
    { const V8 S = y[1]; V8 T = y[7]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[0] = T; }
    // 0x1c91ad7 vmulss %xmm8,%xmm6,%xmm3
    { const V8 S = y[8]; V8 T = y[6]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[3] = T; }
    // 0x1c91adc vmovss %xmm10,0x30(%rsp)
    st32((rsp + 0x30ull), y[10][0]);
    // 0x1c91ae2 vsubss %xmm3,%xmm0,%xmm0
    { const V8 S = y[3]; V8 T = y[0]; T[0] = fop(T[0], S[0], '-'); for (int i = 4; i < 8; ++i) T[i] = 0; y[0] = T; }
    // 0x1c91ae6 vmulss %xmm6,%xmm12,%xmm3
    { const V8 S = y[6]; V8 T = y[12]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[3] = T; }
    // 0x1c91aea vmovss %xmm0,0xe0(%rsp)
    st32((rsp + 0xe0ull), y[0][0]);
    // 0x1c91af3 vmulss %xmm1,%xmm4,%xmm0
    { const V8 S = y[1]; V8 T = y[4]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[0] = T; }
    // 0x1c91af7 vsubss %xmm3,%xmm0,%xmm0
    { const V8 S = y[3]; V8 T = y[0]; T[0] = fop(T[0], S[0], '-'); for (int i = 4; i < 8; ++i) T[i] = 0; y[0] = T; }
    // 0x1c91afb vmulss %xmm1,%xmm5,%xmm3
    { const V8 S = y[1]; V8 T = y[5]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[3] = T; }
    // 0x1c91aff vmovss %xmm0,0x2c(%rsp)
    st32((rsp + 0x2cull), y[0][0]);
    // 0x1c91b05 vmulss %xmm6,%xmm9,%xmm0
    { const V8 S = y[6]; V8 T = y[9]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[0] = T; }
    // 0x1c91b09 vsubss %xmm0,%xmm3,%xmm0
    { const V8 S = y[0]; V8 T = y[3]; T[0] = fop(T[0], S[0], '-'); for (int i = 4; i < 8; ++i) T[i] = 0; y[0] = T; }
    // 0x1c91b0d vmulss %xmm7,%xmm12,%xmm3
    { const V8 S = y[7]; V8 T = y[12]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[3] = T; }
    // 0x1c91b11 vmovss %xmm0,0x28(%rsp)
    st32((rsp + 0x28ull), y[0][0]);
    // 0x1c91b17 vmulss %xmm4,%xmm8,%xmm0
    { const V8 S = y[4]; V8 T = y[8]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[0] = T; }
    // 0x1c91b1b vsubss %xmm3,%xmm0,%xmm0
    { const V8 S = y[3]; V8 T = y[0]; T[0] = fop(T[0], S[0], '-'); for (int i = 4; i < 8; ++i) T[i] = 0; y[0] = T; }
    // 0x1c91b1f vmulss %xmm5,%xmm8,%xmm3
    { const V8 S = y[5]; V8 T = y[8]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[3] = T; }
    // 0x1c91b23 vmovss %xmm0,0x24(%rsp)
    st32((rsp + 0x24ull), y[0][0]);
    // 0x1c91b29 vmulss %xmm7,%xmm9,%xmm0
    { const V8 S = y[7]; V8 T = y[9]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[0] = T; }
    // 0x1c91b2d vmovss 0xc8(%rsp),%xmm7
    { V8 T{}; T[0] = ld32((rsp + 0xc8ull)); y[7] = T; }
    // 0x1c91b36 vsubss %xmm0,%xmm3,%xmm6
    { const V8 S = y[0]; V8 T = y[3]; T[0] = fop(T[0], S[0], '-'); for (int i = 4; i < 8; ++i) T[i] = 0; y[6] = T; }
    // 0x1c91b3a vmulss %xmm4,%xmm9,%xmm3
    { const V8 S = y[4]; V8 T = y[9]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[3] = T; }
    // 0x1c91b3e vmulss %xmm5,%xmm12,%xmm0
    { const V8 S = y[5]; V8 T = y[12]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[0] = T; }
    // 0x1c91b42 vmovss 0xd0(%rsp),%xmm4
    { V8 T{}; T[0] = ld32((rsp + 0xd0ull)); y[4] = T; }
    // 0x1c91b4b vsubss %xmm3,%xmm0,%xmm5
    { const V8 S = y[3]; V8 T = y[0]; T[0] = fop(T[0], S[0], '-'); for (int i = 4; i < 8; ++i) T[i] = 0; y[5] = T; }
    // 0x1c91b4f vmovss 0x85fa4d(%rip),%xmm0
    { V8 T{}; T[0] = ld32(G(0x24f15a4)); y[0] = T; }
    // 0x1c91b57 vmovaps 0xb0(%rsp),%xmm3
    { V8 T{}; ld(T, (rsp + 0xb0ull), 4); y[3] = T; }
    // 0x1c91b60 vdivss %xmm2,%xmm0,%xmm10
    { const V8 S = y[2]; V8 T = y[0]; T[0] = fop(T[0], S[0], '/'); for (int i = 4; i < 8; ++i) T[i] = 0; y[10] = T; }
    // 0x1c91b64 vinsertps $0x10,%xmm1,%xmm8,%xmm0
    { const u32 x = y[1][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[8][i]; T[1] = x;  y[0] = T; }
    // 0x1c91b6a vinsertps $0x10,0x80(%rsp),%xmm13,%xmm2
    { const u32 x = ld32((rsp + 0x80ull)); V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[13][i]; T[1] = x;  y[2] = T; }
    // 0x1c91b75 vinsertps $0x20,%xmm1,%xmm0,%xmm0
    { const u32 x = y[1][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[0][i]; T[2] = x;  y[0] = T; }
    // 0x1c91b7b vinsertps $0x30,%xmm1,%xmm0,%xmm0
    { const u32 x = y[1][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[0][i]; T[3] = x;  y[0] = T; }
    // 0x1c91b81 vinsertps $0x10,%xmm15,%xmm15,%xmm1
    { const u32 x = y[15][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[15][i]; T[1] = x;  y[1] = T; }
    // 0x1c91b87 vmovss 0xcc(%rsp),%xmm15
    { V8 T{}; T[0] = ld32((rsp + 0xccull)); y[15] = T; }
    // 0x1c91b90 vinsertps $0x20,%xmm14,%xmm1,%xmm1
    { const u32 x = y[14][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[1][i]; T[2] = x;  y[1] = T; }
    // 0x1c91b96 vmovss 0x24(%rsp),%xmm14
    { V8 T{}; T[0] = ld32((rsp + 0x24ull)); y[14] = T; }
    // 0x1c91b9c vinsertps $0x30,%xmm13,%xmm1,%xmm1
    { const u32 x = y[13][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[1][i]; T[3] = x;  y[1] = T; }
    // 0x1c91ba2 vmulps %xmm1,%xmm0,%xmm0
    { const V8 S = y[1]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = fop(y[0][i], S[i], '*'); y[0] = T; }
    // 0x1c91ba6 vinsertps $0x10,%xmm12,%xmm12,%xmm1
    { const u32 x = y[12][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[12][i]; T[1] = x;  y[1] = T; }
    // 0x1c91bac vinsertps $0x20,%xmm8,%xmm1,%xmm1
    { const u32 x = y[8][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[1][i]; T[2] = x;  y[1] = T; }
    // 0x1c91bb2 vinsertps $0x20,%xmm3,%xmm2,%xmm2
    { const u32 x = y[3][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[2][i]; T[2] = x;  y[2] = T; }
    // 0x1c91bb8 vinsertps $0x30,%xmm8,%xmm1,%xmm1
    { const u32 x = y[8][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[1][i]; T[3] = x;  y[1] = T; }
    // 0x1c91bbe vmulps 0x40(%rsp),%xmm1,%xmm1
    { V8 S{}; ld(S, (rsp + 0x40ull), 4); V8 T{}; for (int i = 0; i < 4; ++i) T[i] = fop(y[1][i], S[i], '*'); y[1] = T; }
    // 0x1c91bc4 vinsertps $0x30,%xmm3,%xmm2,%xmm2
    { const u32 x = y[3][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[2][i]; T[3] = x;  y[2] = T; }
    // 0x1c91bca vmovaps %xmm6,%xmm8
    { V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[6][i]; y[8] = T; }
    // 0x1c91bce vsubps %xmm1,%xmm0,%xmm0
    { const V8 S = y[1]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = fop(y[0][i], S[i], '-'); y[0] = T; }
    // 0x1c91bd2 vinsertps $0x10,%xmm9,%xmm9,%xmm1
    { const u32 x = y[9][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[9][i]; T[1] = x;  y[1] = T; }
    // 0x1c91bd8 vinsertps $0x20,%xmm9,%xmm1,%xmm1
    { const u32 x = y[9][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[1][i]; T[2] = x;  y[1] = T; }
    // 0x1c91bde vmovss 0xc4(%rsp),%xmm9
    { V8 T{}; T[0] = ld32((rsp + 0xc4ull)); y[9] = T; }
    // 0x1c91be7 vxorps 0x892521(%rip),%xmm10,%xmm13
    { V8 S{}; ld(S, G(0x2524110), 4); V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[10][i] ^ S[i]; y[13] = T; }
    // 0x1c91bef vinsertps $0x30,%xmm12,%xmm1,%xmm1
    { const u32 x = y[12][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[1][i]; T[3] = x;  y[1] = T; }
    // 0x1c91bf5 vmovss 0x28(%rsp),%xmm12
    { V8 T{}; T[0] = ld32((rsp + 0x28ull)); y[12] = T; }
    // 0x1c91bfb vmulps %xmm2,%xmm1,%xmm1
    { const V8 S = y[2]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = fop(y[1][i], S[i], '*'); y[1] = T; }
    // 0x1c91bff vaddps %xmm1,%xmm0,%xmm0
    { const V8 S = y[1]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = fop(y[0][i], S[i], '+'); y[0] = T; }
    // 0x1c91c03 vmovaps 0x60(%rsp),%ymm1
    { V8 T{}; ld(T, (rsp + 0x60ull), 8); y[1] = T; }
    // 0x1c91c09 vinsertps $0x10,%xmm13,%xmm10,%xmm2
    { const u32 x = y[13][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[10][i]; T[1] = x;  y[2] = T; }
    // 0x1c91c0f vinsertf128 $0x1,%xmm0,%ymm1,%ymm0
    { V8 T = y[1]; for (int i = 0; i < 4; ++i) T[4 + i] = y[0][i]; y[0] = T; }
    // 0x1c91c15 vmovss 0x2c(%rsp),%xmm1
    { V8 T{}; T[0] = ld32((rsp + 0x2cull)); y[1] = T; }
    // 0x1c91c1b vblendps $0xf,%ymm2,%ymm10,%ymm2
    { const V8 S = y[2]; V8 T{}; for (int i = 0; i < 8; ++i) T[i] = (15 >> i & 1) ? S[i] : y[10][i]; y[2] = T; }
    // 0x1c91c21 vinsertps $0x20,%xmm10,%xmm2,%xmm3
    { const u32 x = y[10][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[2][i]; T[2] = x;  y[3] = T; }
    // 0x1c91c27 vblendps $0xf,%ymm3,%ymm2,%ymm2
    { const V8 S = y[3]; V8 T{}; for (int i = 0; i < 8; ++i) T[i] = (15 >> i & 1) ? S[i] : y[2][i]; y[2] = T; }
    // 0x1c91c2d vinsertps $0x30,%xmm13,%xmm2,%xmm3
    { const u32 x = y[13][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[2][i]; T[3] = x;  y[3] = T; }
    // 0x1c91c33 vblendps $0xf,%ymm3,%ymm2,%ymm2
    { const V8 S = y[3]; V8 T{}; for (int i = 0; i < 8; ++i) T[i] = (15 >> i & 1) ? S[i] : y[2][i]; y[2] = T; }
    // 0x1c91c39 vextractf128 $0x1,%ymm2,%xmm3
    { V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[2][4 + i]; y[3] = T; }
    // 0x1c91c3f vblendps $0x1,%xmm13,%xmm3,%xmm3
    { const V8 S = y[13]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = (1 >> i & 1) ? S[i] : y[3][i]; y[3] = T; }
    // 0x1c91c45 vinsertf128 $0x1,%xmm3,%ymm2,%ymm2
    { V8 T = y[2]; for (int i = 0; i < 4; ++i) T[4 + i] = y[3][i]; y[2] = T; }
    // 0x1c91c4b vinsertps $0x10,%xmm10,%xmm3,%xmm3
    { const u32 x = y[10][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[3][i]; T[1] = x;  y[3] = T; }
    // 0x1c91c51 vinsertf128 $0x1,%xmm3,%ymm2,%ymm2
    { V8 T = y[2]; for (int i = 0; i < 4; ++i) T[4 + i] = y[3][i]; y[2] = T; }
    // 0x1c91c57 vinsertps $0x20,%xmm13,%xmm3,%xmm3
    { const u32 x = y[13][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[3][i]; T[2] = x;  y[3] = T; }
    // 0x1c91c5d vinsertf128 $0x1,%xmm3,%ymm2,%ymm2
    { V8 T = y[2]; for (int i = 0; i < 4; ++i) T[4 + i] = y[3][i]; y[2] = T; }
    // 0x1c91c63 vinsertps $0x30,%xmm10,%xmm3,%xmm3
    { const u32 x = y[10][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[3][i]; T[3] = x;  y[3] = T; }
    // 0x1c91c69 vinsertf128 $0x1,%xmm3,%ymm2,%ymm2
    { V8 T = y[2]; for (int i = 0; i < 4; ++i) T[4 + i] = y[3][i]; y[2] = T; }
    // 0x1c91c6f vmulss %xmm7,%xmm8,%xmm3
    { const V8 S = y[7]; V8 T = y[8]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[3] = T; }
    // 0x1c91c73 vmulps %ymm0,%ymm2,%ymm0
    { const V8 S = y[0]; V8 T{}; for (int i = 0; i < 8; ++i) T[i] = fop(y[2][i], S[i], '*'); y[0] = T; }
    // 0x1c91c77 vmulss %xmm11,%xmm14,%xmm2
    { const V8 S = y[11]; V8 T = y[14]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[2] = T; }
    // 0x1c91c7c vmovaps %ymm0,0x100(%rsp)
    st(y[0], (rsp + 0x100ull), 8);
    // 0x1c91c85 vmulss %xmm15,%xmm5,%xmm0
    { const V8 S = y[15]; V8 T = y[5]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[0] = T; }
    // 0x1c91c8a vaddss %xmm2,%xmm0,%xmm0
    { const V8 S = y[2]; V8 T = y[0]; T[0] = fop(T[0], S[0], '+'); for (int i = 4; i < 8; ++i) T[i] = 0; y[0] = T; }
    // 0x1c91c8e vmulss %xmm9,%xmm8,%xmm2
    { const V8 S = y[9]; V8 T = y[8]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[2] = T; }
    // 0x1c91c93 vsubss %xmm2,%xmm0,%xmm0
    { const V8 S = y[2]; V8 T = y[0]; T[0] = fop(T[0], S[0], '-'); for (int i = 4; i < 8; ++i) T[i] = 0; y[0] = T; }
    // 0x1c91c97 vmulss %xmm11,%xmm1,%xmm2
    { const V8 S = y[11]; V8 T = y[1]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[2] = T; }
    // 0x1c91c9c vmovaps %xmm0,0xb0(%rsp)
    st(y[0], (rsp + 0xb0ull), 4);
    // 0x1c91ca5 vmulss %xmm7,%xmm5,%xmm0
    { const V8 S = y[7]; V8 T = y[5]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[0] = T; }
    // 0x1c91ca9 vaddss %xmm2,%xmm0,%xmm0
    { const V8 S = y[2]; V8 T = y[0]; T[0] = fop(T[0], S[0], '+'); for (int i = 4; i < 8; ++i) T[i] = 0; y[0] = T; }
    // 0x1c91cad vmulss %xmm9,%xmm12,%xmm2
    { const V8 S = y[9]; V8 T = y[12]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[2] = T; }
    // 0x1c91cb2 vsubss %xmm2,%xmm0,%xmm0
    { const V8 S = y[2]; V8 T = y[0]; T[0] = fop(T[0], S[0], '-'); for (int i = 4; i < 8; ++i) T[i] = 0; y[0] = T; }
    // 0x1c91cb6 vmovaps %xmm0,0x60(%rsp)
    st(y[0], (rsp + 0x60ull), 4);
    // 0x1c91cbc vmovss 0xe0(%rsp),%xmm0
    { V8 T{}; T[0] = ld32((rsp + 0xe0ull)); y[0] = T; }
    // 0x1c91cc5 vmulss %xmm11,%xmm0,%xmm2
    { const V8 S = y[11]; V8 T = y[0]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[2] = T; }
    // 0x1c91cca vmulss %xmm9,%xmm0,%xmm6
    { const V8 S = y[9]; V8 T = y[0]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[6] = T; }
    // 0x1c91ccf vmovaps %xmm14,%xmm11
    { V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[14][i]; y[11] = T; }
    // 0x1c91cd4 vaddss %xmm2,%xmm3,%xmm2
    { const V8 S = y[2]; V8 T = y[3]; T[0] = fop(T[0], S[0], '+'); for (int i = 4; i < 8; ++i) T[i] = 0; y[2] = T; }
    // 0x1c91cd8 vmulss %xmm15,%xmm12,%xmm3
    { const V8 S = y[15]; V8 T = y[12]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[3] = T; }
    // 0x1c91cdd vsubss %xmm3,%xmm2,%xmm2
    { const V8 S = y[3]; V8 T = y[2]; T[0] = fop(T[0], S[0], '-'); for (int i = 4; i < 8; ++i) T[i] = 0; y[2] = T; }
    // 0x1c91ce1 vmovss 0xd8(%rsp),%xmm3
    { V8 T{}; T[0] = ld32((rsp + 0xd8ull)); y[3] = T; }
    // 0x1c91cea vmovaps %xmm2,0x80(%rsp)
    st(y[2], (rsp + 0x80ull), 4);
    // 0x1c91cf3 vmulss %xmm7,%xmm14,%xmm2
    { const V8 S = y[7]; V8 T = y[14]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[2] = T; }
    // 0x1c91cf7 vmovaps %xmm0,%xmm14
    { V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[0][i]; y[14] = T; }
    // 0x1c91cfb vmulss %xmm4,%xmm11,%xmm7
    { const V8 S = y[4]; V8 T = y[11]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[7] = T; }
    // 0x1c91cff vmovss 0x30(%rsp),%xmm0
    { V8 T{}; T[0] = ld32((rsp + 0x30ull)); y[0] = T; }
    // 0x1c91d05 vaddss %xmm6,%xmm2,%xmm2
    { const V8 S = y[6]; V8 T = y[2]; T[0] = fop(T[0], S[0], '+'); for (int i = 4; i < 8; ++i) T[i] = 0; y[2] = T; }
    // 0x1c91d09 vmulss %xmm15,%xmm1,%xmm6
    { const V8 S = y[15]; V8 T = y[1]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[6] = T; }
    // 0x1c91d0e vsubss %xmm6,%xmm2,%xmm9
    { const V8 S = y[6]; V8 T = y[2]; T[0] = fop(T[0], S[0], '-'); for (int i = 4; i < 8; ++i) T[i] = 0; y[9] = T; }
    // 0x1c91d12 vmovss 0xd4(%rsp),%xmm2
    { V8 T{}; T[0] = ld32((rsp + 0xd4ull)); y[2] = T; }
    // 0x1c91d1b vmulss %xmm3,%xmm5,%xmm6
    { const V8 S = y[3]; V8 T = y[5]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[6] = T; }
    // 0x1c91d1f vmulss %xmm0,%xmm5,%xmm5
    { const V8 S = y[0]; V8 T = y[5]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[5] = T; }
    // 0x1c91d23 vaddss %xmm7,%xmm6,%xmm6
    { const V8 S = y[7]; V8 T = y[6]; T[0] = fop(T[0], S[0], '+'); for (int i = 4; i < 8; ++i) T[i] = 0; y[6] = T; }
    // 0x1c91d27 vmulss %xmm2,%xmm8,%xmm7
    { const V8 S = y[2]; V8 T = y[8]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[7] = T; }
    // 0x1c91d2b vsubss %xmm7,%xmm6,%xmm6
    { const V8 S = y[7]; V8 T = y[6]; T[0] = fop(T[0], S[0], '-'); for (int i = 4; i < 8; ++i) T[i] = 0; y[6] = T; }
    // 0x1c91d2f vmulss %xmm4,%xmm1,%xmm7
    { const V8 S = y[4]; V8 T = y[1]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[7] = T; }
    // 0x1c91d33 vmulss %xmm4,%xmm14,%xmm4
    { const V8 S = y[4]; V8 T = y[14]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[4] = T; }
    // 0x1c91d37 vaddss %xmm7,%xmm5,%xmm5
    { const V8 S = y[7]; V8 T = y[5]; T[0] = fop(T[0], S[0], '+'); for (int i = 4; i < 8; ++i) T[i] = 0; y[5] = T; }
    // 0x1c91d3b vmulss %xmm2,%xmm12,%xmm7
    { const V8 S = y[2]; V8 T = y[12]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[7] = T; }
    // 0x1c91d3f vsubss %xmm7,%xmm5,%xmm15
    { const V8 S = y[7]; V8 T = y[5]; T[0] = fop(T[0], S[0], '-'); for (int i = 4; i < 8; ++i) T[i] = 0; y[15] = T; }
    // 0x1c91d43 vmulss %xmm0,%xmm8,%xmm7
    { const V8 S = y[0]; V8 T = y[8]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[7] = T; }
    // 0x1c91d47 vmulss %xmm0,%xmm11,%xmm8
    { const V8 S = y[0]; V8 T = y[11]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[8] = T; }
    // 0x1c91d4b vinsertps $0x10,0x60(%rsp),%xmm10,%xmm0
    { const u32 x = ld32((rsp + 0x60ull)); V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[10][i]; T[1] = x;  y[0] = T; }
    // 0x1c91d53 vmulss %xmm2,%xmm14,%xmm5
    { const V8 S = y[2]; V8 T = y[14]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[5] = T; }
    // 0x1c91d57 vaddss %xmm5,%xmm8,%xmm5
    { const V8 S = y[5]; V8 T = y[8]; T[0] = fop(T[0], S[0], '+'); for (int i = 4; i < 8; ++i) T[i] = 0; y[5] = T; }
    // 0x1c91d5b vaddss %xmm4,%xmm7,%xmm4
    { const V8 S = y[4]; V8 T = y[7]; T[0] = fop(T[0], S[0], '+'); for (int i = 4; i < 8; ++i) T[i] = 0; y[4] = T; }
    // 0x1c91d5f vmulss %xmm3,%xmm12,%xmm7
    { const V8 S = y[3]; V8 T = y[12]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[7] = T; }
    // 0x1c91d63 vmulss %xmm3,%xmm1,%xmm3
    { const V8 S = y[3]; V8 T = y[1]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[3] = T; }
    // 0x1c91d67 vpermilps $0x20,%xmm13,%xmm1
    { V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[13][(i & 4) + (32 >> (2 * (i & 3)) & 3)]; y[1] = T; }
    // 0x1c91d6d vblendps $0x1,0xb0(%rsp),%xmm1,%xmm1
    { V8 S{}; ld(S, (rsp + 0xb0ull), 4); V8 T{}; for (int i = 0; i < 4; ++i) T[i] = (1 >> i & 1) ? S[i] : y[1][i]; y[1] = T; }
    // 0x1c91d78 vsubss %xmm3,%xmm5,%xmm3
    { const V8 S = y[3]; V8 T = y[5]; T[0] = fop(T[0], S[0], '-'); for (int i = 4; i < 8; ++i) T[i] = 0; y[3] = T; }
    // 0x1c91d7c vsubss %xmm7,%xmm4,%xmm4
    { const V8 S = y[7]; V8 T = y[4]; T[0] = fop(T[0], S[0], '-'); for (int i = 4; i < 8; ++i) T[i] = 0; y[4] = T; }
    // 0x1c91d80 vinsertps $0x20,0x80(%rsp),%xmm1,%xmm1
    { const u32 x = ld32((rsp + 0x80ull)); V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[1][i]; T[2] = x;  y[1] = T; }
    // 0x1c91d8b vblendps $0xf,%ymm0,%ymm10,%ymm0
    { const V8 S = y[0]; V8 T{}; for (int i = 0; i < 8; ++i) T[i] = (15 >> i & 1) ? S[i] : y[10][i]; y[0] = T; }
    // 0x1c91d91 vinsertps $0x20,%xmm10,%xmm0,%xmm5
    { const u32 x = y[10][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[0][i]; T[2] = x;  y[5] = T; }
    // 0x1c91d97 vblendps $0xf,%ymm5,%ymm0,%ymm0
    { const V8 S = y[5]; V8 T{}; for (int i = 0; i < 8; ++i) T[i] = (15 >> i & 1) ? S[i] : y[0][i]; y[0] = T; }
    // 0x1c91d9d vinsertps $0x30,%xmm9,%xmm0,%xmm2
    { const u32 x = y[9][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[0][i]; T[3] = x;  y[2] = T; }
    // 0x1c91da3 vblendps $0xf,%ymm2,%ymm0,%ymm0
    { const V8 S = y[2]; V8 T{}; for (int i = 0; i < 8; ++i) T[i] = (15 >> i & 1) ? S[i] : y[0][i]; y[0] = T; }
    // 0x1c91da9 vextractf128 $0x1,%ymm0,%xmm2
    { V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[0][4 + i]; y[2] = T; }
    // 0x1c91daf vblendps $0x1,%xmm6,%xmm2,%xmm2
    { const V8 S = y[6]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = (1 >> i & 1) ? S[i] : y[2][i]; y[2] = T; }
    // 0x1c91db5 vinsertf128 $0x1,%xmm2,%ymm0,%ymm0
    { V8 T = y[0]; for (int i = 0; i < 4; ++i) T[4 + i] = y[2][i]; y[0] = T; }
    // 0x1c91dbb vinsertps $0x10,%xmm10,%xmm2,%xmm2
    { const u32 x = y[10][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[2][i]; T[1] = x;  y[2] = T; }
    // 0x1c91dc1 vinsertf128 $0x1,%xmm2,%ymm0,%ymm0
    { V8 T = y[0]; for (int i = 0; i < 4; ++i) T[4 + i] = y[2][i]; y[0] = T; }
    // 0x1c91dc7 vinsertps $0x20,%xmm4,%xmm2,%xmm2
    { const u32 x = y[4][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[2][i]; T[2] = x;  y[2] = T; }
    // 0x1c91dcd vinsertf128 $0x1,%xmm2,%ymm0,%ymm0
    { V8 T = y[0]; for (int i = 0; i < 4; ++i) T[4 + i] = y[2][i]; y[0] = T; }
    // 0x1c91dd3 vinsertps $0x30,%xmm10,%xmm2,%xmm2
    { const u32 x = y[10][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[2][i]; T[3] = x;  y[2] = T; }
    // 0x1c91dd9 vinsertf128 $0x1,%xmm2,%ymm0,%ymm0
    { V8 T = y[0]; for (int i = 0; i < 4; ++i) T[4 + i] = y[2][i]; y[0] = T; }
    // 0x1c91ddf vmovddup %xmm13,%xmm2
    { V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[13][(i & 4) | (i & 1)]; y[2] = T; }
    // 0x1c91de4 vinsertps $0x10,%xmm15,%xmm2,%xmm2
    { const u32 x = y[15][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[2][i]; T[1] = x;  y[2] = T; }
    // 0x1c91dea vinsertps $0x30,%xmm3,%xmm2,%xmm2
    { const u32 x = y[3][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[2][i]; T[3] = x;  y[2] = T; }
    // 0x1c91df0 vinsertf128 $0x1,%xmm2,%ymm1,%ymm1
    { V8 T = y[1]; for (int i = 0; i < 4; ++i) T[4 + i] = y[2][i]; y[1] = T; }
    // 0x1c91df6 vmulps %ymm1,%ymm0,%ymm0
    { const V8 S = y[1]; V8 T{}; for (int i = 0; i < 8; ++i) T[i] = fop(y[0][i], S[i], '*'); y[0] = T; }
    // 0x1c91dfa vmovaps %ymm0,0xe0(%rsp)
    st(y[0], (rsp + 0xe0ull), 8);
L_1c91e03:;
    // 0x1c91e03 vmovaps 0x100(%rsp),%ymm0
    { V8 T{}; ld(T, (rsp + 0x100ull), 8); y[0] = T; }
    // 0x1c91e0c vmovups %ymm0,0x270(%r10)
    st(y[0], (r10 + 0x270ull), 8);
    // 0x1c91e15 vmovaps 0xe0(%rsp),%ymm0
    { V8 T{}; ld(T, (rsp + 0xe0ull), 8); y[0] = T; }
    // 0x1c91e1e vmovups %ymm0,0x290(%r10)
    st(y[0], (r10 + 0x290ull), 8);
    // 0x1c91e27 vmovups 0xe0(%rdx),%xmm0
    { V8 T{}; ld(T, (rdx + 0xe0ull), 4); y[0] = T; }
    // 0x1c91e2f vmovss 0x120(%r10),%xmm3
    { V8 T{}; T[0] = ld32((r10 + 0x120ull)); y[3] = T; }
    // 0x1c91e38 vmovups 0xc0(%rdx),%xmm2
    { V8 T{}; ld(T, (rdx + 0xc0ull), 4); y[2] = T; }
    // 0x1c91e40 vmovss 0x124(%r10),%xmm4
    { V8 T{}; T[0] = ld32((r10 + 0x124ull)); y[4] = T; }
    // 0x1c91e49 vmovups 0xd0(%rdx),%xmm1
    { V8 T{}; ld(T, (rdx + 0xd0ull), 4); y[1] = T; }
    // 0x1c91e51 vblendps $0x1,%xmm3,%xmm0,%xmm5
    { const V8 S = y[3]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = (1 >> i & 1) ? S[i] : y[0][i]; y[5] = T; }
    // 0x1c91e57 vinsertf128 $0x1,%xmm5,%ymm2,%ymm6
    { V8 T = y[2]; for (int i = 0; i < 4; ++i) T[4 + i] = y[5][i]; y[6] = T; }
    // 0x1c91e5d vinsertps $0x10,%xmm3,%xmm5,%xmm5
    { const u32 x = y[3][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[5][i]; T[1] = x;  y[5] = T; }
    // 0x1c91e63 vinsertf128 $0x1,%xmm5,%ymm6,%ymm6
    { V8 T = y[6]; for (int i = 0; i < 4; ++i) T[4 + i] = y[5][i]; y[6] = T; }
    // 0x1c91e69 vinsertps $0x20,%xmm3,%xmm5,%xmm5
    { const u32 x = y[3][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[5][i]; T[2] = x;  y[5] = T; }
    // 0x1c91e6f vinsertf128 $0x1,%xmm5,%ymm6,%ymm6
    { V8 T = y[6]; for (int i = 0; i < 4; ++i) T[4 + i] = y[5][i]; y[6] = T; }
    // 0x1c91e75 vinsertps $0x30,%xmm3,%xmm5,%xmm3
    { const u32 x = y[3][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[5][i]; T[3] = x;  y[3] = T; }
    // 0x1c91e7b vbroadcastss 0x110(%r10),%xmm5
    { V8 T{}; const u32 x = ld32((r10 + 0x110ull)); for (int i = 0; i < 4; ++i) T[i] = x; y[5] = T; }
    // 0x1c91e84 vinsertf128 $0x1,%xmm3,%ymm6,%ymm3
    { V8 T = y[6]; for (int i = 0; i < 4; ++i) T[4 + i] = y[3][i]; y[3] = T; }
    // 0x1c91e8a vinsertf128 $0x1,%xmm2,%ymm5,%ymm5
    { V8 T = y[5]; for (int i = 0; i < 4; ++i) T[4 + i] = y[2][i]; y[5] = T; }
    // 0x1c91e90 vmulps %ymm5,%ymm3,%ymm3
    { const V8 S = y[5]; V8 T{}; for (int i = 0; i < 8; ++i) T[i] = fop(y[3][i], S[i], '*'); y[3] = T; }
    // 0x1c91e94 vblendps $0x1,%xmm4,%xmm0,%xmm5
    { const V8 S = y[4]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = (1 >> i & 1) ? S[i] : y[0][i]; y[5] = T; }
    // 0x1c91e9a vinsertf128 $0x1,%xmm5,%ymm1,%ymm6
    { V8 T = y[1]; for (int i = 0; i < 4; ++i) T[4 + i] = y[5][i]; y[6] = T; }
    // 0x1c91ea0 vinsertps $0x10,%xmm4,%xmm5,%xmm5
    { const u32 x = y[4][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[5][i]; T[1] = x;  y[5] = T; }
    // 0x1c91ea6 vinsertf128 $0x1,%xmm5,%ymm6,%ymm6
    { V8 T = y[6]; for (int i = 0; i < 4; ++i) T[4 + i] = y[5][i]; y[6] = T; }
    // 0x1c91eac vinsertps $0x20,%xmm4,%xmm5,%xmm5
    { const u32 x = y[4][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[5][i]; T[2] = x;  y[5] = T; }
    // 0x1c91eb2 vinsertf128 $0x1,%xmm5,%ymm6,%ymm6
    { V8 T = y[6]; for (int i = 0; i < 4; ++i) T[4 + i] = y[5][i]; y[6] = T; }
    // 0x1c91eb8 vinsertps $0x30,%xmm4,%xmm5,%xmm4
    { const u32 x = y[4][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[5][i]; T[3] = x;  y[4] = T; }
    // 0x1c91ebe vbroadcastss 0x114(%r10),%xmm5
    { V8 T{}; const u32 x = ld32((r10 + 0x114ull)); for (int i = 0; i < 4; ++i) T[i] = x; y[5] = T; }
    // 0x1c91ec7 vinsertf128 $0x1,%xmm4,%ymm6,%ymm4
    { V8 T = y[6]; for (int i = 0; i < 4; ++i) T[4 + i] = y[4][i]; y[4] = T; }
    // 0x1c91ecd vinsertf128 $0x1,%xmm1,%ymm5,%ymm5
    { V8 T = y[5]; for (int i = 0; i < 4; ++i) T[4 + i] = y[1][i]; y[5] = T; }
    // 0x1c91ed3 vmulps %ymm5,%ymm4,%ymm4
    { const V8 S = y[5]; V8 T{}; for (int i = 0; i < 8; ++i) T[i] = fop(y[4][i], S[i], '*'); y[4] = T; }
    // 0x1c91ed7 vaddps %ymm3,%ymm4,%ymm4
    { const V8 S = y[3]; V8 T{}; for (int i = 0; i < 8; ++i) T[i] = fop(y[4][i], S[i], '+'); y[4] = T; }
    // 0x1c91edb vmovss 0x128(%r10),%xmm3
    { V8 T{}; T[0] = ld32((r10 + 0x128ull)); y[3] = T; }
    // 0x1c91ee4 vblendps $0x1,%xmm3,%xmm0,%xmm5
    { const V8 S = y[3]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = (1 >> i & 1) ? S[i] : y[0][i]; y[5] = T; }
    // 0x1c91eea vinsertf128 $0x1,%xmm5,%ymm0,%ymm6
    { V8 T = y[0]; for (int i = 0; i < 4; ++i) T[4 + i] = y[5][i]; y[6] = T; }
    // 0x1c91ef0 vinsertps $0x10,%xmm3,%xmm5,%xmm5
    { const u32 x = y[3][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[5][i]; T[1] = x;  y[5] = T; }
    // 0x1c91ef6 vinsertf128 $0x1,%xmm5,%ymm6,%ymm6
    { V8 T = y[6]; for (int i = 0; i < 4; ++i) T[4 + i] = y[5][i]; y[6] = T; }
    // 0x1c91efc vinsertps $0x20,%xmm3,%xmm5,%xmm5
    { const u32 x = y[3][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[5][i]; T[2] = x;  y[5] = T; }
    // 0x1c91f02 vinsertf128 $0x1,%xmm5,%ymm6,%ymm6
    { V8 T = y[6]; for (int i = 0; i < 4; ++i) T[4 + i] = y[5][i]; y[6] = T; }
    // 0x1c91f08 vinsertps $0x30,%xmm3,%xmm5,%xmm3
    { const u32 x = y[3][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[5][i]; T[3] = x;  y[3] = T; }
    // 0x1c91f0e vbroadcastss 0x118(%r10),%xmm5
    { V8 T{}; const u32 x = ld32((r10 + 0x118ull)); for (int i = 0; i < 4; ++i) T[i] = x; y[5] = T; }
    // 0x1c91f17 vinsertf128 $0x1,%xmm3,%ymm6,%ymm3
    { V8 T = y[6]; for (int i = 0; i < 4; ++i) T[4 + i] = y[3][i]; y[3] = T; }
    // 0x1c91f1d vmovss 0x12c(%r10),%xmm6
    { V8 T{}; T[0] = ld32((r10 + 0x12cull)); y[6] = T; }
    // 0x1c91f26 vinsertf128 $0x1,%xmm0,%ymm5,%ymm5
    { V8 T = y[5]; for (int i = 0; i < 4; ++i) T[4 + i] = y[0][i]; y[5] = T; }
    // 0x1c91f2c vmulps %ymm5,%ymm3,%ymm5
    { const V8 S = y[5]; V8 T{}; for (int i = 0; i < 8; ++i) T[i] = fop(y[3][i], S[i], '*'); y[5] = T; }
    // 0x1c91f30 vmovups 0xf0(%rdx),%xmm3
    { V8 T{}; ld(T, (rdx + 0xf0ull), 4); y[3] = T; }
    // 0x1c91f38 vblendps $0x1,%xmm6,%xmm0,%xmm7
    { const V8 S = y[6]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = (1 >> i & 1) ? S[i] : y[0][i]; y[7] = T; }
    // 0x1c91f3e vinsertf128 $0x1,%xmm7,%ymm3,%ymm8
    { V8 T = y[3]; for (int i = 0; i < 4; ++i) T[4 + i] = y[7][i]; y[8] = T; }
    // 0x1c91f44 vinsertps $0x10,%xmm6,%xmm7,%xmm7
    { const u32 x = y[6][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[7][i]; T[1] = x;  y[7] = T; }
    // 0x1c91f4a vinsertf128 $0x1,%xmm7,%ymm8,%ymm8
    { V8 T = y[8]; for (int i = 0; i < 4; ++i) T[4 + i] = y[7][i]; y[8] = T; }
    // 0x1c91f50 vinsertps $0x20,%xmm6,%xmm7,%xmm7
    { const u32 x = y[6][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[7][i]; T[2] = x;  y[7] = T; }
    // 0x1c91f56 vinsertf128 $0x1,%xmm7,%ymm8,%ymm8
    { V8 T = y[8]; for (int i = 0; i < 4; ++i) T[4 + i] = y[7][i]; y[8] = T; }
    // 0x1c91f5c vinsertps $0x30,%xmm6,%xmm7,%xmm6
    { const u32 x = y[6][0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[7][i]; T[3] = x;  y[6] = T; }
    // 0x1c91f62 vbroadcastss 0x11c(%r10),%xmm7
    { V8 T{}; const u32 x = ld32((r10 + 0x11cull)); for (int i = 0; i < 4; ++i) T[i] = x; y[7] = T; }
    // 0x1c91f6b vinsertf128 $0x1,%xmm6,%ymm8,%ymm6
    { V8 T = y[8]; for (int i = 0; i < 4; ++i) T[4 + i] = y[6][i]; y[6] = T; }
    // 0x1c91f71 vinsertf128 $0x1,%xmm3,%ymm7,%ymm7
    { V8 T = y[7]; for (int i = 0; i < 4; ++i) T[4 + i] = y[3][i]; y[7] = T; }
    // 0x1c91f77 vmulps %ymm7,%ymm6,%ymm6
    { const V8 S = y[7]; V8 T{}; for (int i = 0; i < 8; ++i) T[i] = fop(y[6][i], S[i], '*'); y[6] = T; }
    // 0x1c91f7b vaddps %ymm6,%ymm5,%ymm5
    { const V8 S = y[6]; V8 T{}; for (int i = 0; i < 8; ++i) T[i] = fop(y[5][i], S[i], '+'); y[5] = T; }
    // 0x1c91f7f vbroadcastss 0x140(%r10),%xmm6
    { V8 T{}; const u32 x = ld32((r10 + 0x140ull)); for (int i = 0; i < 4; ++i) T[i] = x; y[6] = T; }
    // 0x1c91f88 vaddps %ymm5,%ymm4,%ymm4
    { const V8 S = y[5]; V8 T{}; for (int i = 0; i < 8; ++i) T[i] = fop(y[4][i], S[i], '+'); y[4] = T; }
    // 0x1c91f8c vbroadcastss 0x130(%r10),%xmm5
    { V8 T{}; const u32 x = ld32((r10 + 0x130ull)); for (int i = 0; i < 4; ++i) T[i] = x; y[5] = T; }
    // 0x1c91f95 vinsertf128 $0x1,%xmm6,%ymm5,%ymm5
    { V8 T = y[5]; for (int i = 0; i < 4; ++i) T[4 + i] = y[6][i]; y[5] = T; }
    // 0x1c91f9b vmovss 0xc0(%rdx),%xmm6
    { V8 T{}; T[0] = ld32((rdx + 0xc0ull)); y[6] = T; }
    // 0x1c91fa3 vblendps $0x1,%xmm6,%xmm0,%xmm6
    { const V8 S = y[6]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = (1 >> i & 1) ? S[i] : y[0][i]; y[6] = T; }
    // 0x1c91fa9 vinsertf128 $0x1,%xmm6,%ymm2,%ymm2
    { V8 T = y[2]; for (int i = 0; i < 4; ++i) T[4 + i] = y[6][i]; y[2] = T; }
    // 0x1c91faf vinsertps $0x10,0xc4(%rdx),%xmm6,%xmm6
    { const u32 x = ld32((rdx + 0xc4ull)); V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[6][i]; T[1] = x;  y[6] = T; }
    // 0x1c91fb9 vinsertf128 $0x1,%xmm6,%ymm2,%ymm2
    { V8 T = y[2]; for (int i = 0; i < 4; ++i) T[4 + i] = y[6][i]; y[2] = T; }
    // 0x1c91fbf vinsertps $0x20,0xc8(%rdx),%xmm6,%xmm6
    { const u32 x = ld32((rdx + 0xc8ull)); V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[6][i]; T[2] = x;  y[6] = T; }
    // 0x1c91fc9 vinsertf128 $0x1,%xmm6,%ymm2,%ymm2
    { V8 T = y[2]; for (int i = 0; i < 4; ++i) T[4 + i] = y[6][i]; y[2] = T; }
    // 0x1c91fcf vinsertps $0x30,0xcc(%rdx),%xmm6,%xmm6
    { const u32 x = ld32((rdx + 0xccull)); V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[6][i]; T[3] = x;  y[6] = T; }
    // 0x1c91fd9 vinsertf128 $0x1,%xmm6,%ymm2,%ymm2
    { V8 T = y[2]; for (int i = 0; i < 4; ++i) T[4 + i] = y[6][i]; y[2] = T; }
    // 0x1c91fdf vbroadcastss 0x144(%r10),%xmm6
    { V8 T{}; const u32 x = ld32((r10 + 0x144ull)); for (int i = 0; i < 4; ++i) T[i] = x; y[6] = T; }
    // 0x1c91fe8 vmulps %ymm2,%ymm5,%ymm2
    { const V8 S = y[2]; V8 T{}; for (int i = 0; i < 8; ++i) T[i] = fop(y[5][i], S[i], '*'); y[2] = T; }
    // 0x1c91fec vbroadcastss 0x134(%r10),%xmm5
    { V8 T{}; const u32 x = ld32((r10 + 0x134ull)); for (int i = 0; i < 4; ++i) T[i] = x; y[5] = T; }
    // 0x1c91ff5 vinsertf128 $0x1,%xmm6,%ymm5,%ymm5
    { V8 T = y[5]; for (int i = 0; i < 4; ++i) T[4 + i] = y[6][i]; y[5] = T; }
    // 0x1c91ffb vmovss 0xd0(%rdx),%xmm6
    { V8 T{}; T[0] = ld32((rdx + 0xd0ull)); y[6] = T; }
    // 0x1c92003 vblendps $0x1,%xmm6,%xmm0,%xmm6
    { const V8 S = y[6]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = (1 >> i & 1) ? S[i] : y[0][i]; y[6] = T; }
    // 0x1c92009 vinsertf128 $0x1,%xmm6,%ymm1,%ymm1
    { V8 T = y[1]; for (int i = 0; i < 4; ++i) T[4 + i] = y[6][i]; y[1] = T; }
    // 0x1c9200f vinsertps $0x10,0xd4(%rdx),%xmm6,%xmm6
    { const u32 x = ld32((rdx + 0xd4ull)); V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[6][i]; T[1] = x;  y[6] = T; }
    // 0x1c92019 vinsertf128 $0x1,%xmm6,%ymm1,%ymm1
    { V8 T = y[1]; for (int i = 0; i < 4; ++i) T[4 + i] = y[6][i]; y[1] = T; }
    // 0x1c9201f vinsertps $0x20,0xd8(%rdx),%xmm6,%xmm6
    { const u32 x = ld32((rdx + 0xd8ull)); V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[6][i]; T[2] = x;  y[6] = T; }
    // 0x1c92029 vinsertf128 $0x1,%xmm6,%ymm1,%ymm1
    { V8 T = y[1]; for (int i = 0; i < 4; ++i) T[4 + i] = y[6][i]; y[1] = T; }
    // 0x1c9202f vinsertps $0x30,0xdc(%rdx),%xmm6,%xmm6
    { const u32 x = ld32((rdx + 0xdcull)); V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[6][i]; T[3] = x;  y[6] = T; }
    // 0x1c92039 vinsertf128 $0x1,%xmm6,%ymm1,%ymm1
    { V8 T = y[1]; for (int i = 0; i < 4; ++i) T[4 + i] = y[6][i]; y[1] = T; }
    // 0x1c9203f vmulps %ymm1,%ymm5,%ymm1
    { const V8 S = y[1]; V8 T{}; for (int i = 0; i < 8; ++i) T[i] = fop(y[5][i], S[i], '*'); y[1] = T; }
    // 0x1c92043 vbroadcastss 0x148(%r10),%xmm5
    { V8 T{}; const u32 x = ld32((r10 + 0x148ull)); for (int i = 0; i < 4; ++i) T[i] = x; y[5] = T; }
    // 0x1c9204c vaddps %ymm2,%ymm1,%ymm1
    { const V8 S = y[2]; V8 T{}; for (int i = 0; i < 8; ++i) T[i] = fop(y[1][i], S[i], '+'); y[1] = T; }
    // 0x1c92050 vbroadcastss 0x138(%r10),%xmm2
    { V8 T{}; const u32 x = ld32((r10 + 0x138ull)); for (int i = 0; i < 4; ++i) T[i] = x; y[2] = T; }
    // 0x1c92059 vinsertf128 $0x1,%xmm5,%ymm2,%ymm2
    { V8 T = y[2]; for (int i = 0; i < 4; ++i) T[4 + i] = y[5][i]; y[2] = T; }
    // 0x1c9205f vmovss 0xe0(%rdx),%xmm5
    { V8 T{}; T[0] = ld32((rdx + 0xe0ull)); y[5] = T; }
    // 0x1c92067 vblendps $0x1,%xmm5,%xmm0,%xmm5
    { const V8 S = y[5]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = (1 >> i & 1) ? S[i] : y[0][i]; y[5] = T; }
    // 0x1c9206d vinsertf128 $0x1,%xmm5,%ymm0,%ymm0
    { V8 T = y[0]; for (int i = 0; i < 4; ++i) T[4 + i] = y[5][i]; y[0] = T; }
    // 0x1c92073 vinsertps $0x10,0xe4(%rdx),%xmm5,%xmm5
    { const u32 x = ld32((rdx + 0xe4ull)); V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[5][i]; T[1] = x;  y[5] = T; }
    // 0x1c9207d vinsertf128 $0x1,%xmm5,%ymm0,%ymm0
    { V8 T = y[0]; for (int i = 0; i < 4; ++i) T[4 + i] = y[5][i]; y[0] = T; }
    // 0x1c92083 vinsertps $0x20,0xe8(%rdx),%xmm5,%xmm5
    { const u32 x = ld32((rdx + 0xe8ull)); V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[5][i]; T[2] = x;  y[5] = T; }
    // 0x1c9208d vinsertf128 $0x1,%xmm5,%ymm0,%ymm0
    { V8 T = y[0]; for (int i = 0; i < 4; ++i) T[4 + i] = y[5][i]; y[0] = T; }
    // 0x1c92093 vinsertps $0x30,0xec(%rdx),%xmm5,%xmm5
    { const u32 x = ld32((rdx + 0xecull)); V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[5][i]; T[3] = x;  y[5] = T; }
    // 0x1c9209d vinsertf128 $0x1,%xmm5,%ymm0,%ymm0
    { V8 T = y[0]; for (int i = 0; i < 4; ++i) T[4 + i] = y[5][i]; y[0] = T; }
    // 0x1c920a3 vbroadcastss 0x14c(%r10),%xmm5
    { V8 T{}; const u32 x = ld32((r10 + 0x14cull)); for (int i = 0; i < 4; ++i) T[i] = x; y[5] = T; }
    // 0x1c920ac vmulps %ymm0,%ymm2,%ymm0
    { const V8 S = y[0]; V8 T{}; for (int i = 0; i < 8; ++i) T[i] = fop(y[2][i], S[i], '*'); y[0] = T; }
    // 0x1c920b0 vbroadcastss 0x13c(%r10),%xmm2
    { V8 T{}; const u32 x = ld32((r10 + 0x13cull)); for (int i = 0; i < 4; ++i) T[i] = x; y[2] = T; }
    // 0x1c920b9 vinsertf128 $0x1,%xmm5,%ymm2,%ymm2
    { V8 T = y[2]; for (int i = 0; i < 4; ++i) T[4 + i] = y[5][i]; y[2] = T; }
    // 0x1c920bf vmovss 0xf0(%rdx),%xmm5
    { V8 T{}; T[0] = ld32((rdx + 0xf0ull)); y[5] = T; }
    // 0x1c920c7 vblendps $0x1,%xmm5,%xmm0,%xmm5
    { const V8 S = y[5]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = (1 >> i & 1) ? S[i] : y[0][i]; y[5] = T; }
    // 0x1c920cd vinsertf128 $0x1,%xmm5,%ymm3,%ymm3
    { V8 T = y[3]; for (int i = 0; i < 4; ++i) T[4 + i] = y[5][i]; y[3] = T; }
    // 0x1c920d3 vinsertps $0x10,0xf4(%rdx),%xmm5,%xmm5
    { const u32 x = ld32((rdx + 0xf4ull)); V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[5][i]; T[1] = x;  y[5] = T; }
    // 0x1c920dd vinsertf128 $0x1,%xmm5,%ymm3,%ymm3
    { V8 T = y[3]; for (int i = 0; i < 4; ++i) T[4 + i] = y[5][i]; y[3] = T; }
    // 0x1c920e3 vinsertps $0x20,0xf8(%rdx),%xmm5,%xmm5
    { const u32 x = ld32((rdx + 0xf8ull)); V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[5][i]; T[2] = x;  y[5] = T; }
    // 0x1c920ed vinsertf128 $0x1,%xmm5,%ymm3,%ymm3
    { V8 T = y[3]; for (int i = 0; i < 4; ++i) T[4 + i] = y[5][i]; y[3] = T; }
    // 0x1c920f3 vinsertps $0x30,0xfc(%rdx),%xmm5,%xmm5
    { const u32 x = ld32((rdx + 0xfcull)); V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[5][i]; T[3] = x;  y[5] = T; }
    // 0x1c920fd vmovups %ymm4,0x230(%r10)
    st(y[4], (r10 + 0x230ull), 8);
    // 0x1c92106 vinsertf128 $0x1,%xmm5,%ymm3,%ymm3
    { V8 T = y[3]; for (int i = 0; i < 4; ++i) T[4 + i] = y[5][i]; y[3] = T; }
    // 0x1c9210c vmulps %ymm3,%ymm2,%ymm2
    { const V8 S = y[3]; V8 T{}; for (int i = 0; i < 8; ++i) T[i] = fop(y[2][i], S[i], '*'); y[2] = T; }
    // 0x1c92110 vaddps %ymm2,%ymm0,%ymm0
    { const V8 S = y[2]; V8 T{}; for (int i = 0; i < 8; ++i) T[i] = fop(y[0][i], S[i], '+'); y[0] = T; }
    // 0x1c92114 vaddps %ymm0,%ymm1,%ymm0
    { const V8 S = y[0]; V8 T{}; for (int i = 0; i < 8; ++i) T[i] = fop(y[1][i], S[i], '+'); y[0] = T; }
    // 0x1c92118 vmovups %ymm0,0x250(%r10)
    st(y[0], (r10 + 0x250ull), 8);
    // 0x1c92121 cmpq   $0x0,0x298(%rdx)
    zf = ld64((rdx + 0x298ull)) == 0x0ull;
    // 0x1c92129 je     0x1c921b2
    if (zf) goto L_1c921b2;
    // 0x1c9212f vmovups 0x140(%rdx),%xmm0
    { V8 T{}; ld(T, (rdx + 0x140ull), 4); y[0] = T; }
    // 0x1c92137 vmovups 0x891fd1(%rip),%xmm2
    { V8 T{}; ld(T, G(0x2524110), 4); y[2] = T; }
    // 0x1c9213f vmovups %xmm0,0x150(%r10)
    st(y[0], (r10 + 0x150ull), 4);
    // 0x1c92148 vmovups 0x2a0(%rdx),%xmm0
    { V8 T{}; ld(T, (rdx + 0x2a0ull), 4); y[0] = T; }
    // 0x1c92150 vmovups %xmm0,0x160(%r10)
    st(y[0], (r10 + 0x160ull), 4);
    // 0x1c92159 mov    0x130(%rdx),%rax
    rax = ld64((rdx + 0x130ull));
    // 0x1c92160 mov    0x138(%rdx),%rcx
    rcx = ld64((rdx + 0x138ull));
    // 0x1c92167 mov    %eax,0x210(%r10)
    st32((r10 + 0x210ull), rax);
    // 0x1c9216e shr    $0x20,%rax
    rax = rax; rax >>= 32;
    // 0x1c92172 mov    %eax,0x214(%r10)
    st32((r10 + 0x214ull), rax);
    // 0x1c92179 mov    %ecx,0x218(%r10)
    st32((r10 + 0x218ull), rcx);
    // 0x1c92180 shr    $0x20,%rcx
    rcx = rcx; rcx >>= 32;
    // 0x1c92184 mov    %ecx,0x21c(%r10)
    st32((r10 + 0x21cull), rcx);
    // 0x1c9218b vmovq  0x124(%rdx),%xmm0
    { V8 T{}; ld(T, (rdx + 0x124ull), 2); y[0] = T; }
    // 0x1c92193 vmovss 0x120(%rdx),%xmm1
    { V8 T{}; T[0] = ld32((rdx + 0x120ull)); y[1] = T; }
    // 0x1c9219b mov    0x12c(%rdx),%eax
    rax = ld32((rdx + 0x12cull));
    // 0x1c921a1 vxorps %xmm2,%xmm1,%xmm1
    { const V8 S = y[2]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[1][i] ^ S[i]; y[1] = T; }
    // 0x1c921a5 vxorps %xmm2,%xmm0,%xmm0
    { const V8 S = y[2]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[0][i] ^ S[i]; y[0] = T; }
    // 0x1c921a9 mov    %eax,0x22c(%r10)
    st32((r10 + 0x22cull), rax);
    // 0x1c921b0 jmp    0x1c921eb
    if (true) goto L_1c921eb;
L_1c921b2:;
    // 0x1c921b2 vmovups 0x86d526(%rip),%ymm0
    { V8 T{}; ld(T, G(0x24ff6e0), 8); y[0] = T; }
    // 0x1c921ba vxorps %xmm1,%xmm1,%xmm1
    { const V8 S = y[1]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[1][i] ^ S[i]; y[1] = T; }
    // 0x1c921be vmovups %ymm0,0x150(%r10)
    st(y[0], (r10 + 0x150ull), 8);
    // 0x1c921c7 vmovups 0x891f51(%rip),%xmm0
    { V8 T{}; ld(T, G(0x2524120), 4); y[0] = T; }
    // 0x1c921cf vmovups %xmm0,0x210(%r10)
    st(y[0], (r10 + 0x210ull), 4);
    // 0x1c921d8 vmovups 0x891f50(%rip),%xmm0
    { V8 T{}; ld(T, G(0x2524130), 4); y[0] = T; }
    // 0x1c921e0 movl   $0x0,0x22c(%r10)
    st32((r10 + 0x22cull), 0x0u);
L_1c921eb:;
    // 0x1c921eb vmovss %xmm1,0x220(%r10)
    st32((r10 + 0x220ull), y[1][0]);
    // 0x1c921f4 vmovss %xmm0,0x224(%r10)
    st32((r10 + 0x224ull), y[0][0]);
    // 0x1c921fd vextractps $0x1,%xmm0,0x228(%r10)
    st32((r10 + 0x228ull), y[0][1]);
    // 0x1c92207 mov    0x458(%rdx),%rcx
    rcx = ld64((rdx + 0x458ull));
    // 0x1c9220e test   %rcx,%rcx
    zf = (rcx & rcx & 0xffffffffffffffffull) == 0;
    // 0x1c92211 je     0x1c92248
    if (zf) goto L_1c92248;
    // 0x1c92213 mov    0x120(%rcx),%rax
    rax = ld64((rcx + 0x120ull));
    // 0x1c9221a mov    0x128(%rcx),%edi
    rdi = ld32((rcx + 0x128ull));
    // 0x1c92220 mov    0x100(%rcx),%ecx
    rcx = ld32((rcx + 0x100ull));
    // 0x1c92226 mov    %eax,0x170(%r10)
    st32((r10 + 0x170ull), rax);
    // 0x1c9222d shr    $0x20,%rax
    rax = rax; rax >>= 32;
    // 0x1c92231 mov    %eax,0x174(%r10)
    st32((r10 + 0x174ull), rax);
    // 0x1c92238 mov    %edi,0x178(%r10)
    st32((r10 + 0x178ull), rdi);
    // 0x1c9223f mov    %ecx,0x17c(%r10)
    st32((r10 + 0x17cull), rcx);
    // 0x1c92246 jmp    0x1c92255
    if (true) goto L_1c92255;
L_1c92248:;
    // 0x1c92248 vxorps %xmm0,%xmm0,%xmm0
    { const V8 S = y[0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[0][i] ^ S[i]; y[0] = T; }
    // 0x1c9224c vmovups %xmm0,0x170(%r10)
    st(y[0], (r10 + 0x170ull), 4);
L_1c92255:;
    // 0x1c92255 mov    0x448(%rdx),%rcx
    rcx = ld64((rdx + 0x448ull));
    // 0x1c9225c test   %rcx,%rcx
    zf = (rcx & rcx & 0xffffffffffffffffull) == 0;
    // 0x1c9225f je     0x1c9228a
    if (zf) goto L_1c9228a;
    // 0x1c92261 mov    0x268(%rcx),%r8
    r8 = ld64((rcx + 0x268ull));
    // 0x1c92268 mov    0x270(%rcx),%r9d
    r9 = ld32((rcx + 0x270ull));
    // 0x1c9226f mov    %r8,%rdi
    rdi = r8;
    // 0x1c92272 shr    $0x20,%rdi
    rdi = rdi; rdi >>= 32;
    // 0x1c92276 cmpq   $0x0,0x458(%rdx)
    zf = ld64((rdx + 0x458ull)) == 0x0ull;
    // 0x1c9227e je     0x1c922a9
    if (zf) goto L_1c922a9;
    // 0x1c92280 vmovss 0x85f31c(%rip),%xmm0
    { V8 T{}; T[0] = ld32(G(0x24f15a4)); y[0] = T; }
    // 0x1c92288 jmp    0x1c922ad
    if (true) goto L_1c922ad;
L_1c9228a:;
    // 0x1c9228a vxorps %xmm0,%xmm0,%xmm0
    { const V8 S = y[0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[0][i] ^ S[i]; y[0] = T; }
    // 0x1c9228e vmovups %xmm0,0x200(%r10)
    st(y[0], (r10 + 0x200ull), 4);
    // 0x1c92297 vxorps %ymm0,%ymm0,%ymm0
    { const V8 S = y[0]; V8 T{}; for (int i = 0; i < 8; ++i) T[i] = y[0][i] ^ S[i]; y[0] = T; }
    // 0x1c9229b vmovups %ymm0,0x180(%r10)
    st(y[0], (r10 + 0x180ull), 8);
    // 0x1c922a4 jmp    0x1c92346
    if (true) goto L_1c92346;
L_1c922a9:;
    // 0x1c922a9 vxorps %xmm0,%xmm0,%xmm0
    { const V8 S = y[0]; V8 T{}; for (int i = 0; i < 4; ++i) T[i] = y[0][i] ^ S[i]; y[0] = T; }
L_1c922ad:;
    // 0x1c922ad mov    %r8d,0x180(%r10)
    st32((r10 + 0x180ull), r8);
    // 0x1c922b4 mov    %edi,0x184(%r10)
    st32((r10 + 0x184ull), rdi);
    // 0x1c922bb mov    %r9d,0x188(%r10)
    st32((r10 + 0x188ull), r9);
    // 0x1c922c2 vmovss %xmm0,0x18c(%r10)
    st32((r10 + 0x18cull), y[0][0]);
    // 0x1c922cb vmovups 0x280(%rcx),%xmm0
    { V8 T{}; ld(T, (rcx + 0x280ull), 4); y[0] = T; }
    // 0x1c922d3 vmovups %xmm0,0x190(%r10)
    st(y[0], (r10 + 0x190ull), 4);
    // 0x1c922dc mov    0x2d0(%rcx),%rax
    rax = ld64((rcx + 0x2d0ull));
    // 0x1c922e3 mov    0x2c(%rax),%ecx
    rcx = ld32((rax + 0x2cull));
    // 0x1c922e6 mov    0x24(%rax),%edi
    rdi = ld32((rax + 0x24ull));
    // 0x1c922e9 mov    0x28(%rax),%eax
    rax = ld32((rax + 0x28ull));
    // 0x1c922ec mov    %edi,0x1f0(%r10)
    st32((r10 + 0x1f0ull), rdi);
    // 0x1c922f3 mov    %ecx,0x1f4(%r10)
    st32((r10 + 0x1f4ull), rcx);
    // 0x1c922fa mov    %eax,0x1f8(%r10)
    st32((r10 + 0x1f8ull), rax);
    // 0x1c92301 movl   $0x0,0x1fc(%r10)
    st32((r10 + 0x1fcull), 0x0u);
    // 0x1c9230c mov    0x448(%rdx),%rax
    rax = ld64((rdx + 0x448ull));
    // 0x1c92313 mov    0x2c8(%rax),%rax
    rax = ld64((rax + 0x2c8ull));
    // 0x1c9231a vmovss 0x30(%rax),%xmm0
    { V8 T{}; T[0] = ld32((rax + 0x30ull)); y[0] = T; }
    // 0x1c9231f vmulss 0x85f281(%rip),%xmm0,%xmm0
    { V8 S{}; ld(S, G(0x24f15a8), 1); V8 T = y[0]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[0] = T; }
    // 0x1c92327 vmovss %xmm0,0x200(%r10)
    st32((r10 + 0x200ull), y[0][0]);
    // 0x1c92330 movq   $0x0,0x204(%r10)
    st64((r10 + 0x204ull), 0x0ull);
    // 0x1c9233b movl   $0x0,0x20c(%r10)
    st32((r10 + 0x20cull), 0x0u);
L_1c92346:;
    // 0x1c92346 mov    0xa40(%rdx),%ecx
    rcx = ld32((rdx + 0xa40ull));
    // 0x1c9234c test   $0x70c,%cx
    zf = (rcx & 0x70cull & 0xffffull) == 0;
    // 0x1c92351 je     0x1c9238d
    if (zf) goto L_1c9238d;
    // 0x1c92353 test   $0x8,%cl
    zf = (rcx & 0x8ull & 0xffull) == 0;
    // 0x1c92356 jne    0x1c923a0
    if (!zf) goto L_1c923a0;
    // 0x1c92358 vmovss 0xdc(%rsp),%xmm0
    { V8 T{}; T[0] = ld32((rsp + 0xdcull)); y[0] = T; }
    // 0x1c92361 movl   $0x3e800000,0x1a0(%r10)
    st32((r10 + 0x1a0ull), 0x3e800000u);
    // 0x1c9236c vmovss %xmm0,0x1a4(%r10)
    st32((r10 + 0x1a4ull), y[0][0]);
    // 0x1c92375 movl   $0x0,0x1a8(%r10)
    st32((r10 + 0x1a8ull), 0x0u);
    // 0x1c92380 movl   $0x0,0x1ac(%r10)
    st32((r10 + 0x1acull), 0x0u);
    // 0x1c9238b jmp    0x1c923ed
    if (true) goto L_1c923ed;
L_1c9238d:;
    // 0x1c9238d vmovss 0x85f217(%rip),%xmm0
    { V8 T{}; T[0] = ld32(G(0x24f15ac)); y[0] = T; }
    // 0x1c92395 vmovups %xmm0,0x1a0(%r10)
    st(y[0], (r10 + 0x1a0ull), 4);
    // 0x1c9239e jmp    0x1c923ed
    if (true) goto L_1c923ed;
L_1c923a0:;
    // 0x1c923a0 mov    0x798(%rdx),%rax
    rax = ld64((rdx + 0x798ull));
    // 0x1c923a7 movslq 0x794(%rdx),%rcx
    rcx = static_cast<u64>(static_cast<s64>(static_cast<s32>(ld32((rdx + 0x794ull)))));
    // 0x1c923ae vmovss 0xdc(%rsp),%xmm0
    { V8 T{}; T[0] = ld32((rsp + 0xdcull)); y[0] = T; }
    // 0x1c923b7 vmulss 0x9e0(%rax,%rcx,4),%xmm0,%xmm0
    { V8 S{}; ld(S, (rax + rcx * 4ull + 0x9e0ull), 1); V8 T = y[0]; T[0] = fop(T[0], S[0], '*'); for (int i = 4; i < 8; ++i) T[i] = 0; y[0] = T; }
    // 0x1c923c0 mov    0x9f0(%rax,%rcx,4),%eax
    rax = ld32((rax + rcx * 4ull + 0x9f0ull));
    // 0x1c923c7 movl   $0x3e800000,0x1a0(%r10)
    st32((r10 + 0x1a0ull), 0x3e800000u);
    // 0x1c923d2 vmovss %xmm0,0x1a4(%r10)
    st32((r10 + 0x1a4ull), y[0][0]);
    // 0x1c923db mov    %eax,0x1a8(%r10)
    st32((r10 + 0x1a8ull), rax);
    // 0x1c923e2 movl   $0x0,0x1ac(%r10)
    st32((r10 + 0x1acull), 0x0u);
L_1c923ed:;
    // 0x1c923ed mov    0x2b0(%r10),%r8
    r8 = ld64((r10 + 0x2b0ull));
    // 0x1c923f4 mov    (%rsi),%rax
    rax = ld64((rsi));
    // 0x1c923f7 mov    %rsi,%rdi
    rdi = rsi;
    // 0x1c923fa xor    %edx,%edx
    rdx = 0;
    // 0x1c923fc xor    %ecx,%ecx
    rcx = 0;
    // 0x1c923fe xor    %r9d,%r9d
    r9 = 0;
    // 0x1c92401 movl   $0x0,(%rsp)
    st32((rsp), 0x0u);
    // 0x1c92408 mov    %r8,%rsi
    rsi = r8;
    // 0x1c9240b mov    %r10,%r8
    r8 = r10;
    // 0x1c9240e call   *0xd0(%rax)
    update(rdi, rsi, r8); // UpdateSubresource(ctx, buffer, 0, 0, block): the caller decides native or engine
    // 0x1c92414 mov    %rbp,%rsp (frame)
    // 0x1c92417 pop    %rbp (frame)
    // 0x1c92418 ret (frame)
    return;

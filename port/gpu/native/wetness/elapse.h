// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <cstdint>
#include <initializer_list>
#include <vector>

namespace Core::WetRule {
// Elapse subtracts max(1/255, vertex alpha) * (rate * dt), then clamps.
// For half +0 with a strictly positive product the answer is always +0.
// Skip only the vertex fetch and its arithmetic. Preserve the bounds check,
// pack and store, including on the dry branch. Negative zero and unordered
// comparisons take the original path.
inline bool DeferDryAlpha(std::vector<std::uint32_t>& code) {
    using U = std::uint32_t;
    if (code.size() != 4724 / 4) return false;
    std::uint64_t hash = 14695981039346656037ull;
    for (U w : code)
        for (int i = 0; i < 32; i += 8) hash = (hash ^ ((w >> i) & 255u)) * 1099511628211ull;
    if (hash != 0x1caf0d1c27d591c7ull) return false;

    // Locate the straight-line blocks in this exact translation. Leave any
    // other translation untouched, even when the game program ID matches.
    std::size_t alpha{}, wet{}, scale{}, bounds{}, pack{};
    for (std::size_t i = 5; i < code.size();) {
        const U n = code[i] >> 16, op = code[i] & 65535;
        if (!n || i+n > code.size()) return false;
        if (n >= 3) {
            const U id = code[i+2];
            if (op == 196 && id == 94) alpha = i;
            if (op == 65 && id == 104) wet = i;
            if (op == 194 && id == 121) scale = i;
            if (op == 172 && id == 130) bounds = i;
            if (op == 80 && id == 131 && n == 7 && code[i+3] == 129) pack = i;
        }
        i += n;
    }
    if (!(alpha && alpha < wet && wet < scale && scale < bounds && bounds < pack)) return false;
    constexpr U boolean=3, f32=8, zero=30, fzero=32, entry=79, raw=106, decay=119, clamped=129;
    const U dry=code[3], positive=dry+1, skip=dry+2, compute=dry+3, join=dry+4, value=dry+5;
    std::vector<U> out(code.begin(), code.begin()+alpha);
    auto emit = [&](U op, std::initializer_list<U> args) {
        out.push_back(U(args.size()+1) << 16 | op);
        out.insert(out.end(), args);
    };
    out.insert(out.end(), code.begin()+wet, code.begin()+scale);
    emit(170, {boolean, dry, raw, zero});          // OpIEqual
    emit(186, {boolean, positive, decay, fzero}); // OpFOrdGreaterThan
    emit(167, {boolean, skip, dry, positive});
    emit(247, {join, 2}); // DontFlatten
    emit(250, {skip, join, compute});
    emit(248, {compute});
    out.insert(out.end(), code.begin()+alpha, code.begin()+wet);
    out.insert(out.end(), code.begin()+scale, code.begin()+bounds);
    emit(249, {join});
    emit(248, {join});
    emit(245, {f32, value, fzero, entry, clamped, compute}); // OpPhi
    out.insert(out.end(), code.begin()+bounds, code.end());
    out[out.size() - (code.size() - pack) + 3] = value;
    out[3] = value+1;
    code.swap(out);
    return true;
}
} // namespace Core::WetRule

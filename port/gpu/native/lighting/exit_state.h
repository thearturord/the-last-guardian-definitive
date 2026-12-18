// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <cstdint>
#include <optional>

namespace lighting {
// A main-list batch can set the stencil reference even when it has no
// model. The context's slot at +0x68 instead follows the last model.
// Preserve both positions when merging ordinary and shared objects.
struct GeometryExit {
    using U = std::uint32_t;
    struct End {
        U rank{}; // index in this frame's published camera list
        bool marked{};
    };
    struct Model {
        U rank{};
        bool grouped{};
    };
    enum class Slot { Default, Clear, Group };
    std::optional<End> last;
    std::optional<Model> model;
    bool secondary{};
    bool valid{true};

    void Shared(U rank,bool marked,bool has_model,bool group) {
        if (last && last->rank>rank) valid=false;
        last=End{rank,marked};
        if (has_model) model=Model{rank,group};
    }
    // Only the last ordinary object is needed. It has a real model, no
    // group and the same mark for all its solid sections. No cached mark.
    void Ordinary(U rank,std::uint8_t mark,bool verified) {
        if (!verified || (last && last->rank==rank) || (model && model->rank==rank)) {
            valid=false;
            return;
        }
        if (!last || last->rank<rank) last=End{rank,((12ull>>(mark&63))&1)!=0};
        if (!model || model->rank<rank) model=Model{rank,false};
    }
    [[nodiscard]] bool Lit() const { return last.has_value() || secondary; }
    [[nodiscard]] U Stencil(U flags) const {
        return flags && last && last->marked ? flags|64u : flags;
    }
    [[nodiscard]] Slot Binding(bool alternate) const {
        return !model ? Slot::Default : !model->grouped ? Slot::Clear : alternate ? Slot::Group : Slot::Default;
    }
};
}

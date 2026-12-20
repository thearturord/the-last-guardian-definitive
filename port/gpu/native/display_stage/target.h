// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <cstdint>

namespace display_stage {
// Capture the attachment format the backend actually selected for this
// one reference draw. AttachmentFor can create a formatted sibling view.
struct TargetObservation {
    using Id = std::uint64_t;
    Id context, view;
    std::uint32_t count{}, format{};
    void Draw(Id ctx, Id rtv, std::uint32_t attachment) {
        ++count;
        if (context==ctx && view && view==rtv) format=attachment;
    }
    [[nodiscard]] std::uint32_t Selected() const { return count==1 ? format : 0; }
};
inline thread_local TargetObservation* observing{};
struct Scope {
    TargetObservation* previous{observing};
    explicit Scope(TargetObservation& out) { observing=&out; }
    Scope(const Scope&)=delete;
    Scope& operator=(const Scope&)=delete;
    ~Scope() { observing=previous; }
};
} // namespace display_stage

namespace Core::C8 { struct DrawRecord; }
namespace Core::Vkb::Graphics {
struct DrawDesc;
// This selects the pipeline's attachment format without issuing a draw.
bool DescribeWithColour(const DrawDesc&, Core::C8::DrawRecord&, std::uint32_t& format);
}

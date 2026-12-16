// SPDX-License-Identifier: GPL-2.0-or-later
#include "geometry_live/programs.h"

namespace geometry::live {
const char* Programs::Add(const ProgramName& name, const ProgramRec& reads, const ProgramCode& code) {
    if (code.depth_format != static_cast<u32>(vk::Format::eD32SfloatS8Uint)) return "another depth format"; // (the shadow passes have the same programs)
    if (!code.colour_formats.empty() && code.colour_formats.size() != Colours) return "another number of targets";
    const std::scoped_lock lock{m_};
    const std::tuple key{name, reads.instanced, !code.colour_formats.empty()};
    if (shelf_->numbers.contains(key)) return nullptr;
    const u32 number = static_cast<u32>(shelf_->records.size());
    if (const char* why = gpu_.AddProgram(number, code); why != nullptr) return why;
    auto next = std::make_shared<Shelf>(*shelf_);
    next->records.push_back(reads), next->numbers.emplace(key, number), ++next->edition;
    shelf_ = std::move(next);
    return nullptr;
}
std::shared_ptr<const Shelf> Programs::Now() const {
    const std::scoped_lock lock{m_};
    return shelf_;
}
} // namespace geometry::live

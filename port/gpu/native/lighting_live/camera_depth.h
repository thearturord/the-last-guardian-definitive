// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "common/types.h"
#include <atomic>

namespace Core::LightingOwn {
// One camera publication. Source contents can legitimately change after S6.
// The destination must keep the actual copied version through its readers.
struct DepthCopy {
    u64 publication{}, camera{}, source{}, destination{}, srcImage{}, dstImage{}, version{};
    bool Fits(u64 frame,u64 view,u64 from,u64 to,u64 src,u64 dst,u64 stamp) const {
        return publication && camera && version && source && destination && source!=destination &&
               srcImage && dstImage && srcImage!=dstImage && frame==publication && view==camera &&
               from==source && to==destination && src==srcImage && dst==dstImage && stamp==version;
    }
};
struct DepthCount {
    std::atomic<u64> recorded{}, submitted{}, last{};
};
enum class ClearSlot : u32 { Depth, Velocity, Surface2, Surface3, Count };
bool TryCameraClear(ClearSlot slot,u64 guestView,float depth=1.0f);
// Only the camera copy's source may receive the subsequent Z pass.
bool CameraSource(u64 camera,u64 texture,u64 image);
bool TryCameraDepth(u64 view,u64 context,u64 destination,u64 source);
} // namespace Core::LightingOwn
namespace Core::Vkb {
bool ClearSunLayer(u64 id,u32 layer,float depth,LightingOwn::DepthCount&);
bool ClearCamera(u64 viewId,bool depth,LightingOwn::DepthCount&);
bool CopyCameraDepth(u64 destination,u64 source,LightingOwn::DepthCopy&,LightingOwn::DepthCount&);
}
namespace Core::NativeDraw {
bool CameraDepth(u64 context,u64 destination,u64 source,LightingOwn::DepthCopy&,LightingOwn::DepthCount&);
}

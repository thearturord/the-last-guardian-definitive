// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
// Capture-only witness for an assisted GFXReconstruct stream. The mapped
// descriptor row is still pinned here. Copy it now, then label the copy
// when the submission's timeline value is assigned, even for held jobs.
#include <fstream>
#include <mutex>
#include <unordered_map>
#include "native/native_vkb_stream.h"
#include "native/native_vkb_indexed.h"
#include "native/shadps4/shader_recompiler/resource.h"

namespace Core::SceneCapture::IndexedTap {
inline const char* Path() {
    static const char* path = std::getenv("TLG_SCENE_INDEXED_ROWS");
    return path && path[0] ? path : nullptr;
}
struct Field { u32 word, binding, width; };
struct Format { u32 count{}; std::vector<Field> fields; };
struct Log {
    std::mutex lock;
    std::unordered_map<VkPipeline, Format> formats;
    std::ofstream out{Path(),std::ios::out|std::ios::trunc};
};
inline Log& Sink() {
    static Log log;
    return log;
}
template<class Variant>
void Describe(const Variant& v) {
    namespace I = VkbShader::Indexed;
    Format fmt{v.row_dwords,{}};
    const auto add = [&](const auto& stage) {
        const auto& info = *stage.info;
        u32 at = stage.row_start;
        for (u32 j=0;j<stage.buffers.size();++j) {
            const u32 width = info.buffers[j].buffer_type==VkbShader::BufferType::Guest ? 3 : 1;
            fmt.fields.push_back({at,I::BufferBinding,width});
            at+=width;
        }
        for (u32 j=0;j<stage.images.size();++j)
            fmt.fields.push_back({at++,I::ImageBinding+info.images[j].array_key,1});
        for (u32 j=0;j<stage.samplers.size();++j)
            fmt.fields.push_back({at++,I::SamplerBinding,1});
    };
    if (v.has_ps) add(v.ps);
    add(v.vs);
    auto& log=Sink();
    std::scoped_lock lock{log.lock};
    log.formats[static_cast<VkPipeline>(v.pipeline->Handle())]=std::move(fmt);
}
inline void Draw(vk::Pipeline pipeline, const Vkb::Stream::Pass& pass, u32 base,
                 bool indirect, u64 first, u32 count) {
    namespace S = Vkb::Stream;
    const bool extra=!indirect && (pass.color_count || pass.extent.width!=320 || pass.extent.height!=180);
    static const bool extended=[] {
        const char* e=std::getenv("TLG_SCENE_INDEXED_ALL");
        return e && e[0]=='1';
    }();
    if (extra && !extended) return;
    auto& log=Sink();
    Format fmt;
    {
        std::scoped_lock lock{log.lock};
        if (auto it=log.formats.find(static_cast<VkPipeline>(pipeline)); it!=log.formats.end())
            fmt=it->second;
    }
    const u64 offset=u64{base}*4, bytes=u64{fmt.count}*4;
    const auto* words=bytes && offset+bytes <= (64ull<<20) ?
        reinterpret_cast<const u32*>(S::HostBytes(S::HostRingBuffer(),offset,bytes)) : nullptr;
    std::string line=fmt::format(" {} {} {} {} {} {} {} {} {} {}",pass.extent.width,pass.extent.height,
        pass.color_count,indirect?1:0,first,count,base,S::HostRingGeneration(),Vkb::Indexed::Epoch(),fmt.count);
    if (words) for (const Field& x : fmt.fields) {
        if (u64{x.word}+x.width>fmt.count) break;
        line+=fmt::format(" {}:{}:{}",x.word,x.binding,words[x.word]);
        if (x.width==3) line+=fmt::format(":{}:{}",words[x.word+1],words[x.word+2]);
    }
    S::WhenValue([line=std::move(line),extra](u64 value) {
        auto& sink=Sink();
        std::scoped_lock lock{sink.lock};
        if (extra) sink.out<<'+';
        sink.out<<value<<line<<'\n';
        sink.out.flush();
    });
}
} // namespace Core::SceneCapture::IndexedTap

// SPDX-License-Identifier: GPL-2.0-or-later
// Headless single-thread test only. Observe actual Vulkan calls made by the
// native encoder, independently of Declare and its shader binding tables.
namespace pushed {
struct Version {
    u64 address{}, size{};
    std::vector<u8> data;
};
struct Capture {
    std::map<VkBuffer,Version> versions;
    std::vector<std::map<u32,VkDescriptorBufferInfo>> pushes;
    bool invalid{};
};
inline Capture* active{};
inline PFN_vkCmdUpdateBuffer update{};
inline PFN_vkCmdPushDescriptorSetKHR push{};

inline VKAPI_ATTR void VKAPI_CALL Update(VkCommandBuffer cb,VkBuffer dst,VkDeviceSize offset,
                                         VkDeviceSize n,const void* bytes) {
    auto it=active->versions.find(dst);
    if (it!=active->versions.end()) {
        auto& v=it->second;
        if (offset!=v.data.size() || offset>v.size || n>v.size-offset) active->invalid=true;
        else {
            auto* p=static_cast<const u8*>(bytes);
            v.data.insert(v.data.end(),p,p+n);
        }
    }
    update(cb,dst,offset,n,bytes);
}
inline VKAPI_ATTR void VKAPI_CALL Push(VkCommandBuffer cb,VkPipelineBindPoint point,VkPipelineLayout layout,
                                       u32 set,u32 n,const VkWriteDescriptorSet* writes) {
    auto& slots=active->pushes.emplace_back();
    if (point!=VK_PIPELINE_BIND_POINT_COMPUTE || set) active->invalid=true;
    for (u32 j=0;j<n;++j) {
        const auto& w=writes[j];
        if (w.descriptorType!=VK_DESCRIPTOR_TYPE_STORAGE_BUFFER) continue;
        if (w.descriptorCount!=1 || w.dstArrayElement || !w.pBufferInfo ||
            !slots.emplace(w.dstBinding,*w.pBufferInfo).second) active->invalid=true;
    }
    push(cb,point,layout,set,n,writes);
}
struct Scope {
    bool enabled;
    explicit Scope(Capture* c):enabled(c!=nullptr) {
        if (!enabled) return;
        auto& api=VULKAN_HPP_DEFAULT_DISPATCHER;
        active=c;
        update=std::exchange(api.vkCmdUpdateBuffer,Update);
        push=std::exchange(api.vkCmdPushDescriptorSetKHR,Push);
    }
    Scope(const Scope&)=delete;
    ~Scope() {
        if (!enabled) return;
        auto& api=VULKAN_HPP_DEFAULT_DISPATCHER;
        api.vkCmdUpdateBuffer=update;
        api.vkCmdPushDescriptorSetKHR=push;
        active=nullptr;
    }
};
inline bool Same(const Version& v,const VkDescriptorBufferInfo& b,const dataset::Dispatch::Binding& ref,
                 const std::vector<u8>& actual) {
    return v.address==ref.address && b.offset==0 && b.range==ref.bytes &&
           v.size==ref.bytes && v.data.size()==ref.bytes && v.data==actual;
}
inline u64 Judge(const Capture& c,const Set& set,const Shot& frame) {
    const dataset::Dispatch* refs[]{frame.clear,frame.cull,frame.populate,frame.game.at(0),frame.game.at(1),frame.game.at(2)};
    if (c.invalid || c.pushes.size()!=6 || c.versions.size()!=7) {
        Fail("incomplete private descriptor trace");
        return 0;
    }
    std::set<VkBuffer> used;
    u64 count=0;
    for (unsigned j=0;j<6;++j) {
        const auto& ref=refs[j]->bindings;
        if (ref.size()!=c.pushes[j].size()) Fail("missing pushed buffer");
        for (u32 k=0;k<ref.size();++k) {
            const auto& r=ref[k];
            const auto b=c.pushes[j].find(k);
            if (b==c.pushes[j].end()) { Fail("missing descriptor slot"); continue; }
            const auto it=c.versions.find(b->second.buffer);
            // Sizes identify candidates in this recording only. The address,
            // descriptor range and all uploaded bytes must independently agree.
            const bool wanted=r.bytes==688 || r.bytes==192 || r.bytes==16384 || r.bytes==32768 || r.bytes==94208;
            if (wanted!=(it!=c.versions.end())) { Fail("wrong destination at push"); continue; }
            if (!wanted) continue;
            const auto& v=it->second;
            auto actual=set.Bytes(r.piece);
            if (!Same(v,b->second,r,actual)) { Fail("private descriptor differs from recorded input"); continue; }
            used.insert(it->first);
            for (const auto& [other,x]:c.versions) if (other!=it->first && x.size==v.size &&
                Same(x,b->second,r,actual)) Fail("same-size substitution escaped");
            actual.back()^=1;
            if (Same(v,b->second,r,actual)) Fail("last-byte upload damage escaped");
            ++count;
        }
    }
    if (used.size()!=7 || count!=17) Fail("unexpected private input coverage");
    return count;
}
} // namespace pushed

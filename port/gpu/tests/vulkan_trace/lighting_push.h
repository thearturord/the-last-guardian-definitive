// SPDX-License-Identifier: GPL-2.0-or-later
// Headless single-thread test only. Observe actual Vulkan calls made by the
// native encoder, independently of Declare and its shader binding tables.
namespace pushed {
struct Version {
    u64 address{}, size{};
    std::vector<u8> data;
};
struct Other {
    VkDescriptorType type;
    VkDescriptorImageInfo info;
};
struct Call {
    VkBuffer argument{};
    VkDeviceSize offset{};
    std::array<u32,3> groups{};
};
struct Move {
    VkBuffer src,dst;
    VkBufferCopy region;
};
struct Capture {
    bool packet{},tileCopies{};
    std::vector<Move> moves;
    std::vector<std::map<u32,Other>> images;
    std::vector<Call> calls;
    std::map<VkBuffer,Version> versions;
    std::vector<std::map<u32,VkDescriptorBufferInfo>> pushes;
    bool invalid{};
};
inline Capture* active{};
inline PFN_vkCmdCopyBuffer copy{};
inline VKAPI_ATTR void VKAPI_CALL Copy(VkCommandBuffer cb,VkBuffer src,VkBuffer dst,
                                      u32 n,const VkBufferCopy* regions) {
    if (active->packet || active->tileCopies) {
        if (n!=1 || active->pushes.size()!=(active->tileCopies?2u:0u)) active->invalid=true;
        for (u32 j=0;j<n;++j) active->moves.push_back({src,dst,regions[j]});
    }
    copy(cb,src,dst,n,regions);
}
inline PFN_vkCmdUpdateBuffer update{};
inline PFN_vkCmdDispatch direct{};
inline PFN_vkCmdDispatchIndirect indirect{};
inline VKAPI_ATTR void VKAPI_CALL Direct(VkCommandBuffer cb,u32 x,u32 y,u32 z) {
    if (active->pushes.size()!=active->calls.size()+1) active->invalid=true;
    active->calls.push_back({.groups={x,y,z}});
    direct(cb,x,y,z);
}
inline VKAPI_ATTR void VKAPI_CALL Indirect(VkCommandBuffer cb,VkBuffer b,VkDeviceSize o) {
    if (!b || active->pushes.size()!=active->calls.size()+1) active->invalid=true;
    active->calls.push_back({b,o});
    indirect(cb,b,o);
}
inline PFN_vkCmdPushDescriptorSetKHR push{};

inline VKAPI_ATTR void VKAPI_CALL Update(VkCommandBuffer cb,VkBuffer dst,VkDeviceSize offset,
                                         VkDeviceSize n,const void* bytes) {
    if (active->packet && (!active->pushes.empty() ||
        !active->versions.emplace(dst,Version{0,n}).second)) active->invalid=true;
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
    auto& images=active->images.emplace_back();
    if (point!=VK_PIPELINE_BIND_POINT_COMPUTE || set) active->invalid=true;
    for (u32 j=0;j<n;++j) {
        const auto& w=writes[j];
        if (w.descriptorType!=VK_DESCRIPTOR_TYPE_STORAGE_BUFFER) {
            if (w.descriptorCount!=1 || w.dstArrayElement || !w.pImageInfo ||
                !images.emplace(w.dstBinding,Other{w.descriptorType,*w.pImageInfo}).second) active->invalid=true;
            continue;
        }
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
        direct=std::exchange(api.vkCmdDispatch,Direct);
        indirect=std::exchange(api.vkCmdDispatchIndirect,Indirect);
        copy=std::exchange(api.vkCmdCopyBuffer,Copy);
        update=std::exchange(api.vkCmdUpdateBuffer,Update);
        push=std::exchange(api.vkCmdPushDescriptorSetKHR,Push);
    }
    Scope(const Scope&)=delete;
    ~Scope() {
        if (!enabled) return;
        auto& api=VULKAN_HPP_DEFAULT_DISPATCHER;
        api.vkCmdDispatch=direct;
        api.vkCmdDispatchIndirect=indirect;
        api.vkCmdCopyBuffer=copy;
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
// The expected slot order comes from the game's recorded descriptors.
// Join them back to the renderer's resource table by address or view,
// without asking the encoder which resource a descriptor should contain.
inline bool Ports(const Capture& c,const Shot& f,const Deferred& plan,
                  const Bindings& bindings,dataset::Again& replay) {
    const dataset::Dispatch* refs[]{f.clear,f.cull,f.populate,f.game.at(0),f.game.at(1),f.game.at(2)};
    const auto n=plan.passes.size();
    if ((n!=3 && n!=6) || c.invalid || c.images.size()!=n || c.calls.size()!=n || c.pushes.size()!=n) return false;
    for (unsigned j=0;j<n;++j) {
        const auto phase=j+6-n;
        const auto& d=*refs[phase];
        const auto& call=c.calls[j];
        if (d.whole.at("indirect").get<bool>()) {
            const auto& b=bindings.buffers[At(Buffer::Arguments)];
            if ((phase!=3 && phase!=4) || call.argument!=static_cast<VkBuffer>(b.buffer) ||
                !call.argument || call.offset!=b.offset+(phase==3 ? 12 : 0)) return false;
        } else if (call.argument || call.groups!=d.groups) return false;
        u32 slot=0;
        for (const auto& r:d.bindings) {
            auto it=c.pushes[j].find(slot++);
            if (it==c.pushes[j].end()) return false;
            const auto& a=it->second;
            auto same=[&](const auto& b) {
                return a.buffer && a.buffer==static_cast<VkBuffer>(b.buffer) &&
                       a.offset==b.offset && a.range==b.bytes && a.range==r.bytes;
            };
            if (r.address==0) {
                const auto words=bindings.words.find(static_cast<u32>(std::stoul(d.program,nullptr,16)));
                if (words==bindings.words.end() || !same(words->second)) return false;
            } else if (r.bytes==sizeof(plan.tile_constants)) {
                if (!same(bindings.buffers[At(Buffer::TileConstants)])) return false;
            } else {
                bool found=false;
                for (u32 k=0;k<Buffers;++k)
                    if (plan.buffers[k].address==r.address && same(bindings.buffers[k])) found=true;
                if (!found) return false;
            }
        }
        const auto& imgs=d.whole.at("images");
        const auto& smp=d.whole.at("samplers");
        if (slot!=c.pushes[j].size() || c.images[j].size()!=imgs.size()+smp.size()) return false;
        for (const auto& x:imgs) {
            const auto it=c.images[j].find(slot++);
            if (it==c.images[j].end()) return false;
            const auto& o=it->second;
            if (o.type!=(x.at("written").get<bool>() ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE) ||
                o.info.imageLayout!=VK_IMAGE_LAYOUT_GENERAL || !o.info.imageView) return false;
            bool found=false;
            for (u32 k=0;k<Images;++k)
                if (plan.images[k].view==x.at("view") && plan.images[k].texture==x.at("texture") &&
                    static_cast<VkImageView>(bindings.images[k])==o.info.imageView) found=true;
            if (!found) return false;
        }
        for (const auto& s:smp) {
            const auto it=c.images[j].find(slot++);
            if (it==c.images[j].end() || it->second.type!=VK_DESCRIPTOR_TYPE_SAMPLER ||
                it->second.info.sampler!=static_cast<VkSampler>(replay.SamplerOf(s))) return false;
        }
    }
    return true;
}
inline u64 Judge(const Capture& c,const Set& set,const Shot& frame,const Deferred& plan,
                 const Bindings& bindings,dataset::Again& replay) {
    auto accepts=[&](const auto& trace){return Ports(trace,frame,plan,bindings,replay);};
    if (!accepts(c)) { Fail("native commands disagree with the recorded resource identities"); return 0; }
    const auto n=plan.passes.size();
    const auto a=n-3;
    Capture error=c;
    error.calls[a].offset-=12;
    if (accepts(error)) Fail("wrong indirect slot escaped");
    error=c;
    std::swap(error.images[a].at(8),error.images[a].at(9));
    if (accepts(error)) Fail("different image in same descriptor type escaped");
    error=c;
    std::swap(error.pushes[a].at(0),error.pushes[a].at(3));
    if (accepts(error)) Fail("equal-size tile range substitution escaped");
    error=c;
    error.calls[a+2].groups[0]++;
    if (accepts(error)) Fail("dispatch group change escaped");
    const dataset::Dispatch* refs[]{frame.clear,frame.cull,frame.populate,frame.game.at(0),frame.game.at(1),frame.game.at(2)};
    const unsigned versions=n==6 ? 7 : 6;
    if (c.invalid || c.pushes.size()!=n || c.versions.size()!=versions) {
        Fail("incomplete private descriptor trace");
        return 0;
    }
    std::set<VkBuffer> used;
    u64 count=0;
    for (unsigned j=0;j<n;++j) {
        const auto& ref=refs[j+6-n]->bindings;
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
    if (used.size()!=versions || count!=(n==6 ? 17u : 13u)) Fail("unexpected private input coverage");
    return count;
}
// Independently identify each actual source in the outer resource table.
// A correct picture by itself can miss an unused wrong table or late copy.
inline bool Ordered(const Capture& c,const Shot& frame,const Deferred& plan,Bindings outer,
                    const render::gpu::HostBuffer& words,dataset::Again& replay) {
    if (c.invalid || c.moves.size()!=4 || c.versions.size()!=2 || plan.passes.size()!=3)
        return false;
    const auto& program=*plan.passes[0].program;
    const auto expected=DescriptorWords(program,plan);
    if (words.Bytes()!=expected.size()*4 ||
        std::memcmp(words.As<const u8>(),expected.data(),words.Bytes())) return false;
    outer.words[program.hash]={words.Handle(),0,words.Bytes()};
    std::set<VkBuffer> forbidden{static_cast<VkBuffer>(words.Handle())};
    for (const auto& b:outer.buffers) if (b.buffer) forbidden.insert(static_cast<VkBuffer>(b.buffer));
    std::set<Buffer> found;
    for (const auto& m:c.moves) {
        if (m.region.dstOffset || !m.dst || !forbidden.insert(m.dst).second) return false;
        unsigned n=0;
        for (auto role:{Buffer::Lights,Buffer::Table,Buffer::Probes,Buffer::Spots}) {
            auto& b=outer.buffers[At(role)];
            if (m.src!=static_cast<VkBuffer>(b.buffer) || m.region.srcOffset!=b.offset ||
                m.region.size!=b.bytes) continue;
            if (!found.insert(role).second) return false;
            b={vk::Buffer(m.dst),0,m.region.size};
            ++n;
        }
        if (n!=1) return false;
    }
    for (const auto& [dst,v]:c.versions) {
        if (!dst || !forbidden.insert(dst).second) return false;
        const auto role=v.size==688 ? Buffer::ViewConstants : Buffer::LightConstants;
        const auto& published=role==Buffer::ViewConstants ? frame.view_constants : frame.light_constants;
        if (v.data!=published || v.size!=published.size() || !found.insert(role).second) return false;
        outer.buffers[At(role)]={vk::Buffer(dst),0,v.size};
    }
    return found.size()==6 && Ports(c,frame,plan,outer,replay);
}
} // namespace pushed

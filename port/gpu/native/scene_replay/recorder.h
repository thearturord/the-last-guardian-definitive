// SPDX-License-Identifier: GPL-2.0-or-later
// recorder: writes a cave dataset out of the running game (default off: TLG_SCENE_CAPTURE=<new folder>). It knows memory, device resources and frames, and no
// pass: a pass's client (shadow_live/capture.cpp is the first) says when a frame is taken, reads its own moments and adds its own reference.
//   <folder>/pieces        every byte run once, by its content (pieces.h)
//   <folder>/frames.jsonl  one line per frame, written when everything it names is in the file
//   <folder>/dispatches.jsonl  one line per kept compute dispatch, in stream order
//   <folder>/dataset.json  what was captured; written last: without it the capture did not end well
// It writes nothing to game memory and changes no decision. Frames it takes are slow (the whole memory is looked through): never for timing.
#pragma once
#include <functional>
#include <memory>
#include <optional>
#include <nlohmann/json.hpp>
#include "common/types.h"
#include "render_gpu/host_buffer.h"
#include "scene_replay/memory.h"
#include "scene_replay/tap.h"

namespace Core::SceneCapture {
using json = nlohmann::json;
[[nodiscard]] bool On();
[[nodiscard]] bool WholeOn();
[[nodiscard]] bool GroupsOn();

/// Device resources to copy at one place of the command stream
struct Wanted {
    struct Buffer { u64 address{}, bytes{}; };
    std::vector<Buffer> buffers; ///< copied every time: a replay may hold the stamps against the bytes
    std::vector<u64> textures;   ///< engine view ids; copied when their stamp or handle is another one than at the last copy
    bool forward_inputs{};       ///< auxiliary S16 data, never a camera or a source for other passes
    bool all_textures{};         ///< copied whatever the stamps say (a burst's ends: is a stamp to be believed?)
    u64 reference_view{};        ///< a depth target as it stands there (0: none)
    std::vector<Buffer> once_buffers; ///< for coverage: once in the whole capture, some with every frame (ExtraBytes), the rest is counted as left over
    std::vector<u64> once_textures;
};
/// One frame on its way. Filled by the client, finished by the recorder once the device has copied.
struct Frame {
    json line; ///< the frame's own record: the client adds to it; the recorder adds "device". With "pass": one more pass of frame "n", in a line of its own
    std::vector<std::pair<std::string, std::string>> texts; ///< kept as pieces, named in line["texts"]
    json snapshots; ///< the recorder's (its writing thread): what Snapshot copied, by name
};

class Recorder {
public:
    static Recorder& Instance();
    /// The memory for the first time, on a thread of its own while the game runs (what it misses comes with the first frame). Once.
    void PrepareBase();
    [[nodiscard]] bool BaseReady() const;
    /// What changed in the memory since the last call. The caller holds whatever keeps the engine still enough for it. The calls of all frames and passes are
    /// numbered ("order"): the memory at one of them is every change up to it
    void TakeMemory(Frame& f, const char* name = "memory");
    /// What a moment's readers saw
    void KeepMoment(Frame& f, const char* name, replay::TracedMemory& memory);
    /// Some targets (engine view ids; 0 is kept as none) as they stand at this place of the frame stream, depth with its stencil. Before the frame's Finish
    std::string Snapshot(std::shared_ptr<Frame> f, const char* name, std::span<const u64> views);
    /// Bytes as they are now, by their content
    std::string Keep(const void* bytes, u64 size);
    /// Puts the copies into the frame stream behind what is in it now; the frame is written when they are done
    std::string Finish(std::shared_ptr<Frame> f, Wanted wanted);
    /// Dispatches of these programs are kept from now on, inputs and results (dispatches.jsonl; tap.h), or no longer. A frame names the last one before its copies
    /// `most_read`: what they only read is left out where it is larger
    void Tap(std::span<const u64> programs, u64 most_read = ~0ull);
    /// The same for programs whose dispatches are kept with all it takes to run them again: images, samplers, push constants, the module, and what they write as it was
    /// before. Stays until the next call. Only in a session with TLG_SCENE_CAPTURE_WHOLE=1 (the modules are kept as they are compiled, long before)
    /// None: no longer from the first frame on that is not captured (FrameLit): what lights the last one comes behind its own passes
    void TapWhole(std::span<const u64> programs);
    /// The render thread, at the G-buffer of every frame, captured or not: what comes by from here to the next call lights this frame. `number`: the captured frame's "n"
    void MaskStep(u64 view, u64 target, u64 depth, u32 slot, bool shade);
    void MaskBoundary(u64 view, u64 attachment, bool before);
    bool ForwardBoundary(u64 view, const char* name, std::span<const u64> targets);
    // Ordered camera observations after forward shading. The snapshot
    // and its optional draw references belong to this camera only.
    bool LateBoundary(u64 view, const char* name, u64 target, u32 mode);
    void LateInputs(u64 view, const char* name, json reference, Wanted inputs);
    void ForwardInputs(u64 view,bool second, json reference, Wanted inputs);
    void FrameLit(std::optional<u64> number);
    void GiveUp(std::shared_ptr<Frame> f, const std::string& why);
    /// No more frames: shaders, totals, dataset.json. Waits for the frames on their way, on the recorder's thread, and for the last one's light (TapWhole)
    void End(json about);

private:
    friend TapCopy TapDispatch(u64, u32, u32, u32, bool, std::span<const TapBinding>, std::span<const vk::DescriptorBufferInfo>, const TapRest*);
    friend bool WantsWhole(u64,u32);
    friend std::string KeepModule(std::span<const u32>);
    Recorder();
    struct State;
    State* s_;
};
} // namespace Core::SceneCapture

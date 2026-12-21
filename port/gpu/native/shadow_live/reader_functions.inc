// The readers' declarations, once for each compilation of reader.cpp (reader.h)
/// Category 0 and the light view's own data at the end of the cull
void ReadView(u64 scene, u64 light_view, shadow::live::ViewFacts& out);
shadow::live::ObjectFact ReadObject(u64 object);
/// A cull view's occluder volumes (any kind of view)
std::vector<shadow::OccluderVolume> ReadOccluders(u64 cull_view);
/// The same in two parts: what the selection needs (into an existing fact, marked not detailed), then its sections
void ReadObjectHead(u64 object, shadow::live::ObjectFact& out);
void ReadSections(u64 object, shadow::live::ObjectFact& out);
/// False: the object is not the one the head was read from any more (its component, model or group was replaced)
bool SameObject(const shadow::live::ObjectFact& head);
/// The heads of every object of category 0, in the engine's order: `size` is told how many, `at` gives the place of each
void ReadHeads(u64 scene, const std::function<void(u32)>& size, const std::function<shadow::live::ObjectFact&(u32)>& at);
/// Light-specific camera inputs and occluders, without the common category 0 list.
void ReadLightOnly(u64 light_view, shadow::live::ViewFacts& out);
/// ReadView with object heads only; the vectors of `out` are reused
void ReadViewHeads(u64 scene, u64 light_view, shadow::live::ViewFacts& out);
/// Asks the cache for what a head is read from (never faults)
void Prefetch(u64 at);
void PrefetchObject(u64 object);
/// The vertex shader object of the depth variant the engine chose for a primitive (its data + 0x48, + 8; kept there from draw to draw); 0: none yet
u64 OwnVertexShader(u64 primitive);
/// The engine's output list of the view (the oracle of our selection)
std::vector<u64> ReadEngineSelection(u64 light_view);
/// The frame view's camera and list split
void ReadCamera(u64 frame_view, shadow::live::ViewFacts& out);
std::array<float, 16> ReadWorld(u64 object);
shadow::live::ModelFact ReadModel(u64 model);
/// False: its constant buffer was being replaced while it was read (the reader takes no engine lock)
bool ReadMaterial(u64 material, shadow::live::MaterialFact& out);
shadow::live::GroupFact ReadGroup(u64 group, u32 view_type);
/// A buffer view object's range (0: none)
shadow::live::BufferFact View(u64 view);
Signature ReadSignature(u64 object);
/// The frame view can be taken over: one list, not cached, no border step
bool ReadPlainView(u64 frame_view);
/// The engine's own constants of a batch: clip from object, 16 floats
std::array<float, 16> ReadBatchMatrix(u64 batch);
/// ... and the base vertex its programs add themselves (dword 52)
u32 ReadBatchBase(u64 batch);
/// The program hash of a shader object, found behind its code as the translation cache names it; 0: not found
u64 ReadShaderHash(u64 object);
/// The three moments a view is read at, in the order the running game allows it. The replay calls the same three over a capture (scene_replay).
/// The cull's end, scene locked: objects with sections, light, occluders, and the engine's selection beside them
void ReadAtCull(u64 scene, u64 light_view, shadow::live::ViewFacts& out, std::vector<u64>& engine_selection);
/// Behind the batches, scene locked: the camera, every shown object's transform, all models and materials of the scene, the own programs' names.
/// What it returns: materials whose constants were being replaced (they count as without constants)
u32 ReadAtBatches(u64 frame_view, shadow::live::ViewFacts& v);
/// The pass itself: the groups' lists of this light pass and the pass's own alpha reference
void ReadAtPass(u64 pass_block, u32 view_type, shadow::live::ViewFacts& v);

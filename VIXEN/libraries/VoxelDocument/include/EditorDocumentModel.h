#pragma once
// Inc1 editor state: a loaded VoxelDocument, its enabled-layer operations, and the
// flatten/save seam. The application owns input history, while each mutation is applied here so
// the headless module remains the single authority for accepted document state.

#include <cstddef>
#include <cstdint>
#include <array>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "Recipe/generated/VoxelDocument.g.h"
#include "Recipe/SdfInstruction.h"
#include "Recipe/RecipeRegistry.h"
#include "Recipe/RecipeServices.h"
#include "EditorDocumentFraming.h"

namespace Vixen::Editor {

enum class DocumentDiagnosticCode : uint8_t {
    None,
    IoError,
    EmptyDocument,
    MalformedDocument,
    TooManyLayers,
    InvalidLayerIndex,
    InvalidLayerMask,
    InvalidProgramField,
    InvalidParameterValue,
    InvalidBlendRadius,
    InvalidLayerName,
    InvalidTransform,
    StaleBakeSnapshot,
    FlattenError,
    WriteError,
    // Catalogue-driven shape edits (appended: ids are stable).
    InvalidPrimitive,
    InvalidLayerOp,
    FieldNotEditable,
    InvalidPrimitiveField,
    InvalidDocumentMaterial,
    InvalidReferenceId,
    TooManyReferences,
    DuplicateReference,
    ReferenceInUse,
    ReferenceNotFound,
    InvalidReferenceLayer,
    InvalidGraphEdit,
    RawProgram,
    InvalidLayerId,
    InvalidWire,
    WireCapacityExceeded,
    WireTypeMismatch,
    WireAlreadyExists,
    WireNotFound,
    LayerDependencyOrder,
    InvalidParameterIndex,
    InvalidParameterName,
    TooManyParameters,
    ParameterInUse,
};

struct DocumentDiagnostic {
    DocumentDiagnosticCode code = DocumentDiagnosticCode::None;
    std::string message;

    void Clear() {
        code = DocumentDiagnosticCode::None;
        message.clear();
    }
};

// An author's comment, as the text source spells it. It belongs to the element that holds it and moves,
// goes away and comes back (undo) with it. `field` names one field of that element, empty = the element.
struct DocumentComment {
    Yeroket::Sdf::Generated::VoxelDocCommentPlace place = Yeroket::Sdf::Generated::VoxelDocCommentPlace::Above;
    std::string field;
    std::string text;
    bool operator==(const DocumentComment&) const = default;
};
using DocumentComments = std::vector<DocumentComment>;

struct EditableDocumentLayer {
    // Stable in-document identity. Legacy files receive ids in memory at load; ids are emitted
    // only after the first v5 feature makes the document a v5 document.
    uint32_t id = 0;
    uint8_t type = 0;
    uint8_t op = 0;
    bool enabled = true;
    float blendRadius = 0.0f;
    std::string name;
    std::vector<Yeroket::Sdf::Generated::SdfInstruction> program;
    DocumentComments comments;
    // One entry per instruction of `program`, or empty when no instruction has a comment.
    std::vector<DocumentComments> instructionComments;
};

enum class LayerPortKind : uint8_t {
    Field = 0,
    Scalar = 1,
    Vector = 2,
    Channel = 3,
    Set = 4,
    Grid = 5,
    Unknown = 255,
};

struct LayerWire {
    uint32_t readerLayerId = 0;
    uint32_t sourceLayerId = 0;
    LayerPortKind type = LayerPortKind::Field;
    std::string input;
    std::string output;
    DocumentComments comments{};
};

struct LayerBinding {
    uint32_t layerId = 0;
    std::string input;
    std::string query;
    DocumentComments comments{};
};

// One input of the document: a named value with a range, which any layer can read by its slot.
struct DocumentParameter {
    Yeroket::Sdf::Generated::VoxelDocParameterHeader header{};
    DocumentComments comments{};
};

// One layer with its place in the stack and the document's links at that moment: what puts the layer (back) in.
struct LayerSnapshot {
    uint32_t index = 0;
    EditableDocumentLayer layer;
    std::vector<LayerWire> wires;
    std::vector<LayerBinding> bindings;
};

// A layer's placement as the editor shows it: position, Euler rotation (degrees, R = Rz * Ry * Rx)
// and per-axis scale. It is stored as the layer program's leading Transform instruction wrapped
// with a closing RestorePos (translation data[0..2], inverse rotation xyzw data[4..7], inverse
// scale data[8..10], distance scale data[11]); the identity placement stores no wrapper at all.
struct LayerTransform {
    std::array<float, 3> position{0.0f, 0.0f, 0.0f};
    std::array<float, 3> rotationDegrees{0.0f, 0.0f, 0.0f};
    std::array<float, 3> scale{1.0f, 1.0f, 1.0f};

    bool IsIdentity() const {
        return position == std::array<float, 3>{0.0f, 0.0f, 0.0f} &&
               rotationDegrees == std::array<float, 3>{0.0f, 0.0f, 0.0f} &&
               scale == std::array<float, 3>{1.0f, 1.0f, 1.0f};
    }
};

// One editable component group of a layer's primitive: an InstructionData argument of the
// generated catalogue (name, width in floats, declared range), with its current value. `name` and
// `type` point into the generated argument table.
struct PrimitiveFieldInfo {
    const char* name = "";
    const char* type = "";
    const char* label = "";   // the catalogue's display label (points into the generated table)
    uint32_t width = 0;
    bool hasRange = false;
    float minimum = 0.0f;
    float maximum = 0.0f;
    bool hasDefault = false;
    std::array<float, 4> defaultValue{0.0f, 0.0f, 0.0f, 0.0f};
    std::array<float, 4> value{0.0f, 0.0f, 0.0f, 0.0f};
};

// The generated graph is the editor's node seam. The storage is owned by the document model;
// callers may inspect the view and diagnostic until the next document mutation. Invalid authored
// programs remain loadable and are represented as raw=true with the located generated diagnostic.
struct LayerGraph {
    Vixen::SVO::Recipe::SdfGraphView view{};
    Vixen::SVO::Recipe::SdfGraphDiagnostic diagnostic{};
    bool raw = true;
};

// R876.3/LM-C1: the set producer's display state is derived from the pinned plan service. The
// model owns the words; the view only renders them. `status` is empty for ordinary field layers.
struct LayerSetState {
    bool producer = false;
    bool offSpine = false;
    bool stale = false;
    uint32_t requested = 0;
    uint32_t produced = 0;
    uint32_t limit = 0;
    uint32_t capacityClass = 0;
    uint32_t producerEvaluations = 0;
    double recomputeMs = 0.0;
    std::string status;
    std::string diagnostic;
};

struct DocumentBakeSnapshot {
    uint64_t revision = 0;
    std::array<float, 6> parameterValues{};
};

// Loads one VoxelDocument and owns the enabled-layer state used by flatten/save operations.
// VoxelDocumentView stores pointers into the owned byte buffer, so Load parses into a candidate
// buffer and replaces the accepted document only after all validation succeeds.
class EditorDocumentModel {
public:
    static constexpr uint32_t kMaximumLayerCount = 32;
    static constexpr size_t kMaximumLayerNameBytes = 31;
    static constexpr uint32_t kMaximumParameterCount = 6;
    static constexpr size_t kMaximumParameterNameBytes = 31;

    // Production uses the pinned process services. Tests and headless callers may supply an
    // explicitly owned service table to prove the editor's loud degradation when optional
    // analysis/plan services are absent; the pointer must outlive this model.
    explicit EditorDocumentModel(
        const Vixen::SVO::Recipe::RecipeServiceApis* serviceApis = nullptr)
        : serviceApis_(serviceApis) {}

    bool Load(const std::string& path, DocumentDiagnostic& diagnostic);

    const Yeroket::Sdf::Generated::VoxelDocumentView& View() const;
    const std::string& SourcePath() const;
    uint32_t LayerCount() const;
    uint32_t EnabledMask() const;
    uint64_t Revision() const;
    uint32_t FormatVersion() const;
    uint32_t LayerId(uint32_t index) const;
    bool LayerIndexForId(uint32_t id, uint32_t& index) const;
    uint32_t NextLayerId() const { return nextLayerId_; }
    bool UsesLayerPorts() const { return v5FeaturesUsed_; }
    const std::vector<LayerWire>& Wires() const { return wires_; }
    const std::vector<LayerBinding>& Bindings() const { return bindings_; }
    std::vector<std::string> LayerWarnings(uint32_t layerId) const;
    LayerSetState GetLayerSetState(uint32_t index) const;

    uint32_t ParameterCount() const;
    std::string ParameterName(uint32_t index) const;
    std::string ParameterUnit(uint32_t index) const;
    uint32_t ParameterSlot(uint32_t index) const;
    float ParameterValue(uint32_t index) const;
    float ParameterDefault(uint32_t index) const;
    float ParameterMin(uint32_t index) const;
    float ParameterMax(uint32_t index) const;
    std::array<float, 6> EffectiveParameterValues() const;
    DocumentBakeSnapshot CaptureBakeSnapshot() const;

    // VDC1 v3 document-level material regions. A zero triple means no material assignment;
    // otherwise ids are nonzero and majorPercent is 1..99, matching the generated writer.
    uint32_t MajorMaterialId() const { return majorMaterialId_; }
    uint32_t MinorMaterialId() const { return minorMaterialId_; }
    uint32_t MajorMaterialPercent() const { return majorMaterialPercent_; }
    bool SetDocumentMaterials(uint32_t major, uint32_t minor, uint32_t majorPercent,
                              DocumentDiagnostic& diagnostic);

    // R872.13: the v5 header's major slot is a +1 reference-table index for this typed
    // document default. Empty means that unmaterialized surfaces use the neutral instance
    // colour. The model owns the authored string; consumers resolve it through the normal
    // material resolver at flatten time.
    const std::string& DocumentDefaultMaterial() const { return defaultMaterial_; }
    bool SetDocumentDefaultMaterial(const std::string& material,
                                    DocumentDiagnostic& diagnostic);

    // VDC1 v4 recipe-reference table. Ids are the authored <pack>:<recipe> strings; layers carry
    // one InvokeRecipe instruction whose data[0] is the table index.
    const std::vector<std::string>& References() const { return references_; }
    bool IsMaterialReference(const std::string& id) const;
    bool AddReference(const std::string& id, DocumentDiagnostic& diagnostic);
    bool RemoveReference(const std::string& id, DocumentDiagnostic& diagnostic);
    bool MakeRecipeReferenceLayer(const std::string& id, const std::string& name,
                                  EditableDocumentLayer& out, DocumentDiagnostic& diagnostic) const;
    static bool ValidateReferenceId(const std::string& id, DocumentDiagnostic& diagnostic);
    bool IsRecipeReferenceLayer(uint32_t index, std::string* id,
                                DocumentDiagnostic& diagnostic) const;

    // All document layer-state mutations pass through these validated operations. The mask
    // accepts only bits corresponding to layers admitted by Load().
    bool SetLayerEnabled(uint32_t index, bool enabled, DocumentDiagnostic& diagnostic);
    bool SetEnabledMask(uint32_t mask, DocumentDiagnostic& diagnostic);
    bool GetLayer(uint32_t index, EditableDocumentLayer& out,
                  DocumentDiagnostic& diagnostic) const;
    bool InsertLayer(uint32_t index, const EditableDocumentLayer& layer,
                     DocumentDiagnostic& diagnostic);
    // Takes the layer out with the links it reads through. Refused (CanDeleteLayer) while another layer reads it.
    bool CanDeleteLayer(uint32_t index, DocumentDiagnostic& diagnostic) const;
    bool DeleteLayer(uint32_t index, EditableDocumentLayer* removed,
                     DocumentDiagnostic& diagnostic);
    // DeleteLayer and InsertLayer(snapshot) are exact inverses.
    bool GetLayerSnapshot(uint32_t index, LayerSnapshot& out, DocumentDiagnostic& diagnostic) const;
    bool InsertLayer(const LayerSnapshot& snapshot, DocumentDiagnostic& diagnostic);
    // A copy of the layer for the place directly above it: its own id and name, reading the same layers.
    bool MakeDuplicate(uint32_t index, LayerSnapshot& out, DocumentDiagnostic& diagnostic) const;
    bool MoveLayer(uint32_t from, uint32_t to, DocumentDiagnostic& diagnostic);
    bool SetLayerProvide(uint32_t layerId, bool provide, DocumentDiagnostic& diagnostic);
    // R872.11: a material is authored as a typed MaterialRef/Attach suffix on the layer's
    // distance program. The reference table remains the single persisted string table used by
    // recipe and material references alike; callers resolve the content id against the pack.
    bool GetLayerMaterial(uint32_t layerId, std::string& out,
                          DocumentDiagnostic& diagnostic) const;
    bool HasLayerMaterials() const;
    bool SetLayerMaterial(uint32_t layerId, const std::string& material,
                          DocumentDiagnostic& diagnostic);
    bool ClearLayerMaterial(uint32_t layerId, DocumentDiagnostic& diagnostic);
    bool AddWire(uint32_t readerLayerId, const std::string& input,
                 uint32_t sourceLayerId, const std::string& port,
                 DocumentDiagnostic& diagnostic);
    bool RemoveWire(uint32_t readerLayerId, const std::string& input,
                    DocumentDiagnostic& diagnostic);
    // Exact inverse seam for a structural graph edit that removes a ReadPort node. The editor
    // action stack restores the authored wire order together with the prior program snapshot.
    bool RestoreWires(const std::vector<LayerWire>& wires, DocumentDiagnostic& diagnostic);
    bool InsertPortRead(uint32_t layerId, uint32_t afterNode, const std::string& source,
                        DocumentDiagnostic& diagnostic);
    // Solo is presentation state: it never changes revision, serialization, or the undo stack.
    bool SetSoloLayer(uint32_t layerId, DocumentDiagnostic& diagnostic);
    void ClearSoloLayer() { soloLayerId_.reset(); }
    std::optional<uint32_t> SoloLayerId() const { return soloLayerId_; }
    bool GetLayerProgramField(uint32_t layerIndex, uint32_t instructionIndex,
                              uint32_t fieldIndex, float& out,
                              DocumentDiagnostic& diagnostic) const;
    bool SetLayerProgramField(uint32_t layerIndex, uint32_t instructionIndex,
                              uint32_t fieldIndex, float value,
                              DocumentDiagnostic& diagnostic);
    bool SetParameterValue(uint32_t index, float value,
                           DocumentDiagnostic& diagnostic);
    // A new input called `name`, with a free slot and the value 1 in the range 0 to 32. It is not in the document yet.
    bool MakeParameter(const std::string& name, DocumentParameter& out, DocumentDiagnostic& diagnostic) const;
    bool GetParameter(uint32_t index, DocumentParameter& out, DocumentDiagnostic& diagnostic) const;
    static bool SetParameterName(DocumentParameter& parameter, const std::string& name, DocumentDiagnostic& diagnostic);
    // Whether `parameter` can stand in the document: beside the others, or in place of the one at `replaced`.
    bool CanHoldParameter(const DocumentParameter& parameter, std::optional<uint32_t> replaced,
                          DocumentDiagnostic& diagnostic) const;
    bool InsertParameter(uint32_t index, const DocumentParameter& parameter, DocumentDiagnostic& diagnostic);
    // Puts another name, range or value in place of the input at `index`.
    bool SetParameter(uint32_t index, const DocumentParameter& parameter, DocumentDiagnostic& diagnostic);
    // Refused while a layer reads the input, also a layer that is turned off.
    bool CanDeleteParameter(uint32_t index, DocumentDiagnostic& diagnostic) const;
    bool DeleteParameter(uint32_t index, DocumentDiagnostic& diagnostic);
    // The layer's program with the shape of one node made larger by an input: its distance minus the input's value.
    // It is not in the document yet. Refused for a node without a shape.
    bool MakeGrownProgram(uint32_t layerIndex, uint32_t nodeIndex, uint32_t parameterIndex,
                          std::vector<Yeroket::Sdf::Generated::SdfInstruction>& program,
                          DocumentDiagnostic& diagnostic) const;

    // Layer blend radius (finite, >= 0), name (1..31 bytes: the VDC1 header keeps nameBytes[32]
    // NUL-terminated) and placement. Every setter validates before it rebuilds, so a rejected
    // call leaves the accepted document and its revision untouched.
    // The value rules are public so a caller can refuse an invalid edit before it records one.
    static bool ValidateBlendRadius(float radius, DocumentDiagnostic& diagnostic);
    static bool ValidateLayerName(const std::string& name, DocumentDiagnostic& diagnostic);
    static bool ValidateLayerTransform(const LayerTransform& transform,
                                       DocumentDiagnostic& diagnostic);
    bool SetLayerBlendRadius(uint32_t index, float radius, DocumentDiagnostic& diagnostic);
    bool SetLayerName(uint32_t index, const std::string& name, DocumentDiagnostic& diagnostic);
    bool GetLayerTransform(uint32_t index, LayerTransform& out,
                           DocumentDiagnostic& diagnostic) const;
    bool SetLayerTransform(uint32_t index, const LayerTransform& transform,
                           DocumentDiagnostic& diagnostic);
    // Replaces one layer's whole program (finite fields, masks whole bytes). Instructions the new
    // program keeps also keep their comments.
    bool SetLayerProgram(uint32_t index,
                         const std::vector<Yeroket::Sdf::Generated::SdfInstruction>& program,
                         DocumentDiagnostic& diagnostic);

    // Whether the document differs from what was last loaded or saved. An edit that is undone does not count.
    bool HasUnsavedChanges() const;
    void MarkSaved();     // The document as it is now has been written to its file.
    void MarkUnsaved();   // That write failed after all.

    // After a save as text: takes over the hash of the written text from the document the author tool
    // brought up to date, so that the next save is checked against that text.
    void AdoptSourceHash(const EditorDocumentModel& saved);
    // Whether both documents were compiled from the same text.
    bool HasSameSource(const EditorDocumentModel& other) const;

    // The exact inverse of any program edit: puts back the program and its comments from a layer
    // snapshot (GetLayer) taken before the edit.
    bool RestoreLayerProgram(uint32_t index, const EditableDocumentLayer& before,
                             DocumentDiagnostic& diagnostic);

    // R876 LM-V1: node-level graph editing. Structural edits are delegated to the generated
    // graph rewrites; argument edits use the generated catalogue and are re-derived before commit.
    const LayerGraph* GetLayerGraph(uint32_t index, DocumentDiagnostic& diagnostic) const;
    // How many domain operations enclose each node, in node order. RestorePos sits level with the operation it closes.
    static std::vector<int> NodeDepths(const LayerGraph& graph);
    struct WrapChoice { uint32_t firstNode = 0; uint32_t lastNode = 0; std::string op; };
    // One entry per domain operation that can wrap this layer's shape.
    std::vector<WrapChoice> WrapChoices(uint32_t layerIndex) const;
    static std::string GraphDiagnosticMessage(
        const Vixen::SVO::Recipe::SdfGraphDiagnostic& diagnostic);
    bool SetNodeArgument(uint32_t layerIndex, uint32_t nodeIndex, std::string_view argumentName,
                         const std::array<float, 4>& value, DocumentDiagnostic& diagnostic);
    bool InsertNodeAfter(uint32_t layerIndex, uint32_t nodeIndex, std::string_view opcode,
                         DocumentDiagnostic& diagnostic);
    bool RemoveNode(uint32_t layerIndex, uint32_t nodeIndex, DocumentDiagnostic& diagnostic);
    bool WrapNodes(uint32_t layerIndex, uint32_t firstNode, uint32_t lastNode,
                   std::string_view domainOpcode, DocumentDiagnostic& diagnostic);

    // Catalogue-driven shape editing (R872.1). A layer is "shape-editable" only when its program is
    // [Transform] + exactly one Primitive-category instruction + [RestorePos]; any other program
    // reports its fields as not editable and refuses writes (no guessing).
    // MakePrimitiveLayer builds one layer holding one instruction of `primitive` with every
    // InstructionData argument at its declared default; it refuses a non-Primitive opcode and a
    // primitive with an argument that declares no default (the diagnostic names it).
    static bool MakePrimitiveLayer(Vixen::SVO::Recipe::SdfOpCode primitive, const std::string& name,
                                   EditableDocumentLayer& out, DocumentDiagnostic& diagnostic);
    // True when MakePrimitiveLayer can build `primitive` (the picker lists exactly these); on false
    // `reason` receives the diagnostic naming the blocking argument.
    static bool CanMakePrimitive(Vixen::SVO::Recipe::SdfOpCode primitive, std::string* reason = nullptr);
    // R872.9 Q1: a newly created primitive lands visible. The size is ONE declared fraction of the document's
    // conservative bound radius (a quarter: big enough to read next to the document, small enough to stay a
    // detail), applied as a uniform scale on the layer's placement Transform (the catalogue defaults stay
    // untouched: the scale divides out the primitive's own default bound radius). The position is the
    // selected layer's placement position offset along a fixed document axis (+Y, up) by the selected
    // layer's bound radius, so the new shape straddles the selected layer's surface. With no selected
    // layer it sits at the document bounds centre. Deterministic and document-only (no camera state).
    static constexpr float kNewPrimitiveBoundsFraction = 0.25f;
    static constexpr std::array<float, 3> kNewPrimitiveAxis{0.0f, 1.0f, 0.0f};
    // Conservative bound sphere of the enabled layers' flattened program, the one rule the editor's
    // preview frames with (parameter maxima in; a non-whitelisted program falls back to the finite editor
    // bake domain). radius is always finite and positive.
    void DerivePreviewBounds(std::array<float, 3>& center, float& radius) const;
    // The same rule over an already flattened entry (the editor's per-edit re-flatten reuses its entry).
    void DeriveBoundsOf(const Vixen::SVO::RecipeRegistry::RecipeEntry& entry, std::array<float, 3>& center,
                        float& radius) const;
    // Places a layer built by MakePrimitiveLayer: wraps its program in the placement Transform per the rule
    // above. `selectedLayer` is the layer to land on (nullopt: document centre). Refuses nothing that
    // MakePrimitiveLayer accepted; a diagnostic is set only on an impossible transform.
    bool PlaceNewPrimitive(EditableDocumentLayer& layer, std::optional<uint32_t> selectedLayer,
                           DocumentDiagnostic& diagnostic) const;

    // Sets the layer's combine op (a value of the generated SdfLayerOpTable).
    bool SetLayerOp(uint32_t index, uint8_t layerOp, DocumentDiagnostic& diagnostic);
    // The primitive opcode of an editable layer; false (with FieldNotEditable) otherwise.
    bool GetLayerPrimitive(uint32_t index, Vixen::SVO::Recipe::SdfOpCode& out,
                           DocumentDiagnostic& diagnostic) const;
    // The editable fields of the layer's primitive in argument-table order; empty with a
    // FieldNotEditable diagnostic when the layer is not shape-editable.
    bool GetLayerPrimitiveFields(uint32_t index, std::vector<PrimitiveFieldInfo>& out,
                                 DocumentDiagnostic& diagnostic) const;
    bool GetLayerPrimitiveField(uint32_t index, const std::string& argumentName,
                                std::array<float, 4>& out, DocumentDiagnostic& diagnostic) const;
    // The value rule of SetLayerPrimitiveField (finite, inside the declared range), public so a
    // caller can refuse before it records an edit.
    static bool ValidatePrimitiveField(const PrimitiveFieldInfo& field, const std::array<float, 4>& value,
                                       DocumentDiagnostic& diagnostic);
    // Writes the first `width` components of `value` (the rest are ignored). A value outside the
    // declared range, a non-finite value, an unknown argument or a non-editable layer is refused
    // and leaves the document and its revision untouched.
    bool SetLayerPrimitiveField(uint32_t index, const std::string& argumentName,
                                const std::array<float, 4>& value, DocumentDiagnostic& diagnostic);

    // Pure presentation of a catalogue opcode name: split at camel-case boundaries ("CappedTorus" ->
    // "Capped Torus"). Ids, selectors and action params keep the exact opcode name; the catalogue
    // declares no per-opcode display name (a later kernel question), so this is display only.
    static std::string DisplayName(std::string_view opcodeName);
    // How well `filter` matches a primitive (case-insensitive, over the opcode name and its display
    // text): 0 = a prefix of either, 1 = a prefix of one of the display words, 2 = a substring, -1 = no
    // match. An empty filter matches everything at rank 0. The flyout lists matches by rank, then name.
    static int FilterRank(std::string_view opcodeName, std::string_view filter);
    // The flyout's rows: every primitive MakePrimitiveLayer can build, read from the generated op table, that
    // matches `filter`, ordered by FilterRank then opcode name.
    struct PrimitiveChoice {
        std::string name;      // the exact opcode name (ids and action params)
        std::string display;   // DisplayName(name)
        std::string category;  // the catalogue category ("Primitive")
    };
    static std::vector<PrimitiveChoice> CreatablePrimitives(std::string_view filter = {});

    std::string LayerName(uint32_t i) const;
    static const char* OpName(uint8_t op);

    using RecipeReferenceResolver = std::function<bool(const std::string& reference,
                                                       uint32_t& recipeId)>;
    using MaterialReferenceResolver = std::function<bool(const std::string& reference,
                                                         uint32_t& materialId)>;
    bool Flatten(std::vector<uint8_t>& outVrc1Blob, DocumentDiagnostic& diagnostic) const;
    bool Flatten(std::vector<uint8_t>& outVrc1Blob,
                 const MaterialReferenceResolver& materialResolver,
                 DocumentDiagnostic& diagnostic) const;

    // Flattens directly into a RecipeRegistry::RecipeEntry ready to Register()/bake. VRC1 remains
    // the persistence/export format through Flatten(); this preview-only seam avoids a temporary
    // serialize/parse/copy round-trip.
    bool FlattenToRecipeEntry(Vixen::SVO::RecipeRegistry::RecipeEntry& outEntry,
                              DocumentDiagnostic& diagnostic) const;
    bool FlattenToRecipeEntry(Vixen::SVO::RecipeRegistry::RecipeEntry& outEntry,
                              const DocumentBakeSnapshot& snapshot,
                              DocumentDiagnostic& diagnostic) const;
    bool FlattenToRecipeEntry(Vixen::SVO::RecipeRegistry::RecipeEntry& outEntry,
                              const DocumentBakeSnapshot& snapshot,
                              const RecipeReferenceResolver& resolver,
                              bool skipUnresolvedReferences,
                              DocumentDiagnostic& diagnostic) const;
    bool FlattenToRecipeEntry(Vixen::SVO::RecipeRegistry::RecipeEntry& outEntry,
                              const DocumentBakeSnapshot& snapshot,
                              const RecipeReferenceResolver& recipeResolver,
                              const MaterialReferenceResolver& materialResolver,
                              bool skipUnresolvedReferences,
                              DocumentDiagnostic& diagnostic) const;
    bool FlattenToRecipeEntry(Vixen::SVO::RecipeRegistry::RecipeEntry& outEntry,
                              const DocumentBakeSnapshot& snapshot,
                              const RecipeReferenceResolver& recipeResolver,
                              const MaterialReferenceResolver& materialResolver,
                              bool skipUnresolvedReferences,
                              uint32_t& documentDefaultMaterial,
                              DocumentDiagnostic& diagnostic) const;

    // Encodes the accepted document (layers, enabled state, parameter values) as VDC1 bytes.
    bool Serialize(std::vector<uint8_t>& bytes, DocumentDiagnostic& diagnostic) const;

    // Writes the accepted document with its current enabled-layer state.
    bool Save(const std::string& outPath, DocumentDiagnostic& diagnostic) const;

private:
    static uint32_t ValidMaskForLayerCount(uint32_t count);
    std::vector<EditableDocumentLayer> CopyLayers() const;
    std::vector<DocumentParameter> CopyParameters() const;
    std::vector<Yeroket::Sdf::Generated::VoxelDocReference> CopyReferences() const;
    std::vector<Yeroket::Sdf::Generated::VoxelDocBinding> CopyBindings() const;
    bool ValidateWireSet(const std::vector<LayerWire>& wires,
                         const std::vector<EditableDocumentLayer>& layers,
                         DocumentDiagnostic& diagnostic) const;
    bool BuildEvaluationMask(std::vector<uint8_t>& mask, DocumentDiagnostic& diagnostic) const;
    static LayerPortKind InferPortKind(std::string_view name);
    static bool ValidatePortName(std::string_view name, DocumentDiagnostic& diagnostic);
    bool CanInsertLayer(uint32_t index, DocumentDiagnostic& diagnostic) const;
    std::string NameForCopy(const std::string& name) const;
    // Rebuild with the enabled state that each layer carries.
    bool RebuildKeepingEnabled(std::vector<EditableDocumentLayer> layers, DocumentDiagnostic& diagnostic);
    bool Rebuild(std::vector<EditableDocumentLayer> layers,
                 std::vector<DocumentParameter> inputs,
                 uint32_t enabledMask, DocumentDiagnostic& diagnostic);
    std::vector<uint8_t> savedBytes_;
    mutable uint64_t comparedRevision_ = 0;   // the revision `unsaved_` was worked out for
    mutable bool unsaved_ = false;

    // Appends the edit section (source hash and comments) to the document made of these layers, or nothing
    // when this document was not compiled for editing.
    bool AppendEditSection(const std::vector<EditableDocumentLayer>& layers,
                           const std::vector<DocumentParameter>& inputs, std::vector<uint8_t>& document,
                           DocumentDiagnostic& diagnostic) const;
    void RefreshLayerGraphs();

    std::vector<uint8_t> rawBytes_;
    Yeroket::Sdf::Generated::VoxelDocumentView view_{};
    std::string sourcePath_;
    uint32_t enabledMask_ = 0;
    uint64_t revision_ = 0;
    uint32_t authoredFormatVersion_ = 1;
    uint32_t nextLayerId_ = 1;
    bool v5FeaturesUsed_ = false;
    std::vector<uint32_t> layerIds_;
    std::vector<LayerWire> wires_;
    std::vector<LayerBinding> bindings_;
    std::optional<uint32_t> soloLayerId_;
    // A Provide toggle temporarily replaces the ordinary layer op. Keep that op in editor state
    // so turning the mark off is reversible without inventing a new operation value.
    std::unordered_map<uint32_t, uint8_t> provideFallbackOps_;
    uint32_t majorMaterialId_ = 0;
    uint32_t minorMaterialId_ = 0;
    uint32_t majorMaterialPercent_ = 0;
    std::string defaultMaterial_;
    std::vector<std::string> references_;
    bool serializationDirty_ = false;
    std::vector<LayerGraph> layerGraphs_;
    std::vector<std::vector<Vixen::SVO::Recipe::SdfGraphNode>> layerGraphNodes_;
    std::vector<std::vector<Vixen::SVO::Recipe::SdfGraphInputSocket>> layerGraphInputs_;
    std::vector<std::vector<Vixen::SVO::Recipe::SdfGraphOutputSocket>> layerGraphOutputs_;
    const Vixen::SVO::Recipe::RecipeServiceApis* serviceApis_ = nullptr;
    // The plan service owns the keyed producer memory across preview refreshes. It is mutable
    // because flattening is a const snapshot operation; the document state itself remains
    // immutable while a worker consumes the generated plan and caller-owned set bytes.
    mutable std::unique_ptr<Vixen::SVO::Recipe::RecipePlanWorkspace> planWorkspace_;
    struct PlanPreviewStats {
        uint32_t setLayerId = 0;
        uint32_t capacityClass = 0;
        uint32_t producerEvaluations = 0;
        double recomputeMs = 0.0;
        uint64_t revision = 0;
        bool valid = false;
    };
    mutable PlanPreviewStats planPreviewStats_;
};

// The registry number of the first pack recipe that a document calls; the others count on from it. A program holds the
// number as a float, so it has to stay below 2^24.
inline constexpr uint32_t kFirstPackRecipeNumber = 1u;

// Replaces every recipe call in `entry` with the program of the recipe it names, so that analysis, preview shader and
// bake all read one program without calls. `callees` holds entries that are themselves ready to be called.
bool WriteOutRecipeCalls(Vixen::SVO::RecipeRegistry::RecipeEntry& entry, const Vixen::SVO::RecipeRegistry& callees,
                         DocumentDiagnostic& diagnostic);

// Replaces every parameter read with the entry's own value of it, and refuses a read of more than a single value.
// A called recipe needs this: inside its caller the same slot is a parameter of the caller.
bool WriteOutParameterReads(Vixen::SVO::RecipeRegistry::RecipeEntry& entry, DocumentDiagnostic& diagnostic);

// Writes the entry's default material into its program when neither the program nor its placed copies have a material.
// An exported or called recipe needs this: it is only a program, and a default beside it would be lost.
void WriteDefaultMaterial(Vixen::SVO::RecipeRegistry::RecipeEntry& entry);
// Gives `frame`, whose centre is the centre of the entry's bound, the cells of a coarse grid around that bound that can
// hold a surface. Costs about 65 ms for a large recipe, so it is for framing and not for every edit. The cells stay empty
// when the kernel analysis has no grid for the recipe.
void DeriveFilledCells(Vixen::SVO::RecipeRegistry::RecipeEntry entry, EditorCameraFrame& frame);

}  // namespace Vixen::Editor

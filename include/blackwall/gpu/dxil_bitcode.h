// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace blackwall::dxil {
class BitcodeModule;
}

namespace blackwall::gpu {
struct DxilBarrierLdsReport;
struct DxilBarrierLdsAccess;
size_t ElideRedundantBarriers(dxil::BitcodeModule& mod, DxilBarrierLdsReport* report);
size_t ElideMonotonicWaveAnyTrue(dxil::BitcodeModule& mod, DxilBarrierLdsReport* report);
size_t HoistUniformLaneBroadcasts(dxil::BitcodeModule& mod, DxilBarrierLdsReport* report);
size_t FuseCrossHalfWaveExchanges(dxil::BitcodeModule& mod, DxilBarrierLdsReport* report);
size_t ParallelizeSerialLdsClears(dxil::BitcodeModule& mod, DxilBarrierLdsReport* report);
size_t RunDxilBarrierLdsPasses(dxil::BitcodeModule& mod, DxilBarrierLdsReport* report);
}  // namespace blackwall::gpu

namespace blackwall::dxil {

class DxilRegPressureOptimizer;

struct Ty {
    uint32_t id = 0;
    bool operator==(const Ty& o) const { return id == o.id; }
    bool operator!=(const Ty& o) const { return id != o.id; }
};

struct V {
    enum class Kind : uint8_t { Global, Func, Const, Inst };
    Kind kind = Kind::Const;
    uint32_t id = 0;

    static V Global(uint32_t i) { return {Kind::Global, i}; }
    static V Func(uint32_t i) { return {Kind::Func, i}; }
    static V Const(uint32_t i) { return {Kind::Const, i}; }
    static V Inst(uint32_t i) { return {Kind::Inst, i}; }

    bool operator==(const V& o) const { return kind == o.kind && id == o.id; }
    bool operator!=(const V& o) const { return !(*this == o); }
};

struct Md {
    uint32_t id = 0;
};

enum class Bin : uint8_t {
    Add = 0,
    Sub = 1,
    Mul = 2,
    UDiv = 3,
    SDiv = 4,
    URem = 5,
    Shl = 7,
    LShr = 8,
    AShr = 9,
    And = 10,
    Or = 11,
    Xor = 12,
};

enum class Rmw : uint8_t {
    Xchg = 0,
    Add = 1,
    Sub = 2,
    And = 3,
    Or = 5,
    Xor = 6,
    Max = 7,
    Min = 8,
    UMax = 9,
    UMin = 10,
};

enum class Cast : uint8_t {
    Trunc = 0,
    ZExt = 1,
    SExt = 2,
    FpToUi = 3,
    FpToSi = 4,
    UiToFp = 5,
    SiToFp = 6,
    FpTrunc = 7,
    FpExt = 8,
    Bitcast = 11,
};

namespace pred {
inline constexpr uint8_t kFalse = 0;
inline constexpr uint8_t kOeq = 1;
inline constexpr uint8_t kOgt = 2;
inline constexpr uint8_t kOge = 3;
inline constexpr uint8_t kOlt = 4;
inline constexpr uint8_t kOle = 5;
// Ordered-not-equal, LLVM's `one`: true only when the operands are ordered and
// unequal.  `kUne` below is its negation (`une` is true when they are equal or
// either is a NaN), which is the pair `v_cmp_lg_*`/`v_cmp_nlg_*` state.
inline constexpr uint8_t kOne = 6;
inline constexpr uint8_t kOrd = 7;
inline constexpr uint8_t kUno = 8;
inline constexpr uint8_t kUeq = 9;
inline constexpr uint8_t kUgt = 10;
inline constexpr uint8_t kUge = 11;
inline constexpr uint8_t kUlt = 12;
inline constexpr uint8_t kUle = 13;
inline constexpr uint8_t kUne = 14;
inline constexpr uint8_t kTrue = 15;
inline constexpr uint8_t kEq = 32;
inline constexpr uint8_t kNe = 33;
inline constexpr uint8_t kUgtI = 34;
inline constexpr uint8_t kUgeI = 35;
inline constexpr uint8_t kUltI = 36;
inline constexpr uint8_t kUleI = 37;
inline constexpr uint8_t kSgt = 38;
inline constexpr uint8_t kSge = 39;
inline constexpr uint8_t kSlt = 40;
inline constexpr uint8_t kSle = 41;
}  // namespace pred

enum class Attr : uint8_t {
    ReadNone = 1,
    NoUnwind = 2,
    ReadOnly = 3,
    NoDuplicate = 4,
};

struct Term {
    enum class Kind : uint8_t { Ret, Br, CondBr };
    Kind kind = Kind::Ret;
    V cond{};
    size_t target = 0;
    size_t false_target = 0;

    static Term Ret() { return {Kind::Ret, {}, 0, 0}; }
    static Term Br(size_t t) { return {Kind::Br, {}, t, 0}; }
    static Term CondBr(V c, size_t t, size_t f) { return {Kind::CondBr, c, t, f}; }
};

class BitcodeModule {
    friend class DxilRegPressureOptimizer;

public:
    Ty Void();
    Ty Int(uint32_t bits);
    Ty Float();
    Ty Double();
    Ty Ptr(Ty to, uint32_t space = 0);
    Ty Array(uint32_t n, Ty elem);
    Ty Struct(std::vector<Ty> fields);
    Ty NamedStruct(const std::string& name, std::vector<Ty> fields);
    Ty FuncTy(Ty ret, std::vector<Ty> params);

    V IntConst(Ty ty, int64_t val);
    V I32(uint32_t val);
    V I8(uint8_t val);
    V Bool(bool val);
    V F32Bits(uint32_t bits);
    V Undef(Ty ty);
    V Aggregate(Ty ty, const std::vector<V>& fields);

    V Function(const std::string& name, Ty ty, std::optional<Attr> attr, bool has_body);
    V Global(const std::string& name, Ty ty, uint32_t space);
    V ConstantGlobal(const std::string& name, V init);

    size_t NewBlock();
    Ty TypeOf(V v) const;

    /// Declares the basic blocks `func`'s body is made of, in the order the
    /// writer emits them: the first one is the function's entry block.  A
    /// caller that never calls this keeps the single-function layout the
    /// translator has always written, where every block belongs to the first
    /// function that has a body.  A hull program needs a second body (its patch
    /// constant function), which is what this is for; the blocks of one
    /// function must not be mixed with another's, because a body's edges only
    /// reach its own blocks.
    void FunctionBody(V func, std::vector<size_t> blocks);

    V EmitBin(size_t block, Bin op, V a, V b);
    V EmitCast(size_t block, Cast op, V v, Ty to);
    V EmitCmp(size_t block, uint8_t p, V a, V b);
    V EmitSelect(size_t block, V cond, V t, V f);
    V EmitExtract(size_t block, V agg, uint32_t idx);
    V EmitCall(size_t block, V func, std::vector<V> args);
    V EmitPhi(size_t block, Ty ty);
    void SetPhi(V phi, std::vector<std::pair<V, size_t>> incoming);
    V EmitElement(size_t block, V ptr, V index);
    /// A pointer to the field of a named struct a pointer names: the GEP an
    /// aggregate's member is reached through, `getelementptr ptr, 0, index`.
    V EmitField(size_t block, V ptr, uint32_t index);
    /// A stack slot for `allocated`, whose pointer its uses name.  Allocated in
    /// the block it is emitted into, which is the entry block of a module that
    /// wants a static alloca, as `dx.op.dispatchMesh`'s payload is.
    V EmitAlloca(size_t block, Ty allocated);
    V EmitLoad(size_t block, V ptr);
    void EmitStore(size_t block, V ptr, V val);
    V EmitAtomic(size_t block, Rmw op, V ptr, V val);
    V EmitCmpXchg(size_t block, V ptr, V expected, V desired);
    void Terminate(size_t block, Term term);
    /// The terminator a block currently ends with, which is what the writer
    /// emits: an empty answer is a block no terminator was written for.  A
    /// caller that has to put a guard edge in front of a block's own exit reads
    /// it here, moves it into a continuation block and terminates the block it
    /// came from (stage i354's loop counters).
    std::optional<Term> Terminator(size_t block) const;
    /// Moves every body instruction and the terminator of `from` to `to`,
    /// leaving `from`'s phis in place and its body and terminator empty.  A
    /// loop guard that has to sit ahead of the loop body splits the header this
    /// way: the guard keeps the header block (and its phis, and the edges that
    /// enter it), and the moved body becomes the continuation the guard's exit
    /// test branches to (issue #840).
    void MoveBody(size_t from, size_t to);

    Md MdStr(const std::string& s);
    Md MdValue(V v);
    Md MdNode(std::vector<std::optional<Md>> ops);
    void NamedMd(const std::string& name, std::vector<Md> nodes);

    /// Returns true if a named metadata node with the given name exists.
    bool HasNamedMd(const std::string& name) const;

    friend struct gpu::DxilBarrierLdsAccess;
    friend size_t gpu::ElideRedundantBarriers(BitcodeModule& mod, gpu::DxilBarrierLdsReport* report);
    friend size_t gpu::ElideMonotonicWaveAnyTrue(BitcodeModule& mod, gpu::DxilBarrierLdsReport* report);
    friend size_t gpu::HoistUniformLaneBroadcasts(BitcodeModule& mod, gpu::DxilBarrierLdsReport* report);
    friend size_t gpu::FuseCrossHalfWaveExchanges(BitcodeModule& mod, gpu::DxilBarrierLdsReport* report);
    friend size_t gpu::ParallelizeSerialLdsClears(BitcodeModule& mod, gpu::DxilBarrierLdsReport* report);
    friend size_t gpu::RunDxilBarrierLdsPasses(BitcodeModule& mod, gpu::DxilBarrierLdsReport* report);

    /// Runs the optimization pipeline over the module and returns how many
    /// changes it made (a change is a folded instruction, a simplified phi or
    /// branch, a dropped unreachable block or a removed dead instruction).
    ///
    /// It is a fixpoint: constant folding, the integer identities, the
    /// selects whose condition or arms make them constant, the phis that
    /// reduce to one of their incoming values and the conditional branches on
    /// a constant all rewrite uses, dead pure instructions are erased, and
    /// basic blocks no path from the entry block reaches are dropped together
    /// with the phi incoming edges that named them.  It is sound by design:
    /// every substitute value dominates the uses it replaces (a phi is only
    /// simplified when its block has one predecessor or when every incoming
    /// value is the same one), and nothing that reaches memory, a barrier, a
    /// wave operation, a resource or an output is ever removed.  A second call
    /// on a module the first one finished reports 0.
    size_t Optimize();

    /// Issue #527: the loop-shape normalizer, run behind the default-off
    /// BLACKWALL_LOOP_SHAPE switch.  It works per function body, so a hull
    /// program's entry and patch constant function are each normalized on their
    /// own and never branch into each other.  Per body it gives the module one
    /// return block (a block whose terminator is Ret, reached by Branch from
    /// every former early exit of that body), one latch per natural loop (a
    /// single block that branches to the header, joining the values the old
    /// latches supplied) and one exit block per natural loop (a single block
    /// that dispatches back to the loop's old exit targets).  The values the
    /// module computes and its effects are unchanged.  Returns how many changes
    /// it made; a second call reports 0.  `report`, when given, is filled with
    /// the shape the module has after the pass last ran; `return_blocks` counts
    /// one return block per function body.
    struct LoopShapeReport {
        uint32_t return_blocks = 0;
        uint32_t loops = 0;
        uint32_t loops_with_multiple_latches = 0;
        uint32_t loops_with_multiple_exits = 0;
    };
    size_t NormalizeLoopShape(LoopShapeReport* report = nullptr);

    /// Issue #644: the RDNA 2 pixel discard gate (gate 2 of 4). `dx.op.discard`
    /// calls that end a return block are moved into one shared exit block, and
    /// every return block branches there instead of returning, so a pixel
    /// program has one exit block and the killed lanes stay alive through the
    /// program's remaining work. A return block whose last instruction is not
    /// the discard call (an observable side effect after the discard) keeps its
    /// call where it is. Returns how many discard calls were moved; a program
    /// with fewer than two return blocks, or with no discard call to move,
    /// answers 0 and is left unchanged.
    size_t UnifyPixelDiscardExits();

    /// Issue #644: the AMD-only repeated-count test fold (gate 3 of 4). A join
    /// block whose body is join phis, one integer comparison of a phi against a
    /// constant, and the conditional branch that comparison decides, is
    /// bypassed on every incoming edge whose phi value is a constant: the edge
    /// goes straight to the branch side the constant takes. The fold only
    /// fires when the module makes the same comparison against the same
    /// constant somewhere else (the repeated count test), and only for an edge
    /// that can be redirected without breaking the graph: the destination must
    /// carry no phis, the join must keep at least one predecessor, and no other
    /// block may read the join's phis. Returns how many edges were bypassed.
    size_t FoldRepeatedCountTest();

    /// Whether the module carries a function declaration (a body-less
    /// function) with this exact name.  Diagnostics for the sweep's tests, in
    /// the same spirit as the instruction and block counts.
    bool HasFunctionDeclaration(std::string_view name) const;

    /// Removes the function declarations no live instruction uses any more: a
    /// `dx.op` import the lifter declared for a use the optimizer has since
    /// folded away (the call stood in a branch the fixpoint dropped, or the
    /// fold replaced the value the call produced) is a declaration dxil.dll
    /// refuses the whole module for ("External function 'dx.op...' is
    /// unused"), so a module that was valid before the pass ran must not carry
    /// it.  Body-less functions only: the entry point and every other function
    /// with a body stay whatever their use count is.  Returns how many
    /// declarations were removed.
    size_t SweepUnusedDeclarations();

    /// The instructions the module still holds: the phis and body entries of
    /// the blocks that have not been dropped.  Diagnostics for the optimizer's
    /// tests.
    size_t InstructionCount() const;

    /// The basic blocks the module holds, dropped ones excluded.
    size_t BlockCount() const;

    /// Whether the module still holds an instruction that computes on a 64-bit
    /// integer, or on a double: its result or one of its operands carries that
    /// type.  Dropped blocks do not count, and a folded instruction does - the
    /// writer still emits it with its resolved arguments, so dxil.dll sees it.
    /// A DXIL entry point's shader flags have to name the features the module
    /// actually carries, which is why the lifter asks this after the
    /// optimization fixpoint has run (i351: the read-back answers for the
    /// module, not for the lowering's own bookkeeping).
    bool UsesInt64() const;
    bool UsesDouble() const;

    /// Whether the module still holds a call to a `dx.op.wave*` function: the
    /// same rule the validator's own flag collection follows for the wave
    /// operations bit (i351).  Dropped blocks do not count; a folded call
    /// still does, because the writer emits it.
    bool UsesWaveOps() const;

    /// Whether the module still holds a typed UAV load: a `dx.op.textureLoad`
    /// whose mip/sample-index operand is `undef`, the form a UAV handle takes
    /// (the lifter's sampled loads pass a level or zero there).  dxil.dll
    /// requires the TypedUAVLoadAdditionalFormats shader flag for a
    /// multi-component typed UAV load and refuses it otherwise.
    bool UsesTypedUavLoad() const;

    /// Whether the module asks for D3D 11.1's double extensions: it holds a
    /// double division or a conversion between an integer and a double.  The
    /// flag is that narrow in the validator's own collection (the doubles flag
    /// alone covers every other use of the type), so a module that only adds and
    /// multiplies doubles must not declare it.
    bool UsesDoubleExtensions() const;

    std::vector<uint8_t> Write() const;

private:
    struct TypeDef {
        enum class Kind : uint8_t { Void, Int, Float, Double, Ptr, Struct, Array, Func };
        Kind kind = Kind::Void;
        uint32_t a = 0;
        uint32_t b = 0;
        std::optional<std::string> name;
        std::vector<Ty> elems;
        bool operator==(const TypeDef& o) const {
            return kind == o.kind && a == o.a && b == o.b && name == o.name && elems == o.elems;
        }
    };

    struct ConstDef {
        enum class Kind : uint8_t { Int, Float, Undef, Aggregate };
        Ty ty{};
        Kind kind = Kind::Undef;
        int64_t iv = 0;
        uint32_t fv = 0;
        std::vector<uint32_t> agg;
        bool operator==(const ConstDef& o) const {
            return ty == o.ty && kind == o.kind && iv == o.iv && fv == o.fv && agg == o.agg;
        }
    };

    struct GlobalDef {
        std::string name;
        Ty ty{};
        Ty ptr{};
        uint32_t space = 0;
        std::optional<uint32_t> init;
    };

    struct FuncDef {
        std::string name;
        Ty ty{};
        std::optional<Attr> attr;
        bool body = false;
    };

    struct InstDef {
        enum class Kind : uint8_t {
            Bin, Cast, Cmp, Select, Extract, Call, Phi, Gep, Load, Store, AtomicRmw, CmpXchg,
            Alloca
        };
        Ty ty{};
        Kind kind = Kind::Bin;
        uint8_t sub = 0;
        uint32_t u32 = 0;
        Ty aux_ty{};
        std::vector<V> args;
        std::vector<std::pair<V, size_t>> phi_in;
    };

    struct BlockDef {
        std::vector<uint32_t> phis;
        std::vector<uint32_t> body;
        std::optional<Term> term;
    };

    struct MdDef {
        enum class Kind : uint8_t { Str, Value, Node };
        Kind kind = Kind::Str;
        std::string str;
        Ty ty{};
        V val{};
        std::vector<std::optional<Md>> nodes;
    };

    // Whether a live instruction's result or one of its operands is a value of
    // the asked-for scalar type (`double_wanted`: a double; otherwise an
    // integer of `int_bits` bits).
    bool UsesScalar(bool double_wanted, uint32_t int_bits) const;

    Ty InternType(TypeDef def);
    V InternConst(ConstDef def);
    bool IsVoid(Ty t) const;
    V PushInst(size_t block, InstDef inst);
    std::vector<bool> ComputeLive() const;
    /// The block lists the writer emits, one per function that has a body: the
    /// declared ones, or every block under the first body function.
    std::vector<std::pair<uint32_t, std::vector<size_t>>> FunctionBodies() const;

    std::vector<TypeDef> types_;
    std::vector<ConstDef> consts_;
    std::vector<GlobalDef> globals_;
    std::vector<FuncDef> funcs_;
    std::vector<InstDef> insts_;
    std::vector<BlockDef> blocks_;
    std::vector<MdDef> mds_;
    // Instruction ids the optimization pass has already folded away.
    std::vector<uint8_t> folded_;
    // Blocks the optimization pass found no path to, indexed like `blocks_`.
    std::vector<uint8_t> dropped_;
    std::vector<std::pair<std::string, std::vector<Md>>> named_mds_;
    // The blocks of each function that has a body, as declared by
    // `FunctionBody`.  Empty means "one function, every block".
    std::vector<std::pair<uint32_t, std::vector<size_t>>> func_bodies_;
};

// Wraps LLVM 3.7 bitcode into a standard 24-byte DXIL program header chunk payload.
std::vector<uint8_t> WrapDxilProgram(
    uint16_t prog_type,
    uint8_t sm_major,
    uint8_t sm_minor,
    uint32_t dxil_version,
    const std::vector<uint8_t>& bitcode);

struct SigElement {
    std::string name;
    uint32_t index = 0;
    uint8_t kind = 0;    // 0 arbitrary, 1 vertex id, 3 position, 16 target
    uint8_t comp = 9;    // 1 i1, 4 i32, 5 u32, 9 f32
    uint8_t interp = 0;  // 0 none, 1 constant, 2 linear
    std::optional<uint32_t> row;
    uint8_t col = 0;
    uint8_t cols = 4;
    uint8_t usage = 0xF;
    // The rows the element covers.  Above one, the element is a group: the
    // module's metadata states one element for it and the container's signature
    // part holds one entry per row (the tessellation factors are the case).
    uint8_t rows = 1;
    // A system value that spans more than one semantic index carries the whole
    // list: `SV_TessFactor` of a triangle patch is indices {0, 1, 2} in three
    // rows, which is the shape dxc writes for it.  Empty means the single
    // `index` above.
    std::vector<uint32_t> indices;
    // The container's own system-value number, where the stage decides it: the
    // tessellation factors are named per tessellator domain
    // (`FINAL_TRI_EDGE_TESSFACTOR`, `FINAL_QUAD_INSIDE_TESSFACTOR`, ...) while
    // the module's metadata only says `TessFactor`.
    std::optional<uint32_t> sysvalue;
};

struct PsvBinding {
    uint32_t kind = 0;       // 1 sampler, 2 CBV, 4 raw SRV, 7 raw UAV
    uint32_t space = 0;
    uint32_t reg = 0;
    uint32_t dxil_kind = 0;  // 13 cbuffer, 14 sampler, 11 raw_buffer, etc.
    // How many consecutive registers the range covers.  `PSV0` records both
    // bounds, so a range another part of the module declares (a descriptor
    // table's span, stage F23) has to be stated here too.
    uint32_t reg_count = 1;
};

struct PsvInfo {
    uint8_t stage = 5;  // 0 PS, 1 VS, 2 GS, 3 HS, 4 DS, 5 CS, 13 MS
    bool flag = false;  // VS: writes SV_Position; PS: writes depth
    std::vector<SigElement> inputs;
    std::vector<SigElement> outputs;
    // A mesh program's per-primitive outputs, which take the container's PSG1
    // signature and the third slot of the entry's signature metadata.
    std::vector<SigElement> prim_outputs;
    std::vector<PsvBinding> bindings;
    std::array<uint32_t, 3> threads = {0, 0, 0};
    std::optional<uint32_t> wave_size;
    std::string entry_name;
    // An amplification program's payload size in bytes (stage 14), which its
    // runtime info's stage union starts with.
    uint32_t payload_bytes = 0;
    // A mesh program's declared maxima and output topology (stage 13).
    uint32_t mesh_max_vertices = 0;
    uint32_t mesh_max_primitives = 0;
    uint32_t mesh_topology = 0;
    // A hull program's control point counts and tessellation state (stage 3),
    // and a domain program's input control point count and tessellator domain
    // (stage 4).  `patch_constants` is the third signature of both - the patch
    // constant signature - which takes the container's PSG1 part.
    uint32_t hs_input_control_points = 0;
    uint32_t hs_output_control_points = 0;
    uint32_t hs_tessellator_domain = 0;
    uint32_t hs_tessellator_output_primitive = 0;
    uint32_t ds_input_control_points = 0;
    uint32_t ds_tessellator_domain = 0;
    std::vector<SigElement> patch_constants;
    // A geometry program's state (stage 2): the input primitive, the output
    // topology, which streams are active and the declared vertex maximum.
    uint32_t gs_input_primitive = 0;
    uint32_t gs_max_vertex_count = 0;
    uint32_t gs_output_topology = 0;
    uint32_t gs_output_stream_mask = 0;
    bool output_position_present = false;
};

// Builds an ISG1/OSG1 signature chunk payload.
std::vector<uint8_t> BuildSignaturePart(const std::vector<SigElement>& elements, bool is_input);

// Builds a PSV0 runtime info v2 chunk payload.
std::vector<uint8_t> BuildPsv0Part(const PsvInfo& info);

// One function of a DXR shader library, as the container's `RDAT` part (stage
// F26) describes it: the name the module's function carries, the name a state
// object looks the export up by, the `ShaderKind` it is (7 RayGeneration, 8
// Intersection, 9 AnyHit, 10 ClosestHit, 11 Miss, 12 Callable) and the byte
// sizes of the ray payload and intersection attributes its signature carries.
// One resource of the module's `dx.resources` table, as the `RDAT` resource
// table records it (the class, the `ResourceKind`, the range it covers and the
// name it carries).  An export names the resources it reaches by index into
// this table.
struct RdatResource {
    uint32_t cls = 0;  // 0 SRV, 1 UAV, 2 CBV, 3 sampler
    uint32_t kind = 0;  // the DXIL `ResourceKind`
    uint32_t id = 0;
    uint32_t space = 0;
    uint32_t lower = 0;  // first register of the range
    uint32_t upper = 0;  // last register of the range
    std::string name;    // empty: the record names no string
    uint32_t flags = 0;
};
struct RdatExport {
    std::string function_name;
    std::string export_name;
    uint32_t shader_kind = 7;
    uint32_t payload_bytes = 0;
    uint32_t attribute_bytes = 0;
    // The module's feature words, the two dxc writes in every function record
    // (`GetFeatureInfo` of the flags the module declares, then zero).
    uint32_t feature_info1 = 0;
    uint32_t feature_info2 = 0;
    // The minor shader model the export's own features require (the major is
    // always 6): 6.3 for an export dxc would take as-is, 6.5 once it runs an
    // inline ray query, which is the floor dxil.dll reads back.
    uint32_t minimum_target_minor = 0x63u;
    // The module's resources this export reaches, by index into the resource
    // table `BuildRdatPart` is handed.  An export that reaches none states
    // none, and the runtime data marks its record with no reference.
    std::vector<uint32_t> resources;
};

// Builds the `RDAT` (runtime data) part a `lib_6_x` container has to carry:
// the string buffer, the resource table (one record per resource of the
// module's `dx.resources`, present only when a resource exists), the function
// table that describes each export, and the index arrays the function records
// name their resource sets by - which is the table set dxc writes, and where a
// state object reads a shader library's exports and bindings from.  dxil.dll
// refuses a library container without one ("Missing part 'Runtime Data (RDAT)'
// required by module"), and refuses one whose tables disagree with the
// module's own metadata, which is why this exists beside the module itself.
std::vector<uint8_t> BuildRdatPart(const std::vector<RdatResource>& resources,
                                   const std::vector<RdatExport>& exports);

// Packages FourCC chunks into a valid DXBC container with the D3D12 MD5 digest.
std::vector<uint8_t> BuildDxbcContainer(
    const std::vector<std::pair<std::string, std::vector<uint8_t>>>& parts);

}  // namespace blackwall::dxil

// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include <map>
#include <set>
#include <tuple>

#include <fmt/format.h>
#include <sirit/sirit.h>

#include "common/assert.h"
#include "shader/v2/spirv/spirv_aux.h"

namespace GcnV2::Spirv {

namespace {

using Sirit::Id;

constexpr u32 SpirvVersion1_5 = 0x00010500;

/// The auxiliary shaders that turn rect and quad lists into tessellated patches: a rect list's
/// fourth vertex is the one opposite the right angle, a quad list's control points are reordered
/// for the quad domain, and the evaluation stage passes the control points through.
class AuxTessShader : public Sirit::Module {
public:
    explicit AuxTessShader(const Shader::HwFragmentRuntimeInfo& info)
        : Sirit::Module{SpirvVersion1_5}, fs{info} {
        void_id = TypeVoid();
        bool_id = TypeBool();
        float_id = TypeFloat(32U);
        uint_id = TypeUInt(32);
        int_id = TypeInt(32, true);
        bvec2_id = TypeVector(bool_id, 2U);
        vec3_id = TypeVector(float_id, 3U);
        vec4_id = TypeVector(float_id, 4U);
        vec2_id = TypeVector(float_id, 2U);
        int_zero = Constant(int_id, 0);
        float_min_one = Constant(float_id, -1.0f);
        float_one = Constant(float_id, 1.0f);

        // gl_PerVertex
        const Id float_arr{TypeArray(float_id, Constant(uint_id, 1U))};
        per_vertex_type = TypeStruct(vec4_id, float_id, float_arr, float_arr);
        Decorate(per_vertex_type, spv::Decoration::Block);
        const std::array builtins{spv::BuiltIn::Position, spv::BuiltIn::PointSize,
                                  spv::BuiltIn::ClipDistance, spv::BuiltIn::CullDistance};
        for (u32 member = 0; member < builtins.size(); ++member) {
            MemberDecorate(per_vertex_type, member, spv::Decoration::BuiltIn,
                           static_cast<u32>(builtins[member]));
        }
    }

    /// A rect list draws rects as three vertices: the patch gets the fourth, opposite the
    /// vertex at the right angle (the one whose neighbours share its x or y), as v0 * b0 +
    /// v1 * b1 + v2 * b2 with that vertex's weight -1, the others' 1.
    void EmitRectListTCS() {
        DefineEntry(spv::ExecutionModel::TessellationControl);
        StoreUnitTessFactors();
        const Id ptr_out{TypePointer(spv::StorageClass::Output, vec4_id)};
        const Id ptr_in{TypePointer(spv::StorageClass::Input, vec4_id)};

        Id pos[3];
        for (s32 k = 0; k < 3; ++k) {
            pos[k] = OpLoad(vec4_id, OpAccessChain(ptr_in, gl_in, S32(k), int_zero));
        }
        // equal(pos[i].xy, pos[i + 1].xy)
        Id xy_equal_next[3];
        for (s32 k = 0; k < 3; ++k) {
            const Id self{OpVectorShuffle(vec2_id, pos[k], pos[k], 0U, 1U)};
            const Id next{OpVectorShuffle(vec2_id, pos[(k + 1) % 3], pos[(k + 1) % 3], 0U, 1U)};
            xy_equal_next[k] = OpFOrdEqual(bvec2_id, self, next);
        }
        Id weight[3];
        Id is_corner[3];
        for (s32 k = 0; k < 3; ++k) {
            const Id prev = xy_equal_next[(k + 2) % 3];
            const Id x_eq{OpLogicalAnd(bool_id, OpCompositeExtract(bool_id, xy_equal_next[k], 0U),
                                       OpCompositeExtract(bool_id, prev, 1U))};
            const Id y_eq{OpLogicalAnd(bool_id, OpCompositeExtract(bool_id, xy_equal_next[k], 1U),
                                       OpCompositeExtract(bool_id, prev, 0U))};
            is_corner[k] = OpLogicalOr(bool_id, x_eq, y_eq);
            weight[k] = OpSelect(float_id, is_corner[k], float_min_one, float_one);
        }
        const auto interpolate = [&](Id a, Id b, Id d) {
            const Id p0{OpVectorTimesScalar(vec4_id, a, weight[0])};
            const Id p2{OpVectorTimesScalar(vec4_id, d, weight[2])};
            const Id p1{OpVectorTimesScalar(vec4_id, b, weight[1])};
            return OpFAdd(vec4_id, p0, OpFAdd(vec4_id, p1, p2));
        };
        // Invocations 0-2 take the vertices from the corner on, invocation 3 the new one.
        Id first{OpSelect(int_id, is_corner[2], S32(2), S32(0))};
        first = OpSelect(int_id, is_corner[1], S32(1), first);
        const Id invocation_id{OpLoad(int_id, gl_invocation_id)};
        const Id is_fourth{OpIEqual(bool_id, invocation_id, S32(3))};
        const Id shifted{OpIAdd(int_id, first, invocation_id)};
        const Id index{OpSMod(int_id, shifted, S32(3))};

        const Id pos3{interpolate(pos[0], pos[1], pos[2])};
        const Id in_ptr{OpAccessChain(ptr_in, gl_in, index, S32(0))};
        const Id position{OpSelect(vec4_id, is_fourth, pos3, OpLoad(vec4_id, in_ptr))};
        OpStore(OpAccessChain(ptr_out, gl_out, invocation_id, S32(0)), position);

        for (size_t k = 0; k < inputs.size(); ++k) {
            const Id v0{OpLoad(vec4_id, OpAccessChain(ptr_in, inputs[k], S32(0)))};
            const Id v1{OpLoad(vec4_id, OpAccessChain(ptr_in, inputs[k], S32(1)))};
            const Id v2{OpLoad(vec4_id, OpAccessChain(ptr_in, inputs[k], S32(2)))};
            const Id fourth{interpolate(v0, v1, v2)};
            const Id param{OpLoad(vec4_id, OpAccessChain(ptr_in, inputs[k], index))};
            const Id value{OpSelect(vec4_id, is_fourth, fourth, param)};
            OpStore(OpAccessChain(ptr_out, outputs[k], invocation_id), value);
        }
        Finish();
    }

    /// A quad list's four vertices as control points, reordered (1, 2, 0, 3) for the quad
    /// domain's corner order.
    void EmitQuadListTCS() {
        DefineEntry(spv::ExecutionModel::TessellationControl);
        const Id ptr_func_int{TypePointer(spv::StorageClass::Function, int_id)};
        const Id array_type{TypeArray(int_id, S32(4))};
        const Id order{ConstantComposite(array_type, S32(1), S32(2), S32(0), S32(3))};
        const Id indices{AddLocalVariable(TypePointer(spv::StorageClass::Function, array_type),
                                          spv::StorageClass::Function, order)};
        StoreUnitTessFactors();
        const Id invocation_id{OpLoad(int_id, gl_invocation_id)};
        const Id ptr_out{TypePointer(spv::StorageClass::Output, vec4_id)};
        const Id ptr_in{TypePointer(spv::StorageClass::Input, vec4_id)};
        const Id index{OpLoad(int_id, OpAccessChain(ptr_func_int, indices, invocation_id))};

        const Id in_position{OpLoad(vec4_id, OpAccessChain(ptr_in, gl_in, index, S32(0)))};
        OpStore(OpAccessChain(ptr_out, gl_out, invocation_id, S32(0)), in_position);
        for (size_t k = 0; k < inputs.size(); ++k) {
            const Id param{OpLoad(vec4_id, OpAccessChain(ptr_in, inputs[k], index))};
            OpStore(OpAccessChain(ptr_out, outputs[k], invocation_id), param);
        }
        Finish();
    }

    /// Each tessellated vertex is control point (int(v) * 2 + int(u)).
    void EmitPassthroughTES() {
        DefineEntry(spv::ExecutionModel::TessellationEvaluation);
        const Id ptr_in{TypePointer(spv::StorageClass::Input, float_id)};
        const Id u{OpLoad(float_id, OpAccessChain(ptr_in, gl_tess_coord, S32(0)))};
        const Id v{OpLoad(float_id, OpAccessChain(ptr_in, gl_tess_coord, S32(1)))};
        const Id doubled{OpIMul(int_id, OpConvertFToS(int_id, v), S32(2))};
        const Id index{OpIAdd(int_id, doubled, OpConvertFToS(int_id, u))};
        const Id ptr_vec4_out{TypePointer(spv::StorageClass::Output, vec4_id)};
        const Id ptr_vec4_in{TypePointer(spv::StorageClass::Input, vec4_id)};
        const Id position{OpLoad(vec4_id, OpAccessChain(ptr_vec4_in, gl_in, index, S32(0)))};
        OpStore(OpAccessChain(ptr_vec4_out, gl_per_vertex, S32(0)), position);
        for (size_t k = 0; k < inputs.size(); ++k) {
            const Id param{OpLoad(vec4_id, OpAccessChain(ptr_vec4_in, inputs[k], index))};
            OpStore(outputs[k], param);
        }
        Finish();
    }

private:
    Id S32(s32 number) {
        return Constant(int_id, number);
    }

    void Finish() {
        OpReturn();
        OpFunctionEnd();
    }

    /// Outer levels 1 (four), inner 1 (two): one patch, no subdivision.
    void StoreUnitTessFactors() {
        const Id ptr_out{TypePointer(spv::StorageClass::Output, float_id)};
        for (s32 i = 0; i < 4; ++i) {
            OpStore(OpAccessChain(ptr_out, gl_tess_level_outer, S32(i)), float_one);
        }
        for (s32 i = 0; i < 2; ++i) {
            OpStore(OpAccessChain(ptr_out, gl_tess_level_inner, S32(i)), float_one);
        }
    }

    Id AddInterface(spv::StorageClass storage, Id type) {
        const Id variable{AddGlobalVariable(TypePointer(storage, type), storage)};
        interfaces.push_back(variable);
        return variable;
    }

    void DefineEntry(spv::ExecutionModel stage_model) {
        for (const auto cap : {spv::Capability::Shader, spv::Capability::Tessellation}) {
            AddCapability(cap);
        }
        const Id function_type{TypeFunction(void_id)};
        main = OpFunction(void_id, spv::FunctionControlMask::MaskNone, function_type);
        if (stage_model != spv::ExecutionModel::TessellationControl) {
            AddExecutionMode(main, spv::ExecutionMode::Quads);
            AddExecutionMode(main, spv::ExecutionMode::VertexOrderCw);
            AddExecutionMode(main, spv::ExecutionMode::SpacingEqual);
        } else {
            AddExecutionMode(main, spv::ExecutionMode::OutputVertices, 4U);
        }
        DefineInputs(stage_model);
        DefineOutputs(stage_model);
        AddEntryPoint(stage_model, main, "main", interfaces);
        AddLabel(OpLabel());
    }

    void DefineInputs(spv::ExecutionModel stage_model) {
        if (stage_model != spv::ExecutionModel::TessellationEvaluation) {
            gl_invocation_id = AddInterface(spv::StorageClass::Input, int_id);
            Decorate(gl_invocation_id, spv::Decoration::BuiltIn, spv::BuiltIn::InvocationId);
        } else {
            gl_tess_coord = AddInterface(spv::StorageClass::Input, vec3_id);
            Decorate(gl_tess_coord, spv::Decoration::BuiltIn, spv::BuiltIn::TessCoord);
        }
        const Id per_vertex_array{TypeArray(per_vertex_type, Constant(uint_id, 32U))};
        gl_in = AddInterface(spv::StorageClass::Input, per_vertex_array);
        const Id param_array{TypeArray(vec4_id, S32(32))};
        inputs.reserve(fs.num_inputs);
        for (u32 k = 0; k < fs.num_inputs; ++k) {
            const auto& input = fs.inputs[k];
            if (input.IsDefault()) {
                continue;
            }
            inputs.push_back(AddInterface(spv::StorageClass::Input, param_array));
            Decorate(inputs.back(), spv::Decoration::Location, input.param_index);
        }
    }

    void DefineOutputs(spv::ExecutionModel stage_model) {
        const bool is_tcs = stage_model == spv::ExecutionModel::TessellationControl;
        if (is_tcs) {
            const Id per_vertex_array{TypeArray(per_vertex_type, Constant(uint_id, 4U))};
            gl_out = AddInterface(spv::StorageClass::Output, per_vertex_array);
            const Id arr2{TypeArray(float_id, Constant(uint_id, 2U))};
            gl_tess_level_inner = AddInterface(spv::StorageClass::Output, arr2);
            Decorate(gl_tess_level_inner, spv::Decoration::Patch);
            Decorate(gl_tess_level_inner, spv::Decoration::BuiltIn, spv::BuiltIn::TessLevelInner);
            const Id arr4{TypeArray(float_id, Constant(uint_id, 4U))};
            gl_tess_level_outer = AddInterface(spv::StorageClass::Output, arr4);
            Decorate(gl_tess_level_outer, spv::Decoration::Patch);
            Decorate(gl_tess_level_outer, spv::Decoration::BuiltIn, spv::BuiltIn::TessLevelOuter);
        } else {
            gl_per_vertex = AddInterface(spv::StorageClass::Output, per_vertex_type);
        }
        outputs.reserve(fs.num_inputs);
        for (u32 k = 0; k < fs.num_inputs; ++k) {
            const auto& input = fs.inputs[k];
            if (input.IsDefault()) {
                continue;
            }
            const Id param_array_type{is_tcs ? TypeArray(vec4_id, S32(4)) : vec4_id};
            outputs.push_back(AddInterface(spv::StorageClass::Output, param_array_type));
            Decorate(outputs.back(), spv::Decoration::Location, input.param_index);
        }
    }

    Shader::HwFragmentRuntimeInfo fs;
    Id main;
    Id void_id;
    Id bool_id;
    Id int_id;
    Id uint_id;
    Id float_id;
    Id vec4_id;
    Id vec3_id;
    Id vec2_id;
    Id bvec2_id;
    Id float_one;
    Id float_min_one;
    Id int_zero;
    Id per_vertex_type;
    Id gl_in;
    Id gl_out;
    Id gl_per_vertex;
    Id gl_tess_level_inner;
    Id gl_tess_level_outer;
    Id gl_tess_coord;
    Id gl_invocation_id;
    std::vector<Id> outputs;
    std::vector<Id> inputs;
    std::vector<Id> interfaces;
};

bool IsClipDistance(Shader::Output output) {
    return output >= Shader::Output::ClipDist0 && output <= Shader::Output::ClipDist7;
}

/// Reads the vec4 inputs holding clip distances; demotes the invocation for each negative one.
class DiscardShader : public Sirit::Module {
public:
    explicit DiscardShader(const std::array<Shader::OutputMap, 3>& outputs)
        : Sirit::Module{SpirvVersion1_5} {
        void_id = TypeVoid();
        bool_id = TypeBool();
        float_id = TypeFloat(32);
        vec4_id = TypeVector(float_id, 4);
        float_zero = Constant(float_id, 0.0f);
        for (u8 location = 0; location < 3; ++location) {
            for (u8 elem = 0; elem < 4; ++elem) {
                if (IsClipDistance(outputs.at(location).at(elem))) {
                    clip_components.emplace_back(location, elem);
                }
            }
        }
    }

    void Emit() {
        std::set<u8> locations;
        for (const auto& [location, elem] : clip_components) {
            locations.insert(location);
        }
        ASSERT_MSG(locations.size() <= 2, "more than 2 clip planes locations");

        AddCapability(spv::Capability::Shader);
        AddExtension("SPV_EXT_demote_to_helper_invocation");
        AddCapability(spv::Capability::DemoteToHelperInvocation);
        SetMemoryModel(spv::AddressingModel::Logical, spv::MemoryModel::GLSL450);
        const Id void_function{TypeFunction(void_id)};
        const Id main = OpFunction(void_id, spv::FunctionControlMask::MaskNone, void_function);

        const Id input_vec4 = TypePointer(spv::StorageClass::Input, vec4_id);
        const std::vector<u8> location_list(locations.begin(), locations.end());
        std::array<Id, 2> inputs{};
        for (size_t i = 0; i < location_list.size(); ++i) {
            inputs[i] = AddGlobalVariable(input_vec4, spv::StorageClass::Input);
            Decorate(inputs[i], spv::Decoration::Location, location_list[i]);
            Name(inputs[i], fmt::format("ccdist{}_in", i));
        }
        AddEntryPoint(spv::ExecutionModel::Fragment, main, "main",
                      std::span(inputs).first(location_list.size()));
        AddExecutionMode(main, spv::ExecutionMode::OriginUpperLeft);
        AddLabel(OpLabel());

        std::map<u8, Id> values;
        for (size_t i = 0; i < location_list.size(); ++i) {
            const Id value = OpLoad(vec4_id, inputs[i]);
            values[location_list[i]] = value;
            Name(value, fmt::format("ccdist{}", i));
        }
        for (const auto& [location, elem] : clip_components) {
            const Id plane = OpCompositeExtract(float_id, values[location], elem);
            Name(plane, fmt::format("plane{}", location * 4 + elem));
            const Id clipped = OpFOrdLessThan(bool_id, plane, float_zero);
            const Id kill_label{OpLabel()};
            const Id merge_label{OpLabel()};
            OpSelectionMerge(merge_label, spv::SelectionControlMask::MaskNone);
            OpBranchConditional(clipped, kill_label, merge_label);
            AddLabel(kill_label);
            OpDemoteToHelperInvocationEXT();
            OpBranch(merge_label);
            AddLabel(merge_label);
        }
        OpReturn();
        OpFunctionEnd();
    }

private:
    Id void_id;
    Id bool_id;
    Id float_id;
    Id vec4_id;
    Id float_zero;
    std::vector<std::tuple<u8, u8>> clip_components;
};

} // namespace

std::vector<u32> EmitAuxTessShader(AuxTessKind kind, const Shader::HwFragmentRuntimeInfo& fs_info) {
    AuxTessShader shader{fs_info};
    switch (kind) {
    case AuxTessKind::QuadListTCS:
        shader.EmitQuadListTCS();
        break;
    case AuxTessKind::RectListTCS:
        shader.EmitRectListTCS();
        break;
    case AuxTessKind::PassthroughTES:
        shader.EmitPassthroughTES();
        break;
    }
    return shader.Assemble();
}

std::vector<u32> EmitDiscardFragmentShader(const std::array<Shader::OutputMap, 3>& outputs) {
    DiscardShader shader{outputs};
    shader.Emit();
    return shader.Assemble();
}

} // namespace GcnV2::Spirv

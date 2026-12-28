#include "SpirvReflector.h"
#include "Logger.h"
#include "spirv_reflect.h"
#include "Hash.h"
#include <algorithm>
#include <stdexcept>
#include <sstream>
#include <iomanip>

namespace ShaderManagement {

namespace {

// ===== Type Conversion Helpers =====

/**
 * @brief Convert SPIRV-Reflect type to our SpirvTypeInfo
 */
SpirvTypeInfo ConvertType(const ::SpvReflectTypeDescription* typeDesc) {
    SpirvTypeInfo info;

    if (!typeDesc) {
        return info;
    }

    // Determine base type
    switch (typeDesc->type_flags) {
        case SPV_REFLECT_TYPE_FLAG_VOID:
            info.baseType = SpirvTypeInfo::BaseType::Void;
            break;
        case SPV_REFLECT_TYPE_FLAG_BOOL:
            info.baseType = SpirvTypeInfo::BaseType::Boolean;
            info.width = 32;  // Booleans are typically 32-bit
            break;
        case SPV_REFLECT_TYPE_FLAG_INT:
            // signedness: 0 = unsigned (GLSL uint), 1 = signed (GLSL int) -- SPIRV-Reflect's own
            // convention (spirv_reflect.h). Pre-existing gap fixed here (Sampled Lighting Inc2
            // M2): this always collapsed to BaseType::Int regardless of signedness, so any bare
            // scalar `uint` field reflected as Int -- invisible until something actually routed a
            // uint32_t resource through PushConstantGathererNode's generic ExtractTypedResource
            // path (not the CameraData/InputState field-extraction shortcut most existing push
            // constant fields use), where the resulting (Int,1,0,0) dispatch-table key mismatched
            // the real uint32_t-typed Resource and threw bad_any_cast in Resource::GetHandle.
            info.baseType = (typeDesc->traits.numeric.scalar.signedness == 0)
                ? SpirvTypeInfo::BaseType::UInt
                : SpirvTypeInfo::BaseType::Int;
            info.width = typeDesc->traits.numeric.scalar.width;
            break;
        case SPV_REFLECT_TYPE_FLAG_FLOAT:
            info.baseType = SpirvTypeInfo::BaseType::Float;
            info.width = typeDesc->traits.numeric.scalar.width;
            break;
        case SPV_REFLECT_TYPE_FLAG_STRUCT:
            info.baseType = SpirvTypeInfo::BaseType::Struct;
            info.structName = typeDesc->type_name ? typeDesc->type_name : "AnonymousStruct";
            break;
        case SPV_REFLECT_TYPE_FLAG_ARRAY:
            // For arrays, we need to check if it's runtime-sized (dims_count == 0)
            // If runtime-sized, use the element type instead of Array base type
            info.arraySize = typeDesc->traits.array.dims_count > 0 ?
                typeDesc->traits.array.dims[0] : 0;

            // If runtime-sized array (SSBO), extract element type from array element
            if (info.arraySize == 0 && typeDesc->traits.array.dims_count == 0) {
                // Runtime-sized array - use uint32_t as generic element type
                // The actual element type would require recursively parsing typeDesc members
                // For SSBOs with runtime arrays, uint32_t provides safe generic access
                info.baseType = SpirvTypeInfo::BaseType::UInt;
                info.width = 32;
            } else {
                info.baseType = SpirvTypeInfo::BaseType::Array;
            }
            break;
        case SPV_REFLECT_TYPE_FLAG_VECTOR:
            info.baseType = SpirvTypeInfo::BaseType::Vector;
            info.vecSize = typeDesc->traits.numeric.vector.component_count;
            info.width = typeDesc->traits.numeric.scalar.width;
            break;
        case SPV_REFLECT_TYPE_FLAG_MATRIX:
            info.baseType = SpirvTypeInfo::BaseType::Matrix;
            info.columns = typeDesc->traits.numeric.matrix.column_count;
            info.rows = typeDesc->traits.numeric.matrix.row_count;
            info.width = typeDesc->traits.numeric.scalar.width;
            break;
        case SPV_REFLECT_TYPE_FLAG_EXTERNAL_IMAGE:
            info.baseType = SpirvTypeInfo::BaseType::Image;
            break;
        case SPV_REFLECT_TYPE_FLAG_EXTERNAL_SAMPLER:
            info.baseType = SpirvTypeInfo::BaseType::Sampler;
            break;
        case SPV_REFLECT_TYPE_FLAG_EXTERNAL_SAMPLED_IMAGE:
            info.baseType = SpirvTypeInfo::BaseType::SampledImage;
            break;
        case SPV_REFLECT_TYPE_FLAG_EXTERNAL_ACCELERATION_STRUCTURE:
            info.baseType = SpirvTypeInfo::BaseType::AccelerationStructure;
            break;
        default:
            // Handle combinations (e.g., ARRAY | VECTOR)
            if (typeDesc->type_flags & SPV_REFLECT_TYPE_FLAG_ARRAY) {
                info.arraySize = typeDesc->traits.array.dims_count > 0 ?
                    typeDesc->traits.array.dims[0] : 0;

                // If runtime-sized array (SSBO), use uint32_t as element type
                if (info.arraySize == 0 && typeDesc->traits.array.dims_count == 0) {
                    info.baseType = SpirvTypeInfo::BaseType::UInt;
                    info.width = 32;
                } else {
                    info.baseType = SpirvTypeInfo::BaseType::Array;
                }
            } else if (typeDesc->type_flags & SPV_REFLECT_TYPE_FLAG_VECTOR) {
                // Integer vectors retain their scalar kind for typed resource dispatch.
                if (typeDesc->type_flags & SPV_REFLECT_TYPE_FLAG_INT) {
                    info.baseType = typeDesc->traits.numeric.scalar.signedness == 0
                        ? SpirvTypeInfo::BaseType::UInt : SpirvTypeInfo::BaseType::Int;
                    info.width = typeDesc->traits.numeric.scalar.width;
                } else {
                    info.baseType = SpirvTypeInfo::BaseType::Vector;
                }
                info.vecSize = typeDesc->traits.numeric.vector.component_count;
            }
            break;
    }

    if (info.baseType == SpirvTypeInfo::BaseType::Vector ||
        info.baseType == SpirvTypeInfo::BaseType::Matrix) {
        if (typeDesc->type_flags & SPV_REFLECT_TYPE_FLAG_INT) {
            info.componentType = typeDesc->traits.numeric.scalar.signedness
                ? SpirvTypeInfo::BaseType::Int
                : SpirvTypeInfo::BaseType::UInt;
        } else {
            info.componentType = SpirvTypeInfo::BaseType::Float;
        }
    }

    // Size information
    info.sizeInBytes = typeDesc->traits.numeric.scalar.width / 8;
    if (info.baseType == SpirvTypeInfo::BaseType::Vector || info.vecSize > 1) {
        info.sizeInBytes *= info.vecSize;
    } else if (info.baseType == SpirvTypeInfo::BaseType::Matrix) {
        info.sizeInBytes = (info.width / 8) * info.rows * info.columns;
    }

    // Alignment (typically same as size for basic types)
    info.alignment = info.sizeInBytes;

    return info;
}

/**
 * @brief Convert VkDescriptorType to string for documentation
 */
const char* DescriptorTypeToString(VkDescriptorType type) {
    switch (type) {
        case VK_DESCRIPTOR_TYPE_SAMPLER: return "Sampler";
        case VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER: return "CombinedImageSampler";
        case VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE: return "SampledImage";
        case VK_DESCRIPTOR_TYPE_STORAGE_IMAGE: return "StorageImage";
        case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER: return "UniformBuffer";
        case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER: return "StorageBuffer";
        case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC: return "UniformBufferDynamic";
        case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC: return "StorageBufferDynamic";
        case VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT: return "InputAttachment";
        case VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR: return "AccelerationStructure";
        default: return "Unknown";
    }
}

/**
 * @brief Convert SPIRV-Reflect descriptor type to Vulkan descriptor type
 */
VkDescriptorType ConvertDescriptorType(::SpvReflectDescriptorType spvType) {
    switch (spvType) {
        case SPV_REFLECT_DESCRIPTOR_TYPE_SAMPLER:
            return VK_DESCRIPTOR_TYPE_SAMPLER;
        case SPV_REFLECT_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER:
            return VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        case SPV_REFLECT_DESCRIPTOR_TYPE_SAMPLED_IMAGE:
            return VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
        case SPV_REFLECT_DESCRIPTOR_TYPE_STORAGE_IMAGE:
            return VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        case SPV_REFLECT_DESCRIPTOR_TYPE_UNIFORM_BUFFER:
            return VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        case SPV_REFLECT_DESCRIPTOR_TYPE_STORAGE_BUFFER:
            return VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        case SPV_REFLECT_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC:
            return VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
        case SPV_REFLECT_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC:
            return VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC;
        case SPV_REFLECT_DESCRIPTOR_TYPE_INPUT_ATTACHMENT:
            return VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT;
        case SPV_REFLECT_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR:
            return VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR;
        default:
            return VK_DESCRIPTOR_TYPE_MAX_ENUM;
    }
}

/**
 * @brief Convert shader stage to Vulkan flag bits
 */
VkShaderStageFlagBits ShaderStageToVulkan(ShaderStage stage) {
    switch (stage) {
        case ShaderStage::Vertex:   return VK_SHADER_STAGE_VERTEX_BIT;
        case ShaderStage::Fragment: return VK_SHADER_STAGE_FRAGMENT_BIT;
        case ShaderStage::Compute:  return VK_SHADER_STAGE_COMPUTE_BIT;
        case ShaderStage::Geometry: return VK_SHADER_STAGE_GEOMETRY_BIT;
        case ShaderStage::TessControl: return VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT;
        case ShaderStage::TessEval: return VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT;
        case ShaderStage::Mesh:     return VK_SHADER_STAGE_MESH_BIT_EXT;
        case ShaderStage::Task:     return VK_SHADER_STAGE_TASK_BIT_EXT;
        case ShaderStage::RayGen:   return VK_SHADER_STAGE_RAYGEN_BIT_KHR;
        case ShaderStage::Miss:     return VK_SHADER_STAGE_MISS_BIT_KHR;
        case ShaderStage::ClosestHit: return VK_SHADER_STAGE_CLOSEST_HIT_BIT_KHR;
        case ShaderStage::AnyHit:   return VK_SHADER_STAGE_ANY_HIT_BIT_KHR;
        case ShaderStage::Intersection: return VK_SHADER_STAGE_INTERSECTION_BIT_KHR;
        case ShaderStage::Callable: return VK_SHADER_STAGE_CALLABLE_BIT_KHR;
        default: return VK_SHADER_STAGE_ALL;
    }
}

/**
 * @brief Helper to recursively extract struct members from SpvReflectBlockVariable
 */
void ExtractBlockMembers(
    const ::SpvReflectBlockVariable* blockVar,
    std::vector<SpirvStructMember>& outMembers
) {
    if (!blockVar) return;

    // Recursively process all members
    for (uint32_t i = 0; i < blockVar->member_count; ++i) {
        const auto& member = blockVar->members[i];

        SpirvStructMember spirvMember;
        spirvMember.name = member.name ? member.name : "";
        spirvMember.offset = member.offset;

        // Extract stride information
        spirvMember.arrayStride = member.array.stride;
        // SPIRV-Reflect populates `member.array` for fixed arrays, but runtime
        // arrays can leave it empty while retaining the ArrayStride decoration
        // on the array type itself (type_description). Preserve that stride so
        // SSBO tails such as FrameHitPayload hitRecords[] expose their real
        // element layout to callers.
        if (spirvMember.arrayStride == 0 && member.type_description) {
            spirvMember.arrayStride = member.type_description->traits.array.stride;
        }
        spirvMember.matrixStride = member.numeric.matrix.stride;

        // Check if this is a matrix type by checking matrix stride
        if (member.numeric.matrix.stride > 0 && member.numeric.matrix.column_count > 0) {
            // This is a matrix - use matrix information from block variable
            spirvMember.type.baseType = SpirvTypeInfo::BaseType::Matrix;
            spirvMember.type.columns = member.numeric.matrix.column_count;
            spirvMember.type.rows = member.numeric.matrix.row_count;
            spirvMember.type.width = member.numeric.scalar.width;
            spirvMember.type.sizeInBytes = member.size;
            spirvMember.type.alignment = spirvMember.matrixStride;
        }
        // Nested struct handling
        else if (member.member_count > 0) {
            spirvMember.type.baseType = SpirvTypeInfo::BaseType::Struct;
            spirvMember.type.structName = member.type_description && member.type_description->type_name
                ? member.type_description->type_name
                : "NestedStruct";
            spirvMember.type.sizeInBytes = member.size;
            // Recurse so a nested struct (e.g. the element type of an SSBO
            // array-of-struct like `OctreeConfig configs[]`) surfaces its own
            // members with per-field offsets (relative to the nested struct).
            ExtractBlockMembers(&member, spirvMember.members);
        }
        // Other types - use type_description
        else {
            spirvMember.type = ConvertType(member.type_description);
        }

        outMembers.push_back(spirvMember);
    }
}

} // anonymous namespace

// ===== SpirvTypeInfo Methods =====

std::string SpirvTypeInfo::ToCppType() const {
    std::ostringstream oss;

    switch (baseType) {
        case BaseType::Void:
            oss << "void";
            break;
        case BaseType::Boolean:
            oss << "bool";
            break;
        case BaseType::Int:
            if (vecSize > 1) oss << (width == 64 ? "glm::i64vec" : "glm::ivec") << vecSize;
            else oss << (width == 64 ? "int64_t" : "int32_t");
            break;
        case BaseType::UInt:
            if (vecSize > 1) oss << (width == 64 ? "glm::u64vec" : "glm::uvec") << vecSize;
            else oss << (width == 64 ? "uint64_t" : "uint32_t");
            break;
        case BaseType::Float:
            oss << (width == 64 ? "double" : "float");
            break;
        case BaseType::Vector:
            // Use GLM vector types (glm::vec2, glm::vec3, glm::vec4)
            if (width == 32) {
                oss << "glm::vec" << vecSize;
            } else {
                oss << "glm::dvec" << vecSize;
            }
            break;
        case BaseType::Matrix:
            // Use GLM matrix types (glm::mat4, glm::mat3x4, etc.)
            oss << "glm::mat";
            if (columns != rows) {
                oss << columns << "x" << rows;
            } else {
                oss << columns;
            }
            break;
        case BaseType::Struct:
            oss << structName;
            break;
        case BaseType::Array:
            // Return generic element type - array brackets are added separately
            // by the code generation logic based on arraySize
            oss << "uint32_t";  // Generic element type for all array types
            break;
        case BaseType::Sampler:
            oss << "VkSampler";
            break;
        case BaseType::Image:
            oss << "VkImage";
            break;
        case BaseType::SampledImage:
            oss << "VkImageView";
            break;
        case BaseType::AccelerationStructure:
            oss << "VkAccelerationStructureKHR";
            break;
        default:
            oss << "unknown";
            break;
    }

    return oss.str();
}

std::string SpirvTypeInfo::ToGlslType() const {
    std::ostringstream oss;

    switch (baseType) {
        case BaseType::Void:
            oss << "void";
            break;
        case BaseType::Boolean:
            oss << "bool";
            break;
        case BaseType::Int:
            if (vecSize > 1) oss << (width == 64 ? "i64vec" : "ivec") << vecSize;
            else oss << "int";
            break;
        case BaseType::UInt:
            if (vecSize > 1) oss << (width == 64 ? "u64vec" : "uvec") << vecSize;
            else oss << "uint";
            break;
        case BaseType::Float:
            oss << (width == 64 ? "double" : "float");
            break;
        case BaseType::Vector:
            if (width == 32) {
                oss << "vec" << vecSize;
            } else if (width == 64) {
                oss << "dvec" << vecSize;
            } else {
                oss << "ivec" << vecSize;  // Integer vectors
            }
            break;
        case BaseType::Matrix:
            oss << "mat" << columns;
            if (columns != rows) {
                oss << "x" << rows;
            }
            break;
        case BaseType::Struct:
            oss << structName;
            break;
        case BaseType::Array:
            oss << "[" << arraySize << "]";
            break;
        case BaseType::Sampler:
            oss << "sampler";
            break;
        case BaseType::SampledImage:
            oss << "sampler2D";  // Default to 2D
            break;
        case BaseType::Image:
            oss << "image2D";
            break;
        default:
            oss << "unknown";
            break;
    }

    return oss.str();
}

// ===== SpirvReflector Implementation =====

std::unique_ptr<SpirvReflectionData> SpirvReflector::Reflect(const CompiledProgram& program) {
    try {
        auto data = std::make_unique<SpirvReflectionData>();

        data->programName = program.name;
        data->pipelineType = program.pipelineType;

        // Reflect each stage and merge results
        for (const auto& stage : program.stages) {
            if (!stage.spirvCode.empty()) {
                data->stages.push_back(stage.stage);
                data->entryPoints[stage.stage] = stage.entryPoint;

                auto stageData = ReflectStage(stage.spirvCode, stage.stage);
                if (stageData) {
                    MergeReflectionData(*data, *stageData);
                }
            }
        }

        // Compute interface hash
        data->interfaceHash = ComputeInterfaceHash(program);

        return data;

    } catch (const std::exception& e) {
        LOG_ERROR(std::string("SPIRV reflection failed: ") + e.what());
        // Return nullptr on error
        return nullptr;
    }
}

bool SpirvReflector::CanPreserveWorkgroupBuiltinsWhenTiled(
    const std::vector<uint32_t>& spirvCode) {
    // The frame thread asks this whenever a pipeline changes, so it reads the declarations only: a complete reflection
    // of a large shader takes tens of milliseconds, nearly all of it for the function bodies.
    constexpr size_t kHeaderWords = 5;
    if (spirvCode.size() <= kHeaderWords || spirvCode[0] != SpvMagicNumber) return false;
    bool compute = false;
    for (size_t at = kHeaderWords; at < spirvCode.size();) {
        const uint32_t* const words = &spirvCode[at];
        const uint32_t count = words[0] >> SpvWordCountShift;
        if (count == 0 || count > spirvCode.size() - at) return false;
        const auto isNumWorkgroups = [&](uint32_t decoration) {
            return count > decoration + 1 && words[decoration] == SpvDecorationBuiltIn &&
                words[decoration + 1] == SpvBuiltInNumWorkgroups;
        };
        switch (words[0] & SpvOpCodeMask) {
            case SpvOpEntryPoint:
                if (count < 2 || words[1] != SpvExecutionModelGLCompute) return false;
                compute = true;
                break;
            case SpvOpDecorate: if (isNumWorkgroups(2)) return false; break;
            case SpvOpMemberDecorate: if (isNumWorkgroups(3)) return false; break;
            case SpvOpFunction: return compute;   // entry points and decorations come before the first function
            default: break;
        }
        at += count;
    }
    return false;
}

std::unique_ptr<SpirvReflectionData> SpirvReflector::ReflectStage(
    const std::vector<uint32_t>& spirvCode,
    ShaderStage stage
) {
    try {
        auto data = std::make_unique<SpirvReflectionData>();
        data->stages.push_back(stage);

        // Create SPIRV-Reflect module
        ::SpvReflectShaderModule module;
        ::SpvReflectResult result = spvReflectCreateShaderModule(
            spirvCode.size() * sizeof(uint32_t),
            spirvCode.data(),
            &module
        );

        if (result != SPV_REFLECT_RESULT_SUCCESS) {
            return nullptr;
        }

        // Extract entry point
        data->entryPoints[stage] = module.entry_point_name ? module.entry_point_name : "main";

        // Reflect different components
        ReflectDescriptors(module, stage, *data);
        ReflectPushConstants(module, stage, *data);

        if (stage == ShaderStage::Vertex) {
            ReflectVertexInputs(module, *data);
        }

        ReflectStageInputsOutputs(module, stage, *data);
        ReflectSpecializationConstants(module, *data);

        spvReflectDestroyShaderModule(&module);

        return data;

    } catch (const std::exception& e) {
        LOG_ERROR(std::string("SPIRV stage reflection failed: ") + e.what());
        return nullptr;
    }
}

std::string SpirvReflector::ComputeInterfaceHash(const CompiledProgram& program) {
    // Build a byte buffer of all SPIR-V stage bytes
    std::vector<uint8_t> buffer;
    for (const auto& stage : program.stages) {
        if (!stage.spirvCode.empty()) {
            const uint8_t* bytes = reinterpret_cast<const uint8_t*>(stage.spirvCode.data());
            buffer.insert(buffer.end(), bytes, bytes + stage.spirvCode.size() * sizeof(uint32_t));
        }
    }
    return ShaderManagement::ComputeSHA256Hex(buffer);
}

bool SpirvReflector::AreInterfacesCompatible(
    const SpirvReflectionData& a,
    const SpirvReflectionData& b
) {
    // Simple hash-based comparison
    return a.interfaceHash == b.interfaceHash;
}

// ===== Private Implementation Helpers =====

void SpirvReflector::ReflectDescriptors(
    ::SpvReflectShaderModule& module,
    ShaderStage stage,
    SpirvReflectionData& data
) {
    uint32_t bindingCount = 0;
    ::SpvReflectResult result = spvReflectEnumerateDescriptorBindings(&module, &bindingCount, nullptr);

    if (result != SPV_REFLECT_RESULT_SUCCESS || bindingCount == 0) {
        return;
    }

    std::vector<::SpvReflectDescriptorBinding*> bindings(bindingCount);
    result = spvReflectEnumerateDescriptorBindings(&module, &bindingCount, bindings.data());

    if (result != SPV_REFLECT_RESULT_SUCCESS) {
        return;
    }

    VkShaderStageFlagBits stageFlag = ShaderStageToVulkan(stage);

    for (const auto* binding : bindings) {
        SpirvDescriptorBinding desc;
        desc.set = binding->set;
        desc.binding = binding->binding;
        // Instance name when present, else the block TYPE name — house GLSL
        // declares many blocks instance-nameless, and the semantic connect
        // walk needs a name for every member.
        desc.name = (binding->name && binding->name[0]) ? binding->name
            : (binding->type_description && binding->type_description->type_name
                   ? binding->type_description->type_name
                   : "");
        desc.descriptorType = ConvertDescriptorType(binding->descriptor_type);
        desc.descriptorCount = binding->count;
        desc.stageFlags = stageFlag;
        desc.typeInfo = ConvertType(binding->type_description);

        // Access mode (semantic-wiring S3): storage kinds read their
        // NonWritable/NonReadable decorations — glslang places a GLSL
        // readonly/writeonly SSBO qualifier on the block VARIABLE or on every
        // MEMBER depending on front-end version, so accept either (member
        // level counts only when ALL members agree); non-storage kinds are
        // read-only by nature.
        switch (binding->descriptor_type) {
            case SPV_REFLECT_DESCRIPTOR_TYPE_STORAGE_BUFFER:
            case SPV_REFLECT_DESCRIPTOR_TYPE_STORAGE_IMAGE:
            case SPV_REFLECT_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER: {
                uint32_t accessFlags = binding->decoration_flags;
                if (!(accessFlags & (SPV_REFLECT_DECORATION_NON_WRITABLE |
                                     SPV_REFLECT_DECORATION_NON_READABLE)) &&
                    binding->block.member_count > 0) {
                    uint32_t common = ~0u;
                    for (uint32_t m = 0; m < binding->block.member_count; ++m) {
                        common &= binding->block.members[m].decoration_flags;
                    }
                    accessFlags |= common & (SPV_REFLECT_DECORATION_NON_WRITABLE |
                                             SPV_REFLECT_DECORATION_NON_READABLE);
                }
                if (accessFlags & SPV_REFLECT_DECORATION_NON_WRITABLE) {
                    desc.access = SpirvResourceAccess::ReadOnly;
                } else if (accessFlags & SPV_REFLECT_DECORATION_NON_READABLE) {
                    desc.access = SpirvResourceAccess::WriteOnly;
                } else {
                    desc.access = SpirvResourceAccess::ReadWrite;
                }
                break;
            }
            default:
                desc.access = SpirvResourceAccess::ReadOnly;
                break;
        }

        // Extract struct definition for UBO/SSBO from block variable
        if (binding->descriptor_type == SPV_REFLECT_DESCRIPTOR_TYPE_UNIFORM_BUFFER ||
            binding->descriptor_type == SPV_REFLECT_DESCRIPTOR_TYPE_STORAGE_BUFFER) {

            // UBO/SSBO data is in the block member
            if (binding->block.member_count > 0) {
                SpirvStructDefinition structDef;
                structDef.name = binding->block.type_description && binding->block.type_description->type_name
                    ? binding->block.type_description->type_name
                    : (binding->block.name ? binding->block.name : "BufferStruct");
                structDef.sizeInBytes = binding->block.size;
                structDef.alignment = 16;  // std140/std430 alignment

                // Extract members recursively
                ExtractBlockMembers(&binding->block, structDef.members);

                // Add to reflection data's struct definitions
                data.structDefinitions.push_back(structDef);

                // Link descriptor to struct definition by index
                desc.structDefIndex = static_cast<int>(data.structDefinitions.size()) - 1;

                // Also set typeInfo.structName for use during merge deduplication
                desc.typeInfo.structName = structDef.name;
            }
        }

        data.descriptorSets[desc.set].push_back(desc);
    }
}

void SpirvReflector::ReflectPushConstants(
    ::SpvReflectShaderModule& module,
    ShaderStage stage,
    SpirvReflectionData& data
) {
    uint32_t pushConstantCount = 0;
    ::SpvReflectResult result = spvReflectEnumeratePushConstantBlocks(&module, &pushConstantCount, nullptr);

    if (result != SPV_REFLECT_RESULT_SUCCESS || pushConstantCount == 0) {
        return;
    }

    std::vector<::SpvReflectBlockVariable*> pushConstants(pushConstantCount);
    result = spvReflectEnumeratePushConstantBlocks(&module, &pushConstantCount, pushConstants.data());

    if (result != SPV_REFLECT_RESULT_SUCCESS) {
        return;
    }

    VkShaderStageFlagBits stageFlag = ShaderStageToVulkan(stage);

    for (const auto* pushConstant : pushConstants) {
        SpirvPushConstantRange range;
        range.name = pushConstant->name ? pushConstant->name : "PushConstants";
        range.offset = pushConstant->offset;
        range.size = pushConstant->size;
        range.stageFlags = stageFlag;

        // Extract struct definition from block variable
        if (pushConstant->member_count > 0) {
            range.structDef.name = pushConstant->type_description && pushConstant->type_description->type_name
                ? pushConstant->type_description->type_name
                : (pushConstant->name ? pushConstant->name : "PushConstantBlock");
            range.structDef.sizeInBytes = pushConstant->size;
            range.structDef.alignment = 16;

            // Extract members recursively
            ExtractBlockMembers(pushConstant, range.structDef.members);
        }

        data.pushConstants.push_back(range);
    }
}

/**
 * @brief Convert SpirvTypeInfo to VkFormat for vertex attributes
 */
VkFormat ConvertTypeToVkFormat(const SpirvTypeInfo& type) {
    // Handle float types
    if (type.baseType == SpirvTypeInfo::BaseType::Float) {
        if (type.width == 32) {
            switch (type.vecSize) {
                case 1: return VK_FORMAT_R32_SFLOAT;
                case 2: return VK_FORMAT_R32G32_SFLOAT;
                case 3: return VK_FORMAT_R32G32B32_SFLOAT;
                case 4: return VK_FORMAT_R32G32B32A32_SFLOAT;
            }
        } else if (type.width == 64) {
            switch (type.vecSize) {
                case 1: return VK_FORMAT_R64_SFLOAT;
                case 2: return VK_FORMAT_R64G64_SFLOAT;
                case 3: return VK_FORMAT_R64G64B64_SFLOAT;
                case 4: return VK_FORMAT_R64G64B64A64_SFLOAT;
            }
        } else if (type.width == 16) {
            switch (type.vecSize) {
                case 1: return VK_FORMAT_R16_SFLOAT;
                case 2: return VK_FORMAT_R16G16_SFLOAT;
                case 3: return VK_FORMAT_R16G16B16_SFLOAT;
                case 4: return VK_FORMAT_R16G16B16A16_SFLOAT;
            }
        }
    }
    // Handle signed int types
    else if (type.baseType == SpirvTypeInfo::BaseType::Int) {
        if (type.width == 32) {
            switch (type.vecSize) {
                case 1: return VK_FORMAT_R32_SINT;
                case 2: return VK_FORMAT_R32G32_SINT;
                case 3: return VK_FORMAT_R32G32B32_SINT;
                case 4: return VK_FORMAT_R32G32B32A32_SINT;
            }
        } else if (type.width == 16) {
            switch (type.vecSize) {
                case 1: return VK_FORMAT_R16_SINT;
                case 2: return VK_FORMAT_R16G16_SINT;
                case 3: return VK_FORMAT_R16G16B16_SINT;
                case 4: return VK_FORMAT_R16G16B16A16_SINT;
            }
        } else if (type.width == 8) {
            switch (type.vecSize) {
                case 1: return VK_FORMAT_R8_SINT;
                case 2: return VK_FORMAT_R8G8_SINT;
                case 3: return VK_FORMAT_R8G8B8_SINT;
                case 4: return VK_FORMAT_R8G8B8A8_SINT;
            }
        }
    }
    // Handle unsigned int types
    else if (type.baseType == SpirvTypeInfo::BaseType::UInt) {
        if (type.width == 32) {
            switch (type.vecSize) {
                case 1: return VK_FORMAT_R32_UINT;
                case 2: return VK_FORMAT_R32G32_UINT;
                case 3: return VK_FORMAT_R32G32B32_UINT;
                case 4: return VK_FORMAT_R32G32B32A32_UINT;
            }
        } else if (type.width == 16) {
            switch (type.vecSize) {
                case 1: return VK_FORMAT_R16_UINT;
                case 2: return VK_FORMAT_R16G16_UINT;
                case 3: return VK_FORMAT_R16G16B16_UINT;
                case 4: return VK_FORMAT_R16G16B16A16_UINT;
            }
        } else if (type.width == 8) {
            switch (type.vecSize) {
                case 1: return VK_FORMAT_R8_UINT;
                case 2: return VK_FORMAT_R8G8_UINT;
                case 3: return VK_FORMAT_R8G8B8_UINT;
                case 4: return VK_FORMAT_R8G8B8A8_UINT;
            }
        }
    }
    // Handle vector types (already handled above via vecSize)
    else if (type.baseType == SpirvTypeInfo::BaseType::Vector) {
        // Recursively determine format based on the vector's element type
        // For now, assume float vectors as most common case
        if (type.width == 32) {
            switch (type.vecSize) {
                case 1: return VK_FORMAT_R32_SFLOAT;
                case 2: return VK_FORMAT_R32G32_SFLOAT;
                case 3: return VK_FORMAT_R32G32B32_SFLOAT;
                case 4: return VK_FORMAT_R32G32B32A32_SFLOAT;
            }
        }
    }

    // Default fallback
    return VK_FORMAT_R32G32B32A32_SFLOAT;
}

void SpirvReflector::ReflectVertexInputs(
    ::SpvReflectShaderModule& module,
    SpirvReflectionData& data
) {
    uint32_t inputCount = 0;
    ::SpvReflectResult result = spvReflectEnumerateInputVariables(&module, &inputCount, nullptr);

    if (result != SPV_REFLECT_RESULT_SUCCESS || inputCount == 0) {
        return;
    }

    std::vector<::SpvReflectInterfaceVariable*> inputs(inputCount);
    result = spvReflectEnumerateInputVariables(&module, &inputCount, inputs.data());

    if (result != SPV_REFLECT_RESULT_SUCCESS) {
        return;
    }

    for (const auto* input : inputs) {
        // Skip built-ins
        if (input->built_in != -1) {
            continue;
        }

        SpirvVertexInput vertexInput;
        vertexInput.location = input->location;
        vertexInput.name = input->name ? input->name : "";
        vertexInput.type = ConvertType(input->type_description);

        // SPIRV-Reflect provides VkFormat directly - use it!
        vertexInput.format = static_cast<VkFormat>(input->format);

        // Vertex input reflected: location, name, and format extracted from SPIRV
        data.vertexInputs.push_back(vertexInput);
    }
}

void SpirvReflector::ReflectStageInputsOutputs(
    ::SpvReflectShaderModule& module,
    ShaderStage stage,
    SpirvReflectionData& data
) {
    // Reflect outputs
    uint32_t outputCount = 0;
    ::SpvReflectResult result = spvReflectEnumerateOutputVariables(&module, &outputCount, nullptr);

    if (result == SPV_REFLECT_RESULT_SUCCESS && outputCount > 0) {
        std::vector<::SpvReflectInterfaceVariable*> outputs(outputCount);
        result = spvReflectEnumerateOutputVariables(&module, &outputCount, outputs.data());

        if (result == SPV_REFLECT_RESULT_SUCCESS) {
            for (const auto* output : outputs) {
                if (output->built_in != -1) {
                    continue;  // Skip built-ins
                }

                SpirvStageIO stageIO;
                stageIO.location = output->location;
                stageIO.name = output->name ? output->name : "";
                stageIO.type = ConvertType(output->type_description);

                data.stageOutputs[stage].push_back(stageIO);
            }
        }
    }
}

void SpirvReflector::ReflectSpecializationConstants(
    ::SpvReflectShaderModule& module,
    SpirvReflectionData& data
) {
    // SPIRV-Reflect doesn't have direct specialization constant enumeration
    // This would require custom SPIRV parsing or extension
    // Leave as future enhancement
}

SpirvTypeInfo SpirvReflector::ConvertTypeInfo(const ::SpvReflectTypeDescription* typeDesc) {
    return ConvertType(typeDesc);
}

SpirvStructDefinition SpirvReflector::ConvertStructDefinition(const ::SpvReflectTypeDescription* typeDesc) {
    SpirvStructDefinition structDef;

    if (!typeDesc || !(typeDesc->type_flags & SPV_REFLECT_TYPE_FLAG_STRUCT)) {
        return structDef;
    }

    structDef.name = typeDesc->type_name ? typeDesc->type_name : "AnonymousStruct";
    structDef.sizeInBytes = 0;
    structDef.alignment = 16;  // std140/std430 default alignment

    return structDef;
}

void SpirvReflector::MergeReflectionData(SpirvReflectionData& dest, const SpirvReflectionData& src) {
    // Merge descriptor sets
    for (const auto& [setIndex, bindings] : src.descriptorSets) {
        for (const auto& binding : bindings) {
            // Check if binding already exists
            auto& destBindings = dest.descriptorSets[setIndex];
            auto it = std::find_if(destBindings.begin(), destBindings.end(),
                [&binding](const SpirvDescriptorBinding& b) {
                    return b.binding == binding.binding;
                });

            if (it != destBindings.end()) {
                // Merge stage flags
                it->stageFlags |= binding.stageFlags;
            } else {
                // Add new binding
                destBindings.push_back(binding);
            }
        }
    }

    // Merge push constants
    for (const auto& pushConst : src.pushConstants) {
        auto it = std::find_if(dest.pushConstants.begin(), dest.pushConstants.end(),
            [&pushConst](const SpirvPushConstantRange& pc) {
                return pc.offset == pushConst.offset && pc.size == pushConst.size;
            });

        if (it != dest.pushConstants.end()) {
            it->stageFlags |= pushConst.stageFlags;
        } else {
            dest.pushConstants.push_back(pushConst);
        }
    }

    // Merge vertex inputs (usually only in vertex shader)
    dest.vertexInputs.insert(dest.vertexInputs.end(),
        src.vertexInputs.begin(), src.vertexInputs.end());

    // Merge stage I/O
    for (const auto& [stage, ios] : src.stageInputs) {
        dest.stageInputs[stage].insert(dest.stageInputs[stage].end(), ios.begin(), ios.end());
    }
    for (const auto& [stage, ios] : src.stageOutputs) {
        dest.stageOutputs[stage].insert(dest.stageOutputs[stage].end(), ios.begin(), ios.end());
    }

    // Merge struct definitions with deduplication
    // Build a map of existing struct names to their indices for quick lookup
    std::unordered_map<std::string, int> existingStructIndices;
    for (size_t i = 0; i < dest.structDefinitions.size(); ++i) {
        existingStructIndices[dest.structDefinitions[i].name] = static_cast<int>(i);
    }

    // Map from old source index to new destination index (for updating references)
    std::unordered_map<int, int> srcToDstIndexMap;

    for (size_t i = 0; i < src.structDefinitions.size(); ++i) {
        const auto& structDef = src.structDefinitions[i];
        auto it = existingStructIndices.find(structDef.name);

        if (it != existingStructIndices.end()) {
            // Struct already exists - map source index to existing dest index
            srcToDstIndexMap[static_cast<int>(i)] = it->second;
        } else {
            // New struct - add it and update the map
            int newIndex = static_cast<int>(dest.structDefinitions.size());
            dest.structDefinitions.push_back(structDef);
            existingStructIndices[structDef.name] = newIndex;
            srcToDstIndexMap[static_cast<int>(i)] = newIndex;
        }
    }

    // Update structDefIndex references in the newly merged descriptor bindings
    // Note: We need to update bindings that came from src and now reference the mapped indices
    for (auto& [setIndex, bindings] : dest.descriptorSets) {
        for (auto& binding : bindings) {
            // Check if this binding's structDefIndex was from the source
            // by checking if it's >= the original dest size (before merge)
            // However, since we've already added the bindings, we need a different approach:
            // Just ensure all structDefIndices are valid and within bounds
            if (binding.structDefIndex >= 0) {
                // Find the struct by name in our new combined list
                auto nameIt = existingStructIndices.find(binding.typeInfo.structName);
                if (nameIt != existingStructIndices.end()) {
                    binding.structDefIndex = nameIt->second;
                }
            }
        }
    }
}

} // namespace ShaderManagement

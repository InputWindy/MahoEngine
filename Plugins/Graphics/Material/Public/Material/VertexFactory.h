// Adapted from Maho2 Material and Render (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#pragma once

#include <Material/MaterialShaderABI.h>
#include <RDG/PassParameters.h>
#include <ShaderCompiler/IShaderCompiler.h>

#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace Maho
{
struct FMaterialEmitContext;

// Physical stream layout for PSO creation. The factory owns the policy, the
// caller owns the resulting arrays. An empty layout supports shader fetch.
struct FVertexInputLayout
{
    std::vector<FRHIVertexBinding> Bindings;
    std::vector<FRHIVertexAttribute> Attributes;
};

/// Register one immutable description per geometry ABI, never per object.
/// The registering host owns the factory through successful unregistration.
/// Methods must be safe for concurrent reads. No graph data or service leases
/// may be retained. The code hash covers layouts, source and all fetch options.
class IMaterialVertexFactory
{
public:
    virtual ~IMaterialVertexFactory() = default;
    [[nodiscard]] virtual std::string_view GetName() const noexcept = 0;
    [[nodiscard]] virtual std::string_view GetUsageTag() const noexcept { return {}; }
    [[nodiscard]] virtual FMaterialHash128 GetCodeHash() const noexcept = 0;

    // Shader fields follow the pass fields. Fixed streams are not descriptors.
    // Names and metadata remain immutable until unregistration.
    [[nodiscard]] virtual std::span<const FShaderField> GetParameterFields() const noexcept { return {}; }
    virtual void GetVertexInputLayout(FVertexInputLayout& Out) const = 0;
    virtual void EmitGlsl(EShaderStageType Stage, const FMaterialEmitContext& Context,
                          std::string& Out) const = 0;
};

template<class Parameters>
class TMaterialVertexFactory : public IMaterialVertexFactory
{
public:
    using FParameters = Parameters;
    [[nodiscard]] std::span<const FShaderField> GetParameterFields() const noexcept final
    {
        return GetShaderFields<FParameters>();
    }
};
} // namespace Maho

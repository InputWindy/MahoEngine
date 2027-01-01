// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <ComputeParticlesRDG/Columns.h>
#include <GPUDriven/GeometryOperation.h>
#include <RDG/ShaderPass.h>
#include <RenderFramework/DispatchLimits.h>
#include <memory>
#include <string_view>
#include <utility>

namespace Maho::ComputeRendering
{
// Check declared access at compile time. ReadWriteBuffer and ReadBuffer
// have the same C++ handle type but incompatible simulation ownership.
template<class TParameters>
[[nodiscard]] consteval bool HasDeviceObjectBindings()
{
    const auto Has=[](std::string_view Name,EShaderField Kind)
    {
        for (const auto& Field : GetShaderFields<TParameters>())
            if (Field.Name==Name) return Field.Kind==Kind;
        return false;
    };
    return Has("Columns",EShaderField::ReadBuffer) && Has("Original",EShaderField::ReadBuffer)
        && Has("Objects",EShaderField::WriteBuffer) && Has("First",EShaderField::UInt)
        && Has("Count",EShaderField::UInt);
}

// One current-graph device row per rigid object. The project shader validates
// its own schema in BindColumns(view, params), sets field offsets and supplies
// the actual mapping. Its parameters include read buffers Columns, Original,
// write buffer Objects and uints First, Count. Read Original[First+i], write
// the complete Objects[i] and guard i < Count, including partial workgroups.
// Preserve identity and keep all positions inside published candidate bounds.
template<class TShader>
class TDeviceObjects final : public GPUDriven::IGeometryOperation
{
    static_assert(HasDeviceObjectBindings<typename TShader::FParameters>(),
        "Expected read-only Columns and Original, write-only Objects and unsigned First and Count");
    using FView=ComputeParticlesRDG::FDeviceView;
    std::shared_ptr<const FView> Source;
    TComputePipeline<TShader> Pipeline;
    GPUDriven::FGeometryRowRange Rows;
public:
    static constexpr bool bDeclarationOnly=true;
    TDeviceObjects(std::shared_ptr<const FView> View,TComputePipeline<TShader> Program,
                   GPUDriven::FGeometryRowRange Destination={})
        : Source(std::move(View)),Pipeline(std::move(Program)),Rows(Destination) {}

    [[nodiscard]] GPUDriven::EGeometryStream Outputs() const noexcept override
    {
        return GPUDriven::EGeometryStream::Objects;
    }
    [[nodiscard]] GPUDriven::FGeometryWriteRanges WriteRanges() const noexcept override
    {
        return {Rows,{}};
    }
    [[nodiscard]] bool Record(const FRenderFrameContext& C,const GPUDriven::FGeometryStreams& In,
                              const GPUDriven::FGeometryStreams& Out) const override
    {
        static_assert(TShader::GroupSize.Y==1 && TShader::GroupSize.Z==1);
        const auto Count=Rows.Count ? Rows.Count : In.ObjectCount;
        if (!C.Caps || !Pipeline.IsValid() || !Source || !Source->BelongsTo(C.Builder)
            || !Count || Rows.First>In.ObjectCount || Count>In.ObjectCount-Rows.First
            || Count!=Out.ObjectCount || Count!=Source->Range().Count
            || !In.Objects.IsValid() || !Out.Objects.IsValid() || In.Objects==Out.Objects
            || Source->Buffer()==In.Objects || Source->Buffer()==Out.Objects
            || !FitsDispatch2D<TShader>(*C.Caps,{Count,1})) return false;
        // Importing a buffer with a matching layout does not prove that a
        // device producer wrote this version. Only admit recorded results.
        const auto Writes=C.Builder.GetBufferWrites(Source->Buffer());
        if (!Writes.PassCount || !Writes.WriteFirst) return false;
        typename TShader::FParameters Params{};
        if (!TShader::BindColumns(*Source,Params)) return false;
        Params.Columns=Source->Buffer();
        Params.Original=In.Objects;
        Params.Objects=Out.Objects;
        Params.First=Rows.First;
        Params.Count=Count;
        // A project-specific extra binding must not alias the input for writing.
        return C.Builder.AddPass("Compute.DeviceObjects",Pipeline,Params,Dispatch2D({Count,1}))
            && C.Builder.GetBufferWrites(Source->Buffer()).PassCount==Writes.PassCount;
    }
};
} // namespace Maho::ComputeRendering

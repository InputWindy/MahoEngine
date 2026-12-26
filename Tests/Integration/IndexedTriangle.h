// Copyright (c) 2026 Maho Engine contributors.
// Shared real draw input for RDG and Material integration tests.
#pragma once

#include <RDG/IRDG.h>
#include <RDG/VertexFactory.h>

#include <cstddef>
#include <cstdint>
#include <span>

namespace Maho::Tests
{

// A single host upload feeds two vertex streams and a separate index buffer.
// RDG owns all four buffers and makes a copy of the stack data during setup.
struct FTriangleData
{
	float Positions[9] = { -1, -1, 0.8f, 3, -1, 0.8f, -1, 3, 0.8f };
	float NormalUV[15] = { 0, 0, 1, 0, 0,  0, 0, 1, 2, 0,  0, 0, 1, 0, 2 };
	std::uint32_t Indices[3] = { 0, 1, 2 };
};

struct FTriangleBuffers
{
	FRDGBufferHandle Positions, NormalUV, Indices;

	[[nodiscard]] bool Read(IRDGPassBuilder& Pass) const
	{
		return Pass.ReadBuffer(Positions, ERHIBufferState::VertexInput)
			&& Pass.ReadBuffer(NormalUV, ERHIBufferState::VertexInput)
			&& Pass.ReadBuffer(Indices, ERHIBufferState::IndexInput);
	}

	[[nodiscard]] FMeshGeometry Resolve(const FRDGPassContext& Ctx) const
	{
		FMeshGeometry Mesh{};
		Mesh.StreamCount = 2;
		Mesh.Streams[0] = { Ctx.GetRHIBuffer(Positions), 0, 12, false };
		Mesh.Streams[1] = { Ctx.GetRHIBuffer(NormalUV), 0, 20, false };
		Mesh.ElementCount = 3;
		Mesh.Elements[0] = { EVertexAttributeType::Position, 0, ERHIVertexFormat::Float3, 0 };
		Mesh.Elements[1] = { EVertexAttributeType::Normal,   1, ERHIVertexFormat::Float3, 0 };
		Mesh.Elements[2] = { EVertexAttributeType::UV0,      1, ERHIVertexFormat::Float2, 12 };
		Mesh.VertexCount = Mesh.IndexCount = 3;
		Mesh.IndexBuffer = Ctx.GetRHIBuffer(Indices);
		return Mesh;
	}
};

[[nodiscard]] inline bool AddTriangleUpload(FRDGGraphView& Graph, FTriangleBuffers& Out)
{
	const FTriangleData Data{};
	const auto Src = Graph.CreateTransientBuffer(
		{ sizeof(Data), ERHIBufferUsage::TransferSrc, ERHIMemoryUsage::CpuToGpu, "Triangle.Source" },
		std::as_bytes(std::span(&Data, 1)));
	const auto Create = [&Graph](std::size_t Size, ERHIBufferUsage Usage)
	{
		return Graph.CreateTransientBuffer({ Size, Usage | ERHIBufferUsage::TransferDst,
			ERHIMemoryUsage::GpuOnly, "Triangle.Input" });
	};
	Out.Positions = Create(sizeof(FTriangleData::Positions), ERHIBufferUsage::Vertex);
	Out.NormalUV = Create(sizeof(FTriangleData::NormalUV), ERHIBufferUsage::Vertex);
	Out.Indices = Create(sizeof(FTriangleData::Indices), ERHIBufferUsage::Index);
	return Graph.AddPass("Triangle.Upload", [Src, Out](IRDGPassBuilder& Pass) -> FRDGExecuteFn
	{
		if (!Pass.ReadBuffer(Src, ERHIBufferState::TransferSrc)
			|| !Pass.WriteBuffer(Out.Positions, ERHIBufferState::TransferDst)
			|| !Pass.WriteBuffer(Out.NormalUV, ERHIBufferState::TransferDst)
			|| !Pass.WriteBuffer(Out.Indices, ERHIBufferState::TransferDst)) return {};
		return [Src, Out](const FRDGPassContext& Ctx)
		{
			const auto Staging = Ctx.GetRHIBuffer(Src);
			auto& Cmd = Ctx.CommandList;
			Cmd.CopyBuffer(Staging, Ctx.GetRHIBuffer(Out.Positions), sizeof(FTriangleData::Positions));
			Cmd.CopyBuffer(Staging, Ctx.GetRHIBuffer(Out.NormalUV), sizeof(FTriangleData::NormalUV),
				offsetof(FTriangleData, NormalUV));
			Cmd.CopyBuffer(Staging, Ctx.GetRHIBuffer(Out.Indices), sizeof(FTriangleData::Indices),
				offsetof(FTriangleData, Indices));
		};
	});
}

class FRdgMesh3DVF final : public IVertexFactory
{
public:
	static constexpr int KTypeTag = 0;

	const void* GetTypeId() const noexcept override { return &KTypeTag; }
	std::string_view GetName() const noexcept override { return "RdgMesh3D"; }

	static void Layout(FVertexInputLayout& Out)
	{
		Out.Bindings = { { 0, 12, false }, { 1, 20, false } };
		Out.Attributes = {
			{ 0, 0, ERHIVertexFormat::Float3, 0 },
			{ 1, 1, ERHIVertexFormat::Float3, 0 },
			{ 2, 1, ERHIVertexFormat::Float2, 12 },
		};
	}

	bool SupportsGeometry(const FMeshGeometry& Mesh, EVertexFactoryPassType) const noexcept override
	{
		return Mesh.IsValid() && Mesh.StreamCount == 2 && Mesh.Streams[0].IsValid() && Mesh.Streams[1].IsValid()
			&& Mesh.FindStream(EVertexAttributeType::Position) == &Mesh.Streams[0]
			&& Mesh.FindStream(EVertexAttributeType::Normal) == &Mesh.Streams[1]
			&& Mesh.FindStream(EVertexAttributeType::UV0) == &Mesh.Streams[1];
	}

	bool BuildInputLayout(const FMeshGeometry&, EVertexFactoryPassType, FVertexInputLayout& Out) const override
	{
		Layout(Out);
		return true;
	}

	bool BindStreams(IRHIPassCommands& Cmd, const FMeshGeometry& Mesh,
		EVertexFactoryPassType Pass = EVertexFactoryPassType::Default) const override
	{
		if (!SupportsGeometry(Mesh, Pass)) return false;
		for (std::uint32_t I = 0; I < Mesh.StreamCount; ++I)
			Cmd.BindVertexBuffer(I, Mesh.Streams[I].Buffer, Mesh.Streams[I].Offset);
		Cmd.BindIndexBuffer(Mesh.IndexBuffer, 0, Mesh.bIndex32);
		return true;
	}
};

} // namespace Maho::Tests

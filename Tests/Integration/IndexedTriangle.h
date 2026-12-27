// Copyright (c) 2026 Maho Engine contributors.
// Shared real draw input for RDG and Material integration tests.
#pragma once

#include <RDG/IRDG.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

namespace Maho::Tests
{

// A single host upload feeds two vertex streams and a separate index buffer.
// RDG owns all four buffers and makes a copy of the stack data during setup.
struct FTriangleData
{
	static constexpr std::array<FRHIVertexBinding, 2> Bindings{{ {0, 12, false}, {1, 20, false} }};
	static constexpr std::array<FRHIVertexAttribute, 3> Attributes{{
		{0, 0, ERHIVertexFormat::Float3, 0},
		{1, 1, ERHIVertexFormat::Float3, 0},
		{2, 1, ERHIVertexFormat::Float2, 12},
	}};
	static constexpr std::uint32_t IndexCount = 3;

	float Positions[9] = { -1, -1, 0.8f, 3, -1, 0.8f, -1, 3, 0.8f };
	float NormalUV[15] = { 0, 0, 1, 0, 0,  0, 0, 1, 2, 0,  0, 0, 1, 0, 2 };
	std::uint32_t Indices[IndexCount] = { 0, 1, 2 };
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

	[[nodiscard]] bool Bind(const FRDGPassContext& Ctx) const
	{
		const auto PositionStream = Ctx.GetRHIBuffer(Positions, ERHIBufferState::VertexInput);
		const auto NormalStream = Ctx.GetRHIBuffer(NormalUV, ERHIBufferState::VertexInput);
		const auto IndexBuffer = Ctx.GetRHIBuffer(Indices, ERHIBufferState::IndexInput);
		if (!PositionStream.IsValid() || !NormalStream.IsValid() || !IndexBuffer.IsValid()) return false;
		Ctx.CommandList.BindVertexBuffer(0, PositionStream);
		Ctx.CommandList.BindVertexBuffer(1, NormalStream);
		Ctx.CommandList.BindIndexBuffer(IndexBuffer);
		return true;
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

} // namespace Maho::Tests

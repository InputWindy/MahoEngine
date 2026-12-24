// Copyright (c) 2026 Maho Engine contributors.
/// @file
/// @brief Generic `IReflectRegistry` -> UTF-8 JSON serializer bridge for ECS component & singleton inspection.
///        Converts any reflected struct/POD memory into human/Agent-readable field-level JSON; falls back
///        gracefully to `{ "$unreflected": true, "type": "...", "size": N, "hex": "..." }` for unreflected PODs.
#pragma once

#include "InspectJson.h"

#include <Reflect/IReflect.h>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <sstream>
#include <string>

namespace Maho::InspectDetail
{

inline void SerializeReflectedValueJson(const IReflectRegistry* Reflect,
	EReflectFieldType Type, const void* Ptr, std::size_t Size,
	const FReflectFieldDesc* FieldDesc, std::ostringstream& Out, int Depth = 0);

inline void SerializeReflectedObjectJson(const IReflectRegistry& Reflect,
	const FReflectTypeDesc& Desc, const void* ObjPtr, std::ostringstream& Out, int Depth = 0)
{
	if (ObjPtr == nullptr || Depth > 8)
	{
		Out << "null";
		return;
	}
	const auto* Base = static_cast<const std::byte*>(ObjPtr);
	Out << '{';
	bool bFirst = true;
	for (const FReflectFieldDesc& Field : Desc.Fields)
	{
		if (Field.Offset + Field.Size > Desc.Size)
		{
			continue;
		}
		if (!bFirst) { Out << ','; }
		bFirst = false;
		Out << QuoteJson(Field.Name) << ':';
		SerializeReflectedValueJson(&Reflect, Field.FieldType, Base + Field.Offset, Field.Size,
			&Field, Out, Depth + 1);
	}
	Out << '}';
}

inline void SerializeReflectedValueJson(const IReflectRegistry* Reflect,
	EReflectFieldType Type, const void* Ptr, std::size_t Size,
	const FReflectFieldDesc* FieldDesc, std::ostringstream& Out, int Depth)
{
	if (Ptr == nullptr || Depth > 8)
	{
		Out << "null";
		return;
	}
	switch (Type)
	{
	case EReflectFieldType::Bool:
	{
		std::uint8_t V = 0;
		std::memcpy(&V, Ptr, 1u);
		Out << (V != 0 ? "true" : "false");
		break;
	}
	case EReflectFieldType::Int32:
	{
		std::int32_t V = 0;
		std::memcpy(&V, Ptr, sizeof(V));
		Out << V;
		break;
	}
	case EReflectFieldType::UInt32:
	{
		std::uint32_t V = 0;
		std::memcpy(&V, Ptr, sizeof(V));
		Out << V;
		break;
	}
	case EReflectFieldType::Int64:
	{
		std::int64_t V = 0;
		std::memcpy(&V, Ptr, sizeof(V));
		Out << V;
		break;
	}
	case EReflectFieldType::UInt64:
	{
		std::uint64_t V = 0;
		std::memcpy(&V, Ptr, sizeof(V));
		Out << V;
		break;
	}
	case EReflectFieldType::Float:
	{
		float V = 0.0f;
		std::memcpy(&V, Ptr, sizeof(V));
		Out << FormatJsonDouble(static_cast<double>(V));
		break;
	}
	case EReflectFieldType::Double:
	{
		double V = 0.0;
		std::memcpy(&V, Ptr, sizeof(V));
		Out << FormatJsonDouble(V);
		break;
	}
	case EReflectFieldType::String:
	{
		const auto* Str = static_cast<const std::string*>(Ptr);
		Out << QuoteJson(*Str);
		break;
	}
	case EReflectFieldType::Vec2:
	{
		float V[2]{};
		std::memcpy(V, Ptr, sizeof(V));
		Out << '[' << FormatJsonDouble(V[0]) << ',' << FormatJsonDouble(V[1]) << ']';
		break;
	}
	case EReflectFieldType::Vec3:
	{
		float V[3]{};
		std::memcpy(V, Ptr, sizeof(V));
		Out << '[' << FormatJsonDouble(V[0]) << ',' << FormatJsonDouble(V[1]) << ','
			<< FormatJsonDouble(V[2]) << ']';
		break;
	}
	case EReflectFieldType::Vec4:
	{
		float V[4]{};
		std::memcpy(V, Ptr, sizeof(V));
		Out << '[' << FormatJsonDouble(V[0]) << ',' << FormatJsonDouble(V[1]) << ','
			<< FormatJsonDouble(V[2]) << ',' << FormatJsonDouble(V[3]) << ']';
		break;
	}
	case EReflectFieldType::Guid:
	{
		std::uint64_t Halves[2]{};
		std::memcpy(Halves, Ptr, sizeof(Halves));
		char Buf[40];
		std::snprintf(Buf, sizeof(Buf), "%016llx-%016llx",
			static_cast<unsigned long long>(Halves[0]),
			static_cast<unsigned long long>(Halves[1]));
		Out << QuoteJson(Buf);
		break;
	}
	case EReflectFieldType::Enum:
	{
		std::int64_t Raw = 0;
		if (Size == 1u)      { std::int8_t  V = 0; std::memcpy(&V, Ptr, 1u); Raw = V; }
		else if (Size == 2u) { std::int16_t V = 0; std::memcpy(&V, Ptr, 2u); Raw = V; }
		else if (Size == 4u) { std::int32_t V = 0; std::memcpy(&V, Ptr, 4u); Raw = V; }
		else if (Size == 8u) { std::int64_t V = 0; std::memcpy(&V, Ptr, 8u); Raw = V; }
		if (FieldDesc != nullptr)
		{
			for (const FReflectEnumEntry& Entry : FieldDesc->EnumEntries)
			{
				if (Entry.Value == Raw)
				{
					Out << QuoteJson(Entry.Name);
					return;
				}
			}
		}
		Out << Raw;
		break;
	}
	case EReflectFieldType::Struct:
	{
		FReflectTypeDesc SubDesc{};
		if (Reflect != nullptr && FieldDesc != nullptr && FieldDesc->SubTypeId != nullptr
			&& Reflect->GetTypeDesc(FieldDesc->SubTypeId, SubDesc))
		{
			SerializeReflectedObjectJson(*Reflect, SubDesc, Ptr, Out, Depth + 1);
		}
		else
		{
			Out << "{\"$hex\":" << QuoteJson(BytesToHex(static_cast<const std::byte*>(Ptr), Size)) << '}';
		}
		break;
	}
	case EReflectFieldType::Array:
	{
		if (FieldDesc == nullptr || FieldDesc->ArrayOps.GetSize == nullptr
			|| FieldDesc->ArrayOps.GetElementConst == nullptr)
		{
			Out << "[]";
			break;
		}
		const std::size_t Count = FieldDesc->ArrayOps.GetSize(Ptr);
		const std::size_t Cap   = (Count > 256u) ? 256u : Count;
		Out << '[';
		FReflectFieldDesc ElemDesc{};
		ElemDesc.FieldType   = FieldDesc->ElementType;
		ElemDesc.Size        = FieldDesc->ElementSize;
		ElemDesc.SubTypeId   = FieldDesc->SubTypeId;
		ElemDesc.EnumEntries = FieldDesc->EnumEntries;
		for (std::size_t I = 0; I < Cap; ++I)
		{
			if (I > 0u) { Out << ','; }
			const void* ElemPtr = FieldDesc->ArrayOps.GetElementConst(Ptr, I);
			SerializeReflectedValueJson(Reflect, FieldDesc->ElementType, ElemPtr, FieldDesc->ElementSize,
				&ElemDesc, Out, Depth + 1);
		}
		Out << ']';
		break;
	}
	}
}

/// @brief Serializes an ECS component/singleton blob using `IReflectRegistry` when registered,
///        or emits a clean unreflected fallback descriptor (`type`, `size`, `hex`).
inline void SerializeComponentBlobJson(const IReflectRegistry* Reflect,
	const void* TypeId, std::string_view FallbackName,
	const void* DataPtr, std::size_t SizeBytes, std::ostringstream& Out)
{
	if (SizeBytes == 0u || DataPtr == nullptr)
	{
		Out << "{\"$tag\":true}";
		return;
	}
	FReflectTypeDesc Desc{};
	if (Reflect != nullptr && TypeId != nullptr && Reflect->GetTypeDesc(TypeId, Desc))
	{
		SerializeReflectedObjectJson(*Reflect, Desc, DataPtr, Out, 0);
		return;
	}
	Out << "{\"$unreflected\":true,\"type\":" << QuoteJson(FallbackName)
		<< ",\"size\":" << SizeBytes
		<< ",\"hex\":" << QuoteJson(BytesToHex(static_cast<const std::byte*>(DataPtr), SizeBytes, 64u))
		<< '}';
}

} // namespace Maho::InspectDetail

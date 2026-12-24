// Adapted from Maho2 Material (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
/// @file
/// @brief Content-addressed SHA-256 128-bit hasher and extensible `Material x VF x Pass x Env` shader key.
#pragma once

#include <Material/MaterialIR.h>
#include <Material/MaterialParamLayout.h>
#include <Material/MaterialTypes.h>

#include <bit>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace Maho
{

/// @brief 128-bit collision-resistant content hash (first 16 bytes of SHA-256).
struct FMaterialHash128
{
	std::uint64_t High = 0;
	std::uint64_t Low  = 0;

	[[nodiscard]] constexpr bool IsValid() const noexcept { return High != 0 || Low != 0; }
	[[nodiscard]] constexpr bool operator==(const FMaterialHash128&) const noexcept = default;
	[[nodiscard]] constexpr bool operator!=(const FMaterialHash128&) const noexcept = default;
	[[nodiscard]] constexpr bool operator<(const FMaterialHash128& Rhs) const noexcept
	{
		return (High != Rhs.High) ? (High < Rhs.High) : (Low < Rhs.Low);
	}

	[[nodiscard]] std::string ToHexString() const
	{
		static constexpr char KDigits[] = "0123456789abcdef";
		std::string Result(32u, '0');
		for (std::uint32_t Index = 0; Index < 16u; ++Index)
		{
			const std::uint64_t Half  = (Index < 8u) ? High : Low;
			const std::uint32_t Shift = (Index < 8u) ? ((7u - Index) * 8u) : ((15u - Index) * 8u);
			const std::uint8_t  Byte  = static_cast<std::uint8_t>((Half >> Shift) & 0xFFu);
			Result[Index * 2u]        = KDigits[Byte >> 4u];
			Result[Index * 2u + 1u]   = KDigits[Byte & 0x0Fu];
		}
		return Result;
	}
};

static_assert(sizeof(FMaterialHash128) == 16, "FMaterialHash128 must be 16 bytes");

/// @brief Self-contained streaming SHA-256 (FIPS 180-4) truncated to 128 bits.
///        Explicit fixed-width little-endian appends ensure host endianness and struct padding never leak.
class FMaterialHasher
{
public:
	FMaterialHasher() noexcept { Reset(); }

	void Reset() noexcept
	{
		H[0] = 0x6a09e667u; H[1] = 0xbb67ae85u; H[2] = 0x3c6ef372u; H[3] = 0xa54ff53au;
		H[4] = 0x510e527fu; H[5] = 0x9b05688cu; H[6] = 0x1f83d9abu; H[7] = 0x5be0cd19u;
		TotalBytes  = 0;
		BufferBytes = 0;
	}

	void AppendBytes(const void* Data, std::size_t Size) noexcept
	{
		const auto* Input = static_cast<const std::uint8_t*>(Data);
		TotalBytes += Size;
		while (Size > 0u)
		{
			const std::size_t Space = 64u - BufferBytes;
			const std::size_t Take  = (Size < Space) ? Size : Space;
			for (std::size_t I = 0; I < Take; ++I)
			{
				Buffer[BufferBytes + I] = Input[I];
			}
			BufferBytes += static_cast<std::uint32_t>(Take);
			Input       += Take;
			Size        -= Take;
			if (BufferBytes == 64u)
			{
				Transform(Buffer);
				BufferBytes = 0;
			}
		}
	}

	void AppendU32(std::uint32_t Value) noexcept
	{
		const std::uint8_t Bytes[4] = {
			static_cast<std::uint8_t>(Value & 0xFFu),
			static_cast<std::uint8_t>((Value >> 8u) & 0xFFu),
			static_cast<std::uint8_t>((Value >> 16u) & 0xFFu),
			static_cast<std::uint8_t>((Value >> 24u) & 0xFFu) };
		AppendBytes(Bytes, sizeof(Bytes));
	}

	void AppendU64(std::uint64_t Value) noexcept
	{
		AppendU32(static_cast<std::uint32_t>(Value & 0xFFFFFFFFull));
		AppendU32(static_cast<std::uint32_t>((Value >> 32u) & 0xFFFFFFFFull));
	}

	void AppendFloat(float Value) noexcept
	{
		const float Folded = (Value == 0.0f) ? 0.0f : Value;
		AppendU32(std::bit_cast<std::uint32_t>(Folded));
	}

	void AppendBool(bool Value) noexcept
	{
		const std::uint8_t Byte = Value ? 1u : 0u;
		AppendBytes(&Byte, 1u);
	}

	void AppendText(std::string_view Text) noexcept
	{
		AppendU32(static_cast<std::uint32_t>(Text.size()));
		if (!Text.empty())
		{
			AppendBytes(Text.data(), Text.size());
		}
	}

	void AppendHash(const FMaterialHash128& Hash) noexcept
	{
		AppendU64(Hash.High);
		AppendU64(Hash.Low);
	}

	[[nodiscard]] FMaterialHash128 Finalize128() noexcept
	{
		const std::uint64_t BitLength = TotalBytes * 8ull;
		std::uint8_t        Tail[72]  = {};
		std::size_t         TailBytes = 0;
		Tail[TailBytes++]             = 0x80u;
		const std::size_t Remainder   = (static_cast<std::size_t>(BufferBytes) + 1u) % 64u;
		const std::size_t Zeroes      = (Remainder <= 56u) ? (56u - Remainder) : (120u - Remainder);
		TailBytes += Zeroes;
		for (std::uint32_t I = 0; I < 8u; ++I)
		{
			Tail[TailBytes++] = static_cast<std::uint8_t>((BitLength >> ((7u - I) * 8u)) & 0xFFull);
		}
		AppendBytes(Tail, TailBytes);

		FMaterialHash128 Out{};
		Out.High = (static_cast<std::uint64_t>(H[0]) << 32u) | static_cast<std::uint64_t>(H[1]);
		Out.Low  = (static_cast<std::uint64_t>(H[2]) << 32u) | static_cast<std::uint64_t>(H[3]);
		return Out;
	}

private:
	static constexpr std::uint32_t KRounds[64] = {
		0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
		0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
		0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
		0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
		0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
		0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
		0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
		0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u };

	[[nodiscard]] static constexpr std::uint32_t Rotr(std::uint32_t V, std::uint32_t Bits) noexcept
	{
		return (V >> Bits) | (V << (32u - Bits));
	}

	void Transform(const std::uint8_t Block[64]) noexcept
	{
		std::uint32_t W[64] = {};
		for (std::uint32_t I = 0; I < 16u; ++I)
		{
			W[I] = (static_cast<std::uint32_t>(Block[I * 4u]) << 24u)
				| (static_cast<std::uint32_t>(Block[I * 4u + 1u]) << 16u)
				| (static_cast<std::uint32_t>(Block[I * 4u + 2u]) << 8u)
				| static_cast<std::uint32_t>(Block[I * 4u + 3u]);
		}
		for (std::uint32_t I = 16u; I < 64u; ++I)
		{
			const std::uint32_t S0 = Rotr(W[I - 15u], 7u) ^ Rotr(W[I - 15u], 18u) ^ (W[I - 15u] >> 3u);
			const std::uint32_t S1 = Rotr(W[I - 2u], 17u) ^ Rotr(W[I - 2u], 19u) ^ (W[I - 2u] >> 10u);
			W[I] = W[I - 16u] + S0 + W[I - 7u] + S1;
		}

		std::uint32_t A = H[0], B = H[1], C = H[2], D = H[3];
		std::uint32_t E = H[4], F = H[5], G = H[6], K = H[7];

		for (std::uint32_t I = 0; I < 64u; ++I)
		{
			const std::uint32_t S1   = Rotr(E, 6u) ^ Rotr(E, 11u) ^ Rotr(E, 25u);
			const std::uint32_t Ch   = (E & F) ^ ((~E) & G);
			const std::uint32_t Tmp1 = K + S1 + Ch + KRounds[I] + W[I];
			const std::uint32_t S0   = Rotr(A, 2u) ^ Rotr(A, 13u) ^ Rotr(A, 22u);
			const std::uint32_t Maj  = (A & B) ^ (A & C) ^ (B & C);
			const std::uint32_t Tmp2 = S0 + Maj;

			K = G;
			G = F;
			F = E;
			E = D + Tmp1;
			D = C;
			C = B;
			B = A;
			A = Tmp1 + Tmp2;
		}

		H[0] += A; H[1] += B; H[2] += C; H[3] += D;
		H[4] += E; H[5] += F; H[6] += G; H[7] += K;
	}

	std::uint32_t H[8]        = {};
	std::uint8_t  Buffer[64]  = {};
	std::uint64_t TotalBytes  = 0;
	std::uint32_t BufferBytes = 0;
};

/// @brief Complete content-addressed identity of ONE compiled shader permutation across the extensible
///        `Material x StaticSwitch x VertexFactory x ShadingModel x Pass x Environment` axes.
struct FMaterialShaderKey
{
	FMaterialHash128 MaterialIrHash{};
	FMaterialHash128 StaticSwitchHash{};
	FMaterialHash128 VertexFactoryHash{};
	FMaterialHash128 ShadingModelHash{};
	FMaterialHash128 PassTemplateHash{};
	FMaterialHash128 EnvironmentHash{};

	[[nodiscard]] FMaterialHash128 ComputeIdentity() const noexcept
	{
		FMaterialHasher Hasher;
		Hasher.AppendText("MahoMaterialShaderKeyV2");
		Hasher.AppendHash(MaterialIrHash);
		Hasher.AppendHash(StaticSwitchHash);
		Hasher.AppendHash(VertexFactoryHash);
		Hasher.AppendHash(ShadingModelHash);
		Hasher.AppendHash(PassTemplateHash);
		Hasher.AppendHash(EnvironmentHash);
		return Hasher.Finalize128();
	}

	[[nodiscard]] FMaterialHash128 ComputeStageDdcKey(std::uint8_t StageId) const noexcept
	{
		FMaterialHasher Hasher;
		Hasher.AppendText("MahoMaterialStageDdcV2");
		Hasher.AppendHash(ComputeIdentity());
		Hasher.AppendU32(StageId);
		return Hasher.Finalize128();
	}

	[[nodiscard]] constexpr bool operator==(const FMaterialShaderKey&) const noexcept = default;
	[[nodiscard]] constexpr bool operator!=(const FMaterialShaderKey&) const noexcept = default;
};

} // namespace Maho

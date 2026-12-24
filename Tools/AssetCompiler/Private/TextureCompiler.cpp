// Copyright (c) 2026 Maho Engine contributors.
/// @file
/// @brief Single-pass Texture compiler:
///        Step A (platform-neutral DDC): `stb_image` decode + `stb_image_resize2` sRGB-aware mipmap chain.
///        Step B (platform-specific DDC): PC BC1/BC7 (`bc7enc_rdo` + `rgbcx`), Mobile ASTC 4x4/6x6
///               (`astc-encoder`), or RGBA8/RGBA32F -> per-mip LZ4 chunks -> `.masset` v1.
#include "CompilerInternal.h"

#define STB_IMAGE_IMPLEMENTATION
#include <stb_image.h>

#define STB_IMAGE_RESIZE_IMPLEMENTATION
#include <stb_image_resize2.h>

#include <astcenc.h>
#include <bc7enc.h>
#include <rgbcx.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <vector>

namespace Maho::AssetCompiler::Detail
{

namespace
{

void EnsureBcEncodersInitialized()
{
    static std::once_flag Flag;
    std::call_once(Flag, []()
    {
        bc7enc_compress_block_init();
        rgbcx::init(rgbcx::bc1_approx_mode::cBC1Ideal);
    });
}

struct FDecodedMip
{
    std::uint32_t        Width  = 0;
    std::uint32_t        Height = 0;
    std::vector<uint8_t> Rgba8;  ///< Non-empty for LDR images
    std::vector<float>   Rgba32; ///< Non-empty for HDR (.hdr) images
};

struct FTextureStepA
{
    bool                     bIsHdr = false;
    std::uint32_t            Width  = 0;
    std::uint32_t            Height = 0;
    std::vector<FDecodedMip> Mips;
};

void SerializeStepA(const FTextureStepA& A, std::vector<std::byte>& Out)
{
    Out.clear();
    FAssetBinaryWriter W(Out);
    W.WriteU8(A.bIsHdr ? 1u : 0u);
    W.WriteU32(A.Width);
    W.WriteU32(A.Height);
    W.WriteU32(static_cast<std::uint32_t>(A.Mips.size()));
    for (const FDecodedMip& M : A.Mips)
    {
        W.WriteU32(M.Width);
        W.WriteU32(M.Height);
        W.WritePodArray<uint8_t>(M.Rgba8);
        W.WritePodArray<float>(M.Rgba32);
    }
}

[[nodiscard]] bool DeserializeStepA(std::span<const std::byte> Bytes, FTextureStepA& Out)
{
    Out = FTextureStepA{};
    FAssetBinaryReader R(Bytes);
    std::uint8_t HdrU8 = 0;
    std::uint32_t Count = 0;
    if (!R.ReadU8(HdrU8) || !R.ReadU32(Out.Width) || !R.ReadU32(Out.Height)
        || !R.ReadU32(Count) || Count == 0u || Count > 32u)
    {
        return false;
    }
    Out.bIsHdr = (HdrU8 != 0u);
    Out.Mips.resize(Count);
    for (std::uint32_t I = 0; I < Count; ++I)
    {
        if (!R.ReadU32(Out.Mips[I].Width) || !R.ReadU32(Out.Mips[I].Height)
            || !R.ReadPodArray<uint8_t>(Out.Mips[I].Rgba8)
            || !R.ReadPodArray<float>(Out.Mips[I].Rgba32))
        {
            return false;
        }
    }
    return true;
}

[[nodiscard]] EAssetTextureFormat SelectTargetTextureFormat(const FAssetMetaSettings& Meta,
    EAssetTargetPlatform Platform, bool bIsHdr) noexcept
{
    if (Meta.OverrideFormat != EAssetTextureFormat::Unknown)
    {
        return Meta.OverrideFormat;
    }
    if (bIsHdr)
    {
        return EAssetTextureFormat::RGBA32_Float;
    }
    const bool bSRGB = Meta.bSRGB && !Meta.bIsNormalMap;
    switch (Platform)
    {
    case EAssetTargetPlatform::Windows:
    case EAssetTargetPlatform::Linux:
    case EAssetTargetPlatform::MacOS:
        return bSRGB ? EAssetTextureFormat::BC7_SRGB : EAssetTextureFormat::BC7_UNorm;
    case EAssetTargetPlatform::Android:
    case EAssetTargetPlatform::IOS:
        return bSRGB ? EAssetTextureFormat::ASTC_4x4_SRGB : EAssetTextureFormat::ASTC_4x4_UNorm;
    case EAssetTargetPlatform::Neutral:
    default:
        return bSRGB ? EAssetTextureFormat::RGBA8_SRGB : EAssetTextureFormat::RGBA8_UNorm;
    }
}

void Extract4x4BlockRgba8(const uint8_t* Src, std::uint32_t W, std::uint32_t H,
    std::uint32_t Bx, std::uint32_t By, uint8_t OutBlock[64]) noexcept
{
    for (std::uint32_t Py = 0; Py < 4u; ++Py)
    {
        const std::uint32_t Y = std::min(By * 4u + Py, H - 1u);
        for (std::uint32_t Px = 0; Px < 4u; ++Px)
        {
            const std::uint32_t X = std::min(Bx * 4u + Px, W - 1u);
            const uint8_t* Pixel = Src + (static_cast<std::size_t>(Y) * W + X) * 4u;
            uint8_t* Dst         = OutBlock + (Py * 4u + Px) * 4u;
            Dst[0] = Pixel[0];
            Dst[1] = Pixel[1];
            Dst[2] = Pixel[2];
            Dst[3] = Pixel[3];
        }
    }
}

[[nodiscard]] bool EncodeMipRgba8(const FDecodedMip& Mip, EAssetTextureFormat Format,
    bool bIsNormalMap, FTextureMipDesc& OutDesc, std::vector<std::byte>& OutBytes,
    std::string& OutError)
{
    OutBytes.clear();
    OutDesc.Width  = Mip.Width;
    OutDesc.Height = Mip.Height;

    if (Format == EAssetTextureFormat::RGBA32_Float)
    {
        const std::size_t Count = static_cast<std::size_t>(Mip.Width) * Mip.Height * 4u;
        OutDesc.RowPitchBytes   = Mip.Width * 16u;
        OutDesc.DataSizeBytes   = static_cast<std::uint32_t>(Count * sizeof(float));
        OutBytes.resize(OutDesc.DataSizeBytes);
        if (!Mip.Rgba32.empty())
        {
            std::memcpy(OutBytes.data(), Mip.Rgba32.data(), OutBytes.size());
        }
        else
        {
            auto* Dst = reinterpret_cast<float*>(OutBytes.data());
            for (std::size_t I = 0; I < Count; ++I)
            {
                Dst[I] = static_cast<float>(Mip.Rgba8[I]) / 255.0f;
            }
        }
        return true;
    }

    // Ensure RGBA8 source buffer is available (tone-map HDR if forced into LDR format).
    std::vector<uint8_t> LdrScratch;
    const uint8_t* Src8 = nullptr;
    if (!Mip.Rgba8.empty())
    {
        Src8 = Mip.Rgba8.data();
    }
    else
    {
        const std::size_t Count = static_cast<std::size_t>(Mip.Width) * Mip.Height * 4u;
        LdrScratch.resize(Count);
        for (std::size_t I = 0; I < Count; ++I)
        {
            const float Clamped = std::clamp(Mip.Rgba32[I], 0.0f, 1.0f);
            LdrScratch[I] = static_cast<uint8_t>(std::lround(Clamped * 255.0f));
        }
        Src8 = LdrScratch.data();
    }

    if (Format == EAssetTextureFormat::RGBA8_UNorm || Format == EAssetTextureFormat::RGBA8_SRGB)
    {
        OutDesc.RowPitchBytes = Mip.Width * 4u;
        OutDesc.DataSizeBytes = Mip.Width * Mip.Height * 4u;
        OutBytes.resize(OutDesc.DataSizeBytes);
        std::memcpy(OutBytes.data(), Src8, OutBytes.size());
        return true;
    }

    if (Format == EAssetTextureFormat::BC1_UNorm || Format == EAssetTextureFormat::BC1_SRGB)
    {
        EnsureBcEncodersInitialized();
        const std::uint32_t BlocksX = (Mip.Width + 3u) / 4u;
        const std::uint32_t BlocksY = (Mip.Height + 3u) / 4u;
        OutDesc.RowPitchBytes = BlocksX * 8u;
        OutDesc.DataSizeBytes = BlocksX * BlocksY * 8u;
        OutBytes.resize(OutDesc.DataSizeBytes);

        uint8_t Block[64]{};
        for (std::uint32_t By = 0; By < BlocksY; ++By)
        {
            for (std::uint32_t Bx = 0; Bx < BlocksX; ++Bx)
            {
                Extract4x4BlockRgba8(Src8, Mip.Width, Mip.Height, Bx, By, Block);
                std::byte* Dst = OutBytes.data()
                    + (static_cast<std::size_t>(By) * BlocksX + Bx) * 8u;
                rgbcx::encode_bc1(10u, Dst, Block, true, false);
            }
        }
        return true;
    }

    if (Format == EAssetTextureFormat::BC7_UNorm || Format == EAssetTextureFormat::BC7_SRGB)
    {
        EnsureBcEncodersInitialized();
        const std::uint32_t BlocksX = (Mip.Width + 3u) / 4u;
        const std::uint32_t BlocksY = (Mip.Height + 3u) / 4u;
        OutDesc.RowPitchBytes = BlocksX * 16u;
        OutDesc.DataSizeBytes = BlocksX * BlocksY * 16u;
        OutBytes.resize(OutDesc.DataSizeBytes);

        bc7enc_compress_block_params Params{};
        bc7enc_compress_block_params_init(&Params);
        if (bIsNormalMap || Format == EAssetTextureFormat::BC7_UNorm)
        {
            bc7enc_compress_block_params_init_linear_weights(&Params);
        }
        Params.m_max_partitions = 16u; // Fast + high-quality default for offline cook
        Params.m_uber_level     = 0u;

        uint8_t Block[64]{};
        for (std::uint32_t By = 0; By < BlocksY; ++By)
        {
            for (std::uint32_t Bx = 0; Bx < BlocksX; ++Bx)
            {
                Extract4x4BlockRgba8(Src8, Mip.Width, Mip.Height, Bx, By, Block);
                std::byte* Dst = OutBytes.data()
                    + (static_cast<std::size_t>(By) * BlocksX + Bx) * 16u;
                (void)bc7enc_compress_block(Dst, Block, &Params);
            }
        }
        return true;
    }

    if (Format == EAssetTextureFormat::ASTC_4x4_UNorm || Format == EAssetTextureFormat::ASTC_4x4_SRGB
        || Format == EAssetTextureFormat::ASTC_6x6_UNorm || Format == EAssetTextureFormat::ASTC_6x6_SRGB)
    {
        const unsigned int BlockX = (Format == EAssetTextureFormat::ASTC_6x6_UNorm
            || Format == EAssetTextureFormat::ASTC_6x6_SRGB) ? 6u : 4u;
        const unsigned int BlockY = BlockX;
        const bool bSRGB = (Format == EAssetTextureFormat::ASTC_4x4_SRGB
            || Format == EAssetTextureFormat::ASTC_6x6_SRGB);

        const astcenc_profile Profile = bSRGB ? ASTCENC_PRF_LDR_SRGB : ASTCENC_PRF_LDR;
        const unsigned int Flags = bIsNormalMap ? ASTCENC_FLG_MAP_NORMAL : 0u;

        astcenc_config Config{};
        astcenc_error Err = astcenc_config_init(Profile, BlockX, BlockY, 1u,
            ASTCENC_PRE_FAST, Flags, &Config);
        if (Err != ASTCENC_SUCCESS)
        {
            OutError = std::string("astcenc_config_init failed: ") + astcenc_get_error_string(Err);
            return false;
        }

        astcenc_context* Context = nullptr;
        Err = astcenc_context_alloc(&Config, 1u, &Context);
        if (Err != ASTCENC_SUCCESS || Context == nullptr)
        {
            OutError = std::string("astcenc_context_alloc failed: ") + astcenc_get_error_string(Err);
            return false;
        }

        const std::uint32_t BlocksX = (Mip.Width + BlockX - 1u) / BlockX;
        const std::uint32_t BlocksY = (Mip.Height + BlockY - 1u) / BlockY;
        OutDesc.RowPitchBytes = BlocksX * 16u;
        OutDesc.DataSizeBytes = BlocksX * BlocksY * 16u;
        OutBytes.resize(OutDesc.DataSizeBytes);

        // astcenc expects mutable void* slice pointer array.
        std::vector<uint8_t> SliceCopy(Src8, Src8 + static_cast<std::size_t>(Mip.Width) * Mip.Height * 4u);
        void* Slices[1] = { SliceCopy.data() };

        astcenc_image Image{};
        Image.dim_x     = Mip.Width;
        Image.dim_y     = Mip.Height;
        Image.dim_z     = 1u;
        Image.data_type = ASTCENC_TYPE_U8;
        Image.data      = Slices;

        static constexpr astcenc_swizzle KSwizzle{
            ASTCENC_SWZ_R, ASTCENC_SWZ_G, ASTCENC_SWZ_B, ASTCENC_SWZ_A
        };

        Err = astcenc_compress_image(Context, &Image, &KSwizzle,
            reinterpret_cast<uint8_t*>(OutBytes.data()), OutBytes.size(), 0u);
        astcenc_context_free(Context);
        if (Err != ASTCENC_SUCCESS)
        {
            OutError = std::string("astcenc_compress_image failed: ") + astcenc_get_error_string(Err);
            return false;
        }
        return true;
    }

    OutError = "unsupported target texture format";
    return false;
}

} // namespace

bool CompileTextureAsset(const std::filesystem::path& SourcePath,
    const std::vector<std::byte>& SourceBytes,
    const FAssetMetaSettings& Meta,
    const std::filesystem::path& RelativeSourcePath,
    const std::filesystem::path& OutputRoot,
    const FCompileOptions& Options,
    std::vector<FCompiledAssetOutput>& OutOutputs,
    std::string& OutError)
{
    std::filesystem::path RelOut = RelativeSourcePath;
    RelOut.replace_extension(".masset");
    const std::filesystem::path AbsOut = OutputRoot / RelOut;
    const std::string VirtualPath = BuildVirtualPath(Options.VirtualRoot, RelOut);

    const std::uint64_t SourceHash = ComputeAssetHash64(SourceBytes.data(), SourceBytes.size());

    // Step A key: platform-neutral decode + mipmap chain
    std::uint64_t KeyA = HashCombine64(KAssetCompilerVersion, SourceHash);
    KeyA = HashCombine64(KeyA, Meta.bSRGB ? 1u : 0u);
    KeyA = HashCombine64(KeyA, Meta.bIsNormalMap ? 1u : 0u);
    KeyA = HashCombine64(KeyA, Meta.bGenerateMipmaps ? 1u : 0u);
    KeyA = HashCombine64(KeyA, Meta.MaxTextureSize);

    // Step B key: platform-encoded `.masset` image
    const std::string Ext = ToLowerAscii(PathToUtf8(SourcePath.extension()));
    const bool bIsHdrGuess = (Ext == ".hdr");
    const EAssetTextureFormat TargetFormat = SelectTargetTextureFormat(Meta, Options.TargetPlatform, bIsHdrGuess);

    std::uint64_t KeyB = HashCombine64(KeyA, static_cast<std::uint64_t>(Options.TargetPlatform));
    KeyB = HashCombine64(KeyB, static_cast<std::uint64_t>(TargetFormat));
    KeyB = HashCombine64(KeyB, static_cast<std::uint64_t>(Meta.Compression));
    KeyB = HashCombine64(KeyB, Meta.Guid.High);
    KeyB = HashCombine64(KeyB, Meta.Guid.Low);
    KeyB = HashString64(KeyB, VirtualPath);

    // Try Step B DDC first (instant skip of both decode and compression!)
    std::vector<std::byte> FinalImage;
    if (DdcLoad(Options.DdcDirectory, "TextureStepB", KeyB, FinalImage))
    {
        if (!WritePhysicalFile(AbsOut, FinalImage, OutError)) { return false; }
        FCompiledAssetOutput Out{};
        Out.Guid           = Meta.Guid;
        Out.AssetType      = EAssetType::Texture;
        Out.VirtualPath    = VirtualPath;
        Out.OutputFilePath = AbsOut;
        Out.OutputBytes    = FinalImage.size();
        Out.bDdcStepAHit   = true;
        Out.bDdcStepBHit   = true;
        OutOutputs.push_back(std::move(Out));
        return true;
    }

    // Try Step A DDC (reuses decoded + mipmapped RGBA when switching Windows <-> Android!)
    FTextureStepA StepA{};
    bool bStepAHit = false;
    {
        std::vector<std::byte> StepABytes;
        if (DdcLoad(Options.DdcDirectory, "TextureStepA", KeyA, StepABytes)
            && DeserializeStepA(StepABytes, StepA))
        {
            bStepAHit = true;
        }
    }

    if (!bStepAHit)
    {
        int W = 0, H = 0, Channels = 0;
        const auto* RawU8 = reinterpret_cast<const stbi_uc*>(SourceBytes.data());
        const int   RawLen = static_cast<int>(SourceBytes.size());

        const bool bIsHdr = stbi_is_hdr_from_memory(RawU8, RawLen) != 0;
        StepA.bIsHdr = bIsHdr;

        FDecodedMip BaseMip{};
        if (bIsHdr)
        {
            float* Pixels = stbi_loadf_from_memory(RawU8, RawLen, &W, &H, &Channels, 4);
            if (Pixels == nullptr || W <= 0 || H <= 0)
            {
                OutError = std::string("stb_image HDR decode failed: ")
                    + (stbi_failure_reason() ? stbi_failure_reason() : "unknown");
                return false;
            }
            BaseMip.Width  = static_cast<std::uint32_t>(W);
            BaseMip.Height = static_cast<std::uint32_t>(H);
            BaseMip.Rgba32.assign(Pixels, Pixels + static_cast<std::size_t>(W) * H * 4u);
            stbi_image_free(Pixels);
        }
        else
        {
            stbi_uc* Pixels = stbi_load_from_memory(RawU8, RawLen, &W, &H, &Channels, 4);
            if (Pixels == nullptr || W <= 0 || H <= 0)
            {
                OutError = std::string("stb_image decode failed: ")
                    + (stbi_failure_reason() ? stbi_failure_reason() : "unknown");
                return false;
            }
            BaseMip.Width  = static_cast<std::uint32_t>(W);
            BaseMip.Height = static_cast<std::uint32_t>(H);
            BaseMip.Rgba8.assign(Pixels, Pixels + static_cast<std::size_t>(W) * H * 4u);
            stbi_image_free(Pixels);
        }

        // Optional MaxTextureSize clamp
        if (Meta.MaxTextureSize > 0u
            && (BaseMip.Width > Meta.MaxTextureSize || BaseMip.Height > Meta.MaxTextureSize))
        {
            const double Scale = static_cast<double>(Meta.MaxTextureSize)
                / static_cast<double>(std::max(BaseMip.Width, BaseMip.Height));
            const std::uint32_t NewW = std::max(1u, static_cast<std::uint32_t>(std::lround(BaseMip.Width * Scale)));
            const std::uint32_t NewH = std::max(1u, static_cast<std::uint32_t>(std::lround(BaseMip.Height * Scale)));
            FDecodedMip Resized{};
            Resized.Width  = NewW;
            Resized.Height = NewH;
            if (bIsHdr)
            {
                Resized.Rgba32.resize(static_cast<std::size_t>(NewW) * NewH * 4u);
                stbir_resize_float_linear(BaseMip.Rgba32.data(), static_cast<int>(BaseMip.Width),
                    static_cast<int>(BaseMip.Height), 0,
                    Resized.Rgba32.data(), static_cast<int>(NewW), static_cast<int>(NewH), 0,
                    STBIR_RGBA);
            }
            else
            {
                Resized.Rgba8.resize(static_cast<std::size_t>(NewW) * NewH * 4u);
                if (Meta.bSRGB && !Meta.bIsNormalMap)
                {
                    stbir_resize_uint8_srgb(BaseMip.Rgba8.data(), static_cast<int>(BaseMip.Width),
                        static_cast<int>(BaseMip.Height), 0,
                        Resized.Rgba8.data(), static_cast<int>(NewW), static_cast<int>(NewH), 0,
                        STBIR_RGBA);
                }
                else
                {
                    stbir_resize_uint8_linear(BaseMip.Rgba8.data(), static_cast<int>(BaseMip.Width),
                        static_cast<int>(BaseMip.Height), 0,
                        Resized.Rgba8.data(), static_cast<int>(NewW), static_cast<int>(NewH), 0,
                        STBIR_RGBA);
                }
            }
            BaseMip = std::move(Resized);
        }

        StepA.Width  = BaseMip.Width;
        StepA.Height = BaseMip.Height;
        StepA.Mips.push_back(std::move(BaseMip));

        // Generate full mipmap chain using stb_image_resize2
        if (Meta.bGenerateMipmaps)
        {
            while (StepA.Mips.back().Width > 1u || StepA.Mips.back().Height > 1u)
            {
                const FDecodedMip& Prev = StepA.Mips.back();
                FDecodedMip Next{};
                Next.Width  = std::max(1u, Prev.Width / 2u);
                Next.Height = std::max(1u, Prev.Height / 2u);

                if (bIsHdr)
                {
                    Next.Rgba32.resize(static_cast<std::size_t>(Next.Width) * Next.Height * 4u);
                    stbir_resize_float_linear(Prev.Rgba32.data(), static_cast<int>(Prev.Width),
                        static_cast<int>(Prev.Height), 0,
                        Next.Rgba32.data(), static_cast<int>(Next.Width), static_cast<int>(Next.Height), 0,
                        STBIR_RGBA);
                }
                else
                {
                    Next.Rgba8.resize(static_cast<std::size_t>(Next.Width) * Next.Height * 4u);
                    if (Meta.bSRGB && !Meta.bIsNormalMap)
                    {
                        stbir_resize_uint8_srgb(Prev.Rgba8.data(), static_cast<int>(Prev.Width),
                            static_cast<int>(Prev.Height), 0,
                            Next.Rgba8.data(), static_cast<int>(Next.Width), static_cast<int>(Next.Height), 0,
                            STBIR_RGBA);
                    }
                    else
                    {
                        stbir_resize_uint8_linear(Prev.Rgba8.data(), static_cast<int>(Prev.Width),
                            static_cast<int>(Prev.Height), 0,
                            Next.Rgba8.data(), static_cast<int>(Next.Width), static_cast<int>(Next.Height), 0,
                            STBIR_RGBA);
                    }
                }
                StepA.Mips.push_back(std::move(Next));
            }
        }

        std::vector<std::byte> StepABytes;
        SerializeStepA(StepA, StepABytes);
        DdcStore(Options.DdcDirectory, "TextureStepA", KeyA, StepABytes);
    }

    const EAssetTextureFormat FinalFormat = SelectTargetTextureFormat(Meta, Options.TargetPlatform, StepA.bIsHdr);

    FTextureAssetMeta TexMeta{};
    TexMeta.Width        = StepA.Width;
    TexMeta.Height       = StepA.Height;
    TexMeta.Channels     = 4u;
    TexMeta.MipCount     = static_cast<std::uint32_t>(StepA.Mips.size());
    TexMeta.Format       = FinalFormat;
    TexMeta.bSRGB        = Meta.bSRGB && !Meta.bIsNormalMap && !StepA.bIsHdr;
    TexMeta.bIsNormalMap = Meta.bIsNormalMap;
    TexMeta.TailMipLevel = static_cast<std::uint16_t>(StepA.Mips.size() - 1u);
    TexMeta.Mips.resize(StepA.Mips.size());

    std::vector<FAssetChunkWriteInput> MipChunks;
    MipChunks.reserve(StepA.Mips.size());
    for (std::size_t MipIdx = 0; MipIdx < StepA.Mips.size(); ++MipIdx)
    {
        std::vector<std::byte> EncodedMip;
        if (!EncodeMipRgba8(StepA.Mips[MipIdx], FinalFormat, Meta.bIsNormalMap,
                TexMeta.Mips[MipIdx], EncodedMip, OutError))
        {
            return false;
        }
        MipChunks.push_back(MakeChunkInput(EAssetChunkKind::TextureMip,
            static_cast<std::uint16_t>(MipIdx), EncodedMip, Meta.Compression));
    }

    std::vector<std::byte> MetaBytes;
    SerializeTextureMeta(TexMeta, MetaBytes);

    std::vector<FAssetChunkWriteInput> AllChunks;
    AllChunks.reserve(1u + MipChunks.size());
    AllChunks.push_back(MakeChunkInput(EAssetChunkKind::Metadata, 0u, MetaBytes, Meta.Compression));
    for (auto& C : MipChunks) { AllChunks.push_back(std::move(C)); }

    FAssetHeader Header{};
    Header.AssetType      = EAssetType::Texture;
    Header.TargetPlatform = Options.TargetPlatform;
    Header.SchemaVersion  = 1u;
    Header.Guid           = Meta.Guid;
    Header.SourceHash64   = SourceHash;
    Header.VirtualPath    = VirtualPath;
    Header.TypeTag        = ToString(FinalFormat);
    Header.Dependencies   = Meta.ExtraDependencies;

    if (!BuildAssetFileImage(Header, AllChunks, FinalImage))
    {
        OutError = "BuildAssetFileImage failed for Texture";
        return false;
    }

    DdcStore(Options.DdcDirectory, "TextureStepB", KeyB, FinalImage);
    if (!WritePhysicalFile(AbsOut, FinalImage, OutError)) { return false; }

    FCompiledAssetOutput Out{};
    Out.Guid           = Meta.Guid;
    Out.AssetType      = EAssetType::Texture;
    Out.VirtualPath    = VirtualPath;
    Out.OutputFilePath = AbsOut;
    Out.OutputBytes    = FinalImage.size();
    Out.bDdcStepAHit   = bStepAHit;
    Out.bDdcStepBHit   = false;
    OutOutputs.push_back(std::move(Out));
    return true;
}

} // namespace Maho::AssetCompiler::Detail

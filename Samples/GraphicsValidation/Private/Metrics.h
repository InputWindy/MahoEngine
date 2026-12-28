// Copyright (c) 2026 Maho Engine contributors.
#pragma once
#include "Scene.h"

#include <string_view>

namespace Maho::GraphicsValidation
{
struct FDiff
{
    std::uint64_t Pixels{}, Sum{}, Squares{}, Changed{}, OverEight{};
    unsigned Peak{};
    double Mean() const { return Pixels ? double(Sum)/(3.*Pixels) : 0; }
    double Fraction() const { return Pixels ? double(OverEight)/Pixels : 0; }
    void Add(const std::byte* Pixel, const std::byte* Reference);
};

struct FCheck
{
    std::string Key;
    std::string_view Kind;
    FDiff Diff;
    bool Passed{};
};

struct FFrame
{
    std::string_view Phase;
    std::string Camera;
    FCount CameraId{};
    FShaderFloat3 Eye{};
    FShaderMatrix4 VP{};
    bool Cut{}, HistoryUsed{}, VelocityUsed{};
    float MaterialTime{}, PreviousMaterialTime{};
    FShaderFloat2 Jitter{};
    std::uint64_t Id{}, Upload{}, Copies{}, DeviceResidentBytes{}, MaterialTextureBytes{};
    FCount MaterialTextures{};
    double CpuMs{}, SubmitMs{}, GpuMs{}, ShadowMs{}, ReadbackMs{};
    double ShadowBinMs = -1, ShadowRasterMs = -1;
    FCount Samples{};
    std::array<FCount,18> VSM{};
    bool Captured = false;
    FRDGCompileStats Stats{};
    FRHIResourceInspectStats Memory{};
};

struct FReport
{
    std::vector<FCheck> Checks;
    std::vector<FFrame> Frames;
    double ImportMs{}, InitializeMs{};
    bool Rejected = false, GeometryRejected = false, TexturesRejected = false;
    bool Timings = false, Async = false;
    FRHICounters Start{}, End{};
    FRHIResourceInspectStats Loaded{};
    static void Begin(const FOptions&);
    void Capture(const FOptions&, const std::string& Key, const FImage&);
    void Compare(const std::string& Key, std::string_view Kind, const FImage&, const FImage&);
    void Truth(const std::string& Key, const FOptions&, const FImage&, float Offset);
    [[nodiscard]] bool Write(const FOptions&, const FScene&) const;
};
} // namespace Maho::GraphicsValidation

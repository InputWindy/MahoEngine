// Copyright (c) 2026 Maho Engine contributors.
#include "Metrics.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <iomanip>
#include <locale>

namespace Maho::GraphicsValidation
{
namespace
{
using FPixel = std::array<std::byte,4>;

std::ofstream OpenOutput(const std::filesystem::path& Path)
{
    const auto Status = std::filesystem::symlink_status(Path);
    Require(!std::filesystem::exists(Status) || (std::filesystem::is_regular_file(Status)
        && std::filesystem::hard_link_count(Path)==1),"unsafe capture file");
    std::ofstream Out(Path,std::ios::binary);
    Require(bool(Out),"cannot open capture file");
    return Out;
}

void Save(const std::filesystem::path& Path, const FOptions& Options, const FImage& Image)
{
    auto Out = OpenOutput(Path);
    Out.imbue(std::locale::classic());
    Out << "P6\n" << Options.Width << ' ' << Options.Height << "\n255\n";
    std::vector<std::byte> Row(Options.Width*3);
    const auto* Src = Image.data();
    for (FCount Y=0; Y<Options.Height; ++Y)
    {
        for (FCount X=0; X<Options.Width; ++X,Src+=4) std::copy_n(Src,3,Row.data()+X*3);
        Out.write(reinterpret_cast<const char*>(Row.data()),static_cast<std::streamsize>(Row.size()));
    }
    Out.close();
    Require(bool(Out),"image write");
}

FImage Load(const std::filesystem::path& File, const FOptions& Options)
{
    std::ifstream In(File,std::ios::binary);
    In.imbue(std::locale::classic());
    std::string Magic;
    FCount W{},H{},Range{};
    Require(bool(In>>Magic>>W>>H>>Range) && Magic=="P6" && W==Options.Width
        && H==Options.Height && Range==255 && In.get()=='\n',"missing or incompatible reference image");
    FImage Bytes(std::size_t{W}*H*4);
    std::vector<std::byte> Row(W*3);
    auto* Dst = Bytes.data();
    for (FCount Y=0; Y<H; ++Y)
    {
        Require(bool(In.read(reinterpret_cast<char*>(Row.data()),static_cast<std::streamsize>(Row.size()))),
                "reference image truncated");
        for (FCount X=0; X<W; ++X,Dst+=4) std::copy_n(Row.data()+X*3,3,Dst);
    }
    Require(In.peek()==EOF,"reference image suffix");
    return Bytes;
}

template<class T> void Vector(std::ostream& Out, const T& Values)
{
    Out << '[';
    bool First = true;
    for (const auto V : Values)
    {
        if (!First) Out << ',';
        Out << V;
        First = false;
    }
    Out << ']';
}

void Memory(std::ostream& Out, const FRHIResourceInspectStats& Data)
{
    // Do not add heap and child sizes. Placed objects can alias each other.
    Out << R"({"buffer_bytes":)" << Data.LiveBufferBytes << R"(,"texture_est_bytes":)" << Data.LiveTextureEstBytes
        << R"(,"heap_bytes":)" << Data.LiveAliasingHeapBytes << R"(,"deferred":)" << Data.DeferredDestroyPending
        << R"(,"quarantined":)" << Data.DeferredDestroyQuarantine << '}';
}

void Distribution(std::ostream& Out, std::vector<double>& Values)
{
    std::ranges::sort(Values);
    Out << R"({"count":)" << Values.size();
    if (!Values.empty())
    {
        auto Q = [&](unsigned Percent){return Values[(Values.size()*Percent+99)/100-1];};
        Out << R"(,"p50":)" << Q(50) << R"(,"p95":)" << Q(95) << R"(,"p99":)" << Q(99)
            << R"(,"max":)" << Values.back();
    }
    Out << '}';
}
} // namespace

void FDiff::Add(const std::byte* Pixel, const std::byte* Reference)
{
    ++Pixels;
    unsigned Error = 0;
    for (unsigned C=0; C<3; ++C)
    {
        auto V = static_cast<unsigned>(std::abs(int(Pixel[C])-int(Reference[C])));
        Error = std::max(Error,V);
        Sum += V;
        Squares += V*V;
    }
    Peak = std::max(Peak,Error);
    Changed += Error!=0;
    OverEight += Error>8;
}

void FReport::Begin(const FOptions& Options)
{
    // A failed import, render or reference read must never leave a previous
    // successful result looking current to a batch reader.
    auto Out = OpenOutput(Options.Output/"report.json");
    Out << R"({"schema":1,"passed":false,"incomplete":true})" << '\n';
    Out.close();
    Require(bool(Out),"report initialization");
}

void FReport::Compare(const std::string& Key, std::string_view Kind, const FImage& Image, const FImage& Reference)
{
    Require(!Image.empty() && Image.size()==Reference.size() && Image.size()%4==0,"image dimensions");
    FDiff D{};
    for (std::size_t I=0; I<Image.size(); I+=4) D.Add(Image.data()+I,Reference.data()+I);
    // Motion uses adjacent frames. Small subpixel steps may change edges and
    // stochastic shadows, but must not blank or replace a large part of a view.
    const bool Match = Kind=="motion" ? D.Mean()<24 && D.Fraction()<.75
        : Kind=="temporal" ? D.Mean()<5 && D.Fraction()<.25
        : Kind=="cut" ? D.Fraction()>.015
        : Kind=="deformed" ? D.Fraction()>.001
        : Kind=="moved" ? D.Changed>0
        : Kind=="reference" ? D.Mean()<=1 && D.Fraction()<=.01
        : D.Mean()<=.75 && D.Fraction()<=.0075;
    Checks.push_back({Key,Kind,D,Match});
}

void FReport::Capture(const FOptions& Options, const std::string& Key, const FImage& Image)
{
    Require(Image.size()==std::size_t{Options.Width}*Options.Height*4,"capture dimensions");
    const auto Name = Key+".ppm";
    if (!Options.Reference.empty())
    {
        const auto File = Options.Reference/Name;
        if (std::filesystem::exists(Options.Output/Name))
            Require(!std::filesystem::equivalent(File,Options.Output/Name),"reference and output alias");
        Compare(Key,"reference",Image,Load(File,Options));
    }
    if (!Options.LinearReference.empty() && !Key.starts_with("motion_"))
    {
        // The independent island captures store linear RGB in RGBA8 rows.
        // Invert only our final sRGB transfer and allow for its 8-bit rounding.
        std::ifstream In(Options.LinearReference/("probe-"+Key+"-all.rgba"),std::ios::binary);
        FImage Expected(Image.size());
        Require(bool(In.read(reinterpret_cast<char*>(Expected.data()),static_cast<std::streamsize>(Expected.size())))
            && In.peek()==EOF,"missing or incompatible linear reference");
        std::array<std::byte,256> Linear{};
        for (unsigned I=0; I<=255; ++I)
        {
            const double V=I/255.;
            Linear[I]=std::byte(std::lround(255.*(V<=.04045 ? V/12.92 : std::pow((V+.055)/1.055,2.4))));
        }
        FImage Actual(Image.size());
        std::ranges::transform(Image,Actual.begin(),[&](auto V){return Linear[std::to_integer<unsigned>(V)];});
        Compare(Key,"linear_reference",Actual,Expected);
    }
    Save(Options.Output/Name,Options,Image);
    FDiff Extent{};
    constexpr FPixel Black{};
    for (std::size_t I=0; I<Image.size(); I+=4) Extent.Add(Image.data()+I,Black.data());
    Checks.push_back({Key,"coverage",Extent,Extent.Fraction()>.01 && Extent.Peak>24});
}

// Independent oracle in clip coordinates. It checks background, sRGB decode
// and re-encode, the section boundary, reverse-depth rejection and a mask.
// Exclude the subpixel edge band and the translucent calibration strip.
void FReport::Truth(const std::string& Key, const FOptions& Options, const FImage& Image, float Offset)
{
    const auto W = Options.Width, H = Options.Height;
    FDiff D{};
    std::array<std::size_t,4> Samples{};
    for (FCount Y=0; Y<H; ++Y)
    for (FCount X=0; X<W; ++X)
    {
        const float U = (float(X)+.5f)*2/W-1+Offset, V = std::abs((float(Y)+.5f)*2/H-1);
        const float A = std::abs(U);
        if (std::abs(A-.875f)<4.f/W || std::abs(A-.125f)<4.f/W || A<4.f/W
            || std::abs(V-.5f)<4.f/H || std::abs(V-.75f)<4.f/H || (V>=.5f && A<.26f)) continue;
        FPixel Expected{};
        if (A>.875f || V>.75f) ++Samples[0];
        else if (A<.125f && V<.5f) { Expected[2]=std::byte{255}; ++Samples[1]; }
        else if (U<0) { Expected[0]=std::byte{128}; ++Samples[2]; }
        else
        {
            // Four UV periods across the right-hand panel. The alternate
            // half stripe is linear green .25, sRGB8 code 137.
            const float Band = U*8.f/.875f;
            if (std::abs(Band-std::round(Band))*.875f/8.f < 4.f/W) continue;
            Expected[1] = (int(Band)&1) ? std::byte{137} : std::byte{255};
            ++Samples[3];
        }
        D.Add(Image.data()+(std::size_t{Y}*W+X)*4,Expected.data());
    }
    const bool Complete = std::ranges::all_of(Samples,[](std::size_t N){ return N>0; });
    Checks.push_back({Key,"analytic",D,Complete && D.Peak<=2});
}

bool FReport::Write(const FOptions& O, const FScene& Scene) const
{
    const auto& D = Scene.Delivery;
    const auto& Caps = Scene.Device.GetCapabilities();
    const auto Uploads = End.BlockingUploads - Start.BlockingUploads;
    const bool Stable = std::ranges::all_of(Frames,[](const FFrame& F)
    {
        if (F.Phase!="steady") return true;
        const auto& P=F.Stats.Transient;
        return !F.Upload && !F.Copies && !P.BufferCreates && !P.BufferDestroys
            && !P.TextureCreates && !P.TextureDestroys && !P.HeapCreates && !P.HeapDestroys;
    });
    std::uint64_t RetirementCreates = 0, RetirementDestroys = 0;
    for (const auto& F : Frames)
    {
        if (F.Phase!="retire") continue;
        const auto& P=F.Stats.Transient;
        RetirementCreates += P.BufferCreates+P.TextureCreates+P.HeapCreates;
        RetirementDestroys += P.BufferDestroys+P.TextureDestroys+P.HeapDestroys;
    }
    const bool Resident = std::ranges::all_of(Frames,[&](const FFrame& F)
    {
        return F.DeviceResidentBytes==Frames.front().DeviceResidentBytes
            && F.MaterialTextures==Scene.Images.size() && F.MaterialTextureBytes==D.TextureBytes;
    });
    // The last slots may still be in flight. A requested benchmark must
    // nevertheless cover every fixed viewpoint and the retired steady work.
    const auto Slots = Scene.Device.GetFramesInFlight();
    const auto Measured = std::ranges::count_if(Frames,[](const auto& F)
    {
        return F.Phase=="steady" && F.Samples;
    });
    const bool TimingCoverage = Timings && Measured > 0 && std::size_t(Measured)+Slots >= O.Frames
        && std::ranges::all_of(Frames,[](const auto& F)
        {
            return (F.Phase!="cold" && F.Phase!="cut") || (F.Samples && F.Samples==F.Stats.TimedPassCount);
        });
    const bool Passed = (!O.RequireTimings || TimingCoverage) && !Checks.empty() && !Frames.empty() && Rejected && GeometryRejected && TexturesRejected
        && !RetirementCreates && Stable && Resident && !Uploads
        && !End.ValidationErrors && !End.ValidationWarnings
        && std::ranges::all_of(Checks,[](const auto& C){return C.Passed;})
        && std::ranges::all_of(Frames,[&O](const auto& F)
        {
            const auto& V=F.VSM;
            return !F.Captured || (V[1] && !V[4] && !V[5] && V[0]==V[6] && V[1]==V[2]+V[3]
                && V[18]<=O.ShadowPageTarget && V[19]==V[1]-std::min(V[1],V[18]));
        });
    auto Out = OpenOutput(O.Output/"report.json");
    Out.imbue(std::locale::classic());
    Out << std::setprecision(9) << std::boolalpha;
    Out << R"({"schema":1,"passed":)" << Passed << R"(,"scene":")" << (O.Scene.empty()?"calibration":"island-v1")
        << R"(","width":)" << O.Width << R"(,"height":)" << O.Height << R"(,"encoding":"sRGB","profile":"GPUDriven")"
        << R"(,"mode":"offscreen","shadow":"live_vsm","camera_visibility":"bvh_hzb","translucency":")"
        << (O.SortedAlpha?"sorted_alpha":"weighted_oit") << '"' << R"(,"async_compute":)" << Async
        << R"(,"isle_sky":)" << O.IsleSky
        << R"(,"soft_sun":)" << O.SoftSun << R"(,"program_materials":)" << O.ProgramMaterials
        << R"(,"isle_materials":)" << O.IsleMaterials << R"(,"layered_materials":)" << O.LayeredMaterials << R"(,"animate_materials":)" << O.AnimateMaterials
        << R"(,"temporal":)" << O.Temporal << R"(,"linear_casters":)" << O.LinearCasters
        << R"(,"shadow_pages_xy":)" << O.ShadowPool << R"(,"shadow_page_target":)" << O.ShadowPageTarget
        << R"(,"linear_reference":)" << !O.LinearReference.empty()
        << R"(,"external_reference":)" << !O.Reference.empty()
        << R"(,"development":)" << bool(MAHO_BUILD_DEVELOPMENT) << R"(,"backend_revision":)" << Caps.ApiVersion
        << R"(,"max_storage_range":)" << Caps.MaxStorageBufferRange << R"(,"gpu_timing_enabled":)" << Timings
        << R"(,"require_timings":)" << O.RequireTimings << R"(,"timing_coverage":)" << TimingCoverage
        << R"(,"frame_slots":)" << Slots
        << R"(,"delivery":{"sections":)" << D.Rows << R"(,"vertices":)" << D.Vertices << R"(,"indices":)" << D.Indices
        << R"(,"triangles_by_blend":)";
    Vector(Out,D.Triangles);
    Out << R"(,"textures":)" << Scene.Images.size() << R"(,"srgb":)" << D.Srgb << R"(,"texture_bytes":)" << D.TextureBytes
        << R"(,"materials":)" << Scene.Materials.size() << R"(,"masked":)" << D.Masked << R"(,"unlit":)" << D.Unlit
        << R"(,"translucent":)" << D.Translucent << R"(,"cast_shadow_rows":)" << D.Casters << R"(,"cameras":)" << Scene.Cameras.size() << '}'
        << R"(,"import_ms":)" << ImportMs << R"(,"initialize_ms":)" << InitializeMs << R"(,"loaded_memory":)";
    Memory(Out,Loaded);
    Out << R"(,"defer_rejections":)" << O.DeferRejections;
    Out << R"(,"cancelled_after_record":)" << Rejected << R"(,"lower_geometry_budget_rejected":)" << GeometryRejected
        << R"(,"lower_texture_budget_rejected":)" << TexturesRejected << R"(,"stable_residency":)" << Resident
        << R"(,"retirement_creates":)" << RetirementCreates << R"(,"retirement_destroys":)" << RetirementDestroys
        << R"(,"steady_zero_churn":)" << Stable << R"(,"validation_errors":)" << End.ValidationErrors
        << R"(,"validation_warnings":)" << End.ValidationWarnings << R"(,"render_blocking_uploads":)" << Uploads
        << R"(,"readbacks":)" << End.Readbacks-Start.Readbacks;
    std::vector<double> Cpu, Accepted, Gpu;
    for (const auto& F : Frames)
    {
        if (F.Phase!="steady") continue;
        Cpu.push_back(F.CpuMs);
        Accepted.push_back(F.SubmitMs);
        if (F.Samples) Gpu.push_back(F.GpuMs);
    }
    Out << R"(,"steady_render_ms":)";
    Distribution(Out,Cpu);
    Out << R"(,"steady_to_admission_ms":)";
    Distribution(Out,Accepted);
    Out << R"(,"steady_gpu_graphics_sum_ms":)";
    Distribution(Out,Gpu);
    Out << ",\n\"checks\":[";
    bool First = true;
    for (const auto& C : Checks)
    {
        if (!First) Out << ',';
        First = false;
        const auto& V = C.Diff;
        Out << R"({"image":")" << C.Key << R"(","kind":")" << C.Kind << R"(","passed":)" << C.Passed
            << R"(,"pixels":)" << V.Pixels << R"(,"changed":)" << V.Changed << R"(,"peak":)" << V.Peak
            << R"(,"mae_rgb":)" << V.Mean() << R"(,"fraction_gt8":)" << V.Fraction() << R"(,"rmse_rgb":)"
            << std::sqrt(double(V.Squares)/(3.*V.Pixels)) << '}';
        if (!C.Passed)
            std::fprintf(stderr,"Replay %s %s failed mae=%.6f peak=%u over8=%.6f\n",
                C.Key.c_str(),std::string(C.Kind).c_str(),V.Mean(),V.Peak,V.Fraction());
    }
    Out << "],\n\"frames\":[";
    First = true;
    for (const auto& F : Frames)
    {
        if (!First) Out << ',';
        First = false;
        Out << R"({"phase":")" << F.Phase << R"(","camera":")" << F.Camera << R"(","camera_id":)" << F.CameraId
            << R"(,"graph":)" << F.Id << R"(,"cut":)" << F.Cut << R"(,"eye":)";
        Vector(Out,F.Eye);
        Out << R"(,"stable_vp":)";
        Vector(Out,F.VP);
        Out << R"(,"material_time":)" << F.MaterialTime << R"(,"previous_material_time":)" << F.PreviousMaterialTime
            << R"(,"velocity_used":)" << F.VelocityUsed;
        Out << R"(,"history_used":)" << F.HistoryUsed << R"(,"jitter_pixels":)";
        Vector(Out,F.Jitter);
        Out << R"(,"render_ms":)" << F.CpuMs << R"(,"to_admission_ms":)" << F.SubmitMs
            << R"(,"readback_ms":)" << F.ReadbackMs << R"(,"gpu_intervals":)" << F.Samples;
        if (F.Samples) Out << R"(,"gpu_graphics_sum_ms":)" << F.GpuMs << R"(,"shadow_graphics_sum_ms":)" << F.ShadowMs;
        if (F.ShadowBinMs>=0) Out << R"(,"vsm_bin_ms":)" << F.ShadowBinMs;
        if (F.ShadowRasterMs>=0) Out << R"(,"vsm_raster_ms":)" << F.ShadowRasterMs;
        if (F.Captured)
        {
            Out << R"(,"vsm_counters":)";
            Vector(Out,F.VSM);
        }
        const auto& P=F.Stats.Transient;
        Out << R"(,"passes":)" << F.Stats.ExecutedPassCount << R"(,"timed_passes":)" << F.Stats.TimedPassCount
            << R"(,"async_passes":)" << F.Stats.AsyncComputePassCount
            << R"(,"submit_batches":)" << F.Stats.SubmitBatchCount
            << R"(,"cross_graph_wait_batches":)" << F.Stats.CrossGraphWaitBatchCount
            << R"(,"resident_upload_bytes":)" << F.Upload << R"(,"device_copy_bytes":)" << F.Copies
            << R"(,"device_resident_bytes":)" << F.DeviceResidentBytes
            << R"(,"material_textures":)" << F.MaterialTextures << R"(,"material_texture_bytes":)" << F.MaterialTextureBytes
            << R"(,"transient_creates":)" << P.BufferCreates+P.TextureCreates+P.HeapCreates
            << R"(,"transient_destroys":)" << P.BufferDestroys+P.TextureDestroys+P.HeapDestroys << R"(,"memory":)";
        Memory(Out,F.Memory);
        Out << '}';
    }
    Out << "]}\n";
    Out.close();
    Require(bool(Out),"report write");
    std::printf("SceneReplay %ux%u frames=%zu checks=%zu accepted=%d steady_gpu=%zu\n",
        O.Width,O.Height,Frames.size(),Checks.size(),int(Passed),Gpu.size());
    return Passed;
}
} // namespace Maho::GraphicsValidation

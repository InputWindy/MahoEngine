#include "Display.h"

#include <OutputRenderFeature/OutputRenderFeature.h>
#include <RenderFramework/RenderFramework.h>
#include <SpriteRenderFeature/SpriteRenderFeature.h>
#include <Window/IWindow.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <optional>
#include <map>
#include <stdexcept>
#include <string>
#include <system_error>
#include <thread>
#include <variant>

namespace Maho::Skirmish
{
namespace
{
using namespace std::chrono_literals;
using FClock = std::chrono::steady_clock;
// Decode after sampling. Quantizing a linear value to eight bits on upload
// merged multiple dark palette colors before either render path saw them.
struct FAtlasSurface
{
    static constexpr std::array<std::string_view, 1> Programs{R"glsl(
        vec3 encoded = clamp(surf.BaseColor, vec3(0.0), vec3(1.0));
        surf.BaseColor = mix(pow((encoded + 0.055) / 1.055, vec3(2.4)),
                             encoded / 12.92, lessThanEqual(encoded, vec3(0.04045)));
    )glsl"};
};
using FAtlasTraits = Sprite::TCanvasTraits<FDisplayColor, FAtlasSurface>;
using FCanvas = Sprite::TSpriteRenderFeature<FAtlasTraits>;

// As in Maho's LuaGame sample, the span lives only through declaration.
// Sprite.Batch copies the instance data into the graph's transient buffer.
template <bool Windowed> struct TSurfacePolicy;

template <> struct TSurfacePolicy<true>
{
    template <typename Base> using Apply = RenderPolicyMixins::TWindowedSurface<Base>;
};

template <> struct TSurfacePolicy<false>
{
    template <typename Base> using Apply = RenderPolicyMixins::THeadlessSurface<Base>;
};

template <bool Windowed>
struct TPolicy : TComposeRenderPolicy<
    RenderPolicyMixins::TEnableMaterial, RenderPolicyMixins::TEnableShaderCompiler,
    RenderPolicyMixins::TCanvas2DDefaults, TSurfacePolicy<Windowed>::template Apply>
{
    static constexpr bool bPreferTileTransient = true;
    static constexpr bool bHasInlineFrameHooks = true;
    static void OnBeforeRecordInline(const FRenderFrameContext& Context)
    {
        if (!Context.UserFrameData || !Context.Blackboard) return Context.RequestAbort();
        Context.Blackboard->Emplace<FCanvas::FInput>(*static_cast<const FCanvas::FInput*>(Context.UserFrameData));
    }
};

using FOffscreen = TRenderFramework<TPolicy<false>>;
using FWindowed = TRenderFramework<TPolicy<true>>;
static_assert(FWindowed::FTraits::bUseWindowSurface && FWindowed::FTraits::bPreferDirectSwapchain);
static_assert(!FOffscreen::FTraits::bUseWindowSurface && !FOffscreen::FTraits::bPreferDirectSwapchain);

// The same mapping handles the viewport, letterbox clipping and hit testing.
// Window events use client units, while render targets use physical pixels.
struct FViewport
{
    float Scale, Left, Top, PixelsPerX, PixelsPerY;

    FViewport(FRHIExtent2D Size, const HAL::FWindowMetrics& Client)
    {
        const auto W = static_cast<float>(Size.Width), H = static_cast<float>(Size.Height);
        Scale = std::min(W / FDisplay::CanvasWidth, H / FDisplay::CanvasHeight);
        Left = (W - FDisplay::CanvasWidth * Scale) * .5f;
        Top = (H - FDisplay::CanvasHeight * Scale) * .5f;
        PixelsPerX = Client.Width > 0 ? W / static_cast<float>(Client.Width) : 1.f;
        PixelsPerY = Client.Height > 0 ? H / static_cast<float>(Client.Height) : 1.f;
        // Windows HAL divides pointer positions by the exact DPI scale but
        // rounds the logical window size. Invert that scale for odd extents.
        if (Client.Scale > 0 && Client.Width > 0 && Client.Height > 0 &&
            std::round(Size.Width / Client.Scale) == Client.Width &&
            std::round(Size.Height / Client.Scale) == Client.Height)
            PixelsPerX = PixelsPerY = static_cast<float>(Client.Scale);
    }

    std::pair<float, float> Map(float X, float Y) const noexcept
    {
        return {(X * PixelsPerX - Left) / Scale, (Y * PixelsPerY - Top) / Scale};
    }

    struct FTexture
    {
        unsigned Id{}, Width{FDisplay::AtlasSide}, Height{FDisplay::AtlasSide};
    };
    void Append(std::vector<Sprite::FProgramSprite>& List, FMaterialInstanceHandle Material, const FQuad& Q,
                const FTexture& Texture) const
    {
        const float Width = float(Texture.Width), Height = float(Texture.Height);
        if (!std::isfinite(Q.X) || !std::isfinite(Q.Y) || !std::isfinite(Q.W) || !std::isfinite(Q.H) || Q.W < 0 ||
            Q.H < 0 || !(Q.U >= 0 && Q.U <= Width && Q.V >= 0 && Q.V <= Height) ||
            !(Q.U + Q.SW >= 0 && Q.U + Q.SW <= Width && Q.V + Q.SH >= 0 && Q.V + Q.SH <= Height))
            throw std::invalid_argument("Invalid sprite rectangle or atlas coordinates");
        const float X0 = std::max(Q.X, 0.f), Y0 = std::max(Q.Y, 0.f);
        const float X1 = std::min(Q.X + Q.W, float(FDisplay::CanvasWidth));
        const float Y1 = std::min(Q.Y + Q.H, float(FDisplay::CanvasHeight));
        if (X1 <= X0 || Y1 <= Y0) return;

        // Trim the UVs along with the destination so partially visible sprites
        // never spill into a black bar. Negative source sizes mirror the tile.
        const auto U = [&](float X) { return (Q.U + Q.SW * ((X - Q.X) / Q.W)) / Width; };
        const auto V = [&](float Y) { return (Q.V + Q.SH * ((Y - Q.Y) / Q.H)) / Height; };
        List.push_back({Sprite::FSprite{Material,
                        {Left + Scale * X0, Top + Scale * Y0, Scale * (X1 - X0), Scale * (Y1 - Y0)},
                        {U(X0), V(Y0), U(X1), V(Y1)}, 0.f, Texture.Id}, 1});
    }
};

unsigned UploadAtlas(FAtlasTraits::Backend& Batch, std::span<const std::uint8_t> Source, FRHIExtent2D Size)
{
    if (!Size.Width || !Size.Height || Size.Width > 16384 || Size.Height > 16384 ||
        Source.size() != std::size_t(Size.Width) * Size.Height * 4)
        throw std::invalid_argument("Unexpected texture size");
    // The authored sprite material reads the original byte values. Alpha
    // stays linear. Maho blends in floating point and encodes the output once.
    const auto Index = Batch.AddAtlas(Size, std::as_bytes(Source));
    if (!Index) throw std::runtime_error("Maho Sprite.Batch failed to upload the atlas");
    return *Index;
}

struct FDesktop
{
    TServiceLease<IWindow> Window;
    TServiceLease<IInputFrames> Frames;
    HAL::FWindowId Id{};
    std::uint64_t Cursor = 0;
    FInputFrame Frame;
    std::vector<HAL::FWindowEvent> Events;
    std::vector<FInputFrame> Batch;
    bool Closed = false;

    // The renderer must return its surface lease before destruction.
    ~FDesktop()
    {
        if (!Id) return;
        try
        {
            std::error_code Error;
            if (Window->DestroyWindow(Id, Error)) return;
            std::fprintf(stderr, "Maho window close failed (%d)\n", Error.value());
        }
        catch (...)
        {
            std::fputs("Maho window close threw an exception\n", stderr);
        }
    }

    void Open(std::string_view Title, FRenderFrameworkDesc& Desc, bool bResizeTest)
    {
        Window = GetWindow();
        Frames = GetInputFrames();
        if (!Window || !Frames) throw std::runtime_error("Maho Window or Input service unavailable");
        // A second display in this process must continue the service sequence.
        (void)Frames->ReadInputFrames(Cursor, Batch);
        std::error_code Error;
        const auto Size = Desc.InitialExtent;
        Id = Window->CreateWindow(
            {.Title = std::string(Title), .Width = Size.Width, .Height = Size.Height, .bVisible = !bResizeTest},
            Error);
        if (!Id) throw std::system_error(Error, "Creating the game window");
        // Use a real, non-activating swapchain outside the desktop for native resize regression.
        if (bResizeTest &&
            (!Window->SetPosition(Id, -23000, -23000, Error) || !Window->SetVisible(Id, true, Error)))
            throw std::system_error(Error, "Preparing resize test");
        if (!Window->SetMainWindow(Id, Error)) throw std::system_error(Error, "Selecting the game window");
        if (!Window->AcquireSurface(Id, Desc.Surface, Error))
            throw std::system_error(Error, "Acquiring game surface");
        const auto Deadline = FClock::now() + 30s;
        while (!Desc.Surface.GetState().CanPresent())
        {
            if (!Pump()) return;
            if (FClock::now() >= Deadline) throw std::runtime_error("Game surface did not become available");
            std::this_thread::sleep_for(2ms);
        }
    }

    bool Pump()
    {
        if (Closed) return false;
        std::error_code Error;
        if (!Window->PollEvents(Events, Error)) throw std::system_error(Error, "Polling game window");
        for (const auto& Event : Events)
        {
            if (Event.Window == Id && Event.Type == HAL::EWindowEvent::Destroyed) Id = 0;
            if (Event.Type == HAL::EWindowEvent::FilesDropped)
            {
                std::vector<std::filesystem::path> Dropped;
                if (!Window->DrainDroppedFiles(Dropped, Error))
                    throw std::system_error(Error, "Draining file drop");
            }
        }
        const auto State = Window->GetMainWindow();
        Closed = !Id || State.Id != Id || State.bShouldClose;
        if (Closed) return false;
        if (!Frames->PollEvents(Cursor + 1, Events, Id, State.Metrics, State.bCaptured) ||
            Frames->ReadInputFrames(Cursor, Batch) != EInputFrameRead::Complete || Batch.size() != 1)
            throw std::runtime_error("Maho input frame discontinuity");
        Frame = std::move(Batch.front());
        return true;
    }
};
} // namespace

struct FDisplay::FImpl
{
    // Reverse destruction releases the renderer and borrowed features before
    // the window, including a partial startup or a failed shader compilation.
    FDesktop Desktop;
    bool Fullscreen{};
    FViewport View;
    FCanvas Canvas;
    TOutputRenderFeature<FOutputTraits> Image{FOutputConfig{.Encoding = EOutputEncoding::SRGB}};
    TOutputRenderFeature<FPresentOutputTraits> Screen;
    std::variant<FOffscreen, FWindowed> Renderer;
    FMaterialInstanceHandle Material{};
    std::vector<Sprite::FProgramSprite> Sprites;
    FViewport::FTexture Terrain;
    std::map<int, FViewport::FTexture> Maps;
    std::optional<std::size_t> LastSlot;
    FRHIExtent2D Requested{};
    FClock::time_point ResizeAfter{};
    bool Refresh = false, ResizePending = false, Drawable = true;
    unsigned ResizeMisses = 0, AcquireMisses = 0, PresentMisses = 0;

    FImpl(const FWorkerPool& Pool, FRHIExtent2D Size, std::string_view Title, bool Offscreen,
          std::span<const std::uint8_t> Atlas, bool bResizeTest)
        : View(Size, {})
    {
        if (!Size.Width || !Size.Height) throw std::invalid_argument("Empty display extent");
        if (Atlas.size() != std::size_t(AtlasSide) * AtlasSide * 4)
            throw std::invalid_argument("Unexpected Skirmish RGBA8 atlas size");

        FRenderFrameworkDesc Desc;
        Desc.InitialExtent = Size;
        const auto Start = [&](auto& Framework, auto& Output) {
            if (!Framework.AssemblePipeline(Canvas, Output) || !Framework.Initialize(Pool, std::move(Desc)))
                throw std::runtime_error("Maho renderer initialization failed: " +
                                         std::string(Framework.GetLastError()));
            auto& Batch = Canvas.GetBackend();
            Material = Batch.CreateInstance();
            if (!Material.IsValid()) throw std::runtime_error("Could not create sprite material");
            if (UploadAtlas(Batch, Atlas, {AtlasSide, AtlasSide}) != 0)
                throw std::runtime_error("Unexpected primary atlas index");

            auto& Service = *Framework.GetMaterial();
            const auto Deadline = FClock::now() + 30s;
            while (!Service.IsPermutationReady(Material, Sprite::FactoryName, Sprite::PassName))
            {
                Service.PumpAsyncCompilations();
                FMaterialCompileDiagnostic Why;
                if (Service.GetPermutationState(Material, Sprite::FactoryName, Sprite::PassName, &Why) ==
                    EMaterialPermutationState::Failed)
                    throw std::runtime_error("Sprite shader compilation failed: " + Why.Message);
                if (!Offscreen && !Desktop.Pump()) return;
                if (FClock::now() >= Deadline) throw std::runtime_error("Sprite shader compilation timed out");
                std::this_thread::sleep_for(2ms);
            }
        };
        if (Offscreen)
            Start(std::get<FOffscreen>(Renderer), Image);
        else
        {
            Desktop.Open(Title, Desc, bResizeTest);
            if (Desktop.Closed) return;
            auto& Framework = Renderer.emplace<FWindowed>();
            Start(Framework, Screen);
            Requested = Framework.GetCurrentExtent();
            View = FViewport(Requested, Desktop.Window->GetMainWindow().Metrics);
        }
    }

    // The window thread can resize again after Poll. Coalesce changing extents, but
    // continue delivering every input frame (in particular MouseUp and FocusLost).
    bool PrepareSurface(FWindowed& Framework, FRHIExtent2D Size)
    {
        const auto Now = FClock::now();
        if (Size != Requested)
        {
            Requested = Size;
            ResizePending = true;
            ResizeAfter = Now + 32ms;
            ResizeMisses = AcquireMisses = PresentMisses = 0;
        }
        if (!Size.Width || !Size.Height || Now < ResizeAfter) return false;

        auto* Device = Framework.GetRHI();
        auto Surface = Device->GetSwapchainInfo();
        if (Device->GetDeviceFault() != ERHIDeviceFault::None || Surface.Surface != ERHISurfaceStatus::Attached)
            throw std::runtime_error("Lost graphics device or presentation surface");

        const auto Matches = [&]() {
            return Surface.Format != ERHIFormat::Unknown &&
                   LogicalViewExtent(Surface.Extent, Surface.Transform) == Requested;
        };
        if (!ResizePending && !Refresh && Matches()) return true;

        // A failed framework resize blocks recording until NotifyResize succeeds,
        // even when a drag returns to the original dimensions.
        bool Ready = true;
        if (ResizePending)
        {
            Ready = Framework.NotifyResize(Requested);
            ResizePending = !Ready;
            Surface = Device->GetSwapchainInfo();
        }
        if (Ready && (Refresh || !Matches()))
        {
            // After minimize/restore the framework extent can be unchanged while
            // Vulkan has retired its swapchain. NotifyResize is then a no-op.
            auto Rhi = GetRHI();
            const auto Physical = LogicalViewExtent(Requested, Surface.Transform);
            Ready = Rhi && Rhi->Resize(Physical.Width, Physical.Height);
            Surface = Device->GetSwapchainInfo();
        }
        if (!Ready)
        {
            if (++ResizeMisses > 5 || Device->GetDeviceFault() != ERHIDeviceFault::None)
                throw std::runtime_error("Window resize failed: " + std::string(Framework.GetLastError()));
            ResizeAfter = Now + 32ms;
            return false;
        }
        ResizeMisses = 0;
        Refresh = !Matches();
        if (Refresh) ResizeAfter = Now + 32ms;
        return !Refresh;
    }

    bool Poll()
    {
        if (Desktop.Closed) return false;
        auto* Framework = std::get_if<FWindowed>(&Renderer);
        if (!Framework) return true;
        if (!Desktop.Pump()) return false;
        auto& Input = Desktop.Frame;
        const auto& M = Input.Metrics;
        if (M.Width <= 0 || M.Height <= 0 || M.PixelWidth <= 0 || M.PixelHeight <= 0)
        {
            Drawable = PrepareSurface(*Framework, {});
            Refresh = true;
            return true;
        }
        const FRHIExtent2D Size{static_cast<unsigned>(M.PixelWidth), static_cast<unsigned>(M.PixelHeight)};
        Drawable = PrepareSurface(*Framework, Size);
        View = FViewport(Size, M);
        FDisplay::MapInput(Input, Size.Width, Size.Height);
        return true;
    }

    bool Present(FTaskSystem& Tasks, std::span<const FQuad> Quads)
    {
        LastSlot.reset();
        if (Desktop.Closed || !Drawable) return false;
        Sprites.clear();
        Sprites.reserve(Quads.size());
        for (const auto& Q : Quads)
            View.Append(Sprites, Material, Q, Q.Terrain ? Terrain : FViewport::FTexture{});
        const FCanvas::FInput Packet{Sprites, {0, 0, 0, 1}};
        return std::visit(
            [&](auto& Framework) {
                const auto Work = Framework.RenderFrame(Tasks, {.UserFrameData = &Packet});
                if (!Work)
                {
                    // No submission exists. Retry acquisition on a later input frame.
                    if (Desktop.Id && Framework.GetRHI()->GetDeviceFault() == ERHIDeviceFault::None &&
                        Framework.GetRHI()->HasPresentationSurface() && ++AcquireMisses <= 2)
                    {
                        Refresh = true;
                        ResizeAfter = FClock::now() + 32ms;
                        return false;
                    }
                    throw std::runtime_error("Maho render graph failed: " + std::string(Framework.GetLastError()));
                }
                // Join just this graph's CPU submission, not GPU idle. Only the
                // explicit diagnostic readback below needs the output pixels.
                AcquireMisses = 0;
                Tasks.Wait(Work.Task);
                if (Work.GetStatus() != ERDGSubmitStatus::Accepted)
                    throw std::runtime_error("RDG submission rejected at stage " +
                                             std::to_string(static_cast<unsigned>(Work.GetFailure().Stage)));
                if (Desktop.Id)
                {
                    using E = ERHIPresentationResult;
                    const auto Status = Work.GetSubmitResult().Presentation;
                    if (Status != E::Presented)
                    {
                        Refresh = Status == E::ResizeNeeded || Status == E::Suspended;
                        if (!Refresh && (Status != E::TimedOut || ++PresentMisses > 10))
                            throw std::runtime_error("Window presentation failed with result " +
                                                     std::to_string(static_cast<unsigned>(Status)));
                        ResizeAfter = FClock::now() + 32ms;
                        return false;
                    }
                }
                else
                    LastSlot = Work.Slot;
                PresentMisses = 0;
                return true;
            },
            Renderer);
    }
};

FDisplay::FDisplay(const FWorkerPool& Pool, unsigned Width, unsigned Height, std::string_view Title,
                   bool bOffscreen, std::span<const std::uint8_t> AtlasRGBA, bool bResizeTest)
    : Impl(std::make_unique<FImpl>(Pool, FRHIExtent2D{Width, Height}, Title, bOffscreen, AtlasRGBA, bResizeTest))
{
}

FDisplay::~FDisplay() = default;
bool FDisplay::SelectTerrain(int Index)
{
    if (!Index)
        Impl->Terrain = {};
    else
    {
        const auto Found = Impl->Maps.find(Index);
        if (Found == Impl->Maps.end()) return false;
        Impl->Terrain = Found->second;
    }
    return true;
}

void FDisplay::AddTerrain(int Index, unsigned Width, unsigned Height, std::span<const std::uint8_t> Pixels)
{
    if (SelectTerrain(Index)) return;
    if (!std::visit([](auto& Framework) { return Framework.WaitForSubmissions(); }, Impl->Renderer))
        throw std::runtime_error("Cannot prepare new terrain");
    auto Id = UploadAtlas(Impl->Canvas.GetBackend(), Pixels, {Width, Height});
    Impl->Terrain = {Id, Width, Height};
    Impl->Maps.emplace(Index, Impl->Terrain);
}

bool FDisplay::ToggleFullscreen()
{
    auto& Host = Impl->Desktop;
    std::error_code Error;
    if (!Host.Id || !Host.Window || !Host.Window->SetFullscreen(Host.Id, !Impl->Fullscreen, Error)) return false;
    Impl->Fullscreen = !Impl->Fullscreen;
    return true;
}

bool FDisplay::Poll()
{
    return Impl->Poll();
}
const FInputFrame& FDisplay::Input() const noexcept
{
    return Impl->Desktop.Frame;
}

void FDisplay::MapInput(FInputFrame& Frame, unsigned PixelWidth, unsigned PixelHeight)
{
    if (!PixelWidth || !PixelHeight) throw std::invalid_argument("Empty input extent");
    const FViewport View({PixelWidth, PixelHeight}, Frame.Metrics);
    const auto [X, Y] = View.Map(Frame.MouseX, Frame.MouseY);
    Frame.MouseX = X;
    Frame.MouseY = Y;
    Frame.MouseDeltaX *= View.PixelsPerX / View.Scale;
    Frame.MouseDeltaY *= View.PixelsPerY / View.Scale;
    for (auto& E : Frame.Events)
    {
        using T = HAL::EWindowEvent;
        if (E.Type != T::MouseMove && E.Type != T::MouseDown && E.Type != T::MouseUp && E.Type != T::Wheel)
            continue;
        const auto [U, V] = View.Map(float(E.X), float(E.Y));
        E.X = U;
        E.Y = V;
    }
}

bool FDisplay::Present(FTaskSystem& Tasks, std::span<const FQuad> Quads)
{
    return Impl->Present(Tasks, Quads);
}

std::vector<std::uint8_t> FDisplay::Readback()
{
    auto* Framework = std::get_if<FOffscreen>(&Impl->Renderer);
    if (!Framework || !Impl->LastSlot) throw std::logic_error("Readback requires a completed offscreen frame");
    const auto Size = Framework->GetCurrentExtent();
    std::uint32_t W{}, H{};
    std::vector<std::byte> Bytes;
    if (!Framework->WaitForSubmissions() ||
        !Framework->GetRDG()->ReadbackRenderTarget("Output.Color", *Impl->LastSlot, W, H, Bytes) ||
        W != Size.Width || H != Size.Height || Bytes.size() != std::size_t(W) * H * 4)
        throw std::runtime_error("RDG Output.Color readback failed");
    std::vector<std::uint8_t> Result(Bytes.size());
    std::memcpy(Result.data(), Bytes.data(), Bytes.size());
    return Result;
}
} // namespace Maho::Skirmish

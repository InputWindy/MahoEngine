#pragma once
#include "Platform/Display.h"
#include <filesystem>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace Maho::Skirmish
{
class FCatalog;
struct FView;
struct FScreen;
struct FButton;

// Builds one ordered Maho sprite batch. The renderer owns the texture, and
// the interface and controller share the FButton rectangles in FScreen.
class FPainter final
{
  public:
    explicit FPainter(const std::filesystem::path& Content);
    [[nodiscard]] int PickPixel(const FView& View, const FScreen& Screen) const;
    [[nodiscard]] const std::vector<FQuad>& Paint(const FCatalog&, const FView&, const FScreen&);

  private:
    friend void VerifyPicking(FCatalog&, const std::string&, FPainter&);
    struct FRegion
    {
        int X, Y, W, H, Ax, Ay;
    };
    std::map<std::string, FRegion, std::less<>> Atlas;
    // Keep the parts of the last drawn frame in paint order, independent of ECS storage.
    struct FHitPart
    {
        int Serial, X, Y;
        FRegion Sprite;
    };
    std::vector<std::uint8_t> HitMask;
    std::vector<FHitPart> Parts;
    int HitFrame{-1}, HitMap{-1};
    unsigned HitSeed{};
    std::vector<FQuad> Batch;
    int ClipWidth = 800, ClipHeight = 600;
    // Only the suggested centres are cached. Placement itself is checked on release.
    struct FBuildGuide
    {
        int Type{-1}, Map{}, Frame{}, CameraX{}, CameraY{};
        unsigned Seed{};
        std::vector<std::pair<int, int>> Sites;
    } Guide;

    // World-space mask shared by the main camera and radar. Cache only the
    // rasterized exploration, never the actors or their visibility.
    static constexpr int FogStep = 4;
    int FogWidth{}, FogHeight{}, FogFrame{-1};
    const FCatalog* FogMap{};
    std::vector<unsigned char> Fog, PreviousExplored;
    void UpdateFog(const FCatalog&, const FView&);
    void DrawFog(int X, int Y, int W, int H, int SourceX, int SourceY, int SourceW, int SourceH);
    void DrawGaps(const FCatalog&, const FView&, const FScreen&);

    void Quad(int X, int Y, int W, int H, int U, int V, int SW, int SH, bool Terrain = false);
    void Image(std::string_view Id, int X, int Y, int W = 0, int H = 0);
    void Fill(std::string_view Color, int X, int Y, int W, int H);
    void Border(std::string_view Color, int X, int Y, int W, int H);
    void Text(std::string_view Label, int X, int CenterY, bool Center = false, bool White = false);
    void MenuKey(const FButton&, const FScreen&);
    void Menu(const FCatalog&, const FScreen&);
    void World(const FCatalog&, const FView&, const FScreen&);
    void Guides(const FCatalog&, const FView&, const FScreen&);
    void Placement(const FCatalog&, const FView&, const FScreen&);
    void Sidebar(const FCatalog&, const FView&, const FScreen&);
    void Modal(const FView&, const FScreen&);
    void Results(const FView&, const FScreen&);
};
} // namespace Maho::Skirmish

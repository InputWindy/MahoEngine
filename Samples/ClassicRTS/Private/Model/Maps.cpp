#include "Model/Catalog.h"
#include <algorithm>
#include <cmath>
#include <fstream>
#include <stdexcept>
#include <utility>

namespace Maho::Skirmish
{
void FCatalog::LoadMap(int Index)
{
    if (Index == LoadedMapIndex) return;
    const auto& Info = Maps.at(Index);
    // Stage everything first. Failed loads leave the active match and its
    // references intact. The terrain texture is loaded independently.
    FCatalog Next = *this;
    Next.ReadGrid(Index);
    for (const auto& Site : Next.Sites)
        if (!Find(Site.Id)) throw std::runtime_error(Info.Code + ": unknown neutral site " + Site.Id);
    for (const auto& Source : Next.Deposits)
        if (!DepositRules.contains(Source.Id)) throw std::runtime_error(Info.Code + ": unknown mine " + Source.Id);

    // Preserve the site order for the scenario draw and the distance tie break.
    for (auto& R : Next.Rules)
        if (R.Id == "GAYARD" || R.Id == "NAYARD") R.Disabled = Info.DisableYards;
    Next.LoadedMapIndex = Index;
    *this = std::move(Next);
}

namespace
{
using FColor = std::array<std::uint8_t, 4>;
FColor RGB565(unsigned C)
{
    const unsigned R = C >> 11, G = (C >> 5) & 63, B = C & 31;
    return {std::uint8_t((R << 3) | (R >> 2)), std::uint8_t((G << 2) | (G >> 4)),
            std::uint8_t((B << 3) | (B >> 2)), 255};
}
} // namespace

std::vector<std::uint8_t> FCatalog::ReadTerrain(int Index) const
{
    if (Index == 0) return {}; // GOLD_MAP stays in the shared sprite atlas.
    const auto& Info = Maps.at(Index);
    const auto File = ContentRoot / "Maps" / (Info.Code + ".bc1");
    std::ifstream Stream(File, std::ios::binary | std::ios::ate);
    const int W = Info.Width, H = Info.Height, Pitch = ((W + 3) / 4) * 8;
    if (!Stream || Stream.tellg() != Pitch * ((H + 3) / 4))
        throw std::runtime_error("Missing or invalid terrain " + Info.Code);
    Stream.seekg(0);
    // Read four scanlines at a time, cropping the final block to the exact
    // bounds. This avoids keeping the whole compressed map alongside RGBA.
    std::vector<std::uint8_t> Bytes(Pitch), Output(std::size_t(W) * H * 4);
    for (int Y = 0; Y < H; Y += 4)
    {
        if (!Stream.read(reinterpret_cast<char*>(Bytes.data()), Pitch))
            throw std::runtime_error("Cannot read terrain " + Info.Code);
        for (int X = 0; X < W; X += 4)
        {
            const auto* Block = Bytes.data() + X * 2;
            const unsigned Hi = Block[0] + (Block[1] << 8), Lo = Block[2] + (Block[3] << 8);
            if (Hi <= Lo) throw std::runtime_error("Expected opaque terrain " + Info.Code);
            FColor Palette[4]{RGB565(Hi), RGB565(Lo)};
            for (int Ch = 0; Ch < 4; ++Ch)
            {
                Palette[2][Ch] = std::uint8_t((2 * Palette[0][Ch] + Palette[1][Ch]) / 3);
                Palette[3][Ch] = std::uint8_t((Palette[0][Ch] + 2 * Palette[1][Ch]) / 3);
            }
            for (int J = 0; J < 4 && Y + J < H; ++J)
            {
                auto* Row = Output.data() + ((Y + J) * W + X) * 4;
                for (int I = 0; I < 4 && X + I < W; ++I)
                {
                    const auto& Color = Palette[(Block[4 + J] >> (2 * I)) & 3];
                    std::copy_n(Color.data(), 4, Row + I * 4);
                }
            }
        }
    }
    return Output;
}
} // namespace Maho::Skirmish

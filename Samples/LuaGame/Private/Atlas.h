// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <SpriteRenderFeature/SpriteRenderFeature.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <initializer_list>
#include <map>
#include <stdexcept>

namespace Maho::LuaGame
{
// Original pixel art. Source colors are sRGB. Sprite expects linear RGBA8.
struct FAtlas
{
    struct FTile { FVec4 UV; };
    static constexpr unsigned Side = 256;
    std::map<std::string_view, FTile> Tiles;
    std::map<std::string_view, FMaterialInstanceHandle> Ink;
    FMaterialInstanceHandle Plain;
    static constexpr std::string_view Letters = "ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789/";
    std::array<FTile, Letters.size()> Glyphs{};

    static FVec4 Linear(unsigned RGB)
    {
        const auto Channel = [](unsigned Byte)
        {
            const auto C = float(Byte & 255u) / 255.f;
            return C <= .04045f ? C / 12.92f : std::pow((C + .055f) / 1.055f, 2.4f);
        };
        return {Channel(RGB >> 16), Channel(RGB >> 8), Channel(RGB), 1};
    }

    explicit FAtlas(Sprite::FBatchBackend& Batch)
    {
        const auto Instance = [&](unsigned RGB)
        {
            auto Handle = Batch.CreateInstance(Linear(RGB));
            if (!Handle.IsValid()) throw std::runtime_error("sprite tint creation failed");
            return Handle;
        };
        Plain = Instance(0xffffff);
        Ink = {{"white", Instance(0xfff8d6)}, {"gold", Instance(0xffcf64)}, {"mint", Instance(0x87e3d9)},
               {"rose", Instance(0xff8292)}, {"shade", Instance(0x15233e)}};

        std::vector<std::uint8_t> Pixels(Side * Side * 4);
        const auto Pixel = [&](unsigned X, unsigned Y, unsigned RGB, std::uint8_t Alpha = 255)
        {
            const auto Color = Linear(RGB);
            const auto P = 4 * (X + Y * Side);
            Pixels[P] = std::uint8_t(Color.X * 255 + .5f);
            Pixels[P + 1] = std::uint8_t(Color.Y * 255 + .5f);
            Pixels[P + 2] = std::uint8_t(Color.Z * 255 + .5f);
            Pixels[P + 3] = Alpha;
        };
        const auto Region = [](unsigned X, unsigned Y, unsigned W, unsigned H)
        {
            return FTile{{float(X)/Side, float(Y)/Side, float(X+W)/Side, float(Y+H)/Side}};
        };
        const std::map<char, unsigned> Palette{
            {'n',0x142240}, {'s',0x262850}, {'v',0x434078}, {'a',0x826497}, {'b',0xe7959c},
            {'w',0xfff8d6}, {'g',0xffd469}, {'o',0xff9351}, {'r',0xf55155}, {'h',0x963969},
            {'p',0x195473}, {'d',0x124363}, {'f',0x316d8c}, {'u',0x4b99a8}, {'c',0x84e1cd},
            {'t',0x16606b}, {'l',0x188273}, {'m',0x44bf86}, {'e',0xb8ec72}, {'y',0xe5ffac},
            {'k',0x0d2037}, {'x',0x154055}, {'q',0xf79661}
        };
        const auto Add = [&](std::string_view Name, std::initializer_list<std::string_view> Rows)
        {
            const auto Index = static_cast<unsigned>(Tiles.size());
            const unsigned X = Index % 8 * 32, Y = Index / 8 * 32;
            unsigned W = 0, H = 0;
            for (auto Row : Rows)
            {
                if (Index >= 56 || Row.size() > 32 || H >= 32) throw std::runtime_error("atlas full");
                W = std::max(W, static_cast<unsigned>(Row.size()));
                for (unsigned I = 0; I < Row.size(); ++I)
                    if (Row[I] != '.') Pixel(X + I, Y + H, Palette.at(Row[I]), Row[I] == 'q' ? 60 : 255);
                ++H;
            }
            Tiles.emplace(Name, Region(X, Y, W, H));
        };
        Add("sky", {"s"});
        Add("mist", {"v"});
        Add("haze", {"a"});
        Add("pond", {"p"});
        Add("deep", {"d"});
        Add("rim", {"u"});
        Add("button", {".gggggggggggggggggggggg.", "gggggggggggggggggggggggg",
                       "gggggggggggggggggggggggg", ".oooooooooooooooooooooo."});
        Add("moon", {
            "....gggg....", "..ggwwwwgg..", ".gwwwwwwwwg.", ".gwwwwwwwwg.",
            "gwwwwwwwwwwg", "gwwwwwwwwwwg", "gwwwwwwwwwwg", "gwwwwwwwwwgg",
            ".gwwwwwwggg.", ".gggwwggggg.", "..gggggggg..", "....gggg...."});
        Add("ridge", {".....x..........", "....xxx.....x...", "....xxx....xxx..",
                      "...xxxxx...xxx..", "..xxxxxxxxxxxxx.", "xxxxxxxxxxxxxxxx"});
        Add("wave", {"...fff...ff", "fff...fff.."});
        Add("ripple", {"....uuuuuuuu....", ".fff........fff.", "u..............u",
                       ".ccu........ucc.", "....uuuuuuuu...."});
        Add("reed", {
            "......o.....", ".....ooo....", ".....ooo....", ".....hhh....",
            "......t.....", ".m....t.....", ".lm...t...m.", "..lm..t..lm.",
            "..xlm.t.lm..", "...xlmtlm...", "..ttxlmxxt..", ".xxxxxxxxxx.",
            "....uuuuu..."});
        Add("pad", {
            ".......cccccccc.......", "....cceeeeeeeeeec.....", "...ceemmmmmmmmmeee....",
            "..cemmmmmmmmmmmmmeec..", ".cemmmmmmmmmmmmmmmee..", ".emmmmllmmmmmmmlmmme..",
            "cemmmmmmmllmmllmmmmme.", "cemmmmmmmmmttmmmmmmme.", ".lmmmmmmmmlttllmmmmm..",
            ".tlmmmmmmmlt..tllllt..", "..ttllllllt....tttt...", "....tttttt.....xxx....",
            ".....xxxxxxxxxxxx.....", "........fffffff......."});
        Add("glow", {"..qqq..", ".qqqqq.", "qqqqqqq", "qqqqqqq", "qqqqqqq", ".qqqqq.", "..qqq.."});
        Add("star", {"...g...", "..gwg..", "..gwg..", ".gwwwg.", "gwwwwwg", ".gwwwg.", "..gwg..", "...o..."});
        Add("locked", {
            ".nn.......", ".nvvvvvv..", ".naaaaavv.", ".nawwwaavv", ".naaaaavv.",
            ".nvvvvvv..", ".n........", ".n........", ".n........", ".n........", "nnn......."});
        Add("flag", {
            ".gg.......", ".wrrrrrr..", ".wroooorr.", ".wrgwggoor", ".wroooorr.",
            ".wrrrrrr..", ".w........", ".w........", ".w........", ".w........", "ggg......."});
        Add("frog", {
            "...kkkk....kkkk...", "..kyyyyk..kyyyyk..", ".kywwwwykkwwwwyyk.", ".kywwkkyeewwkkyyk.",
            ".kywwkkyeewwkkyyk.", ".keeyyeeeeeeyyeek.", ".keoeeeeeeeeeoeek.", "..kyeekkkkkeeeek..",
            "...kyeeeeeeeeek...", ".rrrkrroooorrk....", "rr..keewwwwyeek...", "...klewwwwwwyelk..",
            "..kmmewwwwwwwemmk.", ".kmmelewwwwwelmmlk", ".kkkkkkkkkkkkkkkk."});

        // Six rows per glyph, most significant nibble first.
        constexpr unsigned Font[]{
            0x699f99,0xe9e99e,0x788887,0xe9999e,0xf8e88f,0xf8e888,0x789997,0x99f999,0xe4444e,
            0x111196,0x9acaa9,0x88888f,0x9ff999,0x9ddbb9,0x699996,0xe99e88,0x6999b7,0xe99ea9,
            0x78611e,0xf44444,0x999996,0x999966,0x999ff9,0x996699,0x996444,0xf1248f,
            0x699996,0x4c444e,0xe1124f,0xe1611e,0x99f111,0xf8e11e,0x68e996,0xf12244,
            0x696996,0x699716,0x112488
        };
        static_assert(std::size(Font) == Letters.size());
        for (unsigned I = 0; I < Letters.size(); ++I)
        {
            const unsigned X = I * 6, Y = Side - 8;
            for (unsigned Bit = 0; Bit < 24; ++Bit)
                if ((Font[I] >> (23 - Bit)) & 1u) Pixel(X + Bit % 4, Y + Bit / 4, 0xffffff);
            Glyphs[I] = Region(X, Y, 4, 6);
        }
        if (Batch.AddAtlas({Side, Side}, std::as_bytes(std::span(Pixels))) != 0u)
            throw std::runtime_error("sprite upload failed");
    }
};
} // namespace Maho::LuaGame

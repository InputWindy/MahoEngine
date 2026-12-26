// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <UI/UI.h>

#include <algorithm>
#include <array>
#include <limits>

inline bool CheckUIBindingAfterInteraction()
{
    using namespace Maho;
    // A synchronous edit performed without a view replacement or input device.
    struct FToggle final : IUIBackend, IUIBackendContext
    {
        bool IsStopping() const noexcept override { return false; }
        IUIBackendContext* CreateContext() noexcept override { return this; }
        void DestroyContext(IUIBackendContext*) noexcept override {}
        bool SetFont(std::span<const std::byte>) noexcept override { return false; }
        bool Update(FUIBackendFrame& Frame) noexcept override
        {
            if (Frame.Views.size() != 1 || Frame.Views.front().Nodes.size() != 1) return false;
            Frame.Views.front().Nodes.front().BoolValue = true;
            Frame.Packet.Width = Frame.Options.Width;
            Frame.Packet.Height = Frame.Options.Height;
            return true;
        }
    } Backend;
    FServiceRegistry Services;
    FUIContext UI;
    FUIViewDesc View;
    View.Id = "Toggle";
    std::vector<FUINode> Nodes;
    FUIBuilder(Nodes).Checkbox("Enabled", "Enabled", false);
    const auto Set = [&](bool Value)
    {
        return UI.UpdateBoundValue(View.Id, "Enabled", "BoolValue", FUIPropertyValue::MakeBool(Value));
    };
    if (!Services.Register<IUIBackend>(&Backend) || !UI.Initialize(Services) || !UI.RegisterView(View)
        || !UI.UpdateViewTree(View.Id, std::move(Nodes)) || !UI.BindProperty(View.Id, {"Enabled", "BoolValue"})
        || Set(false) || !UI.Update(.016f) || Set(true) || !Set(false) || Set(false)
        || UI.FlushDirtyBindings(View.Id) != 1 || Set(false)) return false;
    return UI.Shutdown() && Services.Unregister<IUIBackend>(&Backend);
}

inline bool CheckUIValidation(Maho::FUIContext& UI)
{
    using namespace Maho;
    constexpr float Inf = std::numeric_limits<float>::infinity();
    constexpr float NaN = std::numeric_limits<float>::quiet_NaN();
    constexpr float Max = (std::numeric_limits<float>::max)();

    FUIViewDesc View;
    View.Id = "Validation";
    if (!UI.RegisterView(View)) return false;

    std::vector<FUINode> Nodes;
    FUIBuilder Tree(Nodes);
    Tree.SliderFloat("Level", "Level", 0, 1, -1); // reversed
    Tree.DragFloat("Drag", "Drag", 0, 1);        // unbounded
    Tree.DragFloat3("Point", "Point", {}, 1);
    Tree.ColorEdit4("Color", "Color", {0, 0, 1, 1});
    auto& Text = Tree.Text("No numeric input");
    Text.MinValue = NaN;
    Text.Vec4Value.X = Inf; // unused until tint is enabled
    if (!UI.UpdateViewTree(View.Id, Nodes)) return false;

    const auto Accepts = [&](auto Mutate)
    {
        auto Copy = Nodes;
        Mutate(Copy);
        return UI.UpdateViewTree(View.Id, std::move(Copy));
    };
    if (Accepts([&](auto& N) { N[0].MinValue = -Max; })
        || Accepts([&](auto& N) { N[0].MaxValue = Max; })
        || Accepts([&](auto& N) { N[0].MinValue = NaN; })
        || Accepts([&](auto& N) { N[1].MaxValue = Inf; })
        || Accepts([&](auto& N) { N[2].Vec3Value.Z = NaN; })
        || Accepts([&](auto& N) { N[3].Vec4Value.W = Inf; })
        || Accepts([](auto& N) { N[4].bHasColorTint = true; })) return false;

    using V = FUIPropertyValue;
    if (!UI.BindProperty(View.Id, {"Level", "FloatValue"})
        || !UI.BindProperty(View.Id, {"Point", "Vec3Value"})
        || !UI.BindProperty(View.Id, {"Color", "Vec4Value"})
        || !UI.UpdateBoundValue(View.Id, "Level", "FloatValue", V::MakeFloat(.5f))
        || UI.UpdateBoundValue(View.Id, "Level", "FloatValue", V::MakeFloat(Inf))
        || UI.UpdateBoundValue(View.Id, "Point", "Vec3Value", V::MakeVec3({0, NaN, 0}))
        || UI.UpdateBoundValue(View.Id, "Color", "Vec4Value", V::MakeVec4({0, 0, Inf, 1}))
        || UI.FlushDirtyBindings(View.Id) != 1) return false;
    std::vector<FUIViewSnapshot> Snapshot;
    UI.SnapshotViewsForScope("", Snapshot);
    if (Snapshot.size() != 1 || Snapshot[0].Children.size() != Nodes.size()
        || Snapshot[0].Children[0].FloatValue != .5f) return false;

    // Replace the whole tree, move the bound control and restore the last flushed value.
    std::swap(Nodes[0], Nodes[1]);
    if (!UI.UpdateViewTree(View.Id, Nodes)
        || UI.UpdateBoundValue(View.Id, "Level", "FloatValue", V::MakeFloat(0))
        || !UI.UpdateBoundValue(View.Id, "Level", "FloatValue", V::MakeFloat(.5f))
        || UI.UpdateBoundValue(View.Id, "Level", "FloatValue", V::MakeFloat(.5f))
        || UI.FlushDirtyBindings(View.Id) != 1) return false;
    Snapshot.clear();
    UI.SnapshotViewsForScope("", Snapshot);
    if (Snapshot.size() != 1 || Snapshot[0].Children.size() != Nodes.size()
        || Snapshot[0].Children[1].FloatValue != .5f || !UI.UnregisterView(View.Id)
        || !CheckUIBindingAfterInteraction()) return false;

    // Distinct public keys must retain their own window position and tree state,
    // even with a shared suffix or a title containing an embedded null.
    constexpr std::array Keys{"Panel", "Other###Panel", "Left", "Right"};
    View.bOverlay = View.bNoPadding = true;
    View.DefaultWidth = 210;
    bool DrawsImages = false;
    for (std::uint32_t I = 0; I < Keys.size(); ++I)
    {
        View.Id = Keys[I];
        View.Title = I < 2 ? "Display#" : std::string("Title\0tail", 10);
        View.DefaultPosX = 16.f + 240.f * I;
        if (!UI.RegisterView(View)) return false;
        std::vector<FUINode> Items;
        FUIBuilder Builder(Items);
        if (I == 0)
            Builder.Image("direct", {1, 1}, 8, 8);
        else
        {
            Builder.AddTreeNode("Node", "Branch", false);
            auto& Open = Builder.AddTreeNode("Other###Node", "Branch", true);
            FUIBuilder(Open.Children).Image("nested", {I + 1, 1}, 8, 8);
        }
        if (!UI.UpdateViewTree(View.Id, Builder.TakeNodes())) return false;
        if (I == 0)
        {
            if (!UI.Update(.016f)) return false;
            const auto Packet = UI.GetDrawPacket();
            if (!Packet) return false;
            // A headless replacement may emit only its own atlas geometry.
            DrawsImages = std::any_of(Packet->Commands.begin(), Packet->Commands.end(),
                [](const auto& C) { return C.Image.IsValid(); });
        }
    }
    if (!UI.Update(.016f) || UI.GetViewCount() != Keys.size()) return false;
    const auto Packet = UI.GetDrawPacket();
    if (!Packet || Packet->Commands.empty()) return false;
    if (DrawsImages)
    {
        std::array<bool, Keys.size()> Found{};
        for (const auto& C : Packet->Commands)
        {
            if (!C.Image.IsValid()) continue;
            const auto I = C.Image.Index - 1;
            if (I >= Found.size() || C.FirstIndex >= Packet->Indices.size()) return false;
            const auto Vertex = Packet->Indices[C.FirstIndex];
            if (Vertex >= Packet->Vertices.size()) return false;
            const float Offset = Packet->Vertices[Vertex].X - 240.f * I;
            if (!(Offset >= 0 && Offset < 240.f)) return false;
            Found[I] = true;
        }
        if (std::find(Found.begin(), Found.end(), false) != Found.end()) return false;
    }
    for (auto Key : Keys)
        if (!UI.UnregisterView(Key)) return false;
    return true;
}

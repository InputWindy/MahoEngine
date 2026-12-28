// Copyright (c) 2026 Maho Engine contributors.
#include <ScriptFeature/GameplayUI.h>
#include <ScriptFeature/GameplayScripts.h>
#include <UI/UI.h>

#include <algorithm>
#include <charconv>
#include <cmath>
#include <iterator>
#include <limits>
#include <map>
#include <stdexcept>
#include <unordered_set>

namespace Maho
{
namespace
{
using V = FScriptValue;
using FResult = TScriptResult<V>;
using W = EUIWidgetType;
using E = EUIEventType;

void Check(bool Valid, const char* Why)
{
    if (!Valid) throw std::invalid_argument(Why);
}

float Number(const V& Value)
{
    const auto N = Value.AsDouble();
    Check(Value.IsNumber() && std::isfinite(N) && std::abs(N) <= std::numeric_limits<float>::max(),
          "expected a finite UI number");
    return static_cast<float>(N);
}

// Account for every property so a misspelled key or a value on the wrong widget
// fails before the previous view is changed.
struct FProperties
{
    const V& Object;
    std::size_t Used = 0;

    const V* Take(std::string_view Key)
    {
        const auto* Field = Object.FindMapValue(Key);
        if (Field) ++Used;
        return Field;
    }

    std::string Text(std::string_view Key, std::string Default = {})
    {
        const auto* Field = Take(Key);
        if (!Field) return Default;
        Check(Field->IsString() && Field->AsString().find('\0') == std::string_view::npos, "invalid UI text");
        return std::string(Field->AsString());
    }

    bool Flag(std::string_view Key, bool Default = false)
    {
        const auto* Field = Take(Key);
        if (!Field) return Default;
        Check(Field->IsBool(), "expected a UI boolean");
        return Field->AsBool();
    }

    float Float(std::string_view Key, float Default = 0)
    {
        const auto* Field = Take(Key);
        return Field ? Number(*Field) : Default;
    }

    const FScriptArray& Array(std::string_view Key, std::size_t Size)
    {
        const auto* Field = Take(Key);
        const auto* Items = Field ? Field->TryGetArray() : nullptr;
        Check(Items && Items->size() == Size, "incorrect UI vector width");
        return *Items;
    }

    void Finish() const
    {
        Check(Object.TryGetMap() && Object.TryGetMap()->size() == Used, "unexpected UI property");
    }
};

constexpr std::string_view Widgets[]{
    "Text", "Button", "Checkbox", "SliderFloat", "DragFloat", "DragFloat3", "ColorEdit4",
    "Image", "InputText", "Selectable", "Separator", "SameLine", "TreeNode", "CollapsingHeader",
    "ProgressBar", "Spacing", "Canvas", "VerticalBox", "HorizontalBox", "Grid", "Overlay", "ScrollBox"
};
static_assert(std::size(Widgets) == static_cast<std::size_t>(W::ScrollBox) + 1);

std::vector<FUINode> Tree(const V& List, std::unordered_set<std::string>& Ids, unsigned Depth)
{
    Check(Depth <= KUILayoutMaxDepth, "UI tree too deep");
    std::vector<FUINode> Nodes;
    if (List.TryGetMap() && List.TryGetMap()->empty()) return Nodes;
    const auto* Children = List.TryGetArray();
    Check(Children != nullptr, "UI children must be an array");
    Nodes.reserve(Children->size());
    for (const auto& Item : *Children)
    {
        FProperties Fields{Item};
        auto& Node = Nodes.emplace_back();
        const auto Type = Fields.Text("type");
        const auto It = std::find(std::begin(Widgets), std::end(Widgets), Type);
        Check(It != std::end(Widgets) && Type != "Image", "unsupported UI widget");
        Node.Type = static_cast<W>(It - std::begin(Widgets));
        Node.Id = Fields.Text("id");
        Node.Label = Fields.Text("label");
        Node.Width = Fields.Float("width");
        Node.Height = Fields.Float("height");
        Node.LayoutWeight = Fields.Float("weight");
        const bool Interactive = Node.Type == W::Button || Node.Type == W::Checkbox
            || Node.Type == W::SliderFloat || Node.Type == W::DragFloat || Node.Type == W::DragFloat3
            || Node.Type == W::ColorEdit4 || Node.Type == W::InputText || Node.Type == W::Selectable;
        Node.bFocusable = Fields.Flag("focusable", Interactive);
        Check((!Interactive && !Node.bFocusable) || !Node.Id.empty(), "interactive UI node needs an id");
        Check(Node.Id.empty() || Ids.insert(Node.Id).second, "duplicate UI node id");
        if (UIIsLayoutContainer(Node.Type))
        {
            Node.Anchor = FUILayoutAnchor::Stretch();
            Node.LayoutSpacing = Fields.Float("spacing");
            if (Node.Type == W::Grid)
            {
                const auto* Count = Fields.Take("columns");
                Check(Count && Count->IsInt() && Count->AsInt() >= 1 && Count->AsInt() <= 65536,
                      "invalid UI grid columns");
                Node.GridColumnCount = static_cast<std::uint32_t>(Count->AsInt());
            }
        }
        else if (Node.Type == W::TreeNode || Node.Type == W::CollapsingHeader)
            Node.bDefaultOpen = Fields.Flag("open", Node.Type == W::CollapsingHeader);
        else if (Node.Type == W::Checkbox) Node.BoolValue = Fields.Flag("value");
        else if (Node.Type == W::Selectable) Node.bSelected = Fields.Flag("value");
        else if (Node.Type == W::InputText) Node.TextValue = Fields.Text("value");
        else if (Node.Type == W::ProgressBar) Node.FloatValue = Fields.Float("value");
        else if (Node.Type == W::DragFloat || Node.Type == W::SliderFloat)
        {
            Node.FloatValue = Fields.Float("value");
            Node.MinValue = Fields.Float("min");
            Node.MaxValue = Fields.Float("max", Node.Type == W::SliderFloat ? 1.f : 0.f);
            if (Node.Type == W::DragFloat) Node.Speed = Fields.Float("speed", 0.1f);
        }
        else if (Node.Type == W::DragFloat3)
        {
            const auto& Parts = Fields.Array("value", 3);
            Node.Vec3Value = {Number(Parts[0]), Number(Parts[1]), Number(Parts[2])};
            Node.Speed = Fields.Float("speed", 0.1f);
        }
        else if (Node.Type == W::ColorEdit4 || (Node.Type == W::Text && Item.FindMapValue("color")))
        {
            Node.bHasColorTint = Node.Type == W::Text;
            const auto& Parts = Fields.Array(Node.bHasColorTint ? "color" : "value", 4);
            Node.Vec4Value = {Number(Parts[0]), Number(Parts[1]), Number(Parts[2]), Number(Parts[3])};
        }
        if (UIIsLayoutContainer(Node.Type) || Node.Type == W::TreeNode || Node.Type == W::CollapsingHeader)
            if (const auto* Subtree = Fields.Take("children")) Node.Children = Tree(*Subtree, Ids, Depth + 1);
        Fields.Finish();
    }
    return Nodes;
}

FUIViewDesc Registration(const std::string& Id, FProperties& Fields, const FUIViewDesc* Previous)
{
    FUIViewDesc Desc = Previous ? *Previous : FUIViewDesc{};
    Desc.Id = Id;
    Desc.Title = Fields.Text("title", Previous ? Desc.Title : Id);
    Desc.RenderScope = Fields.Text("scope", Desc.RenderScope);
    Desc.DefaultWidth = Fields.Float("width", Desc.DefaultWidth);
    Desc.DefaultHeight = Fields.Float("height", Desc.DefaultHeight);
    Desc.DefaultPosX = Fields.Float("x", Desc.DefaultPosX);
    Desc.DefaultPosY = Fields.Float("y", Desc.DefaultPosY);
    Desc.bOverlay = Fields.Flag("overlay", Desc.bOverlay);
    Desc.bNoPadding = Fields.Flag("noPadding", Desc.bNoPadding);
    Desc.bClosable = Fields.Flag("closable", Desc.bClosable);
    if (const auto* Key = Fields.Take("viewKey"))
    {
        const auto Hex = Key->AsString();
        Check(Hex.size() == 16, "expected 16 hex digits for viewKey");
        const auto* End = Hex.data() + Hex.size();
        const auto Parsed = std::from_chars(Hex.data(), End, Desc.ActivationKey, 16);
        Check(Parsed.ec == std::errc{} && Parsed.ptr == End, "invalid viewKey");
    }
    if (Previous)
    {
        Check(Desc.Title == Previous->Title && Desc.RenderScope == Previous->RenderScope
            && Desc.DefaultWidth == Previous->DefaultWidth && Desc.DefaultHeight == Previous->DefaultHeight
            && Desc.DefaultPosX == Previous->DefaultPosX && Desc.DefaultPosY == Previous->DefaultPosY
            && Desc.bOverlay == Previous->bOverlay && Desc.bNoPadding == Previous->bNoPadding
            && Desc.bClosable == Previous->bClosable && Desc.ActivationKey == Previous->ActivationKey,
            "remove the view before changing registration options");
    }
    return Desc;
}

V Interaction(const FUIEvent& Event)
{
    constexpr std::string_view Names[]{
        "None", "Clicked", "BoolChanged", "FloatChanged", "Vec3Changed", "ColorChanged",
        "TextChanged", "TextSubmitted", "Selected", "ViewportResized", "WindowClosed"
    };
    static_assert(std::size(Names) == static_cast<std::size_t>(E::WindowClosed) + 1);
    FScriptMap Values{
        {"type", V::MakeString(Names[static_cast<std::size_t>(Event.Type)])},
        {"id", V::MakeString(Event.NodeId)}, {"hovered", V::MakeBool(Event.bHovered)},
        {"x", V::MakeDouble(Event.PosX)}, {"y", V::MakeDouble(Event.PosY)}
    };
    const auto& XYZ = Event.Vec3Value;
    const auto& Color = Event.Vec4Value;
    switch (Event.Type)
    {
    case E::BoolChanged: Values.push_back({"value", V::MakeBool(Event.BoolValue)}); break;
    case E::FloatChanged: Values.push_back({"value", V::MakeDouble(Event.FloatValue)}); break;
    case E::TextChanged:
    case E::TextSubmitted: Values.push_back({"value", V::MakeString(Event.StringValue)}); break;
    case E::Vec3Changed:
        Values.push_back({"value", V::MakeArray({
            V::MakeDouble(XYZ.X), V::MakeDouble(XYZ.Y), V::MakeDouble(XYZ.Z)})});
        break;
    case E::ColorChanged:
        Values.push_back({"value", V::MakeArray({V::MakeDouble(Color.X), V::MakeDouble(Color.Y),
            V::MakeDouble(Color.Z), V::MakeDouble(Color.W)})});
        break;
    case E::ViewportResized:
        Values.push_back({"width", V::MakeDouble(Event.Width)});
        Values.push_back({"height", V::MakeDouble(Event.Height)});
        break;
    default: break;
    }
    return V::MakeMap(std::move(Values));
}

struct FScriptView
{
    FUIViewDesc Registration;
    std::int64_t Sequence = 0;
    FUIEventLoss Loss;
    FScriptArray Items;

    V Read() const
    {
        return V::MakeMap({
            {"sequence", V::MakeInt(Sequence)}, {"items", V::MakeArray(Items)},
            {"droppedSamples", V::MakeInt(static_cast<std::int64_t>(Loss.DroppedSamples))},
            {"rejectedActions", V::MakeInt(static_cast<std::int64_t>(Loss.RejectedActions))}
        });
    }
};

struct FBinding
{
    explicit FBinding(FUIViews& InViews) : Views(InViews) {}
    FUIViews& Views;
    std::map<std::string, FScriptView> Owned;

    void Show(const std::string& Id, FProperties& Fields)
    {
        const auto* Children = Fields.Take("children");
        const auto Found = Owned.find(Id);
        const bool New = Found == Owned.end();
        Check(!New || Children, "UI.Show needs initial children");
        auto Desc = Registration(Id, Fields, New ? nullptr : &Found->second.Registration);
        Fields.Finish();
        std::vector<FUINode> Nodes;
        if (Children)
        {
            std::unordered_set<std::string> Ids;
            Nodes = Tree(*Children, Ids, 0);
        }
        if (!New)
        {
            Check(!Children || Views.UpdateViewTree(Id, std::move(Nodes)), "UI tree update rejected");
            Check(Views.SetViewVisible(Id, true), "UI view unavailable");
            return;
        }
        const auto Entry = Owned.try_emplace(Id).first;
        bool Registered = false;
        try
        {
            Entry->second.Registration = std::move(Desc);
            Registered = Views.RegisterView(Entry->second.Registration);
            Check(Registered, "UI view registration rejected");
            Check(Views.UpdateViewTree(Id, std::move(Nodes)), "UI tree rejected");
        }
        catch (...)
        {
            Owned.erase(Entry);
            if (Registered) (void)Views.UnregisterView(Id);
            throw;
        }
    }

    V Invoke(std::string_view Operation, FEntity Entity, const V& Args)
    {
        Check(!Entity.IsValid(), "UI operations require a world target");
        FProperties Fields{Args};
        const auto Id = Fields.Text("id");
        Check(!Id.empty(), "UI operation requires a view id");
        if (Operation == "UI.Show")
        {
            Show(Id, Fields);
            return {};
        }
        Fields.Finish();
        const auto It = Owned.find(Id);
        Check(It != Owned.end(), "unknown script UI view");
        auto& Cache = It->second;
        if (Operation == "UI.Events") return Cache.Read();
        if (Operation == "UI.Hide") Check(Views.SetViewVisible(Id, false), "UI hide rejected");
        else if (Operation == "UI.Remove")
        {
            Check(Views.UnregisterView(Id), "UI removal rejected");
            Owned.erase(It);
        }
        else if (Operation == "UI.Drain")
        {
            Check(Cache.Sequence < INT64_MAX, "UI event sequence exhausted");
            std::vector<FUIEvent> Events;
            Cache.Loss = Views.DrainEvents(Id, Events);
            Cache.Items.clear();
            Cache.Items.reserve(Events.size());
            for (const auto& Event : Events) Cache.Items.push_back(Interaction(Event));
            ++Cache.Sequence;
        }
        return {};
    }
};
} // namespace

bool BindGameplayUI(FGameplayScripts& Scripts, FUIViews& Views)
{
    auto Binding = std::make_shared<FBinding>(Views);
    for (const std::string_view Op : {"UI.Show", "UI.Hide", "UI.Remove", "UI.Drain", "UI.Events"})
    {
        if (!Scripts.Bind({std::string(Op), Op == "UI.Events", false,
            [Binding, Op](const FGameplayContext&, FEntity Entity, const V& Args)
            {
                try { return FResult::Ok(Binding->Invoke(Op, Entity, Args)); }
                catch (const std::invalid_argument& Error)
                {
                    return FResult::Fail(EScriptErrorCode::InvalidArgument, std::string(Op) + ": " + Error.what());
                }
                catch (...) { return FResult::Fail(EScriptErrorCode::InternalError, std::string(Op)); }
            }, {}, std::vector<const void*>{}})) return false;
    }
    return true;
}
} // namespace Maho

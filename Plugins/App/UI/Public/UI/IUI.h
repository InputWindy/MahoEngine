// Adapted from Maho2 (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
/// @file
/// @brief Declarative component-tree UI contract: `FUINode`, `FUIBuilder`, `FUIEvent`,
///        retained two-pass layout, geometric focus routing, dirty-marked property bindings,
///        `IUIService`, and immutable drawing data.
/// @note The public contract has no third-party, device or window dependency.
#pragma once

#include <Core/Module/ServiceRegistry.h>
#include <UI/UIFontAtlas.h>

#include <algorithm>
#include <bitset>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Maho
{

/// @brief Which thread is allowed to mutate a view's tree.
enum class EUIOwnership : std::uint8_t
{
	/// @brief One thread touches the view (default): no cross-thread contract to honour.
	SameThread = 0,

	/// @brief Mutated via exclusive writes while snapshots take a shared read lock;
	///        interaction events are queued and drained by the owner.
	CrossThread = 1,
};

/// @brief The widget case of one tree node.
enum class EUIWidgetType : std::uint8_t
{
	Text = 0,
	Button,
	Checkbox,
	SliderFloat,
	DragFloat,
	DragFloat3,
	ColorEdit4,
	Image,
	InputText,
	Selectable,
	Separator,
	SameLine,
	TreeNode,
	CollapsingHeader,
	ProgressBar,
	Spacing,

	// Retention layout containers (indexes 16..21)
	Canvas,
	VerticalBox,
	HorizontalBox,
	Grid,
	Overlay,
	ScrollBox,
};

/// @brief The layout rule a container node applies to its children (`None` for a leaf widget).
enum class EUILayoutContainerType : std::uint8_t
{
	None = 0,
	Canvas,
	VerticalBox,
	HorizontalBox,
	Grid,
	Overlay,
	ScrollBox,
};

/// @brief `true` = `WidgetType` is one of the six retention layout containers.
[[nodiscard]] constexpr bool UIIsLayoutContainer(EUIWidgetType WidgetType) noexcept
{
	return WidgetType == EUIWidgetType::Canvas || WidgetType == EUIWidgetType::VerticalBox
		|| WidgetType == EUIWidgetType::HorizontalBox || WidgetType == EUIWidgetType::Grid
		|| WidgetType == EUIWidgetType::Overlay || WidgetType == EUIWidgetType::ScrollBox;
}

/// @brief Maps a widget type onto the child-stacking rule it implies (`None` for a leaf widget).
[[nodiscard]] constexpr EUILayoutContainerType UIGetLayoutContainerType(EUIWidgetType WidgetType) noexcept
{
	switch (WidgetType)
	{
	case EUIWidgetType::Canvas:        return EUILayoutContainerType::Canvas;
	case EUIWidgetType::VerticalBox:   return EUILayoutContainerType::VerticalBox;
	case EUIWidgetType::HorizontalBox: return EUILayoutContainerType::HorizontalBox;
	case EUIWidgetType::Grid:          return EUILayoutContainerType::Grid;
	case EUIWidgetType::Overlay:       return EUILayoutContainerType::Overlay;
	case EUIWidgetType::ScrollBox:     return EUILayoutContainerType::ScrollBox;
	default:                           return EUILayoutContainerType::None;
	}
}

/// @brief Which direction a focus request travels (`Confirm` / `Back` are verbs, not geometry).
enum class EUINavDirectionType : std::uint8_t
{
	Up = 0,
	Down,
	Left,
	Right,
	/// @brief Activates the focused node (emits the same `FUIEvent` as a pointer click).
	Confirm,
	/// @brief Unwinds one activatable layer, restoring the previous focus.
	Back,
};

/// @brief Sentinel for "no node" in a layout document's parent / child / sibling links.
inline constexpr std::uint32_t KUILayoutNoNode = 0xFFFFFFFFu;

/// @brief A resolved pixel-space rectangle in the view's coordinate space.
struct FUICachedLayoutRect
{
	float X      = 0.0f;
	float Y      = 0.0f;
	float Width  = 0.0f;
	float Height = 0.0f;
	bool  bValid = false;

	[[nodiscard]] constexpr float GetLeft() const noexcept { return X; }
	[[nodiscard]] constexpr float GetTop() const noexcept { return Y; }
	[[nodiscard]] constexpr float GetRight() const noexcept { return X + Width; }
	[[nodiscard]] constexpr float GetBottom() const noexcept { return Y + Height; }
	[[nodiscard]] constexpr float GetCenterX() const noexcept { return X + (Width * 0.5f); }
	[[nodiscard]] constexpr float GetCenterY() const noexcept { return Y + (Height * 0.5f); }

	[[nodiscard]] constexpr bool IsEmpty() const noexcept
	{
		return !(Width > 0.0f) || !(Height > 0.0f);
	}

	[[nodiscard]] constexpr bool Contains(const FUICachedLayoutRect& Other) const noexcept
	{
		return Other.GetLeft() >= GetLeft() && Other.GetTop() >= GetTop()
			&& Other.GetRight() <= GetRight() && Other.GetBottom() <= GetBottom();
	}

	[[nodiscard]] constexpr bool ContainsPoint(float PointX, float PointY) const noexcept
	{
		return PointX >= GetLeft() && PointX <= GetRight() && PointY >= GetTop()
			&& PointY <= GetBottom();
	}

	[[nodiscard]] constexpr bool Intersects(const FUICachedLayoutRect& Other) const noexcept
	{
		return GetLeft() < Other.GetRight() && Other.GetLeft() < GetRight() && GetTop() < Other.GetBottom()
			&& Other.GetTop() < GetBottom();
	}
};

/// @brief Inset applied to a container's content box (and to a leaf's own desired size).
struct FUILayoutPadding
{
	float Left   = 0.0f;
	float Top    = 0.0f;
	float Right  = 0.0f;
	float Bottom = 0.0f;
};

/// @brief Which edge of its allotted span a non-stretched node aligns to.
enum class EUILayoutAlignType : std::uint8_t
{
	Begin = 0,
	Center,
	End,
	Stretch,
};

/// @brief Anchors a node inside its parent's content box.
struct FUILayoutAnchor
{
	float              MinX         = 0.0f;
	float              MinY         = 0.0f;
	float              MaxX         = 0.0f;
	float              MaxY         = 0.0f;
	float              OffsetLeft   = 0.0f;
	float              OffsetTop    = 0.0f;
	float              OffsetRight  = 0.0f;
	float              OffsetBottom = 0.0f;
	EUILayoutAlignType AlignX       = EUILayoutAlignType::Begin;
	EUILayoutAlignType AlignY       = EUILayoutAlignType::Begin;

	[[nodiscard]] constexpr bool IsStretchedX() const noexcept { return MaxX > MinX + 1.0e-6f; }
	[[nodiscard]] constexpr bool IsStretchedY() const noexcept { return MaxY > MinY + 1.0e-6f; }

	[[nodiscard]] static constexpr FUILayoutAnchor Stretch() noexcept
	{
		FUILayoutAnchor Anchor;
		Anchor.MaxX   = 1.0f;
		Anchor.MaxY   = 1.0f;
		Anchor.AlignX = EUILayoutAlignType::Stretch;
		Anchor.AlignY = EUILayoutAlignType::Stretch;
		return Anchor;
	}

	[[nodiscard]] static constexpr FUILayoutAnchor Point(float NormalizedX, float NormalizedY) noexcept
	{
		FUILayoutAnchor Anchor;
		Anchor.MinX = NormalizedX;
		Anchor.MinY = NormalizedY;
		Anchor.MaxX = NormalizedX;
		Anchor.MaxY = NormalizedY;
		return Anchor;
	}
};

/// @brief Resolves an anchor against a parent box, given the node's desired size.
[[nodiscard]] inline FUICachedLayoutRect UIResolveLayoutAnchor(const FUILayoutAnchor& Anchor,
	const FUICachedLayoutRect& Parent, float DesiredWidth, float DesiredHeight) noexcept
{
	FUICachedLayoutRect Rect;
	Rect.bValid = true;

	if (Anchor.IsStretchedX())
	{
		const float Left  = Parent.GetLeft() + (Anchor.MinX * Parent.Width) + Anchor.OffsetLeft;
		const float Right = Parent.GetLeft() + (Anchor.MaxX * Parent.Width) - Anchor.OffsetRight;
		const float Span  = (Right > Left) ? (Right - Left) : 0.0f;
		const float Sized = (std::max)(0.0f, DesiredWidth);
		if (Anchor.AlignX == EUILayoutAlignType::Stretch || Sized >= Span)
		{
			Rect.X     = Left;
			Rect.Width = Span;
		}
		else
		{
			const float Offset = (Anchor.AlignX == EUILayoutAlignType::Center) ? ((Span - Sized) * 0.5f)
				: (Anchor.AlignX == EUILayoutAlignType::End)                   ? (Span - Sized)
																			   : 0.0f;
			Rect.X     = Left + Offset;
			Rect.Width = Sized;
		}
	}
	else
	{
		Rect.X     = Parent.GetLeft() + (Anchor.MinX * Parent.Width) + Anchor.OffsetLeft;
		Rect.Width = (std::max)(0.0f, DesiredWidth);
	}

	if (Anchor.IsStretchedY())
	{
		const float Top    = Parent.GetTop() + (Anchor.MinY * Parent.Height) + Anchor.OffsetTop;
		const float Bottom = Parent.GetTop() + (Anchor.MaxY * Parent.Height) - Anchor.OffsetBottom;
		const float Span   = (Bottom > Top) ? (Bottom - Top) : 0.0f;
		const float Sized  = (std::max)(0.0f, DesiredHeight);
		if (Anchor.AlignY == EUILayoutAlignType::Stretch || Sized >= Span)
		{
			Rect.Y      = Top;
			Rect.Height = Span;
		}
		else
		{
			const float Offset = (Anchor.AlignY == EUILayoutAlignType::Center) ? ((Span - Sized) * 0.5f)
				: (Anchor.AlignY == EUILayoutAlignType::End)                   ? (Span - Sized)
																			   : 0.0f;
			Rect.Y      = Top + Offset;
			Rect.Height = Sized;
		}
	}
	else
	{
		Rect.Y      = Parent.GetTop() + (Anchor.MinY * Parent.Height) + Anchor.OffsetTop;
		Rect.Height = (std::max)(0.0f, DesiredHeight);
	}

	return Rect;
}

/// @brief Which built-in palette a renderer-side translator applies to its style.
enum class EUIThemeType : std::uint8_t
{
	Default        = 0,
	MahoEditorDark = 1,
};

/// @brief The interaction case carried by `FUIEvent`.
enum class EUIEventType : std::uint8_t
{
	None = 0,
	Clicked,
	BoolChanged,
	FloatChanged,
	Vec3Changed,
	ColorChanged,
	TextChanged,
	TextSubmitted,
	Selected,
	ViewportResized,
	WindowClosed,
};

/// @brief One interaction, queued by a translator or focus router and drained on the view owner's thread.
struct FUIEvent
{
	EUIEventType Type       = EUIEventType::None;
	std::string  ViewId;
	std::string  NodeId;
	bool         BoolValue  = false;
	float        FloatValue = 0.0f;
	FUIVal3      Vec3Value{};
	FUIVal4      Vec4Value{};
	std::string  StringValue;
	float        Width      = 0.0f;
	float        Height     = 0.0f;
	float        PosX       = 0.0f;
	float        PosY       = 0.0f;
	bool         bHovered   = false;
};

/// @brief One declared widget. Value type: copying a node copies its whole subtree.
struct FUINode
{
	EUIWidgetType        Type           = EUIWidgetType::Text;
	std::string          Id;
	std::string          Label;
	std::string          TextValue;
	bool                 BoolValue      = false;
	bool                 bSelected      = false;
	bool                 bDefaultOpen   = false;
	bool                 bFillAvailable = false;
	bool                 bHasColorTint  = false;
	float                FloatValue     = 0.0f;
	float                MinValue       = 0.0f;
	float                MaxValue       = 1.0f;
	float                Speed          = 0.1f;
	FUIVal3              Vec3Value{};
	FUIVal4              Vec4Value{ 1.0f, 1.0f, 1.0f, 1.0f };
	FUITextureHandle     Texture{};
	float                Width          = 0.0f;
	float                Height         = 0.0f;
	std::vector<FUINode> Children;

	// Retention layout & focus fields
	FUILayoutAnchor      Anchor{};
	FUILayoutPadding     Padding{};
	float                LayoutSpacing   = 0.0f;
	float                LayoutWeight    = 0.0f;
	std::uint32_t        GridColumnCount = 1u;
	float                ScrollOffsetY   = 0.0f;
	bool                 bRetainToTarget = false;
	bool                 bFocusable      = false;
	std::int32_t         NavOrder        = 0;
};

/// @brief Registration descriptor of one view (its own tree lives in `IUIService`).
struct FUIViewDesc
{
	std::string  Id;
	std::string  Title;
	std::string  RenderScope   = "Default";
	EUIOwnership Ownership     = EUIOwnership::SameThread;
	bool         bVisible      = true;
	bool         bOverlay      = false;
	bool         bNoPadding    = false;
	bool         bClosable     = false;
	float        DefaultPosX   = 16.0f;
	float        DefaultPosY   = 16.0f;
	float        DefaultWidth  = 360.0f;
	float        DefaultHeight = 240.0f;
};

/// @brief Immutable copy of one view, handed to a translator by `SnapshotViewsForScope`.
struct FUIViewSnapshot
{
	FUIViewDesc          Desc;
	std::vector<FUINode> Children;
};

/// @brief Header-only value-tree builder: composes `FUINode`s, owns no state beyond the target vector.
class FUIBuilder
{
public:
	explicit FUIBuilder(std::vector<FUINode>& InNodes) noexcept
		: Nodes(&InNodes)
	{
	}

	FUIBuilder(const FUIBuilder&)            = delete;
	FUIBuilder& operator=(const FUIBuilder&) = delete;

	[[nodiscard]] FUIBuilder Sub(std::vector<FUINode>& InNodes) const noexcept
	{
		return FUIBuilder(InNodes);
	}

	[[nodiscard]] std::vector<FUINode> TakeNodes() noexcept
	{
		return std::move(*Nodes);
	}

	// ── Leaf widgets ───────────────────────────────────────────────────────────────────────

	FUINode& Text(std::string_view Label)
	{
		return Push(EUIWidgetType::Text, std::string_view{}, Label);
	}

	FUINode& ColoredText(std::string_view Label, const FUIVal4& Color)
	{
		FUINode& Node      = Push(EUIWidgetType::Text, std::string_view{}, Label);
		Node.Vec4Value     = Color;
		Node.bHasColorTint = true;
		return Node;
	}

	FUINode& Button(std::string_view Id, std::string_view Label)
	{
		return Push(EUIWidgetType::Button, Id, Label);
	}

	FUINode& Checkbox(std::string_view Id, std::string_view Label, bool bValue)
	{
		FUINode& Node  = Push(EUIWidgetType::Checkbox, Id, Label);
		Node.BoolValue = bValue;
		return Node;
	}

	FUINode& SliderFloat(std::string_view Id, std::string_view Label, float Value, float Min, float Max)
	{
		FUINode& Node   = Push(EUIWidgetType::SliderFloat, Id, Label);
		Node.FloatValue = Value;
		Node.MinValue   = Min;
		Node.MaxValue   = Max;
		return Node;
	}

	FUINode& DragFloat(std::string_view Id, std::string_view Label, float Value, float Speed,
		float Min = 0.0f, float Max = 0.0f)
	{
		FUINode& Node   = Push(EUIWidgetType::DragFloat, Id, Label);
		Node.FloatValue = Value;
		Node.Speed      = Speed;
		Node.MinValue   = Min;
		Node.MaxValue   = Max;
		return Node;
	}

	FUINode& DragFloat3(std::string_view Id, std::string_view Label, const FUIVal3& Value, float Speed)
	{
		FUINode& Node  = Push(EUIWidgetType::DragFloat3, Id, Label);
		Node.Vec3Value = Value;
		Node.Speed     = Speed;
		return Node;
	}

	FUINode& ColorEdit4(std::string_view Id, std::string_view Label, const FUIVal4& Value)
	{
		FUINode& Node  = Push(EUIWidgetType::ColorEdit4, Id, Label);
		Node.Vec4Value = Value;
		return Node;
	}

	FUINode& Image(std::string_view Id, FUITextureHandle Texture, float Width, float Height,
		bool bFillAvailable = false)
	{
		FUINode& Node       = Push(EUIWidgetType::Image, Id, std::string_view{});
		Node.Texture        = Texture;
		Node.Width          = Width;
		Node.Height         = Height;
		Node.bFillAvailable = bFillAvailable;
		return Node;
	}

	FUINode& InputText(std::string_view Id, std::string_view Label, std::string_view InitialText)
	{
		FUINode& Node  = Push(EUIWidgetType::InputText, Id, Label);
		Node.TextValue = std::string(InitialText);
		return Node;
	}

	FUINode& Selectable(std::string_view Id, std::string_view Label, bool bSelected)
	{
		FUINode& Node  = Push(EUIWidgetType::Selectable, Id, Label);
		Node.bSelected = bSelected;
		return Node;
	}

	FUINode& Separator()
	{
		return Push(EUIWidgetType::Separator, std::string_view{}, std::string_view{});
	}

	FUINode& SameLine()
	{
		return Push(EUIWidgetType::SameLine, std::string_view{}, std::string_view{});
	}

	FUINode& Spacing()
	{
		return Push(EUIWidgetType::Spacing, std::string_view{}, std::string_view{});
	}

	FUINode& ProgressBar(float Fraction, std::string_view OverlayText)
	{
		FUINode& Node   = Push(EUIWidgetType::ProgressBar, std::string_view{}, OverlayText);
		Node.FloatValue = Fraction;
		return Node;
	}

	// ── Containers ─────────────────────────────────────────────────────────────────────────

	FUINode& AddCollapsingHeader(std::string_view Id, std::string_view Label, bool bDefaultOpen = true)
	{
		FUINode& Node     = Push(EUIWidgetType::CollapsingHeader, Id, Label);
		Node.bDefaultOpen = bDefaultOpen;
		return Node;
	}

	FUINode& AddTreeNode(std::string_view Id, std::string_view Label, bool bDefaultOpen = false)
	{
		FUINode& Node     = Push(EUIWidgetType::TreeNode, Id, Label);
		Node.bDefaultOpen = bDefaultOpen;
		return Node;
	}

	FUINode& AddCanvas(std::string_view Id, const FUILayoutAnchor& Anchor = FUILayoutAnchor::Stretch())
	{
		FUINode& Node = Push(EUIWidgetType::Canvas, Id, std::string_view{});
		Node.Anchor   = Anchor;
		return Node;
	}

	FUINode& AddVerticalBox(std::string_view Id,
		const FUILayoutAnchor& Anchor = FUILayoutAnchor::Stretch())
	{
		FUINode& Node = Push(EUIWidgetType::VerticalBox, Id, std::string_view{});
		Node.Anchor   = Anchor;
		return Node;
	}

	FUINode& AddHorizontalBox(std::string_view Id,
		const FUILayoutAnchor& Anchor = FUILayoutAnchor::Stretch())
	{
		FUINode& Node = Push(EUIWidgetType::HorizontalBox, Id, std::string_view{});
		Node.Anchor   = Anchor;
		return Node;
	}

	FUINode& AddGrid(std::string_view Id, std::uint32_t Columns,
		const FUILayoutAnchor& Anchor = FUILayoutAnchor::Stretch())
	{
		FUINode& Node        = Push(EUIWidgetType::Grid, Id, std::string_view{});
		Node.Anchor          = Anchor;
		Node.GridColumnCount = (Columns == 0u) ? 1u : Columns;
		return Node;
	}

	FUINode& AddOverlay(std::string_view Id, const FUILayoutAnchor& Anchor = FUILayoutAnchor::Stretch())
	{
		FUINode& Node = Push(EUIWidgetType::Overlay, Id, std::string_view{});
		Node.Anchor   = Anchor;
		return Node;
	}

	FUINode& AddScrollBox(std::string_view Id,
		const FUILayoutAnchor& Anchor = FUILayoutAnchor::Stretch())
	{
		FUINode& Node = Push(EUIWidgetType::ScrollBox, Id, std::string_view{});
		Node.Anchor   = Anchor;
		return Node;
	}

	FUINode& Add(const FUINode& Node)
	{
		Nodes->push_back(Node);
		return Nodes->back();
	}

private:
	FUINode& Push(EUIWidgetType Type, std::string_view Id, std::string_view Label)
	{
		FUINode Node;
		Node.Type  = Type;
		Node.Id    = std::string(Id);
		Node.Label = std::string(Label);
		Nodes->push_back(std::move(Node));
		return Nodes->back();
	}

	std::vector<FUINode>* Nodes = nullptr;
};

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// RETAINED TWO-PASS LAYOUT (DesiredSize -> ArrangeChildren) WITH SUBTREE-HASH INVALIDATION
// ════════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Depth ceiling of the layout walk (a malformed declaration cannot blow the stack).
inline constexpr std::uint32_t KUILayoutMaxDepth = 64u;

/// @brief Everything the two passes need that is NOT part of the node tree.
struct FUILayoutContext
{
	float                               ViewportWidth        = 0.0f;
	float                               ViewportHeight       = 0.0f;
	float                               FontPixelSize        = 14.0f;
	float                               LineHeight           = 0.0f;
	float                               DefaultSpacing       = 4.0f;
	float                               DefaultControlHeight = 22.0f;
	float                               DefaultControlWidth  = 120.0f;
	float                               DefaultPadding       = 6.0f;
	const std::vector<FUIFontFaceDesc>* FontFaces            = nullptr;

	[[nodiscard]] float GetLineHeight() const noexcept
	{
		return (LineHeight > 0.0f) ? LineHeight : UIGetDefaultLineHeight(FontPixelSize);
	}

	[[nodiscard]] float GetSpacing(float NodeSpacing) const noexcept
	{
		return (NodeSpacing > 0.0f) ? NodeSpacing : DefaultSpacing;
	}

	[[nodiscard]] float MeasureLabel(std::string_view Utf8) const noexcept
	{
		if (FontFaces != nullptr)
		{
			return UIMeasureTextWidth(*FontFaces, Utf8, FontPixelSize);
		}
		return static_cast<float>(Utf8.size()) * (FontPixelSize * 0.5f);
	}

	[[nodiscard]] FUICachedLayoutRect GetViewportRect() const noexcept
	{
		FUICachedLayoutRect Rect;
		Rect.bValid = true;
		Rect.Width  = ViewportWidth;
		Rect.Height = ViewportHeight;
		return Rect;
	}
};

/// @brief One arranged node: its final rectangle, its content box and its own invalidation state.
struct FUILayoutRecord
{
	std::string         NodeId;
	EUIWidgetType       Type                = EUIWidgetType::Text;
	FUICachedLayoutRect Rect{};
	FUICachedLayoutRect ContentRect{};
	float               DesiredWidth        = 0.0f;
	float               DesiredHeight       = 0.0f;
	float               ScrollContentHeight = 0.0f;
	std::uint64_t       SubtreeHash         = 0u;
	std::uint32_t       Parent              = KUILayoutNoNode;
	std::uint32_t       FirstChild          = KUILayoutNoNode;
	std::uint32_t       NextSibling         = KUILayoutNoNode;
	std::uint32_t       Depth               = 0u;
	std::int32_t        NavOrder            = 0;
	bool                bRetainToTarget     = false;
	bool                bFocusable          = false;
	bool                bDirty              = false;
};

/// @brief The immutable result of one evaluation: one record per node, in pre-order.
struct FUILayoutDocument
{
	std::vector<FUILayoutRecord> Records;
	FUICachedLayoutRect          ViewportRect{};
	std::uint64_t                TreeHash       = 0u;
	std::uint64_t                ViewportHash   = 0u;
	std::uint32_t                NodeCount      = 0u;
	std::uint32_t                MaxDepth       = 0u;
	std::uint32_t                FocusableCount = 0u;
	std::uint32_t                RetainedCount  = 0u;
	bool                         bEvaluated     = false;

	[[nodiscard]] const FUILayoutRecord* FindRecord(std::string_view InNodeId) const noexcept
	{
		for (const FUILayoutRecord& Record : Records)
		{
			if (Record.NodeId == InNodeId)
			{
				return &Record;
			}
		}
		return nullptr;
	}
};

namespace UILayoutDetail
{

inline constexpr std::uint64_t KUILayoutHashOffset = 0xCBF29CE484222325ull;
inline constexpr std::uint64_t KUILayoutHashPrime  = 0x100000001B3ull;

[[nodiscard]] inline std::uint64_t HashMix(std::uint64_t Hash, std::uint64_t Value) noexcept
{
	Hash ^= Value;
	Hash *= KUILayoutHashPrime;
	return Hash;
}

[[nodiscard]] inline std::uint64_t HashBytes(std::uint64_t Hash, std::string_view Text) noexcept
{
	Hash = HashMix(Hash, static_cast<std::uint64_t>(Text.size()));
	for (const char Character : Text)
	{
		Hash = HashMix(Hash, static_cast<std::uint64_t>(static_cast<std::uint8_t>(Character)));
	}
	return Hash;
}

[[nodiscard]] inline std::uint64_t HashFloat(std::uint64_t Hash, float Value) noexcept
{
	std::uint32_t Bits = 0u;
	std::memcpy(&Bits, &Value, sizeof(Bits));
	return HashMix(Hash, static_cast<std::uint64_t>(Bits));
}

struct FFlatNode
{
	const FUINode* Node        = nullptr;
	std::uint32_t  Parent      = KUILayoutNoNode;
	std::uint32_t  FirstChild  = KUILayoutNoNode;
	std::uint32_t  LastChild   = KUILayoutNoNode;
	std::uint32_t  NextSibling = KUILayoutNoNode;
	std::uint32_t  Depth       = 0u;
	std::uint64_t  SubtreeHash = 0u;
};

[[nodiscard]] inline std::uint64_t HashNodeFields(const FUINode& Node) noexcept
{
	std::uint64_t Hash = KUILayoutHashOffset;
	Hash = HashMix(Hash, static_cast<std::uint64_t>(Node.Type));
	Hash = HashBytes(Hash, Node.Id);
	Hash = HashBytes(Hash, Node.Label);
	Hash = HashBytes(Hash, Node.TextValue);
	Hash = HashMix(Hash, Node.BoolValue ? 1u : 0u);
	Hash = HashMix(Hash, Node.bSelected ? 1u : 0u);
	Hash = HashMix(Hash, Node.bDefaultOpen ? 1u : 0u);
	Hash = HashMix(Hash, Node.bFillAvailable ? 1u : 0u);
	Hash = HashMix(Hash, Node.bHasColorTint ? 1u : 0u);
	Hash = HashFloat(Hash, Node.FloatValue);
	Hash = HashFloat(Hash, Node.MinValue);
	Hash = HashFloat(Hash, Node.MaxValue);
	Hash = HashFloat(Hash, Node.Speed);
	Hash = HashFloat(Hash, Node.Vec3Value.X);
	Hash = HashFloat(Hash, Node.Vec3Value.Y);
	Hash = HashFloat(Hash, Node.Vec3Value.Z);
	Hash = HashFloat(Hash, Node.Vec4Value.X);
	Hash = HashFloat(Hash, Node.Vec4Value.Y);
	Hash = HashFloat(Hash, Node.Vec4Value.Z);
	Hash = HashFloat(Hash, Node.Vec4Value.W);
	Hash = HashMix(Hash, Node.Texture.Index);
	Hash = HashMix(Hash, Node.Texture.Generation);
	Hash = HashFloat(Hash, Node.Width);
	Hash = HashFloat(Hash, Node.Height);
	Hash = HashFloat(Hash, Node.Anchor.MinX);
	Hash = HashFloat(Hash, Node.Anchor.MinY);
	Hash = HashFloat(Hash, Node.Anchor.MaxX);
	Hash = HashFloat(Hash, Node.Anchor.MaxY);
	Hash = HashFloat(Hash, Node.Anchor.OffsetLeft);
	Hash = HashFloat(Hash, Node.Anchor.OffsetTop);
	Hash = HashFloat(Hash, Node.Anchor.OffsetRight);
	Hash = HashFloat(Hash, Node.Anchor.OffsetBottom);
	Hash = HashMix(Hash, static_cast<std::uint64_t>(Node.Anchor.AlignX));
	Hash = HashMix(Hash, static_cast<std::uint64_t>(Node.Anchor.AlignY));
	Hash = HashFloat(Hash, Node.Padding.Left);
	Hash = HashFloat(Hash, Node.Padding.Top);
	Hash = HashFloat(Hash, Node.Padding.Right);
	Hash = HashFloat(Hash, Node.Padding.Bottom);
	Hash = HashFloat(Hash, Node.LayoutSpacing);
	Hash = HashFloat(Hash, Node.LayoutWeight);
	Hash = HashMix(Hash, Node.GridColumnCount);
	Hash = HashFloat(Hash, Node.ScrollOffsetY);
	Hash = HashMix(Hash, Node.bRetainToTarget ? 1u : 0u);
	Hash = HashMix(Hash, Node.bFocusable ? 1u : 0u);
	Hash = HashMix(Hash, static_cast<std::uint64_t>(static_cast<std::uint32_t>(Node.NavOrder)));
	return Hash;
}

/// @brief Flattens the tree in PRE-ORDER and computes every node's subtree hash.
[[nodiscard]] inline bool BuildFlatTree(const std::vector<FUINode>& Root, std::vector<FFlatNode>& OutFlat)
{
	OutFlat.clear();
	if (Root.empty())
	{
		return true;
	}

	struct FPending
	{
		const std::vector<FUINode>* List   = nullptr;
		std::size_t                 Index  = 0u;
		std::uint32_t               Parent = KUILayoutNoNode;
		std::uint32_t               Depth  = 0u;
	};

	std::vector<FPending> Stack;
	// Push top-level roots in reverse order so they pop in declaration order.
	for (std::size_t RootIndex = Root.size(); RootIndex-- > 0;)
	{
		Stack.push_back(FPending{ &Root, RootIndex, KUILayoutNoNode, 0u });
	}

	while (!Stack.empty())
	{
		const FPending Current = Stack.back();
		Stack.pop_back();

		if (Current.List == nullptr || Current.Index >= Current.List->size())
		{
			continue;
		}

		const FUINode& Node = (*Current.List)[Current.Index];
		if (Current.Depth > KUILayoutMaxDepth)
		{
			continue;
		}

		const auto Index = static_cast<std::uint32_t>(OutFlat.size());
		FFlatNode  Flat;
		Flat.Node   = &Node;
		Flat.Parent = Current.Parent;
		Flat.Depth  = Current.Depth;
		OutFlat.push_back(Flat);

		if (Current.Parent != KUILayoutNoNode)
		{
			FFlatNode& Parent = OutFlat[Current.Parent];
			if (Parent.FirstChild == KUILayoutNoNode)
			{
				Parent.FirstChild = Index;
			}
			else
			{
				OutFlat[Parent.LastChild].NextSibling = Index;
			}
			Parent.LastChild = Index;
		}

		for (std::size_t Child = Node.Children.size(); Child-- > 0;)
		{
			Stack.push_back(FPending{ &Node.Children, Child, Index, Current.Depth + 1u });
		}
	}

	for (std::size_t Reverse = OutFlat.size(); Reverse-- > 0;)
	{
		std::uint64_t Hash = HashNodeFields(*OutFlat[Reverse].Node);
		for (std::uint32_t Child = OutFlat[Reverse].FirstChild; Child != KUILayoutNoNode;
			 Child = OutFlat[Child].NextSibling)
		{
			Hash = HashMix(Hash, OutFlat[Child].SubtreeHash);
		}
		OutFlat[Reverse].SubtreeHash = Hash;
	}

	return true;
}

} // namespace UILayoutDetail

/// @brief Rollup hash of one declared tree (the layout cache's invalidation key).
[[nodiscard]] inline std::uint64_t UIHashLayoutTree(const std::vector<FUINode>& Root)
{
	std::vector<UILayoutDetail::FFlatNode> Flat;
	const bool bBuilt = UILayoutDetail::BuildFlatTree(Root, Flat);
	(void)bBuilt;

	std::uint64_t Hash = UILayoutDetail::KUILayoutHashOffset;
	for (const UILayoutDetail::FFlatNode& Node : Flat)
	{
		if (Node.Parent == KUILayoutNoNode)
		{
			Hash = UILayoutDetail::HashMix(Hash, Node.SubtreeHash);
		}
	}
	return Hash;
}

/// @brief Hash of every context field that can move a rectangle (the second invalidation key).
[[nodiscard]] inline std::uint64_t UIHashLayoutContext(const FUILayoutContext& Context) noexcept
{
	std::uint64_t Hash = UILayoutDetail::KUILayoutHashOffset;
	Hash = UILayoutDetail::HashFloat(Hash, Context.ViewportWidth);
	Hash = UILayoutDetail::HashFloat(Hash, Context.ViewportHeight);
	Hash = UILayoutDetail::HashFloat(Hash, Context.FontPixelSize);
	Hash = UILayoutDetail::HashFloat(Hash, Context.GetLineHeight());
	Hash = UILayoutDetail::HashFloat(Hash, Context.DefaultSpacing);
	Hash = UILayoutDetail::HashFloat(Hash, Context.DefaultControlHeight);
	Hash = UILayoutDetail::HashFloat(Hash, Context.DefaultControlWidth);
	Hash = UILayoutDetail::HashFloat(Hash, Context.DefaultPadding);
	if (Context.FontFaces != nullptr)
	{
		for (const FUIFontFaceDesc& Face : *Context.FontFaces)
		{
			Hash = UILayoutDetail::HashBytes(Hash, Face.Name);
			Hash = UILayoutDetail::HashMix(Hash, static_cast<std::uint64_t>(Face.FaceType));
			Hash = UILayoutDetail::HashMix(Hash, Face.FullWidthUnits);
			for (const FUIUnicodeRange& Range : Face.Coverage)
			{
				Hash = UILayoutDetail::HashMix(Hash, Range.First);
				Hash = UILayoutDetail::HashMix(Hash, Range.Last);
			}
		}
	}
	return Hash;
}

/// @brief Runs BOTH passes over `Root` and fills `OutDocument`.
[[nodiscard]] inline bool UIEvaluateLayout(const std::vector<FUINode>& Root,
	const FUILayoutContext& Context, FUILayoutDocument& OutDocument)
{
	using namespace UILayoutDetail;

	OutDocument              = FUILayoutDocument{};
	OutDocument.ViewportRect = Context.GetViewportRect();
	OutDocument.TreeHash     = UIHashLayoutTree(Root);
	OutDocument.ViewportHash = UIHashLayoutContext(Context);
	OutDocument.bEvaluated   = true;

	std::vector<FFlatNode> Flat;
	if (!BuildFlatTree(Root, Flat))
	{
		return false;
	}

	OutDocument.NodeCount = static_cast<std::uint32_t>(Flat.size());
	OutDocument.Records.resize(Flat.size());
	for (std::size_t Index = 0; Index < Flat.size(); ++Index)
	{
		FUILayoutRecord& Record = OutDocument.Records[Index];
		const FUINode&   Node   = *Flat[Index].Node;
		Record.NodeId           = Node.Id;
		Record.Type             = Node.Type;
		Record.Parent           = Flat[Index].Parent;
		Record.FirstChild       = Flat[Index].FirstChild;
		Record.NextSibling      = Flat[Index].NextSibling;
		Record.Depth            = Flat[Index].Depth;
		Record.SubtreeHash      = Flat[Index].SubtreeHash;
		Record.NavOrder         = Node.NavOrder;
		Record.bRetainToTarget  = Node.bRetainToTarget;
		Record.bFocusable       = Node.bFocusable;
		OutDocument.MaxDepth    = (std::max)(OutDocument.MaxDepth, Flat[Index].Depth);
		OutDocument.FocusableCount += Node.bFocusable ? 1u : 0u;
		OutDocument.RetainedCount  += Node.bRetainToTarget ? 1u : 0u;
	}

	// Pass 1: ComputeDesiredSizes (bottom-up)
	for (std::size_t Reverse = Flat.size(); Reverse-- > 0;)
	{
		const FUINode&               Node      = *Flat[Reverse].Node;
		FUILayoutRecord&             Record    = OutDocument.Records[Reverse];
		const EUILayoutContainerType Container = UIGetLayoutContainerType(Node.Type);

		const float HPad = Node.Padding.Left + Node.Padding.Right;
		const float VPad = Node.Padding.Top + Node.Padding.Bottom;

		float ContentWidth  = 0.0f;
		float ContentHeight = 0.0f;

		const bool bHasChildren = Flat[Reverse].FirstChild != KUILayoutNoNode;
		if (Container == EUILayoutContainerType::None && !bHasChildren)
		{
			const float LineHeight = Context.GetLineHeight();
			switch (Node.Type)
			{
			case EUIWidgetType::Text:
				ContentWidth  = Context.MeasureLabel(Node.Label);
				ContentHeight = LineHeight;
				break;
			case EUIWidgetType::Button:
				ContentWidth  = Context.MeasureLabel(Node.Label) + (Context.DefaultPadding * 2.0f);
				ContentHeight = Context.DefaultControlHeight;
				break;
			case EUIWidgetType::Checkbox:
			case EUIWidgetType::Selectable:
				ContentWidth  = Context.MeasureLabel(Node.Label) + Context.DefaultControlHeight;
				ContentHeight = Context.DefaultControlHeight;
				break;
			case EUIWidgetType::SliderFloat:
			case EUIWidgetType::DragFloat:
			case EUIWidgetType::DragFloat3:
			case EUIWidgetType::ColorEdit4:
			case EUIWidgetType::InputText:
			case EUIWidgetType::ProgressBar:
				ContentWidth  = Context.DefaultControlWidth;
				ContentHeight = Context.DefaultControlHeight;
				break;
			case EUIWidgetType::Image:
				ContentWidth  = Node.bFillAvailable ? Context.ViewportWidth : Node.Width;
				ContentHeight = Node.bFillAvailable ? Context.ViewportHeight : Node.Height;
				break;
			case EUIWidgetType::Separator:
				ContentWidth  = 0.0f;
				ContentHeight = 1.0f;
				break;
			case EUIWidgetType::Spacing:
				ContentWidth  = 0.0f;
				ContentHeight = Context.DefaultSpacing;
				break;
			case EUIWidgetType::SameLine:
			default:
				ContentWidth  = 0.0f;
				ContentHeight = 0.0f;
				break;
			}
		}
		else
		{
			const float Spacing = Context.GetSpacing(Node.LayoutSpacing);

			switch (Container)
			{
			case EUILayoutContainerType::VerticalBox:
			case EUILayoutContainerType::ScrollBox:
			case EUILayoutContainerType::None:
			{
				std::uint32_t Count = 0u;
				for (std::uint32_t Child = Flat[Reverse].FirstChild; Child != KUILayoutNoNode;
					 Child = Flat[Child].NextSibling)
				{
					ContentWidth = (std::max)(ContentWidth, OutDocument.Records[Child].DesiredWidth);
					ContentHeight += OutDocument.Records[Child].DesiredHeight;
					++Count;
				}
				if (Count > 1u)
				{
					ContentHeight += Spacing * static_cast<float>(Count - 1u);
				}
				break;
			}
			case EUILayoutContainerType::HorizontalBox:
			{
				std::uint32_t Count = 0u;
				for (std::uint32_t Child = Flat[Reverse].FirstChild; Child != KUILayoutNoNode;
					 Child = Flat[Child].NextSibling)
				{
					ContentWidth += OutDocument.Records[Child].DesiredWidth;
					ContentHeight = (std::max)(ContentHeight, OutDocument.Records[Child].DesiredHeight);
					++Count;
				}
				if (Count > 1u)
				{
					ContentWidth += Spacing * static_cast<float>(Count - 1u);
				}
				break;
			}
			case EUILayoutContainerType::Grid:
			{
				const std::uint32_t Columns = (std::max)(1u, Node.GridColumnCount);
				std::vector<float>  ColumnWidths(Columns, 0.0f);
				std::vector<float>  RowHeights;
				std::uint32_t       Slot = 0u;
				for (std::uint32_t Child = Flat[Reverse].FirstChild; Child != KUILayoutNoNode;
					 Child = OutDocument.Records[Child].NextSibling)
				{
					const std::uint32_t Column = Slot % Columns;
					const std::uint32_t Row    = Slot / Columns;
					ColumnWidths[Column]       = (std::max)(ColumnWidths[Column],
						OutDocument.Records[Child].DesiredWidth);
					if (Row >= RowHeights.size())
					{
						RowHeights.push_back(0.0f);
					}
					RowHeights[Row] = (std::max)(RowHeights[Row],
						OutDocument.Records[Child].DesiredHeight);
					++Slot;
				}
				for (const float ColumnWidth : ColumnWidths)
				{
					ContentWidth += ColumnWidth;
				}
				for (const float RowHeight : RowHeights)
				{
					ContentHeight += RowHeight;
				}
				if (ColumnWidths.size() > 1u)
				{
					ContentWidth += Spacing * static_cast<float>(ColumnWidths.size() - 1u);
				}
				if (RowHeights.size() > 1u)
				{
					ContentHeight += Spacing * static_cast<float>(RowHeights.size() - 1u);
				}
				break;
			}
			case EUILayoutContainerType::Overlay:
			case EUILayoutContainerType::Canvas:
			default:
			{
				for (std::uint32_t Child = Flat[Reverse].FirstChild; Child != KUILayoutNoNode;
					 Child = Flat[Child].NextSibling)
				{
					ContentWidth  = (std::max)(ContentWidth,
						OutDocument.Records[Child].DesiredWidth);
					ContentHeight = (std::max)(ContentHeight,
						OutDocument.Records[Child].DesiredHeight);
				}
				break;
			}
			}

			if (Node.Width > 0.0f)
			{
				ContentWidth = Node.Width;
			}
			if (Node.Height > 0.0f)
			{
				ContentHeight = Node.Height;
			}
		}

		if (!bHasChildren)
		{
			if (Node.Width > 0.0f && !Node.bFillAvailable) ContentWidth = Node.Width;
			if (Node.Height > 0.0f && !Node.bFillAvailable) ContentHeight = Node.Height;
		}
		Record.DesiredWidth  = (std::max)(0.0f, ContentWidth + HPad);
		Record.DesiredHeight = (std::max)(0.0f, ContentHeight + VPad);
	}

	// Pass 2: ArrangeChildren (top-down)
	for (std::size_t Index = 0; Index < Flat.size(); ++Index)
	{
		const FUINode&   Node   = *Flat[Index].Node;
		FUILayoutRecord& Record = OutDocument.Records[Index];

		if (Flat[Index].Parent == KUILayoutNoNode)
		{
			Record.Rect = UIResolveLayoutAnchor(Node.Anchor, OutDocument.ViewportRect,
				Record.DesiredWidth, Record.DesiredHeight);
		}

		Record.ContentRect = FUICachedLayoutRect{ Record.Rect.X + Node.Padding.Left,
			Record.Rect.Y + Node.Padding.Top,
			(std::max)(0.0f, Record.Rect.Width - Node.Padding.Left - Node.Padding.Right),
			(std::max)(0.0f, Record.Rect.Height - Node.Padding.Top - Node.Padding.Bottom), true };

		if (Flat[Index].FirstChild == KUILayoutNoNode)
		{
			continue;
		}

		const EUILayoutContainerType Container = UIGetLayoutContainerType(Node.Type);
		const float                  Spacing   = Context.GetSpacing(Node.LayoutSpacing);
		const FUICachedLayoutRect&   Content   = Record.ContentRect;

		switch (Container)
		{
		case EUILayoutContainerType::VerticalBox:
		case EUILayoutContainerType::ScrollBox:
		case EUILayoutContainerType::None:
		{
			float         TotalHeight = 0.0f;
			float         TotalWeight = 0.0f;
			std::uint32_t Count       = 0u;
			for (std::uint32_t Child = Flat[Index].FirstChild; Child != KUILayoutNoNode;
				 Child = Flat[Child].NextSibling)
			{
				TotalHeight += OutDocument.Records[Child].DesiredHeight;
				const float Weight = Flat[Child].Node->LayoutWeight;
				TotalWeight += (Weight > 0.0f) ? Weight : 0.0f;
				++Count;
			}
			if (Count > 1u)
			{
				TotalHeight += Spacing * static_cast<float>(Count - 1u);
			}

			const float Leftover = (std::max)(0.0f, Content.Height - TotalHeight);
			const bool  bScroll  = (Container == EUILayoutContainerType::ScrollBox);
			float       CursorY  = Content.GetTop() - (bScroll ? Node.ScrollOffsetY : 0.0f);
			for (std::uint32_t Child = Flat[Index].FirstChild; Child != KUILayoutNoNode;
				 Child = Flat[Child].NextSibling)
			{
				FUILayoutRecord& ChildRecord = OutDocument.Records[Child];
				const float      Weight      = Flat[Child].Node->LayoutWeight;
				float            Height      = ChildRecord.DesiredHeight;
				if (Weight > 0.0f && TotalWeight > 0.0f && Leftover > 0.0f)
				{
					Height += Leftover * (Weight / TotalWeight);
				}
				ChildRecord.Rect = FUICachedLayoutRect{ Content.GetLeft(), CursorY, Content.Width,
					(std::max)(0.0f, Height), true };
				CursorY += Height + Spacing;
			}
			if (bScroll)
			{
				Record.ScrollContentHeight = (std::max)(0.0f, TotalHeight);
			}
			break;
		}
		case EUILayoutContainerType::HorizontalBox:
		{
			float         TotalWidth  = 0.0f;
			float         TotalWeight = 0.0f;
			std::uint32_t Count       = 0u;
			for (std::uint32_t Child = Flat[Index].FirstChild; Child != KUILayoutNoNode;
				 Child = Flat[Child].NextSibling)
			{
				TotalWidth += OutDocument.Records[Child].DesiredWidth;
				const float Weight = Flat[Child].Node->LayoutWeight;
				TotalWeight += (Weight > 0.0f) ? Weight : 0.0f;
				++Count;
			}
			if (Count > 1u)
			{
				TotalWidth += Spacing * static_cast<float>(Count - 1u);
			}

			const float Leftover = (std::max)(0.0f, Content.Width - TotalWidth);
			float       CursorX  = Content.GetLeft();
			for (std::uint32_t Child = Flat[Index].FirstChild; Child != KUILayoutNoNode;
				 Child = Flat[Child].NextSibling)
			{
				FUILayoutRecord& ChildRecord = OutDocument.Records[Child];
				const float      Weight      = Flat[Child].Node->LayoutWeight;
				float            Width       = ChildRecord.DesiredWidth;
				if (Weight > 0.0f && TotalWeight > 0.0f && Leftover > 0.0f)
				{
					Width += Leftover * (Weight / TotalWeight);
				}
				ChildRecord.Rect = FUICachedLayoutRect{ CursorX, Content.GetTop(), (std::max)(0.0f, Width),
					Content.Height, true };
				CursorX += Width + Spacing;
			}
			break;
		}
		case EUILayoutContainerType::Grid:
		{
			const std::uint32_t Columns = (std::max)(1u, Node.GridColumnCount);
			std::vector<float>  ColumnWidths(Columns, 0.0f);
			std::vector<float>  RowHeights;
			std::uint32_t       Slot = 0u;
			for (std::uint32_t Child = Flat[Index].FirstChild; Child != KUILayoutNoNode;
				 Child = Flat[Child].NextSibling)
			{
				const std::uint32_t Column = Slot % Columns;
				const std::uint32_t Row    = Slot / Columns;
				ColumnWidths[Column]       = (std::max)(ColumnWidths[Column],
					OutDocument.Records[Child].DesiredWidth);
				if (Row >= RowHeights.size())
				{
					RowHeights.push_back(0.0f);
				}
				RowHeights[Row] = (std::max)(RowHeights[Row], OutDocument.Records[Child].DesiredHeight);
				++Slot;
			}

			std::vector<float> ColumnOffsets(Columns, 0.0f);
			float              Running = Content.GetLeft();
			for (std::uint32_t Column = 0u; Column < Columns; ++Column)
			{
				ColumnOffsets[Column] = Running;
				Running += ColumnWidths[Column] + Spacing;
			}
			std::vector<float> RowOffsets(RowHeights.size(), 0.0f);
			Running = Content.GetTop();
			for (std::size_t Row = 0; Row < RowHeights.size(); ++Row)
			{
				RowOffsets[Row] = Running;
				Running += RowHeights[Row] + Spacing;
			}

			Slot = 0u;
			for (std::uint32_t Child = Flat[Index].FirstChild; Child != KUILayoutNoNode;
				 Child = Flat[Child].NextSibling)
			{
				const std::uint32_t Column      = Slot % Columns;
				const std::uint32_t Row         = Slot / Columns;
				FUILayoutRecord&    ChildRecord = OutDocument.Records[Child];
				ChildRecord.Rect                = FUICachedLayoutRect{ ColumnOffsets[Column], RowOffsets[Row],
					ChildRecord.DesiredWidth, ChildRecord.DesiredHeight, true };
				++Slot;
			}
			break;
		}
		case EUILayoutContainerType::Overlay:
		{
			for (std::uint32_t Child = Flat[Index].FirstChild; Child != KUILayoutNoNode;
				 Child = Flat[Child].NextSibling)
			{
				OutDocument.Records[Child].Rect = FUICachedLayoutRect{ Content.GetLeft(),
					Content.GetTop(), Content.Width, Content.Height, true };
			}
			break;
		}
		case EUILayoutContainerType::Canvas:
		default:
		{
			for (std::uint32_t Child = Flat[Index].FirstChild; Child != KUILayoutNoNode;
				 Child = Flat[Child].NextSibling)
			{
				FUILayoutRecord& ChildRecord = OutDocument.Records[Child];
				ChildRecord.Rect             = UIResolveLayoutAnchor(Flat[Child].Node->Anchor, Content,
					ChildRecord.DesiredWidth, ChildRecord.DesiredHeight);
			}
			break;
		}
		}
	}

	return true;
}

/// @brief Cumulative counters of ONE `FUIInvalidationCache`.
struct FUIInvalidationCacheStats
{
	std::uint64_t Evaluations         = 0u;
	std::uint64_t Recomputes          = 0u;
	std::uint64_t Hits                = 0u;
	std::uint64_t ArrangedNodes       = 0u;
	std::uint64_t RetainedPanels      = 0u;
	std::uint64_t DirtyRetainedPanels = 0u;

	[[nodiscard]] double GetHitRate() const noexcept
	{
		return (Evaluations == 0u) ? 0.0 : (static_cast<double>(Hits) / static_cast<double>(Evaluations));
	}
};

/// @brief The retained layout cache of one view: tree hash + viewport hash, else a cached document.
class FUIInvalidationCache
{
public:
	FUIInvalidationCache()  = default;
	~FUIInvalidationCache() = default;

	FUIInvalidationCache(const FUIInvalidationCache&)            = default;
	FUIInvalidationCache& operator=(const FUIInvalidationCache&) = default;

	[[nodiscard]] bool Evaluate(const std::vector<FUINode>& Root, const FUILayoutContext& Context)
	{
		++Stats.Evaluations;

		const std::uint64_t TreeHash     = UIHashLayoutTree(Root);
		const std::uint64_t ViewportHash = UIHashLayoutContext(Context);
		if (bHasDocument && TreeHash == CachedTreeHash && ViewportHash == CachedViewportHash)
		{
			++Stats.Hits;
			return false;
		}

		++Stats.Recomputes;
		FUILayoutDocument Fresh;
		if (!UIEvaluateLayout(Root, Context, Fresh))
		{
			return false;
		}

		std::uint64_t DirtyRetained = 0u;
		for (std::size_t Index = 0; Index < Fresh.Records.size(); ++Index)
		{
			FUILayoutRecord& Record = Fresh.Records[Index];
			if (!bHasDocument || Index >= Document.Records.size())
			{
				Record.bDirty = true;
			}
			else
			{
				const FUILayoutRecord& Previous = Document.Records[Index];
				Record.bDirty                   = Previous.SubtreeHash != Record.SubtreeHash
					|| Previous.Rect.X != Record.Rect.X || Previous.Rect.Y != Record.Rect.Y
					|| Previous.Rect.Width != Record.Rect.Width
					|| Previous.Rect.Height != Record.Rect.Height;
			}
			if (Record.bRetainToTarget && Record.bDirty)
			{
				++DirtyRetained;
			}
		}

		Document                  = std::move(Fresh);
		CachedTreeHash            = TreeHash;
		CachedViewportHash        = ViewportHash;
		bHasDocument              = true;
		Stats.ArrangedNodes       = Document.NodeCount;
		Stats.RetainedPanels      = Document.RetainedCount;
		Stats.DirtyRetainedPanels = DirtyRetained;
		return true;
	}

	void Invalidate() noexcept
	{
		bHasDocument       = false;
		CachedTreeHash     = 0u;
		CachedViewportHash = 0u;
	}

	[[nodiscard]] bool                             HasDocument() const noexcept { return bHasDocument; }
	[[nodiscard]] const FUILayoutDocument&         GetDocument() const noexcept { return Document; }
	[[nodiscard]] const FUIInvalidationCacheStats& GetStats() const noexcept { return Stats; }
	[[nodiscard]] std::uint64_t                    GetCachedTreeHash() const noexcept { return CachedTreeHash; }

private:
	FUILayoutDocument         Document;
	FUIInvalidationCacheStats Stats;
	std::uint64_t             CachedTreeHash     = 0u;
	std::uint64_t             CachedViewportHash = 0u;
	bool                      bHasDocument       = false;
};

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// FOCUS ROUTING (gamepad / keyboard nearest-neighbour navigation + activatable layers)
// ════════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The nearest-neighbour focus router of ONE view, driven by the arranged rectangles.
class FUIFocusRouter
{
public:
	static constexpr std::size_t KNoFocus = static_cast<std::size_t>(-1);

	FUIFocusRouter()  = default;
	~FUIFocusRouter() = default;

	void Reset()
	{
		Entries.clear();
		FocusedIndex = KNoFocus;
	}

	[[nodiscard]] bool Rebuild(const FUILayoutDocument& Layout)
	{
		std::string Previous;
		if (FocusedIndex != KNoFocus && FocusedIndex < Entries.size())
		{
			Previous = Entries[FocusedIndex].NodeId;
		}

		Entries.clear();
		FocusedIndex = KNoFocus;
		for (const FUILayoutRecord& Record : Layout.Records)
		{
			if (!Record.bFocusable || Record.NodeId.empty() || !Record.Rect.bValid)
			{
				continue;
			}
			FEntry Entry;
			Entry.NodeId   = Record.NodeId;
			Entry.Rect     = Record.Rect;
			Entry.NavOrder = Record.NavOrder;
			Entries.push_back(std::move(Entry));
		}

		if (!Previous.empty())
		{
			(void)SetFocusedNodeId(Previous);
		}
		return !Entries.empty();
	}

	[[nodiscard]] bool        IsEmpty() const noexcept { return Entries.empty(); }
	[[nodiscard]] std::size_t GetFocusableCount() const noexcept { return Entries.size(); }
	[[nodiscard]] bool        HasFocus() const noexcept { return FocusedIndex != KNoFocus; }

	void ClearFocus() noexcept { FocusedIndex = KNoFocus; }

	[[nodiscard]] const std::string& GetFocusedNodeId() const noexcept
	{
		if (FocusedIndex != KNoFocus && FocusedIndex < Entries.size())
		{
			return Entries[FocusedIndex].NodeId;
		}
		return EmptyId;
	}

	[[nodiscard]] bool SetFocusedNodeId(std::string_view NodeId)
	{
		for (std::size_t Index = 0; Index < Entries.size(); ++Index)
		{
			if (Entries[Index].NodeId == NodeId)
			{
				FocusedIndex = Index;
				return true;
			}
		}
		return false;
	}

	[[nodiscard]] bool Navigate(EUINavDirectionType Direction, std::string& OutFocusedNodeId)
	{
		OutFocusedNodeId.clear();
		if (Entries.empty())
		{
			return false;
		}

		if (Direction == EUINavDirectionType::Confirm || Direction == EUINavDirectionType::Back)
		{
			OutFocusedNodeId = GetFocusedNodeId();
			return false;
		}

		if (FocusedIndex == KNoFocus)
		{
			FocusedIndex     = 0u;
			OutFocusedNodeId = Entries[0].NodeId;
			return true;
		}

		const FEntry& Current   = Entries[FocusedIndex];
		const float   CenterX   = Current.Rect.GetCenterX();
		const float   CenterY   = Current.Rect.GetCenterY();
		const float   ConeScale = (Current.Rect.Width + Current.Rect.Height) * 0.5f;

		std::size_t  BestIndex = KNoFocus;
		double       BestScore = 1.0e30;
		std::int32_t BestOrder = 0;

		for (std::size_t Index = 0; Index < Entries.size(); ++Index)
		{
			if (Index == FocusedIndex)
			{
				continue;
			}
			const FEntry& Candidate = Entries[Index];
			const float   DeltaX    = Candidate.Rect.GetCenterX() - CenterX;
			const float   DeltaY    = Candidate.Rect.GetCenterY() - CenterY;

			float Primary   = 0.0f;
			float Secondary = 0.0f;
			switch (Direction)
			{
			case EUINavDirectionType::Up:   Primary = -DeltaY; Secondary = std::fabs(DeltaX); break;
			case EUINavDirectionType::Down: Primary = DeltaY;  Secondary = std::fabs(DeltaX); break;
			case EUINavDirectionType::Left: Primary = -DeltaX; Secondary = std::fabs(DeltaY); break;
			default:                        Primary = DeltaX;  Secondary = std::fabs(DeltaY); break;
			}

			if (!(Primary > 0.5f))
			{
				continue;
			}
			if (Secondary > (Primary * 4.0f) + ConeScale)
			{
				continue;
			}

			const double Score = static_cast<double>(Primary)
				+ (static_cast<double>(Secondary) * 2.0);
			const bool bBetter = Score < BestScore - 1.0e-4
				|| (std::fabs(Score - BestScore) <= 1.0e-4
					&& (BestIndex == KNoFocus || Candidate.NavOrder < BestOrder));
			if (bBetter)
			{
				BestIndex = Index;
				BestScore = Score;
				BestOrder = Candidate.NavOrder;
			}
		}

		if (BestIndex == KNoFocus)
		{
			return false;
		}
		FocusedIndex     = BestIndex;
		OutFocusedNodeId = Entries[BestIndex].NodeId;
		return true;
	}

private:
	struct FEntry
	{
		std::string         NodeId;
		FUICachedLayoutRect Rect{};
		std::int32_t        NavOrder = 0;
	};

	std::vector<FEntry> Entries;
	std::size_t         FocusedIndex = KNoFocus;
	std::string         EmptyId;
};

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// DIRTY-MARKED PROPERTY BINDINGS
// ════════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Which `FUINode` field a binding writes.
enum class EUIBoundPropertyType : std::uint8_t
{
	Label = 0,
	TextValue,
	FloatValue,
	BoolValue,
	Vec3Value,
	Vec4Value,
};

[[nodiscard]] constexpr const char* UIGetBoundPropertyName(EUIBoundPropertyType Property) noexcept
{
	switch (Property)
	{
	case EUIBoundPropertyType::Label:      return "Label";
	case EUIBoundPropertyType::TextValue:  return "TextValue";
	case EUIBoundPropertyType::FloatValue: return "FloatValue";
	case EUIBoundPropertyType::BoolValue:  return "BoolValue";
	case EUIBoundPropertyType::Vec3Value:  return "Vec3Value";
	case EUIBoundPropertyType::Vec4Value:  return "Vec4Value";
	default:                               return "";
	}
}

[[nodiscard]] inline bool UIParseBoundPropertyName(std::string_view Name,
	EUIBoundPropertyType& OutProperty) noexcept
{
	if (Name == "Label")      { OutProperty = EUIBoundPropertyType::Label;      return true; }
	if (Name == "TextValue")  { OutProperty = EUIBoundPropertyType::TextValue;  return true; }
	if (Name == "FloatValue") { OutProperty = EUIBoundPropertyType::FloatValue; return true; }
	if (Name == "BoolValue")  { OutProperty = EUIBoundPropertyType::BoolValue;  return true; }
	if (Name == "Vec3Value")  { OutProperty = EUIBoundPropertyType::Vec3Value;  return true; }
	if (Name == "Vec4Value")  { OutProperty = EUIBoundPropertyType::Vec4Value;  return true; }
	return false;
}

/// @brief One property value a binding can carry.
struct FUIPropertyValue
{
	EUIBoundPropertyType Type       = EUIBoundPropertyType::FloatValue;
	bool                 BoolValue  = false;
	float                FloatValue = 0.0f;
	FUIVal3              Vec3Value{};
	FUIVal4              Vec4Value{};
	std::string          StringValue;

	[[nodiscard]] static FUIPropertyValue MakeFloat(float InValue)
	{
		FUIPropertyValue Value;
		Value.Type       = EUIBoundPropertyType::FloatValue;
		Value.FloatValue = InValue;
		return Value;
	}

	[[nodiscard]] static FUIPropertyValue MakeBool(bool bInValue)
	{
		FUIPropertyValue Value;
		Value.Type      = EUIBoundPropertyType::BoolValue;
		Value.BoolValue = bInValue;
		return Value;
	}

	[[nodiscard]] static FUIPropertyValue MakeText(std::string_view InValue)
	{
		FUIPropertyValue Value;
		Value.Type        = EUIBoundPropertyType::TextValue;
		Value.StringValue = std::string(InValue);
		return Value;
	}

	[[nodiscard]] static FUIPropertyValue MakeLabel(std::string_view InValue)
	{
		FUIPropertyValue Value;
		Value.Type        = EUIBoundPropertyType::Label;
		Value.StringValue = std::string(InValue);
		return Value;
	}

	[[nodiscard]] static FUIPropertyValue MakeVec3(const FUIVal3& InValue)
	{
		FUIPropertyValue Value;
		Value.Type      = EUIBoundPropertyType::Vec3Value;
		Value.Vec3Value = InValue;
		return Value;
	}

	[[nodiscard]] static FUIPropertyValue MakeVec4(const FUIVal4& InValue)
	{
		FUIPropertyValue Value;
		Value.Type      = EUIBoundPropertyType::Vec4Value;
		Value.Vec4Value = InValue;
		return Value;
	}
};

/// @brief Declaration of one bound `(NodeId, Property)` pair.
struct FUIPropertyBinding
{
	std::string          NodeId;
	std::string          PropertyName;
	EUIBoundPropertyType Type = EUIBoundPropertyType::FloatValue;
};

/// @brief Applies one bound value to a node.
/// @return `true` when the node's value ACTUALLY changed.
[[nodiscard]] inline bool UIApplyBoundProperty(FUINode& Node, EUIBoundPropertyType Property,
	const FUIPropertyValue& Value)
{
	switch (Property)
	{
	case EUIBoundPropertyType::Label:
		if (Node.Label == Value.StringValue)
		{
			return false;
		}
		Node.Label = Value.StringValue;
		return true;
	case EUIBoundPropertyType::TextValue:
		if (Node.TextValue == Value.StringValue)
		{
			return false;
		}
		Node.TextValue = Value.StringValue;
		return true;
	case EUIBoundPropertyType::FloatValue:
		if (Node.FloatValue == Value.FloatValue)
		{
			return false;
		}
		Node.FloatValue = Value.FloatValue;
		return true;
	case EUIBoundPropertyType::BoolValue:
		if (Node.BoolValue == Value.BoolValue)
		{
			return false;
		}
		Node.BoolValue = Value.BoolValue;
		return true;
	case EUIBoundPropertyType::Vec3Value:
		if (Node.Vec3Value == Value.Vec3Value)
		{
			return false;
		}
		Node.Vec3Value = Value.Vec3Value;
		return true;
	case EUIBoundPropertyType::Vec4Value:
		if (Node.Vec4Value == Value.Vec4Value)
		{
			return false;
		}
		Node.Vec4Value = Value.Vec4Value;
		return true;
	default:
		return false;
	}
}

/// @brief Live counters of one view's binding table.
struct FUIBindingStats
{
	std::size_t   BoundProperties = 0u;
	std::size_t   DirtyProperties = 0u;
	std::uint64_t FlushCount      = 0u;
	std::uint64_t NodesTouched    = 0u;
};

/// @brief Finds a node by id inside a tree (`nullptr` = not there).
[[nodiscard]] inline FUINode* UIFindNodeById(std::vector<FUINode>& Nodes, std::string_view NodeId) noexcept
{
	for (FUINode& Node : Nodes)
	{
		if (Node.Id == NodeId)
		{
			return &Node;
		}
		if (!Node.Children.empty())
		{
			if (FUINode* Found = UIFindNodeById(Node.Children, NodeId))
			{
				return Found;
			}
		}
	}
	return nullptr;
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// SERVICES
// ════════════════════════════════════════════════════════════════════════════════════════════════════

/// Logical client units. Dimensions are used until the Input service publishes a window.
struct FUIUpdateOptions
{
	float Width = 1280, Height = 720;
	float FontSize = 15;
	std::string_view RenderScope = "Default";
	EUIThemeType Theme = EUIThemeType::Default;
};

struct FUIInputCapture
{
	bool Mouse = false, Keyboard = false, Text = false;
	bool InputOverflow = false, TextSessionFailed = false;
	// Captured downs stay owned through the update containing the matching up.
	std::bitset<256> Keys;
	std::bitset<5> Buttons;
	std::uint64_t LastInputFrame = 0;
	std::uint64_t TextSession = 0;
};

struct FUIDrawVertex
{
	float X, Y, U, V;
	std::uint32_t Color; // Straight alpha, R in the low byte.
};

struct FUIDrawAtlas
{
	std::uint64_t Revision = 0;
	std::uint32_t Width = 0, Height = 0;
	std::vector<std::byte> RGBA;
};

struct FUIDrawCommand
{
	std::uint32_t FirstIndex = 0, IndexCount = 0;
	float Left = 0, Top = 0, Right = 0, Bottom = 0;
	FUITextureHandle Image{}; // Valid for application textures, otherwise use AtlasIndex.
	std::uint32_t AtlasIndex = 0;
};

/// Immutable CPU output, independent of the next update. Coordinates and clip boundaries
/// are in client units, indices absolute. Revisions are unique within one service instance.
struct FUIDrawPacket
{
	std::uint64_t Revision = 0;
	float Width = 0, Height = 0;
	std::uint32_t Views = 0, Widgets = 0;
	std::vector<FUIDrawVertex> Vertices;
	std::vector<std::uint32_t> Indices;
	std::vector<FUIDrawCommand> Commands;
	std::vector<std::shared_ptr<const FUIDrawAtlas>> Atlases;
};

/// @brief Thread-safe declarative UI registry (implemented by the `UI` logical module).
///
/// Threading & lifecycle contract:
/// - Update and font setup run on the startup thread. Other operations are synchronized.
/// - Allocation failures may propagate unless noexcept. No callbacks may reenter Update.
/// - Acquire through `GetUIService(services)` and hold the `TServiceLease<IUIService>` for the entire
///   access period.
/// - After `RequestStop`, new mutating calls are rejected (return `false` / `0` / no-op), while
///   outstanding leases may still perform read-only queries, snapshots, and `DrainEvents`.
class IUIService
{
protected:
	virtual ~IUIService() = default;

public:
	// Drive once per logical UI tick, after publishing Input, independent of graph count.
	// Update consumes each ordered input batch once. With no Input it runs headlessly.
	// Keep the service lease alive until all packet and atlas references (including weak ones) are released.
	[[nodiscard]] virtual bool Update(float DeltaSeconds, const FUIUpdateOptions& Options = {}) = 0;
	[[nodiscard]] virtual std::shared_ptr<const FUIDrawPacket> GetDrawPacket() const = 0;
	[[nodiscard]] virtual FUIInputCapture GetInputCapture() const = 0;
	// Optional trusted TrueType data (copied). Configure once before the first Update.
	[[nodiscard]] virtual bool SetFontData(std::span<const std::byte> Data) = 0;

	virtual bool RegisterView(const FUIViewDesc& Desc)                                = 0;
	virtual bool UnregisterView(std::string_view ViewId)                              = 0;
	virtual bool SetViewVisible(std::string_view ViewId, bool bVisible)               = 0;
	virtual bool UpdateViewTree(std::string_view ViewId, std::vector<FUINode> Children) = 0;

	virtual void PushEvent(FUIEvent Event)                                            = 0;
	virtual void DrainEvents(std::string_view ViewId, std::vector<FUIEvent>& OutEvents) = 0;

	virtual void SnapshotViewsForScope(std::string_view RenderScope,
		std::vector<FUIViewSnapshot>& OutViews) const                                 = 0;

	[[nodiscard]] virtual std::size_t GetViewCount() const noexcept                   = 0;

	// Retained layout
	virtual bool ComputeViewLayout(std::string_view ViewId, const FUILayoutContext& Context) = 0;
	[[nodiscard]] virtual bool CopyViewLayout(std::string_view ViewId,
		FUILayoutDocument& OutLayout) const                                           = 0;
	[[nodiscard]] virtual bool GetViewLayoutStats(std::string_view ViewId,
		FUIInvalidationCacheStats& OutStats) const                                    = 0;
	virtual bool InvalidateViewLayout(std::string_view ViewId)                        = 0;

	// Focus routing & activatable layer stack
	virtual bool PushActivatableLayer(std::string_view ViewId, std::string_view LayerId) = 0;
	virtual bool PopActivatableLayer(std::string_view ViewId, std::string& OutLayerId)   = 0;
	[[nodiscard]] virtual std::size_t GetActivatableLayerDepth(std::string_view ViewId) const = 0;
	virtual bool NavigateFocus(std::string_view ViewId, EUINavDirectionType Direction)   = 0;
	[[nodiscard]] virtual std::string GetFocusedNodeId(std::string_view ViewId) const    = 0;
	virtual bool SetFocusedNodeId(std::string_view ViewId, std::string_view NodeId)      = 0;

	// Dirty-marked property bindings
	virtual bool BindProperty(std::string_view ViewId, const FUIPropertyBinding& Binding) = 0;
	virtual bool UnbindProperty(std::string_view ViewId, std::string_view NodeId,
		std::string_view PropertyName)                                                = 0;
	virtual bool UpdateBoundValue(std::string_view ViewId, std::string_view NodeId,
		std::string_view PropertyName, const FUIPropertyValue& Value)                 = 0;
	virtual std::size_t FlushDirtyBindings(std::string_view ViewId)                   = 0;
	[[nodiscard]] virtual bool GetBindingStats(std::string_view ViewId,
		FUIBindingStats& OutStats) const                                              = 0;

	// Typography fallback chain
	virtual void SetFontFallbackFaces(const std::vector<FUIFontFaceDesc>& Faces)      = 0;
	[[nodiscard]] virtual std::vector<FUIFontFaceDesc> GetFontFallbackFaces() const   = 0;
};

/// @brief Acquires a scoped lease to `IUIService` (empty when `UI` is not installed or stopping).
[[nodiscard]] inline TServiceLease<IUIService> GetUIService(
	const FServiceRegistry& Services = GetServiceRegistry())
{
	return Services.Acquire<IUIService>();
}

} // namespace Maho

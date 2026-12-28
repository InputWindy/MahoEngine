// Copyright (c) 2026 Maho Engine contributors.
#pragma once

namespace Maho
{
class FGameplayScripts;
class FUIViews;

/// Bind before Load. Supply this world's FUIFeature::Views() and keep its feature
/// attached for all script callbacks. The UI context owns registrations and retires
/// them at shutdown. Do not remove or reuse script-owned IDs from other code.
/// On partial binding failure discard Scripts. All operations use entity zero.
///
/// UI.Show takes {id, children = {{type="Button", id="go", label="Go"}}}.
/// Creation accepts title, scope, viewKey (16 hex digits), x, y, width, height,
/// overlay, noPadding and closable. Remove before changing these. Showing an existing
/// view replaces its tree only if children is supplied. Widgets use EUIWidgetType
/// names except Image (no texture handles). Interactive nodes require unique IDs.
/// Use value for controls, min/max/speed for ranges, color for Text, columns for
/// Grid, open for tree nodes, spacing for containers, and children for subtrees.
///
/// UI.Hide, UI.Remove and UI.Drain take {id}. Submit UI.Drain in OnBeginFrame after
/// UI. In OnTick, inspect UI.Events with {id} for the last completed drain's
/// {sequence, items = {{type, id, ...}}, droppedSamples, rejectedActions}. Reads
/// never consume events. Each successful drain replaces the snapshot, even if empty.
[[nodiscard]] bool BindGameplayUI(FGameplayScripts& Scripts, FUIViews& Views);
} // namespace Maho

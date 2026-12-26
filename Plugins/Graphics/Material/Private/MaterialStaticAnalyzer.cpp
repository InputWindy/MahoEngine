// Adapted from Maho2 Material (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
/// @file
/// @brief Implementation of the pure-CPU Material static analyzer & canonical SHA-256 hasher.

#include "MaterialStaticAnalyzer.h"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Maho::MaterialDetail
{

namespace
{

[[nodiscard]] bool IsIdentChar(char Ch) noexcept
{
	return (Ch >= 'a' && Ch <= 'z') || (Ch >= 'A' && Ch <= 'Z')
		|| (Ch >= '0' && Ch <= '9') || Ch == '_';
}

/// @brief Strips `//` and `/* ... */` comments while preserving newlines so line numbers stay exact.
[[nodiscard]] std::string StripCommentsPreserveLines(std::string_view Code)
{
	std::string Out;
	Out.reserve(Code.size());

	bool        bInBlockComment = false;
	std::size_t I               = 0;
	while (I < Code.size())
	{
		if (bInBlockComment)
		{
			if (I + 1u < Code.size() && Code[I] == '*' && Code[I + 1u] == '/')
			{
				bInBlockComment = false;
				Out.append("  ");
				I += 2u;
			}
			else
			{
				Out.push_back(Code[I] == '\n' ? '\n' : ' ');
				++I;
			}
			continue;
		}
		if (I + 1u < Code.size() && Code[I] == '/' && Code[I + 1u] == '*')
		{
			bInBlockComment = true;
			Out.append("  ");
			I += 2u;
			continue;
		}
		if (I + 1u < Code.size() && Code[I] == '/' && Code[I + 1u] == '/')
		{
			while (I < Code.size() && Code[I] != '\n')
			{
				Out.push_back(' ');
				++I;
			}
			continue;
		}
		Out.push_back(Code[I]);
		++I;
	}
	return Out;
}

[[nodiscard]] bool ContainsWord(std::string_view Text, std::string_view Word) noexcept
{
	std::size_t Pos = 0;
	while (Pos < Text.size())
	{
		const std::size_t Hit = Text.find(Word, Pos);
		if (Hit == std::string_view::npos)
		{
			return false;
		}
		const bool bLeftOk  = (Hit == 0) || !IsIdentChar(Text[Hit - 1u]);
		const bool bRightOk = (Hit + Word.size() >= Text.size()) || !IsIdentChar(Text[Hit + Word.size()]);
		if (bLeftOk && bRightOk)
		{
			return true;
		}
		Pos = Hit + 1u;
	}
	return false;
}

[[nodiscard]] bool LineHasForbiddenLayout(std::string_view Line) noexcept
{
	std::size_t Pos = 0;
	while (Pos < Line.size())
	{
		const std::size_t Hit = Line.find("layout", Pos);
		if (Hit == std::string_view::npos)
		{
			return false;
		}
		const bool bLeftOk = (Hit == 0) || !IsIdentChar(Line[Hit - 1u]);
		std::size_t After  = Hit + 6u;
		while (After < Line.size() && (Line[After] == ' ' || Line[After] == '\t'))
		{
			++After;
		}
		if (bLeftOk && After < Line.size() && Line[After] == '(')
		{
			return true;
		}
		Pos = Hit + 1u;
	}
	return false;
}

[[nodiscard]] bool LineHasForbiddenVoidMain(std::string_view Line) noexcept
{
	std::size_t Pos = 0;
	while (Pos < Line.size())
	{
		const std::size_t Hit = Line.find("main", Pos);
		if (Hit == std::string_view::npos)
		{
			return false;
		}
		const bool bLeftOk = (Hit == 0) || !IsIdentChar(Line[Hit - 1u]);
		std::size_t After  = Hit + 4u;
		while (After < Line.size() && (Line[After] == ' ' || Line[After] == '\t'))
		{
			++After;
		}
		if (bLeftOk && After < Line.size() && Line[After] == '(')
		{
			// Check preceded by `void` token on the same line.
			std::size_t Before = Hit;
			while (Before > 0 && (Line[Before - 1u] == ' ' || Line[Before - 1u] == '\t'))
			{
				--Before;
			}
			if (Before >= 4u && Line.substr(Before - 4u, 4u) == "void"
				&& (Before == 4u || !IsIdentChar(Line[Before - 5u])))
			{
				return true;
			}
		}
		Pos = Hit + 1u;
	}
	return false;
}

[[nodiscard]] bool LineHasDirective(std::string_view Line, std::string_view Directive) noexcept
{
	std::size_t I = 0;
	while (I < Line.size() && (Line[I] == ' ' || Line[I] == '\t'))
	{
		++I;
	}
	if (I >= Line.size() || Line[I] != '#')
	{
		return false;
	}
	++I;
	while (I < Line.size() && (Line[I] == ' ' || Line[I] == '\t'))
	{
		++I;
	}
	if (I + Directive.size() > Line.size())
	{
		return false;
	}
	if (Line.substr(I, Directive.size()) != Directive)
	{
		return false;
	}
	return (I + Directive.size() == Line.size()) || !IsIdentChar(Line[I + Directive.size()]);
}

[[nodiscard]] bool IsWhitespaceOnly(std::string_view Text) noexcept
{
	for (const char Ch : Text)
	{
		if (Ch != ' ' && Ch != '\t' && Ch != '\r' && Ch != '\n')
		{
			return false;
		}
	}
	return true;
}

} // namespace

bool ValidateSandboxedCode(std::string_view Section, std::string_view Code,
	FMaterialCompileDiagnostic& OutDiag)
{
	if (Code.empty())
	{
		return true;
	}

	const std::string Stripped  = StripCommentsPreserveLines(Code);
	std::size_t       LineBegin = 0;
	std::uint32_t     LineNum   = 1u;

	while (LineBegin <= Stripped.size())
	{
		std::size_t LineEnd = Stripped.find('\n', LineBegin);
		if (LineEnd == std::string_view::npos)
		{
			LineEnd = Stripped.size();
		}
		const std::string_view Line(Stripped.data() + LineBegin,
			(LineEnd > LineBegin) ? (LineEnd - LineBegin) : 0u);

		const char* Violation = nullptr;
		if (LineHasForbiddenLayout(Line))
		{
			Violation = "sandbox violation: 'layout(' descriptor/location rebinding is forbidden in author code";
		}
		else if (LineHasForbiddenVoidMain(Line))
		{
			Violation = "sandbox violation: 'void main()' entry point is forbidden in author code";
		}
		else if (LineHasDirective(Line, "version"))
		{
			Violation = "sandbox violation: '#version' directive is forbidden in author code";
		}
		else if (LineHasDirective(Line, "extension"))
		{
			Violation = "sandbox violation: '#extension' directive is forbidden in author code";
		}
		else if (ContainsWord(Line, "gl_FragColor"))
		{
			Violation = "sandbox violation: removed built-in 'gl_FragColor' is forbidden";
		}
		else if (ContainsWord(Line, "discard"))
		{
			Violation = "sandbox violation: bare 'discard' is forbidden; write surf.Opacity with BlendMode::Masked";
		}

		if (Violation != nullptr)
		{
			OutDiag.bSuccess = false;
			OutDiag.Section  = std::string(Section);
			OutDiag.Line     = LineNum;
			OutDiag.Column   = 1u;
			OutDiag.Message  = Violation;
			return false;
		}

		if (LineEnd >= Stripped.size())
		{
			break;
		}
		LineBegin = LineEnd + 1u;
		++LineNum;
	}
	return true;
}

bool AnalyzeMaterialAsset(const FMaterialAsset& Master, FAnalysisOutput& Out)
{
	Out = FAnalysisOutput{};

	if (Master.Domain.empty())
	{
		Out.Diagnostic.bSuccess = false;
		Out.Diagnostic.Section  = "Template";
		Out.Diagnostic.Message  = "material Domain must not be empty";
		return false;
	}
	if (Master.ShadingModel.empty())
	{
		Out.Diagnostic.bSuccess = false;
		Out.Diagnostic.Section  = "Template";
		Out.Diagnostic.Message  = "material ShadingModel must not be empty";
		return false;
	}

	// 1. Freeze parameter layout (checks duplicate/empty parameter names & limits).
	std::string LayoutErr;
	if (!BuildMaterialParamLayout(Master, Out.Layout, &LayoutErr))
	{
		Out.Diagnostic.bSuccess = false;
		Out.Diagnostic.Section  = "Template";
		Out.Diagnostic.Message  = std::move(LayoutErr);
		return false;
	}

	// 2. Validate every authored code block against the sandbox + check duplicate block names.
	std::vector<std::string_view> SeenBlockNames;
	SeenBlockNames.reserve(Master.CodeBlocks.size());
	for (const FMaterialCodeBlock& Block : Master.CodeBlocks)
	{
		if (Block.Name.empty())
		{
			Out.Diagnostic.bSuccess = false;
			Out.Diagnostic.Section  = "Template";
			Out.Diagnostic.Message  = "material CodeBlock has an empty Name";
			return false;
		}
		for (const std::string_view Prev : SeenBlockNames)
		{
			if (Prev == Block.Name)
			{
				Out.Diagnostic.bSuccess = false;
				Out.Diagnostic.Section  = Block.Name;
				Out.Diagnostic.Message  = "duplicate material CodeBlock name: " + Block.Name;
				return false;
			}
		}
		SeenBlockNames.push_back(Block.Name);

		if (!ValidateSandboxedCode(Block.Name, Block.Code, Out.Diagnostic))
		{
			return false;
		}
	}

	// 3. Extract static feature flags from schema + stripped code blocks.
	FMaterialStaticAnalysisResult& A = Out.Analysis;
	A.bIsMasked         = (Master.BlendMode == EMaterialBlendModeType::Masked);
	A.bIsTranslucent    = Master.IsTranslucent();
	A.StaticSwitchCount = Out.Layout.StaticSwitchCount;
	A.bUsesTextures     = (Out.Layout.TextureParamCount > 0u);
	for (const FMaterialParamSlot& Slot : Out.Layout.Slots)
	{
		if (Slot.Type == EMaterialParamType::VirtualTexture)
		{
			A.bUsesVirtualTexture = true;
		}
		if (Slot.SpaceType == EMaterialParamSpaceType::CustomData)
		{
			A.bUsesCustomData = true;
		}
	}

	for (const FMaterialCodeBlock& Block : Master.CodeBlocks)
	{
		const std::string Clean = StripCommentsPreserveLines(Block.Code);
		if (IsWhitespaceOnly(Clean))
		{
			continue;
		}
		if (Block.Name == "VertexOffset")
		{
			A.bUsesVertexOffset = true;
		}
		else if (Block.Name == "CustomLighting")
		{
			A.bUsesCustomLighting = true;
		}
		if (ContainsWord(Clean, "PixelDepthOffset"))
		{
			A.bUsesPixelDepthOffset = true;
		}
		if (ContainsWord(Clean, "MahoSampleSceneColor") || ContainsWord(Clean, "SceneColor"))
		{
			A.bReadsSceneColor = true;
		}
		if (ContainsWord(Clean, "MahoSampleSceneDepth") || ContainsWord(Clean, "SceneDepth"))
		{
			A.bReadsSceneDepth = true;
		}
		if (ContainsWord(Clean, "MahoCustomData") || ContainsWord(Clean, "CustomData"))
		{
			A.bUsesCustomData = true;
		}
		if (ContainsWord(Clean, "dFdx") || ContainsWord(Clean, "dFdy") || ContainsWord(Clean, "fwidth"))
		{
			A.bNeedsDerivatives = true;
		}
		if (ContainsWord(Clean, "UV1"))
		{
			A.MaxTexCoordUsed = std::max(A.MaxTexCoordUsed, 2u);
		}
		else if (ContainsWord(Clean, "UV0") || ContainsWord(Clean, "UV"))
		{
			A.MaxTexCoordUsed = std::max(A.MaxTexCoordUsed, 1u);
		}
	}

	Out.Diagnostic.bSuccess = true;
	Out.bSuccess            = true;
	return true;
}

FMaterialHash128 ComputeMaterialIrHash(const FMaterialAsset& Master,
	const FMaterialStaticAnalysisResult& Analysis, const FMaterialParamLayout& Layout)
{
	FMaterialHasher H;
	H.AppendText("MahoMaterialIrV2");
	H.AppendU32(Master.Version);
	H.AppendText(Master.Domain);
	H.AppendText(Master.ShadingModel);
	H.AppendU32(static_cast<std::uint32_t>(Master.BlendMode));
	H.AppendU32(Master.CullMode);
	H.AppendBool(Master.bTwoSided);
	H.AppendBool(Master.bDepthTest);
	H.AppendBool(Master.bDepthWrite);
	H.AppendFloat(Master.AlphaClipValue);
	H.AppendBool(Master.bCastShadow);
	H.AppendBool(Master.bReceiveShadow);

	// Sorted usage tags (order-independent).
	std::vector<std::string_view> Tags(Master.UsageTags.begin(), Master.UsageTags.end());
	std::sort(Tags.begin(), Tags.end());
	H.AppendU32(static_cast<std::uint32_t>(Tags.size()));
	for (const std::string_view Tag : Tags)
	{
		H.AppendText(Tag);
	}

	// Frozen sorted parameter schema (NOTE: default numeric values are excluded — they seed instances,
	// not shader bytecode; only StaticSwitch defaults participate via ComputeStaticSwitchHash).
	H.AppendU64(Layout.LayoutHash);
	H.AppendU32(Layout.ParamVec4Count);
	H.AppendU32(Layout.TextureParamCount);
	H.AppendU32(Layout.BoolParamCount);

	// Sorted code blocks (order-independent).
	std::vector<const FMaterialCodeBlock*> Blocks;
	Blocks.reserve(Master.CodeBlocks.size());
	for (const FMaterialCodeBlock& B : Master.CodeBlocks)
	{
		Blocks.push_back(&B);
	}
	std::sort(Blocks.begin(), Blocks.end(),
		[](const FMaterialCodeBlock* A, const FMaterialCodeBlock* B) { return A->Name < B->Name; });
	H.AppendU32(static_cast<std::uint32_t>(Blocks.size()));
	for (const FMaterialCodeBlock* B : Blocks)
	{
		H.AppendText(B->Name);
		H.AppendText(B->Code);
	}

	// Sorted dependencies & extensions (future-proof for L1 layers and pipeline metadata).
	std::vector<const FMaterialDependencyRef*> Deps;
	Deps.reserve(Master.Dependencies.size());
	for (const FMaterialDependencyRef& D : Master.Dependencies)
	{
		Deps.push_back(&D);
	}
	std::sort(Deps.begin(), Deps.end(),
		[](const FMaterialDependencyRef* A, const FMaterialDependencyRef* B)
		{
			if (A->Kind != B->Kind) return A->Kind < B->Kind;
			if (A->Name != B->Name) return A->Name < B->Name;
			return A->Guid < B->Guid;
		});
	H.AppendU32(static_cast<std::uint32_t>(Deps.size()));
	for (const FMaterialDependencyRef* D : Deps)
	{
		H.AppendText(D->Kind);
		H.AppendText(D->Name);
		H.AppendU64(D->Guid.High);
		H.AppendU64(D->Guid.Low);
	}

	std::vector<const FMaterialExtensionEntry*> Exts;
	Exts.reserve(Master.Extensions.size());
	for (const FMaterialExtensionEntry& E : Master.Extensions)
	{
		Exts.push_back(&E);
	}
	std::sort(Exts.begin(), Exts.end(),
		[](const FMaterialExtensionEntry* A, const FMaterialExtensionEntry* B)
		{
			if (A->Key != B->Key) return A->Key < B->Key;
			return A->Value < B->Value;
		});
	H.AppendU32(static_cast<std::uint32_t>(Exts.size()));
	for (const FMaterialExtensionEntry* E : Exts)
	{
		H.AppendText(E->Key);
		H.AppendText(E->Value);
	}

	// Static analysis flags.
	H.AppendBool(Analysis.bUsesVertexOffset);
	H.AppendBool(Analysis.bUsesCustomLighting);
	H.AppendBool(Analysis.bUsesPixelDepthOffset);
	H.AppendBool(Analysis.bReadsSceneColor);
	H.AppendBool(Analysis.bReadsSceneDepth);
	H.AppendBool(Analysis.bUsesCustomData);
	H.AppendBool(Analysis.bNeedsDerivatives);
	H.AppendBool(Analysis.bUsesVirtualTexture);
	H.AppendU32(Analysis.MaxTexCoordUsed);

	return H.Finalize128();
}

FMaterialHash128 ComputeStaticSwitchHash(
	const std::vector<std::pair<std::string, std::int32_t>>& SortedSwitches)
{
	FMaterialHasher H;
	H.AppendText("MahoMaterialStaticSwitchesV3");
	H.AppendU32(static_cast<std::uint32_t>(SortedSwitches.size()));
	for (const auto& Entry : SortedSwitches)
	{
		H.AppendText(Entry.first);
		H.AppendU32(static_cast<std::uint32_t>(Entry.second));
	}
	return H.Finalize128();
}

FMaterialHash128 ComputeEnvironmentHash(std::uint32_t ShaderCapabilityMask,
	std::string_view CompilerIdentity)
{
	FMaterialHasher H;
	H.AppendText("MahoMaterialEnvV4");
	H.AppendText(CompilerIdentity);
	H.AppendU32(KMaterialCompilerVersion);
	H.AppendU32(KMaterialCoordinateConvention);
	H.AppendU32(ShaderCapabilityMask);
	return H.Finalize128();
}

} // namespace Maho::MaterialDetail

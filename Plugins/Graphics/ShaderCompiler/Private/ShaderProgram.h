// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <ShaderCompiler/IShaderCompiler.h>

namespace shaderc { class Compiler; }

namespace Maho::ShaderCompiler
{
[[nodiscard]] FShaderProgram CompileParameters(const IShaderCompiler& Owner, const shaderc::Compiler& Compiler,
	const FServiceRegistry& Services, const FShaderProgramSource& Sources,
	std::span<const FShaderField> Fields, std::string& Error);
}

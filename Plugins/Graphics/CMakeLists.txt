# Graphics hardware abstraction, shader compilation, render dependency graph, material mechanism, render framework, and UI render feature.
maho_optional_plugin(RHI RHI)
maho_optional_plugin(ShaderCompiler ShaderCompiler Maho::RHI)
add_subdirectory(RDG)
add_subdirectory(Material)
add_subdirectory(RenderFramework)
add_subdirectory(Features/UIRenderFeature)

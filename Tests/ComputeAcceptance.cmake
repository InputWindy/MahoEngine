# Headless runtime and offline regression suite. Build only providers already selected
# by the caller. An engine subdirectory must not pull tooling into a lean product.
add_custom_target(MahoComputationChecks)
foreach(check IN ITEMS
    ComputeWorldSample ComputeGraphCases ComputeAnimationCases ComputeInteractionCases
    ComputeParticleCases ComputeSparkCases ComputeSnowCases ComputeExpressionCases
    ComputeFunctionCases ComputeFunctionQuery ComputeFunctionBake ComputeFunctionCookCases
    ComputeEmitterCases ComputeEmitterDeviceCases ComputeEmitterBake ComputeEmitterReplay
    ComputeDunesCases ComputeDunesServer ComputeDunesBake ComputeDunesRendering ComputeDunesResident
    ComputeWeatherHostCases ComputeWeatherCases ComputeRDGCases ComputeGPUParticleCases
    ComputeParticleDrawCases ComputeExpressionDeviceCases ComputeDeformCases ComputeCanvasCases
    ComputeForwardCases ComputeGeometryCases ComputeScaleCases ComputeDeviceBakeCases
    ComputeDataBakeCases FieldBakeCases ComputeSparkBakeCases ComputeSparkSnapshot
    MahoComputePlayback MahoComputeBake MahoShaderParametersTests MahoRenderFrameworkTests
    MahoMaterialTests MahoMaterialXAssetTests MahoMaterialXCompilerTests MahoMaterialXRenderTests
    MahoRDGPipelineCacheTests MahoRDGGraphStress MahoRDGQueueStress MahoGPUDrivenTests
    MahoGPUDrivenBackendTests MahoTemporalPipelineTests MahoShadowFeatureTests MahoStreamingCoreTests)
    if(TARGET ${check})
        add_dependencies(MahoComputationChecks ${check})
    endif()
endforeach()

# Keep display/surface tests out of unattended runs, including TemporalPipeline.Window.
set(computation_tests [[^(Compute\..*|Graphics\.Compute.*|Integration\.(ComputeDataBakeCases|FieldBakeCases|ShaderParameters|RenderFramework|Material|MaterialXAsset|MaterialXCompiler|RDGPipelineCache|RDGGraphStress|RDGQueueStress)|Compute(Spark|Snow|Particle)Cases|Graphics\.(GPUDriven(Backend)?|MaterialX|TemporalPipeline|ShadowFeature)|Asset\.StreamingCore|Build\.ProviderSelection)$]])
add_custom_target(VerifyMahoComputation
    COMMAND "${CMAKE_CTEST_COMMAND}" --test-dir "${CMAKE_CURRENT_BINARY_DIR}/.." -C "$<CONFIG>"
        -R "${computation_tests}" --no-tests=error --output-on-failure
    DEPENDS MahoComputationChecks USES_TERMINAL VERBATIM)

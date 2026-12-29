# Copyright (c) 2026 Maho Engine contributors.
maho_test_render_pipeline(Billboard)
target_link_libraries(MahoBillboardPipelineTests PRIVATE Maho::BillboardRenderFeature Maho::RenderFeature Maho::SceneComponent)
maho_link_plugins(MahoBillboardPipelineTests Log Paths Config RHI ShaderCompiler RDG ECS RenderScene)

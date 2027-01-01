# Copyright (c) 2026 Maho Engine contributors.
add_library(ComputeWeather STATIC Private/Weather.cpp)
add_library(Maho::ComputeWeather ALIAS ComputeWeather)
maho_configure_target(ComputeWeather)
target_include_directories(ComputeWeather PUBLIC Public)
target_link_libraries(ComputeWeather PUBLIC
    ComputeSnow Maho::ComputeGraph Maho::ComputeExpression Maho::ComputeField)

maho_add_application(NAME MinimalApp
    SOURCES Main.cpp Greeting.cpp
    ASSETS "${CMAKE_CURRENT_SOURCE_DIR}/Assets"
    IDENTIFIER org.maho.minimalapp)
if(MAHO_PLATFORM STREQUAL "IOS")
    target_sources(MinimalApp PRIVATE IOSStatus.mm)
endif()

if(NOT MAHO_MOBILE AND NOT TARGET Maho::SceneReference)
    add_subdirectory(SceneReference EXCLUDE_FROM_ALL)
endif()

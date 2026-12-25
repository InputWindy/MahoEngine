# Copyright (c) 2026 Maho Engine contributors.
# No game modules or data staging until there is a verified runtime to load.
if(MAHO_APPLICATION_DIR)
    maho_add_application(NAME ClassicRTS
        SOURCES Source/Main.cpp
        IDENTIFIER org.maho.classicrts)
else()
    add_executable(ClassicRTS
        Source/Main.cpp
        "${MAHO_ROOT}/Engine/Runtime/Private/EntryPoint.cpp")
    maho_configure_target(ClassicRTS)
    if(MAHO_PLATFORM STREQUAL "MacOS")
        target_sources(ClassicRTS PRIVATE "${MAHO_ROOT}/Engine/Runtime/Private/MacOS/MacOSEntryPoint.cpp")
    endif()
    target_link_libraries(ClassicRTS PRIVATE Maho::Runtime)
endif()
maho_link_plugins(ClassicRTS)

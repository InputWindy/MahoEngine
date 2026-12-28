# Adapted from Maho2 RHI (73e19235e358), copyright (c) 2026 InputWindy.
# MIT license, see LICENSE.Maho2.txt.
#
# RHI plugin: backend-agnostic GPU interface (`Maho::RHI`) plus the default
# Vulkan 1.3 Core + VMA backend (`MahoRHI`).
#
# Third-party isolation is a build-level guarantee:
#   - `Maho::RHI` is header-only and carries zero Vulkan / VMA / platform SDK includes;
#   - `Vulkan::Vulkan` is linked PRIVATE to `MahoRHI` only;
#   - `vulkan/vulkan.h`, `vk_mem_alloc.h` and platform WSI headers appear only under Private/.

find_package(Vulkan REQUIRED)
# The Android NDK supplies Vulkan headers, but not the VMA header. Use
# the SDK's allocator in isolation so it cannot shadow the target vulkan.h.
find_path(MAHO_VMA_INCLUDE_DIR vk_mem_alloc.h
    HINTS "${Vulkan_INCLUDE_DIR}/vma" "$ENV{VULKAN_SDK}/Include/vma"
    PATH_SUFFIXES vma
    NO_CMAKE_FIND_ROOT_PATH REQUIRED)

maho_add_plugin(
    NAME MahoRHI
    MODULE RHI
    DEFAULT
    SOURCES
        Private/VulkanContext.cpp
        Private/VulkanSwapchain.cpp
        Private/VulkanResources.cpp
        Private/VulkanCommandList.cpp
        Private/VulkanRHIModule.cpp
    PRIVATE_DEPS
        Maho::RHI
        Maho::Runtime
        Maho::Config
        Maho::Log
)

target_link_libraries(MahoRHI PRIVATE Vulkan::Vulkan)
target_include_directories(MahoRHI SYSTEM PRIVATE "${MAHO_VMA_INCLUDE_DIR}")

if(MAHO_PLATFORM STREQUAL "Windows")
    target_compile_definitions(MahoRHI PRIVATE
        VK_USE_PLATFORM_WIN32_KHR=1
        WIN32_LEAN_AND_MEAN
        NOMINMAX
    )
elseif(MAHO_PLATFORM STREQUAL "Linux")
    target_compile_definitions(MahoRHI PRIVATE VK_USE_PLATFORM_XLIB_KHR=1)
elseif(MAHO_PLATFORM STREQUAL "Android")
    target_compile_definitions(MahoRHI PRIVATE VK_USE_PLATFORM_ANDROID_KHR=1)
elseif(MAHO_PLATFORM STREQUAL "MacOS" OR MAHO_PLATFORM STREQUAL "IOS")
    target_compile_definitions(MahoRHI PRIVATE VK_USE_PLATFORM_METAL_EXT=1)
endif()

# The fault target is never a default provider. Only its private backend can synthesize errors.
if(BUILD_TESTING AND NOT MAHO_MOBILE)
    maho_add_plugin(NAME MahoRHIFaultTest MODULE RHI
        SOURCES Private/VulkanContext.cpp Private/VulkanSwapchain.cpp Private/VulkanResources.cpp
                Private/VulkanCommandList.cpp Private/VulkanRHIModule.cpp
        PRIVATE_DEPS Maho::RHI Maho::Runtime Maho::Config Maho::Log)
    target_link_libraries(MahoRHIFaultTest PRIVATE Vulkan::Vulkan)
    target_include_directories(MahoRHIFaultTest SYSTEM PRIVATE "${MAHO_VMA_INCLUDE_DIR}")
    get_target_property(_rhi_definitions MahoRHI COMPILE_DEFINITIONS)
    list(FILTER _rhi_definitions INCLUDE REGEX "^(VK_USE_PLATFORM_|WIN32_LEAN_AND_MEAN|NOMINMAX)")
    target_compile_definitions(MahoRHIFaultTest PRIVATE MAHO_TEST_RHI_EXECUTION=1 ${_rhi_definitions})
endif()

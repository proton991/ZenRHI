cmake_minimum_required(VERSION 3.24)
project(ZenRHI VERSION 0.2.0 LANGUAGES C CXX)
# Zen components are released together: each one requires the matching ZenFoundation major.minor.
set(ZENRHI_FOUNDATION_ABI "${PROJECT_VERSION_MAJOR}.${PROJECT_VERSION_MINOR}")
include(GNUInstallDirs)
include(CMakePackageConfigHelpers)
include(FetchContent)
option(ZENRHI_BUILD_TESTS "Build RHI tests" ${PROJECT_IS_TOP_LEVEL})
option(ZENRHI_BUILD_EXAMPLES "Build Triangle and the compute examples" ${PROJECT_IS_TOP_LEVEL})
option(ZENRHI_INSTALL "Install ZenRHI and CMake package files" ${PROJECT_IS_TOP_LEVEL})

if(NOT TARGET ZenFoundation::Foundation)
    if(ZENRHI_INSTALL AND NOT DEFINED ZENFOUNDATION_INSTALL)
        set(ZENFOUNDATION_INSTALL ON)
    endif()
    if(ZEN_FOUNDATION_SOURCE_DIR)
        add_subdirectory("${ZEN_FOUNDATION_SOURCE_DIR}" "${PROJECT_BINARY_DIR}/ZenFoundation")
    else()
        find_package(ZenFoundation ${ZENRHI_FOUNDATION_ABI} CONFIG QUIET)
        if(NOT TARGET ZenFoundation::Foundation)
            include(FetchContent)
            FetchContent_Declare(ZenFoundation GIT_REPOSITORY https://github.com/proton991/ZenFoundation.git
                GIT_TAG v${PROJECT_VERSION} GIT_SHALLOW TRUE)
            FetchContent_MakeAvailable(ZenFoundation)
        endif()
    endif()
endif()
get_target_property(foundation_abi ZenFoundation::Foundation INTERFACE_ZenFoundation_ABI)
if(NOT foundation_abi STREQUAL ZENRHI_FOUNDATION_ABI)
    message(FATAL_ERROR "${PROJECT_NAME} ${PROJECT_VERSION} requires ZenFoundation ${ZENRHI_FOUNDATION_ABI}.x, found ABI ${foundation_abi}")
endif()
find_package(Vulkan REQUIRED COMPONENTS SPIRV-Tools)
add_library(ZenRHICore STATIC
    Source/Core/RHICommandList.cpp
    Source/Core/RHICommandListExecutor.cpp
    Source/Core/RHIGPUFrameTiming.cpp
    Source/Core/RHIGlobals.cpp
    Source/Core/RHIPipelineTicket.cpp
    Source/Core/RHIRayTracing.cpp
    Source/Core/RHIResource.cpp
    Source/Core/RHIShaderUtil.cpp
    Source/Core/RHIValidation.cpp
    Source/Core/RHIThread.cpp
    Source/Core/ThreadStack.cpp)
if(WIN32)
    target_link_libraries(ZenRHICore PRIVATE dbghelp)
endif()
add_library(ZenRHIVulkan STATIC
    Source/Vulkan/Platform/VulkanWindowBridge.cpp
    Source/Vulkan/VulkanAccelerationStructure.cpp
    Source/Vulkan/VulkanBuffer.cpp
    Source/Vulkan/VulkanUniformRing.cpp
    Source/Vulkan/VulkanCommandList.cpp
    Source/Vulkan/VulkanCommandRecorders.cpp
    Source/Vulkan/VulkanContext.cpp
    Source/Vulkan/VulkanBindlessCapacity.cpp
    Source/Vulkan/VulkanBindlessHeap.cpp
    Source/Vulkan/VulkanDescriptorAllocator.cpp
    Source/Vulkan/VulkanDescriptorSetState.cpp
    Source/Vulkan/VulkanDevice.cpp
    Source/Vulkan/VulkanExtension.cpp
    Source/Vulkan/VulkanLifetimeTracker.cpp
    Source/Vulkan/VulkanMemory.cpp
    Source/Vulkan/VulkanPipeline.cpp
    Source/Vulkan/VulkanQueue.cpp
    Source/Vulkan/VulkanSetLayout.cpp
    Source/Vulkan/VulkanShader.cpp
    Source/Vulkan/VulkanSwapchain.cpp
    Source/Vulkan/VulkanSynchronization.cpp
    Source/Vulkan/VulkanTexture.cpp
    Source/Vulkan/VulkanTypes.cpp
    Source/Vulkan/VulkanRHIFactory.cpp
    Source/Vulkan/VulkanViewport.cpp
    Source/Vulkan/vk_mem_alloc.cpp)
add_library(ZenRHI INTERFACE)
foreach(part IN ITEMS Core Vulkan)
    add_library(ZenRHI::${part} ALIAS ZenRHI${part})
    set_target_properties(ZenRHI${part} PROPERTIES EXPORT_NAME ${part})
endforeach()
add_library(ZenRHI::ZenRHI ALIAS ZenRHI)
add_library(ZenRHITestSupport INTERFACE)
add_library(ZenRHI::TestSupport ALIAS ZenRHITestSupport)
set_target_properties(ZenRHITestSupport PROPERTIES EXPORT_NAME TestSupport)
target_link_libraries(ZenRHITestSupport INTERFACE ZenRHI::Core $<BUILD_INTERFACE:GTest::gtest>)
target_include_directories(ZenRHITestSupport INTERFACE
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/TestSupport/Include>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)
set_property(TARGET ZenRHICore PROPERTY ZenFoundation_ABI "${ZENRHI_FOUNDATION_ABI}")
target_compile_features(ZenRHICore PUBLIC cxx_std_20)
target_include_directories(ZenRHICore PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/Include> $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)
target_include_directories(ZenRHIVulkan PRIVATE Source "${Vulkan_INCLUDE_DIRS}")
target_link_libraries(ZenRHICore PUBLIC ZenFoundation::Foundation PRIVATE Vulkan::SPIRV-Tools)
target_link_libraries(ZenRHIVulkan PUBLIC ZenRHICore Vulkan::Headers)
target_link_libraries(ZenRHI INTERFACE ZenRHIVulkan)
target_compile_definitions(ZenRHIVulkan PRIVATE VK_NO_PROTOTYPES ZENRHI_VERSION_MAJOR=${PROJECT_VERSION_MAJOR}
    ZENRHI_VERSION_MINOR=${PROJECT_VERSION_MINOR} ZENRHI_VERSION_PATCH=${PROJECT_VERSION_PATCH})
include(CMake/BackendDependencies.cmake)

zen_add_version(ZenRHICore ZenRHI "${PROJECT_SOURCE_DIR}" "${PROJECT_VERSION}")

if(ZENRHI_BUILD_TESTS)
    enable_testing()
    add_subdirectory(Tests)
endif()
if(ZENRHI_BUILD_EXAMPLES)
    add_subdirectory(Example/Triangle)
    add_subdirectory(Example/Compute)
endif()
if(ZENRHI_INSTALL)
    set(package_dir "${CMAKE_INSTALL_LIBDIR}/cmake/ZenRHI")
    install(FILES "${CMAKE_CURRENT_BINARY_DIR}/generated/ZenRHI/Version.h" DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/ZenRHI")
    install(TARGETS ZenRHICore ZenRHIVulkan ZenRHI EXPORT ZenRHITargets)
    install(FILES ProgrammingGuide.md DESTINATION "${CMAKE_INSTALL_DOCDIR}")
    install(FILES Include/ZenRHI/README.md DESTINATION "${CMAKE_INSTALL_DOCDIR}/Include/ZenRHI")
    install(DIRECTORY Include/ DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}" PATTERN "*.md" EXCLUDE)
    install(TARGETS ZenRHITestSupport EXPORT ZenRHITestSupportTargets)
    install(DIRECTORY TestSupport/Include/ DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}")
    install(EXPORT ZenRHITestSupportTargets NAMESPACE ZenRHI:: DESTINATION "${package_dir}")
    install(EXPORT ZenRHITargets NAMESPACE ZenRHI:: DESTINATION "${package_dir}")
    configure_package_config_file(CMake/ZenRHIConfig.cmake.in "${CMAKE_CURRENT_BINARY_DIR}/ZenRHIConfig.cmake" INSTALL_DESTINATION "${package_dir}")
    write_basic_package_version_file("${CMAKE_CURRENT_BINARY_DIR}/ZenRHIConfigVersion.cmake" COMPATIBILITY SameMinorVersion)
    install(FILES "${CMAKE_CURRENT_BINARY_DIR}/ZenRHIConfig.cmake" "${CMAKE_CURRENT_BINARY_DIR}/ZenRHIConfigVersion.cmake" DESTINATION "${package_dir}")
endif()

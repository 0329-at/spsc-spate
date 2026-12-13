cmake_minimum_required(VERSION 3.20)

project(spate VERSION 0.7.0 LANGUAGES CXX)

include(GNUInstallDirs)
include(CMakePackageConfigHelpers)

# 单头文件、无依赖：一个 INTERFACE target 就够。
add_library(spate INTERFACE)
add_library(spate::spate ALIAS spate)

target_compile_features(spate INTERFACE cxx_std_23)
target_include_directories(spate INTERFACE
    "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>"
    "$<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>")

install(TARGETS spate EXPORT spateTargets)
install(DIRECTORY include/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
install(FILES LICENSE DESTINATION ${CMAKE_INSTALL_DATADIR}/licenses/spate)
install(EXPORT spateTargets
    NAMESPACE spate::
    FILE spateTargets.cmake
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/spate)

write_basic_package_version_file(
    "${CMAKE_CURRENT_BINARY_DIR}/spateConfigVersion.cmake"
    VERSION ${PROJECT_VERSION}
    COMPATIBILITY SameMinorVersion
    ARCH_INDEPENDENT)

configure_package_config_file(
    "${CMAKE_CURRENT_SOURCE_DIR}/cmake/spateConfig.cmake.in"
    "${CMAKE_CURRENT_BINARY_DIR}/spateConfig.cmake"
    INSTALL_DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/spate)

install(FILES
    "${CMAKE_CURRENT_BINARY_DIR}/spateConfig.cmake"
    "${CMAKE_CURRENT_BINARY_DIR}/spateConfigVersion.cmake"
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/spate)

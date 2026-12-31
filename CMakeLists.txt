cmake_minimum_required(VERSION 3.24)
project(iiPhotoLibrary VERSION 0.1.1 LANGUAGES CXX)
include(./cmake/ModuleImports.cmake)
include(GNUInstallDirs)
include(CMakePackageConfigHelpers)
include(CTest)
option(BUILD_SHARED_LIBS "Build photo components as shared libraries" ON)
if(EMSCRIPTEN AND BUILD_SHARED_LIBS)
    set_property(GLOBAL PROPERTY TARGET_SUPPORTS_SHARED_LIBS TRUE)
endif()
function(iiphoto_configure_shared target)
    if(NOT BUILD_SHARED_LIBS)
        return()
    endif()
    if(CMAKE_SYSTEM_NAME STREQUAL "iOS")
        set_target_properties(${target} PROPERTIES FRAMEWORK TRUE FRAMEWORK_VERSION A
            MACOSX_FRAMEWORK_IDENTIFIER "com.iisacc.${target}")
    elseif(APPLE)
        set_property(TARGET ${target} APPEND PROPERTY INSTALL_RPATH "@loader_path")
    elseif(UNIX AND NOT EMSCRIPTEN)
        set_property(TARGET ${target} APPEND PROPERTY INSTALL_RPATH "$ORIGIN")
    endif()
    if(EMSCRIPTEN)
        target_compile_options(${target} PRIVATE -fPIC -sSIDE_MODULE=1)
        target_link_options(${target} PRIVATE -sSIDE_MODULE=1)
    endif()
endfunction()
if(PROJECT_IS_TOP_LEVEL AND CMAKE_INSTALL_PREFIX_INITIALIZED_TO_DEFAULT)
    set(CMAKE_INSTALL_PREFIX "${CMAKE_CURRENT_SOURCE_DIR}/build/install" CACHE PATH "Install prefix" FORCE)
endif()

find_package(iiSDKCore 0.20 CONFIG REQUIRED COMPONENTS Runtime)
find_package(iiJson 0.1.2 CONFIG REQUIRED)
find_package(iiFileProvider 0.11.1 CONFIG REQUIRED)
find_package(iiSocietyContainer 0.16.2 CONFIG REQUIRED)
find_package(iiVisualCodec 0.2 CONFIG REQUIRED COMPONENTS Image)
add_subdirectory(src/Presentation)
find_package(Threads REQUIRED)
set(_photo_public_headers
    "${CMAKE_CURRENT_SOURCE_DIR}/src/Albums/Album.h"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/Albums/GooglePhotosAlbumSource.h"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/Library/PhotoLibrary.h"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/Library/PhotoStore.h"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/Library/AndroidPhotoHost.h"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/Library/PhotoLibraryExport.h"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/Library/PhotoLibraryAlbumSource.h"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/Library/iiPhotoLibrary.h")
foreach(_header IN LISTS _photo_public_headers)
    get_filename_component(_name "${_header}" NAME)
    file(GENERATE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/include/iiPhotoLibrary/${_name}"
        CONTENT "#pragma once\n#include \"${_header}\"\n")
endforeach()
add_library(iiPhotoLibraryAlbums src/Albums/Album.cpp src/Albums/GooglePhotosSource.cpp)
iiphoto_configure_shared(iiPhotoLibraryAlbums)
add_library(iiPhotoLibrary::Albums ALIAS iiPhotoLibraryAlbums)
target_compile_features(iiPhotoLibraryAlbums PUBLIC cxx_std_23)
target_include_directories(iiPhotoLibraryAlbums PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/src>
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/src/Albums>
    $<BUILD_INTERFACE:${CMAKE_CURRENT_BINARY_DIR}/include>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)
target_include_directories(iiPhotoLibraryAlbums SYSTEM PRIVATE ThirdParty)
target_link_libraries(iiPhotoLibraryAlbums PUBLIC Threads::Threads)
set_target_properties(iiPhotoLibraryAlbums PROPERTIES EXPORT_NAME Albums CXX_EXTENSIONS OFF POSITION_INDEPENDENT_CODE ON WINDOWS_EXPORT_ALL_SYMBOLS ON)
if(BUILD_TESTING)
    add_test(NAME iiPhotoLibrary.source_layout COMMAND "${CMAKE_COMMAND}"
        "-DSOURCE_ROOT=${CMAKE_CURRENT_SOURCE_DIR}" -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/source_layout.cmake")
endif()
if(BUILD_TESTING AND NOT CMAKE_CROSSCOMPILING)
    add_executable(iiPhotoLibraryAlbumTests tests/album_tests.cpp)
    target_link_libraries(iiPhotoLibraryAlbumTests PRIVATE iiPhotoLibrary::Albums)
    if(BUILD_SHARED_LIBS)
        add_test(NAME iiPhotoLibrary.AlbumsSharedType COMMAND "${CMAKE_COMMAND}"
            "-DTARGET_TYPE=$<TARGET_PROPERTY:iiPhotoLibraryAlbums,TYPE>"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/shared_target_type.cmake")
        add_test(NAME iiPhotoLibrary.AlbumsSharedLink COMMAND "${CMAKE_COMMAND}"
            "-DIMAGE=$<TARGET_FILE:iiPhotoLibraryAlbumTests>" "-DEXPECTED=$<TARGET_FILE:iiPhotoLibraryAlbums>"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/shared_link.cmake")
    endif()
    add_test(NAME iiPhotoLibrary.AlbumManager COMMAND iiPhotoLibraryAlbumTests manager)
    add_test(NAME iiPhotoLibrary.GooglePhotosAlbums COMMAND iiPhotoLibraryAlbumTests google)
    set_tests_properties(iiPhotoLibrary.AlbumManager iiPhotoLibrary.GooglePhotosAlbums PROPERTIES TIMEOUT 30)
    add_executable(iiPhotoLibraryAllLibraryTests tests/all_library_tests.cpp)
    target_link_libraries(iiPhotoLibraryAllLibraryTests PRIVATE iiPhotoLibrary::Albums)
    add_test(NAME iiPhotoLibrary.AllLibrary COMMAND iiPhotoLibraryAllLibraryTests)
    set_tests_properties(iiPhotoLibrary.AllLibrary PROPERTIES TIMEOUT 30)
    add_executable(iiPhotoLibrarySmartAlbumTests tests/smart_album_tests.cpp)
    target_link_libraries(iiPhotoLibrarySmartAlbumTests PRIVATE iiPhotoLibrary::Albums)
    add_test(NAME iiPhotoLibrary.SmartAlbums COMMAND iiPhotoLibrarySmartAlbumTests)
    set_tests_properties(iiPhotoLibrary.SmartAlbums PROPERTIES TIMEOUT 30)
    add_test(NAME iiPhotoLibrary.AlbumsInstalledConsumer COMMAND ${CMAKE_COMMAND}
        "-DGENERATOR=${CMAKE_GENERATOR}" "-DPROJECT_BUILD=${CMAKE_CURRENT_BINARY_DIR}" "-DPROJECT_SOURCE=${CMAKE_CURRENT_SOURCE_DIR}"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/albums_installed_consumer.cmake")
    set_tests_properties(iiPhotoLibrary.AlbumsInstalledConsumer PROPERTIES TIMEOUT 120)
endif()


add_library(iiPhotoLibrary src/Library/PhotoLibrarySource.cpp src/Library/PhotoLibrary.cpp src/Library/PhotoStore.cpp)
add_library(iiPhotoLibrary::iiPhotoLibrary ALIAS iiPhotoLibrary)
target_compile_features(iiPhotoLibrary PUBLIC cxx_std_23)
target_include_directories(iiPhotoLibrary PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_BINARY_DIR}/include>
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/src/Library>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)
target_link_libraries(iiPhotoLibrary PUBLIC iiPhotoLibrary::Albums iiJson::iiJson iiPhotoLibrary::Presentation
    iiFileProvider::iiFileProvider iiSocietyContainer::iiSocietyContainer iiSDKCore::Runtime
    PRIVATE iiVisualCodec::Image)
iiphoto_configure_shared(iiPhotoLibrary)
set_target_properties(iiPhotoLibrary PROPERTIES CXX_EXTENSIONS OFF POSITION_INDEPENDENT_CODE ON WINDOWS_EXPORT_ALL_SYMBOLS ON)
target_compile_definitions(iiPhotoLibrary PRIVATE IIPHOTOLIBRARY_BUILDING_LIBRARY)
if(NOT BUILD_SHARED_LIBS)
    target_compile_definitions(iiPhotoLibrary PUBLIC IIPHOTOLIBRARY_STATIC)
endif()
if(APPLE)
    enable_language(OBJCXX)
    target_sources(iiPhotoLibrary PRIVATE src/Platform/PhotoLibraryApple.mm)
    set_source_files_properties(src/Platform/PhotoLibraryApple.mm PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
    set_target_properties(iiPhotoLibrary PROPERTIES OBJCXX_STANDARD 23 OBJCXX_STANDARD_REQUIRED ON)
    target_link_libraries(iiPhotoLibrary PRIVATE "-framework Photos" "-framework Foundation" "-framework UniformTypeIdentifiers")
    if(CMAKE_SYSTEM_NAME STREQUAL "iOS")
        target_link_libraries(iiPhotoLibrary PRIVATE "-framework UIKit")
    else()
        target_link_libraries(iiPhotoLibrary PRIVATE "-framework AppKit")
    endif()
elseif(ANDROID)
    # The no-host factory is deliberately unprivileged. Android applications
    # inject their Activity explicitly through androidPhotoLibrary().
    target_sources(iiPhotoLibrary PRIVATE src/Platform/PhotoLibraryAndroid.cpp src/Platform/PhotoLibraryUnsupported.cpp)
elseif(WIN32)
    target_sources(iiPhotoLibrary PRIVATE src/Platform/PhotoLibraryWindows.cpp)
    target_compile_definitions(iiPhotoLibrary PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    target_link_libraries(iiPhotoLibrary PRIVATE shell32 ole32 gdi32 uuid)
else()
    target_sources(iiPhotoLibrary PRIVATE src/Platform/PhotoLibraryUnsupported.cpp)
endif()


if(BUILD_TESTING AND NOT CMAKE_CROSSCOMPILING)
    add_executable(iiPhotoLibraryStoreTests tests/store.cpp)
    target_link_libraries(iiPhotoLibraryStoreTests PRIVATE iiPhotoLibrary::iiPhotoLibrary iiVisualCodec::Image)
    add_test(NAME iiPhotoLibrary.Store COMMAND iiPhotoLibraryStoreTests "${CMAKE_CURRENT_BINARY_DIR}")
    add_executable(iiPhotoLibraryBridgeTests tests/album_bridge_tests.cpp)
    target_link_libraries(iiPhotoLibraryBridgeTests PRIVATE iiPhotoLibrary::iiPhotoLibrary)
    add_test(NAME iiPhotoLibrary.NativeAlbumSource COMMAND iiPhotoLibraryBridgeTests)
endif()
install(TARGETS iiPhotoLibrary EXPORT iiPhotoLibraryTargets
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR} LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR} FRAMEWORK DESTINATION ${CMAKE_INSTALL_LIBDIR})
install(FILES ${_photo_public_headers} DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/iiPhotoLibrary)
install(DIRECTORY platform/android/src/ DESTINATION ${CMAKE_INSTALL_DATADIR}/iiPhotoLibrary/platform/android/src)
install(TARGETS iiPhotoLibraryAlbums EXPORT iiPhotoLibraryAlbumTargets
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR} LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR} FRAMEWORK DESTINATION ${CMAKE_INSTALL_LIBDIR})
install(FILES ThirdParty/nlohmann/LICENSE.MIT DESTINATION ${CMAKE_INSTALL_DATADIR}/iiPhotoLibrary/licenses/nlohmann-json)
install(DIRECTORY docs/ DESTINATION ${CMAKE_INSTALL_DATADIR}/iiPhotoLibrary/docs)
install(FILES README.md DESTINATION ${CMAKE_INSTALL_DATADIR}/iiPhotoLibrary)
set(package_dir "${CMAKE_INSTALL_LIBDIR}/cmake/iiPhotoLibrary")
install(EXPORT iiPhotoLibraryAlbumTargets NAMESPACE iiPhotoLibrary:: DESTINATION ${package_dir})
export(EXPORT iiPhotoLibraryAlbumTargets NAMESPACE iiPhotoLibrary::)
export(EXPORT iiPhotoLibraryPresentationTargets NAMESPACE iiPhotoLibrary::)
export(EXPORT iiPhotoLibraryTargets NAMESPACE iiPhotoLibrary::)
install(EXPORT iiPhotoLibraryPresentationTargets NAMESPACE iiPhotoLibrary:: DESTINATION ${package_dir})
install(EXPORT iiPhotoLibraryTargets NAMESPACE iiPhotoLibrary:: DESTINATION ${package_dir})
configure_package_config_file(cmake/iiPhotoLibraryConfig.cmake.in
    "${CMAKE_CURRENT_BINARY_DIR}/iiPhotoLibraryConfig.cmake" INSTALL_DESTINATION ${package_dir}
    PATH_VARS CMAKE_INSTALL_DATADIR)
write_basic_package_version_file("${CMAKE_CURRENT_BINARY_DIR}/iiPhotoLibraryConfigVersion.cmake"
    VERSION ${PROJECT_VERSION} COMPATIBILITY SameMajorVersion)
install(FILES "${CMAKE_CURRENT_BINARY_DIR}/iiPhotoLibraryConfig.cmake"
    "${CMAKE_CURRENT_BINARY_DIR}/iiPhotoLibraryConfigVersion.cmake" DESTINATION ${package_dir})

"""Exercise Qt plugin discovery in the real compatibility CMake project.

The temporary packages model discovery only. A separate device SDK build is
needed to verify the actual Qt toolchain and generated archive.
"""

from pathlib import Path
import subprocess
import sys
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]
BRIDGE = ROOT / "src/Presentation/QtCompatibility"
CMAKE = Path(sys.argv[1]) if len(sys.argv) == 2 else None


def package(directory: Path, name: str, body: str, version: str) -> Path:
    """Create an isolated discoverable package; no installed SDK is changed."""
    result = directory / name
    result.mkdir()
    (result / f"{name}Config.cmake").write_text(body, encoding="utf-8")
    (result / f"{name}ConfigVersion.cmake").write_text(
        f'set(PACKAGE_VERSION "{version}")\n'
        'set(PACKAGE_VERSION_COMPATIBLE TRUE)\n', encoding="utf-8")
    return result


class PluginScopeTest(unittest.TestCase):
    """Verify defaults, overrides and the independent parent application."""

    def test_discovery_defaults_are_confined_to_the_standalone_ios_archive(self):
        if CMAKE is None or not CMAKE.is_absolute():
            self.fail("Pass an absolute CMake executable path")
        resources = ROOT / "resources/.state"
        build_root = ROOT / "build"
        resources.mkdir(parents=True, exist_ok=True)
        build_root.mkdir(parents=True, exist_ok=True)
        with tempfile.TemporaryDirectory(prefix="qt-bridge-plugin-input-", dir=resources) as input_dir, \
                tempfile.TemporaryDirectory(prefix="qt-bridge-plugin-build-", dir=build_root) as output_dir:
            source = Path(input_dir)
            output = Path(output_dir)
            photo = package(source, "iiPhotoLibrary", '''
add_library(iiPhotoLibrary::iiPhotoLibrary SHARED IMPORTED)
set_target_properties(iiPhotoLibrary::iiPhotoLibrary PROPERTIES
    IMPORTED_LOCATION "${CMAKE_CURRENT_LIST_DIR}/photo-placeholder")
set(iiPhotoLibrary_Library_FOUND TRUE)
''', "0.1.1")
            (photo / "photo-placeholder").write_bytes(b"")
            presentation = package(source, "iiPhotoLibraryPresentation", '''
add_library(iiPhotoLibrary::Presentation INTERFACE IMPORTED)
''', "0.1.1")
            qt = package(source, "Qt6", '''
foreach(option IN ITEMS QT_SKIP_AUTO_PLUGIN_INCLUSION QT_SKIP_AUTO_QML_PLUGIN_INCLUSION)
    if(DEFINED ${option} AND ${option})
        set(actual ON)
    else()
        set(actual OFF)
    endif()
    if(option STREQUAL "QT_SKIP_AUTO_PLUGIN_INCLUSION")
        set(expected "${TEST_EXPECT_AUTO}")
    else()
        set(expected "${TEST_EXPECT_QML}")
    endif()
    if(NOT actual STREQUAL expected)
        message(FATAL_ERROR "${option} is ${actual}; expected ${expected}")
    endif()
endforeach()
if(NOT TARGET Qt6::Core)
    add_library(Qt6::Core INTERFACE IMPORTED)
endif()
set(Qt6Core_FOUND TRUE)
''', "6.8.3")
            ios_hook = source / "simulate-ios.cmake"
            ios_hook.write_text('set(CMAKE_SYSTEM_NAME "iOS")\n', encoding="utf-8")
            desktop_hook = source / "simulate-desktop.cmake"
            desktop_hook.write_text('set(CMAKE_SYSTEM_NAME "DesktopFixture")\n', encoding="utf-8")
            parent = source / "parent"
            parent.mkdir()
            (parent / "CMakeLists.txt").write_text(f'''cmake_minimum_required(VERSION 3.24)
project(PluginScopeConsumer LANGUAGES CXX)
set(CMAKE_SYSTEM_NAME "iOS")
add_subdirectory([=[{BRIDGE}]=] bridge)
if(QT_SKIP_AUTO_PLUGIN_INCLUSION OR QT_SKIP_AUTO_QML_PLUGIN_INCLUSION)
    message(FATAL_ERROR "The child changed application plugin discovery")
endif()
find_package(Qt6 6.8 CONFIG REQUIRED COMPONENTS Core)
''', encoding="utf-8")

            common = [f"-DiiPhotoLibrary_DIR={photo}",
                      f"-DiiPhotoLibraryPresentation_DIR={presentation}",
                      f"-DQt6_DIR={qt}", "-DBUILD_TESTING=OFF"]
            cases = (
                ("ios-static", BRIDGE, ios_hook, False, "ON", "ON", ()),
                ("ios-explicit", BRIDGE, ios_hook, False, "OFF", "ON",
                 ("-DQT_SKIP_AUTO_PLUGIN_INCLUSION=OFF", "-DQT_SKIP_AUTO_QML_PLUGIN_INCLUSION=ON")),
                ("desktop-static", BRIDGE, desktop_hook, False, "OFF", "OFF", ()),
                ("ios-shared", BRIDGE, ios_hook, True, "OFF", "OFF", ()),
                ("ios-parent", parent, None, False, "OFF", "OFF", ()),
            )
            for name, project, hook, shared, auto, qml, overrides in cases:
                with self.subTest(case=name):
                    args = [str(CMAKE), "-S", str(project), "-B", str(output / name),
                            *common, f"-DBUILD_SHARED_LIBS={'ON' if shared else 'OFF'}",
                            f"-DTEST_EXPECT_AUTO={auto}", f"-DTEST_EXPECT_QML={qml}", *overrides]
                    if hook:
                        args.append(f"-DCMAKE_PROJECT_iiPhotoLibraryQtPresentationBridge_INCLUDE={hook}")
                    result = subprocess.run(args, capture_output=True, text=True, timeout=90)
                    self.assertEqual(result.returncode, 0, result.stdout + result.stderr)


if __name__ == "__main__":
    unittest.main(argv=[sys.argv[0]])

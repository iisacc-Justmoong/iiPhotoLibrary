#----------------------------------------------------------------
# Generated CMake target import file for configuration "Release".
#----------------------------------------------------------------

# Commands may need to know the format version.
set(CMAKE_IMPORT_FILE_VERSION 1)

# Import target "iiPhotoLibrary::QtPresentationBridge" for configuration "Release"
set_property(TARGET iiPhotoLibrary::QtPresentationBridge APPEND PROPERTY IMPORTED_CONFIGURATIONS RELEASE)
set_target_properties(iiPhotoLibrary::QtPresentationBridge PROPERTIES
  IMPORTED_LOCATION_RELEASE "${_IMPORT_PREFIX}/lib/libiiPhotoLibraryQtPresentationBridge.0.1.1.dylib"
  IMPORTED_SONAME_RELEASE "@rpath/libiiPhotoLibraryQtPresentationBridge.0.dylib"
  )

list(APPEND _cmake_import_check_targets iiPhotoLibrary::QtPresentationBridge )
list(APPEND _cmake_import_check_files_for_iiPhotoLibrary::QtPresentationBridge "${_IMPORT_PREFIX}/lib/libiiPhotoLibraryQtPresentationBridge.0.1.1.dylib" )

# Commands beyond this point should not need to know the version.
set(CMAKE_IMPORT_FILE_VERSION)

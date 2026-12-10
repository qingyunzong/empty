#----------------------------------------------------------------
# Generated CMake target import file for configuration "Debug".
#----------------------------------------------------------------

# Commands may need to know the format version.
set(CMAKE_IMPORT_FILE_VERSION 1)

# Import target "ubifs::ubifs_validator" for configuration "Debug"
set_property(TARGET ubifs::ubifs_validator APPEND PROPERTY IMPORTED_CONFIGURATIONS DEBUG)
set_target_properties(ubifs::ubifs_validator PROPERTIES
  IMPORTED_LINK_INTERFACE_LANGUAGES_DEBUG "CXX"
  IMPORTED_LOCATION_DEBUG "${_IMPORT_PREFIX}/lib/libubifs_validator.a"
  )

list(APPEND _cmake_import_check_targets ubifs::ubifs_validator )
list(APPEND _cmake_import_check_files_for_ubifs::ubifs_validator "${_IMPORT_PREFIX}/lib/libubifs_validator.a" )

# Commands beyond this point should not need to know the version.
set(CMAKE_IMPORT_FILE_VERSION)

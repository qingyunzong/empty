#----------------------------------------------------------------
# Generated CMake target import file for configuration "RelWithDebInfo".
#----------------------------------------------------------------

# Commands may need to know the format version.
set(CMAKE_IMPORT_FILE_VERSION 1)

# Import target "sqlite3_recovery::sqlite3_recovery" for configuration "RelWithDebInfo"
set_property(TARGET sqlite3_recovery::sqlite3_recovery APPEND PROPERTY IMPORTED_CONFIGURATIONS RELWITHDEBINFO)
set_target_properties(sqlite3_recovery::sqlite3_recovery PROPERTIES
  IMPORTED_LINK_INTERFACE_LANGUAGES_RELWITHDEBINFO "CXX"
  IMPORTED_LOCATION_RELWITHDEBINFO "${_IMPORT_PREFIX}/lib/libsqlite3_recovery.a"
  )

list(APPEND _cmake_import_check_targets sqlite3_recovery::sqlite3_recovery )
list(APPEND _cmake_import_check_files_for_sqlite3_recovery::sqlite3_recovery "${_IMPORT_PREFIX}/lib/libsqlite3_recovery.a" )

# Commands beyond this point should not need to know the version.
set(CMAKE_IMPORT_FILE_VERSION)

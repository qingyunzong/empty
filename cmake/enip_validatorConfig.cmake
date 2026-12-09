include("${CMAKE_CURRENT_LIST_DIR}/enip_validator_targets.cmake")

if(TARGET enip_validator AND NOT TARGET enip::validator)
    add_library(enip::validator ALIAS enip_validator)
endif()

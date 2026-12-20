# linux specific target definitions

if(NOT FREEBSD)
    # Using newer c++ compilers / features on older distros causes runtime dyn link errors
    list(APPEND SUNSHINE_EXTERNAL_LIBRARIES -static-libgcc)

    if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU" AND CMAKE_CXX_COMPILER_VERSION VERSION_GREATER_EQUAL 15)
        list(APPEND SUNSHINE_EXTERNAL_LIBRARIES stdc++)
    else()
        list(APPEND SUNSHINE_EXTERNAL_LIBRARIES -static-libstdc++)
    endif()
endif()

option(SUNSHINE_USE_FAST_LINKER "Use mold or lld linker if available on Linux" ON)
if(SUNSHINE_USE_FAST_LINKER AND NOT FREEBSD)
    find_program(SUNSHINE_MOLD_LINKER mold)
    find_program(SUNSHINE_LLD_LINKER ld.lld)
    if(SUNSHINE_MOLD_LINKER)
        list(APPEND SUNSHINE_LINK_OPTIONS "-fuse-ld=mold")
        message(STATUS "Using fast linker: mold (${SUNSHINE_MOLD_LINKER})")
    elseif(SUNSHINE_LLD_LINKER)
        list(APPEND SUNSHINE_LINK_OPTIONS "-fuse-ld=lld")
        message(STATUS "Using fast linker: lld (${SUNSHINE_LLD_LINKER})")
    endif()
endif()

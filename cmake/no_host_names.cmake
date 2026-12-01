# SPDX-License-Identifier: MIT
# Copyright (C) 2026 PinPoint Golf
#
# cmake -DROOT=<repo> -P cmake/no_host_names.cmake
#
# Fails when a name from the application this library was taken out of appears anywhere in include/ or src/: the
# library must read as a general-purpose capture buffer. Case-insensitive. The two-line licence header (the
# SPDX line and the copyright line, which names the copyright holder) is the only text exempt.
set(_words pinpoint swing golf witmotion hackmotion shotprocessor cameramanager)
file(GLOB_RECURSE _files "${ROOT}/include/*" "${ROOT}/src/*")
set(_hits "")
foreach(_f IN LISTS _files)
    file(STRINGS "${_f}" _lines)
    foreach(_line IN LISTS _lines)
        if(_line MATCHES "^(//|#) (SPDX-License-Identifier|Copyright)")
            continue()
        endif()
        string(TOLOWER "${_line}" _low)
        foreach(_w IN LISTS _words)
            string(FIND "${_low}" "${_w}" _at)
            if(NOT _at EQUAL -1)
                file(RELATIVE_PATH _rel "${ROOT}" "${_f}")
                list(APPEND _hits "${_rel}: '${_w}' in: ${_line}")
            endif()
        endforeach()
    endforeach()
endforeach()
if(_hits)
    list(JOIN _hits "\n  " _msg)
    message(FATAL_ERROR "no_host_names: host names in the library:\n  ${_msg}")
endif()
list(LENGTH _files _count)
message(STATUS "no_host_names: ${_count} files clean")

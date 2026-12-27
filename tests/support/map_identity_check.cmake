# Runs cmake/map_identity.cmake on a fixture executable whose SHA-256 is known
# and checks the sidecar it writes.
#
#   cmake -DSCRIPT=<map_identity.cmake> -DWORK=<this test's folder> -P map_identity_check.cmake
#
# WORK is this test's own folder under the build tree; only the three named files
# in it are written and removed. Two runs of this test in one build tree at once
# share those files, so run it once at a time.

set(_files "${WORK}/fixture.exe" "${WORK}/fixture.map" "${WORK}/fixture.map.identity")
file(MAKE_DIRECTORY "${WORK}")
file(REMOVE ${_files})
# No newline: file(WRITE) writes text mode, so a newline would be CRLF on Windows.
file(WRITE "${WORK}/fixture.exe" "map identity fixture")
file(WRITE "${WORK}/fixture.map" "map\n")
execute_process(
    COMMAND ${CMAKE_COMMAND} "-DEXE=${WORK}/fixture.exe" "-DMAP=${WORK}/fixture.map" -P "${SCRIPT}"
    RESULT_VARIABLE _result)
if(NOT _result EQUAL 0)
    message(FATAL_ERROR "map_identity.cmake failed: ${_result}")
endif()
file(READ "${WORK}/fixture.map.identity" _text)
string(REPLACE "\r\n" "\n" _text "${_text}")
set(_expected "exe=fixture.exe\nexe_sha256=FA5B5F0DB039C5B8F93AF83137B3E019FE51FCD7426C1FDCC8A3FF1DE408B5D9\nexe_bytes=20\nmap=fixture.map\n")
if(NOT _text STREQUAL _expected)
    message(FATAL_ERROR "unexpected sidecar:\n${_text}")
endif()
file(REMOVE ${_files})
message(STATUS "map identity sidecar names the executable's SHA-256 and size")

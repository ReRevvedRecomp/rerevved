# Writes MAP.identity beside the linker map: the executable's SHA-256 and size,
# so a run that recorded the executable's hash can tell whether this map is
# the one that names its offsets.
#
#   cmake -DEXE=<executable> -DMAP=<linker map> -P map_identity.cmake

if(NOT EXE OR NOT MAP)
    message(FATAL_ERROR "map_identity.cmake needs EXE and MAP")
endif()
file(SHA256 "${EXE}" _hash)
string(TOUPPER "${_hash}" _hash)
file(SIZE "${EXE}" _bytes)
get_filename_component(_exe_name "${EXE}" NAME)
get_filename_component(_map_name "${MAP}" NAME)
file(WRITE "${MAP}.identity"
    "exe=${_exe_name}\nexe_sha256=${_hash}\nexe_bytes=${_bytes}\nmap=${_map_name}\n")

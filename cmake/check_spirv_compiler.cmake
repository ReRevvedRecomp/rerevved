# Checks the SPIR-V shader compiler: run with cmake -P at configure time and before every
# SPIR-V shader rule, so a compiler or dxcompiler.dll replaced after configure is rechecked.
#
#   -DCOMPILER=<dxc.exe> -DDLL=<dxcompiler.dll> [-DCOMPILER_SHA256=<hex>] [-DDLL_SHA256=<hex>]
#
# The compiler must report DXC 1.8.2407.7. A pin that is given at all must be a 64-digit
# hex SHA-256 and must match; an empty pin is no pin, any other value is an error.

foreach(_file IN ITEMS COMPILER DLL)
    if(NOT EXISTS "${${_file}}")
        message(FATAL_ERROR "The SPIR-V compiler's ${_file} does not exist: ${${_file}}")
    endif()
endforeach()

execute_process(COMMAND "${COMPILER}" --version
    OUTPUT_VARIABLE _out ERROR_VARIABLE _err RESULT_VARIABLE _result)
if(NOT _result EQUAL 0 OR NOT "${_out}${_err}" MATCHES "(^|[^0-9.])1\\.8\\.2407\\.7 ")
    message(FATAL_ERROR "The SPIR-V compiler must be DXC 1.8.2407.7 (reported: ${_out}${_err})")
endif()

foreach(_pin IN ITEMS "COMPILER;COMPILER_SHA256" "DLL;DLL_SHA256")
    list(GET _pin 0 _pin_file)
    list(GET _pin 1 _pin_variable)
    set(_want "${${_pin_variable}}")
    if(_want STREQUAL "")
        continue()
    endif()
    if(NOT _want MATCHES "^[0-9A-Fa-f]+$")
        message(FATAL_ERROR "${_pin_variable} must be a 64-digit hex SHA-256 or empty, not '${_want}'")
    endif()
    string(LENGTH "${_want}" _length)
    if(NOT _length EQUAL 64)
        message(FATAL_ERROR "${_pin_variable} must be a 64-digit hex SHA-256 or empty, not '${_want}'")
    endif()
    file(SHA256 "${${_pin_file}}" _have)
    string(TOLOWER "${_want}" _want)
    if(NOT _have STREQUAL _want)
        message(FATAL_ERROR "${${_pin_file}} has SHA-256 ${_have}, ${_pin_variable} expects ${_want}")
    endif()
endforeach()

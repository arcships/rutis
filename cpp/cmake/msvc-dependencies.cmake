# Ninja compares the /showIncludes prefix byte for byte. CMake can decode
# UTF-8 diagnostics with the system ANSI code page on a localized machine.
# This silently loses all header dependencies, even in a successful build.
if(NOT CMAKE_GENERATOR MATCHES "^Ninja" OR NOT CMAKE_CXX_COMPILER_ID STREQUAL "MSVC")
  return()
endif()

function(rutis_show_includes)
  set(probe "${CMAKE_CURRENT_BINARY_DIR}/CMakeFiles/rutis-includes")
  file(MAKE_DIRECTORY "${probe}")
  file(WRITE "${probe}/rutis_probe.hpp" "\n")
  file(WRITE "${probe}/probe.cpp" "#include \"rutis_probe.hpp\"\n")
  execute_process(
    COMMAND "${CMAKE_CXX_COMPILER}" /nologo /Zs /showIncludes probe.cpp
    WORKING_DIRECTORY "${probe}" ENCODING NONE
    RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE errors)
  if(NOT status EQUAL 0 OR NOT output MATCHES "(^|\n)([^:\r\n]+:[^:\r\n]+:?[ \t]+)([A-Za-z]:[/\\\\]|[.][/\\\\]|/)[^\r\n]*rutis_probe[.]hpp")
    message(FATAL_ERROR "Cannot detect the MSVC /showIncludes prefix for Ninja. Use the Visual Studio generator.\n${output}\n${errors}")
  endif()
  set(prefix "${CMAKE_MATCH_2}")
  if(NOT prefix STREQUAL CMAKE_CL_SHOWINCLUDES_PREFIX)
    message(STATUS "Preserving native MSVC /showIncludes bytes for Ninja")
    set(CMAKE_CL_SHOWINCLUDES_PREFIX "${prefix}" PARENT_SCOPE)
    # Invalidate existing compiler commands that recorded no dependencies.
    add_compile_definitions(RUTIS_MSVC_NATIVE_INCLUDES=1)
  endif()
endfunction()
rutis_show_includes()

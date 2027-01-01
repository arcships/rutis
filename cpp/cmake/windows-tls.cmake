# Collect only OpenSSL DLLs actually imported by this binary. In particular
# a static OpenSSL build must not pick up another SDK from PATH.
cmake_minimum_required(VERSION 3.22)
if(POLICY CMP0207)
  cmake_policy(SET CMP0207 NEW)
endif()
file(GET_RUNTIME_DEPENDENCIES LIBRARIES "${binary}"
  RESOLVED_DEPENDENCIES_VAR libraries UNRESOLVED_DEPENDENCIES_VAR missing
  PRE_INCLUDE_REGEXES "^[Ll][Ii][Bb](ssl|crypto|eay)[^/]*[.]dll$" "^ssleay32[.]dll$"
  PRE_EXCLUDE_REGEXES ".*"
  DIRECTORIES "${location}")
if(missing)
  message(FATAL_ERROR "Missing Windows OpenSSL DLLs: ${missing}. Set RUTIS_OPENSSL_BIN to the directory from this OpenSSL build.")
endif()
get_filename_component(folder "${binary}" DIRECTORY)
file(WRITE "${binary}.tls" "")
foreach(dll IN LISTS libraries)
  get_filename_component(name "${dll}" NAME)
  if(EXISTS "${location}/${name}")
    set(dll "${location}/${name}")
  endif()
  file(COPY_FILE "${dll}" "${folder}/${name}" ONLY_IF_DIFFERENT)
  file(APPEND "${binary}.tls" "${folder}/${name}\n")
endforeach()

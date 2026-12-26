cmake_minimum_required(VERSION 3.16)

# A directory may expose individual headers only. Where an umbrella exists,
# keep dependencies pointing from the umbrella to its members.
set(root "${CMAKE_CURRENT_LIST_DIR}/xpp")

function(read_header name output)
  file(READ "${root}/${name}" contents)
  string(REGEX REPLACE "/\\*([^*]|\\*+[^*/])*\\*+/|//[^\n]*" "" contents "${contents}")
  set(${output} "${contents}" PARENT_SCOPE)
endfunction()

file(GLOB_RECURSE headers RELATIVE "${root}" "${root}/*.h")
foreach(header IN LISTS headers)
  string(REGEX REPLACE "[.]h$" "" module "${header}")
  if(NOT IS_DIRECTORY "${root}/${module}")
    continue()
  endif()

  read_header("${header}" source)
  if(NOT source MATCHES "(^|\n)[ \t]*#include[ \t]+<xpp/${module}/")
    message(SEND_ERROR "xpp/${header} must export a header from xpp/${module}/")
  endif()
  # Preserve C++ semicolons when splitting the source into a CMake list.
  string(REPLACE ";" "\\;" source "${source}")
  string(REGEX MATCHALL "[^\n\r]+" lines "${source}")
  foreach(line IN LISTS lines)
    string(STRIP "${line}" line)
    if(line STREQUAL "" OR line MATCHES "^#include[ \t]+<xpp/[^>]+[.]h>$"
       OR line MATCHES "^#define[ \t]+XPP_[A-Z0-9_]+_H_?$"
       OR line MATCHES "^#(if|ifdef|ifndef|elif)[ \t]+" OR line MATCHES "^#(else|endif)$")
      continue()
    endif()
    message(SEND_ERROR "Move code from xpp/${header} into xpp/${module}/\n  ${line}")
    break()
  endforeach()

  file(GLOB_RECURSE members RELATIVE "${root}" "${root}/${module}/*.h")
  foreach(member IN LISTS members)
    read_header("${member}" source)
    get_filename_component(dir "${root}/${member}" DIRECTORY)
    file(RELATIVE_PATH relative "${dir}" "${root}/${header}")
    string(REPLACE "." "[.]" parent "(xpp/${header}|${relative})")
    if(source MATCHES "(^|\n)[ \t]*#[ \t]*include[ \t]*[<\"]${parent}[>\"]")
      message(SEND_ERROR "xpp/${member} includes its own umbrella xpp/${header}")
    endif()
  endforeach()
endforeach()

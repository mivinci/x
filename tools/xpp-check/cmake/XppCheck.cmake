# xpp_check_target(<target> [ENTRIES <name>...] [ALLOW_NO_ENTRIES])
#
# Runs xpp-check on the C++ sources of <target>, with that target's own compile
# commands, before the target is compiled. A failed check stops the target.
#
# The checker is XPP_CHECK_EXECUTABLE if set, otherwise the xpp-check target.
include_guard(GLOBAL)

function(xpp_check_target target)
  cmake_parse_arguments(PARSE_ARGV 1 arg "ALLOW_NO_ENTRIES" "" "ENTRIES")
  if(arg_UNPARSED_ARGUMENTS)
    message(FATAL_ERROR "xpp_check_target: unknown arguments: ${arg_UNPARSED_ARGUMENTS}")
  endif()
  if(NOT CMAKE_GENERATOR MATCHES "Ninja|Makefiles")
    message(FATAL_ERROR "xpp_check_target needs compile_commands.json (Ninja or Makefiles)")
  endif()
  get_target_property(_type ${target} TYPE)
  if(_type STREQUAL "INTERFACE_LIBRARY")
    message(FATAL_ERROR "xpp_check_target: ${target} compiles nothing")
  endif()

  if(XPP_CHECK_EXECUTABLE)
    set(_checker "${XPP_CHECK_EXECUTABLE}")
  elseif(TARGET xpp-check)
    set(_checker "$<TARGET_FILE:xpp-check>")
  else()
    message(FATAL_ERROR "xpp_check_target: xpp-check is missing; set XPP_CHECK_EXECUTABLE")
  endif()

  # Resolve trusted headers from the SDK the target actually uses.
  if(TARGET xpp::core)
    get_target_property(_imported xpp::core IMPORTED)
  endif()
  if(_imported)
    get_target_property(_xpp xpp::core INTERFACE_INCLUDE_DIRECTORIES)
    list(GET _xpp 0 _xpp)
  else()
    get_filename_component(_xpp "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../../../libxpp" ABSOLUTE)
  endif()
  set(_args "--xpp-include=${_xpp}")
  foreach(_entry IN LISTS arg_ENTRIES)
    list(APPEND _args "--entry=${_entry}")
  endforeach()
  if(arg_ALLOW_NO_ENTRIES)
    list(APPEND _args --allow-no-entries)
  endif()

  set_property(TARGET ${target} PROPERTY EXPORT_COMPILE_COMMANDS ON)
  get_target_property(_source_dir ${target} SOURCE_DIR)
  add_custom_target(xpp_check_${target}
    COMMAND "${_checker}" -p "${CMAKE_BINARY_DIR}"
            "--output-filter=CMakeFiles/${target}.dir/" ${_args}
            "$<TARGET_PROPERTY:${target},SOURCES>"
    WORKING_DIRECTORY "${_source_dir}"
    COMMENT "xpp-check ${target}"
    COMMAND_EXPAND_LISTS
    VERBATIM)
  if(TARGET xpp-check AND NOT XPP_CHECK_EXECUTABLE)
    add_dependencies(xpp_check_${target} xpp-check)
  endif()
  add_dependencies(${target} xpp_check_${target})
endfunction()

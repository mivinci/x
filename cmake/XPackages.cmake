# One relocatable SDK per version. Other builds contribute install trees.
foreach(dir IN ITEMS BINDIR LIBDIR LIBEXECDIR INCLUDEDIR DATADIR)
  if(IS_ABSOLUTE "${CMAKE_INSTALL_${dir}}")
    message(STATUS "The SDK archive requires a relative CMAKE_INSTALL_${dir}")
    return()
  endif()
endforeach()

set(X_PACKAGE_PREFIXES "" CACHE STRING "Additional SDK install prefixes for this release")
set(_x_stem "xpp-${PROJECT_VERSION}")
set(_x_stage "${CMAKE_CURRENT_BINARY_DIR}/CMakeFiles/x-package")
set(_x_output "${CMAKE_CURRENT_BINARY_DIR}/packages")
if(TARGET xpp-check)
  list(APPEND _x_binaries xpp-check)
endif()

add_custom_target(x_package
  COMMAND "${CMAKE_COMMAND}" -E remove_directory "${_x_stage}/${_x_stem}"
  COMMAND "${CMAKE_COMMAND}" -E make_directory "${_x_output}"
  COMMAND "${CMAKE_COMMAND}" --install "${CMAKE_CURRENT_BINARY_DIR}"
          --prefix "${_x_stage}/${_x_stem}" --config "$<CONFIG>"
  COMMAND "${CMAKE_COMMAND}" "-Ddestination=${_x_stage}/${_x_stem}"
          "-Dprefixes=${X_PACKAGE_PREFIXES}" "-Dconfig_dir=${_x_config_dir}"
          -P "${CMAKE_CURRENT_LIST_DIR}/XMerge.cmake"
  COMMAND "${CMAKE_COMMAND}" -E chdir "${_x_stage}"
          "${CMAKE_COMMAND}" -E tar czf "${_x_stem}.tar.gz" --format=gnutar "${_x_stem}"
  COMMAND "${CMAKE_COMMAND}" -E rename "${_x_stage}/${_x_stem}.tar.gz"
          "${_x_output}/${_x_stem}.tar.gz"
  BYPRODUCTS "${_x_output}/${_x_stem}.tar.gz"
  DEPENDS ${_x_binaries}
  COMMENT "Packaging ${_x_stem}"
  VERBATIM)

# Existing automation can build the same archive with the plural target.
add_custom_target(x_packages)
add_dependencies(x_packages x_package)

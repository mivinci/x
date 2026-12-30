cmake_minimum_required(VERSION 3.16)

# A release shares its headers and package metadata. Reject conflicts before
# publishing the archive, including different SDK versions or build policies.
foreach(prefix IN LISTS prefixes)
  if(NOT IS_ABSOLUTE "${prefix}" OR NOT EXISTS "${prefix}/${config_dir}/xConfig.cmake")
    message(FATAL_ERROR "Expected an absolute SDK install prefix, got '${prefix}'")
  endif()

  file(GLOB_RECURSE entries RELATIVE "${prefix}" "${prefix}/*")
  foreach(entry IN LISTS entries)
    if(EXISTS "${destination}/${entry}")
      file(SHA256 "${prefix}/${entry}" incoming)
      file(SHA256 "${destination}/${entry}" existing)
      if(NOT incoming STREQUAL existing)
        message(FATAL_ERROR "Conflicting SDK file '${entry}' from '${prefix}'")
      endif()
    endif()
  endforeach()
  file(COPY "${prefix}/" DESTINATION "${destination}")
endforeach()

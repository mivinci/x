include(CMakePackageConfigHelpers)

set(_x_config_dir "${CMAKE_INSTALL_LIBDIR}/cmake/x")
set(_x_include "${CMAKE_INSTALL_INCLUDEDIR}")
_x_target_platform(_x_platform)
string(TOLOWER "${X_LIB_TYPE}" _x_linkage)
set(_x_variant "${_x_platform}/${_x_linkage}")
set(_x_library_dir "${CMAKE_INSTALL_LIBDIR}/${_x_variant}")
if(TARGET x)
  set(_x_variant_dir "${_x_config_dir}/${_x_variant}")
  # A subsequent find_package call must use the same libraries as x::base.
  set_property(TARGET xbase PROPERTY X_SDK_LINKAGE "${_x_linkage}")
  set_property(TARGET xbase APPEND PROPERTY EXPORT_PROPERTIES X_SDK_LINKAGE)
else()
  set(_x_variant_dir "${_x_config_dir}")
endif()
set(_x_binaries)
set(_x_dependencies "")

# Export each target separately. A consumer of one component should only
# discover the external packages required by its own link interface.
foreach(name IN LISTS _x_selected)
  if(TARGET x${name} AND name IN_LIST _x_native)
    set(target x${name})
    list(APPEND _x_binaries ${target})
    install(TARGETS ${target} EXPORT x-${name}
      ARCHIVE DESTINATION "${_x_library_dir}" COMPONENT native
      LIBRARY DESTINATION "${_x_library_dir}" COMPONENT native
      RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}/${_x_variant}" COMPONENT native)
    install(EXPORT x-${name} NAMESPACE x:: DESTINATION "${_x_variant_dir}" COMPONENT native)
    # Static libraries propagate private dependencies as LINK_ONLY entries.
    get_target_property(links ${target} INTERFACE_LINK_LIBRARIES)
    string(REGEX MATCHALL "[A-Za-z0-9_]+::[A-Za-z0-9_]+" external "${links}")
    if(external)
      list(REMOVE_DUPLICATES external)
      string(APPEND _x_dependencies "set(_x_external_${name} \"${external}\")\n")
    endif()

    if(name STREQUAL "ice")
      install(FILES libx/x/rtc/ice.h DESTINATION "${_x_include}/x/rtc" COMPONENT native)
    elseif(name STREQUAL "rtc")
      install(FILES libx/x/rtc/peer_connection.h DESTINATION "${_x_include}/x/rtc" COMPONENT native)
    else()
      install(DIRECTORY "libx/x/${name}" DESTINATION "${_x_include}/x" COMPONENT native
        FILES_MATCHING PATTERN "*.h" PATTERN "*_private.h" EXCLUDE
        PATTERN "*test*.h" EXCLUDE PATTERN "webtransport.h" EXCLUDE)
    endif()
  endif()

  if(TARGET xpp::${name})
    get_target_property(target xpp::${name} ALIASED_TARGET)
    if(name IN_LIST _x_portable)
      set(group headers)
      set(config_dir "${_x_config_dir}")
    else()
      set(group bindings)
      set(config_dir "${_x_variant_dir}")
    endif()
    install(TARGETS ${target} EXPORT xpp-${name} COMPONENT ${group})
    install(EXPORT xpp-${name} NAMESPACE xpp:: DESTINATION "${config_dir}" COMPONENT ${group})
  endif()
endforeach()

if(TARGET x)
  # Each library variant carries its own ABI flags and external dependencies.
  file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/xNative.cmake"
    "set(_x_tracing ${X_TRACING})\n"
    "set(_x_http3 ${X_HTTP3})\n"
    "set(_x_pointer_size ${CMAKE_SIZEOF_VOID_P})\n"
    "${_x_dependencies}")
  install(FILES "${CMAKE_CURRENT_BINARY_DIR}/xNative.cmake"
    DESTINATION "${_x_variant_dir}" COMPONENT native)
  install(TARGETS x EXPORT x-all COMPONENT native)
  install(EXPORT x-all NAMESPACE x:: DESTINATION "${_x_variant_dir}" COMPONENT native)
  if(X_SIMULATION)
    install(DIRECTORY libx/x/sim DESTINATION "${_x_include}/x" COMPONENT native
      FILES_MATCHING PATTERN "*.h" PATTERN "*_private.h" EXCLUDE)
  endif()
  if(X_WEBTRANSPORT)
    install(FILES libx/x/http/webtransport.h DESTINATION "${_x_include}/x/http" COMPONENT native)
  endif()
  if(TARGET xquic AND NOT TARGET xnet)
    install(FILES libx/x/net/tls.h DESTINATION "${_x_include}/x/net" COMPONENT native)
  endif()
  if(TARGET xpg OR TARGET xsqlite OR TARGET xmysql)
    install(FILES libx/x/sql/driver.h DESTINATION "${_x_include}/x/sql" COMPONENT native)
  endif()
endif()

if(TARGET xpp)
  install(TARGETS xpp_test xpp_test_main EXPORT xpp-core COMPONENT headers)
  install(FILES libxpp/tests/main.cpp DESTINATION "${CMAKE_INSTALL_DATADIR}/xpp"
    RENAME test_main.cpp COMPONENT headers)
  install(FILES libxpp/xpp/test.h libxpp/xpp/random_index.h DESTINATION "${_x_include}/xpp" COMPONENT headers)
  install(FILES
    libxpp/xpp/test/assertion.h libxpp/xpp/test/case.h libxpp/xpp/test/platform.h
    libxpp/xpp/test/prefixed.h libxpp/xpp/test/registration.h libxpp/xpp/test/runner.h
    libxpp/xpp/test/short.h DESTINATION "${_x_include}/xpp/test" COMPONENT headers)
  install(TARGETS xpp EXPORT xpp-all COMPONENT bindings)
  install(EXPORT xpp-all NAMESPACE xpp:: DESTINATION "${_x_variant_dir}" COMPONENT bindings)
  list(TRANSFORM _x_core_headers PREPEND "libxpp/xpp/" OUTPUT_VARIABLE headers)
  install(FILES libxpp/xpp/core.h ${headers} DESTINATION "${_x_include}/xpp" COMPONENT headers)
endif()
if(TARGET xpp::serde)
  install(DIRECTORY libxpp/xpp/serde DESTINATION "${_x_include}/xpp" COMPONENT headers
    FILES_MATCHING PATTERN "*.h" PATTERN "json.h" EXCLUDE)
endif()

function(xpp_install_headers)
  foreach(path IN LISTS ARGN)
    get_filename_component(parent "${path}" DIRECTORY)
    set(dest "${_x_include}/xpp/${parent}")
    if(IS_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/libxpp/xpp/${path}")
      install(DIRECTORY "libxpp/xpp/${path}" DESTINATION "${dest}" COMPONENT bindings
        FILES_MATCHING PATTERN "*.h" PATTERN "test_helper*.h" EXCLUDE
        PATTERN "length_delimited.h" EXCLUDE)
    else()
      install(FILES "libxpp/xpp/${path}" DESTINATION "${dest}" COMPONENT bindings)
    endif()
  endforeach()
endfunction()

if(TARGET xpp::runtime)
  xpp_install_headers(cli.h cli event.h fiber.h io process.h process promise.h promise
    runtime.h runtime scheduler.h select.h service.h service stream.h stream sync sys
    task.h task timer.h test/async.h test/runtime.h)
  if(X_SIMULATION)
    xpp_install_headers(test/simulation.h test/simulation)
  endif()
  install(DIRECTORY libxpp/xpp/tracing DESTINATION "${_x_include}/xpp" COMPONENT bindings
    FILES_MATCHING PATTERN "*.h" PATTERN "otlp*.h" EXCLUDE
    PATTERN "flight_recorder.h" EXCLUDE PATTERN "writer.h" EXCLUDE
    PATTERN "perfetto.h" EXCLUDE PATTERN "output.h" EXCLUDE)
endif()
if(TARGET xpp::tracing)
  if(NOT TARGET xtrace)
    # The disabled Flight Recorder API still exposes snapshot and statistics types.
    install(FILES libx/x/trace/tracer.h libx/x/trace/flight_recorder.h
      DESTINATION "${_x_include}/x/trace" COMPONENT bindings)
  endif()
  xpp_install_headers(tracing.h tracing/flight_recorder.h tracing/writer.h
    tracing/perfetto.h tracing/output.h)
endif()
if(TARGET xpp::otlp)
  xpp_install_headers(tracing/otlp.h tracing/otlp_http.h tracing/otlp_proto.h)
endif()
if(TARGET xpp::net)
  xpp_install_headers(net io/length_delimited.h)
endif()
if(TARGET xpp::ice)
  xpp_install_headers(rtc/ice_transport.h rtc/driver.h rtc/driver_io.h rtc/inbox.h rtc/types.h)
endif()
if(TARGET xpp::rtc)
  xpp_install_headers(rtc.h rtc/peer_connection.h rtc/data_channel.h rtc/peer_session.h
                      rtc/peer_wait.h rtc/message.h rtc/signal.h)
endif()
if(TARGET xpp::fs)
  xpp_install_headers(fs)
endif()
if(TARGET xpp::json)
  xpp_install_headers(serde/json.h)
endif()
if(TARGET xpp::http)
  xpp_install_headers(http sse sse.h ws ws.h)
endif()
if(TARGET xpp::bt)
  install(DIRECTORY libxpp/xpp/bt DESTINATION "${_x_include}/xpp" COMPONENT bindings
    FILES_MATCHING PATTERN "*.h" PATTERN "test_helper*.h" EXCLUDE
    PATTERN "utp.h" EXCLUDE PATTERN "webtorrent.h" EXCLUDE)
  xpp_install_headers(bt.h)
  if(TARGET xpp::utp)
    xpp_install_headers(bt/utp.h)
  endif()
  if(TARGET xpp::rtc AND TARGET xpp::json)
    xpp_install_headers(bt/webtorrent.h)
  endif()
endif()
foreach(name IN ITEMS grpc quic webtransport)
  if(TARGET xpp::${name})
    xpp_install_headers(${name} ${name}.h)
  endif()
endforeach()
if(TARGET xpp::quic AND NOT TARGET xpp::http)
  xpp_install_headers(http/callback.h)
endif()
if(TARGET xpp::quic AND NOT TARGET xpp::net)
  xpp_install_headers(net/addr.h net/tls.h)
endif()
if(TARGET xpp::sql)
  xpp_install_headers(sql.h)
  install(DIRECTORY libxpp/xpp/sql DESTINATION "${_x_include}/xpp" COMPONENT bindings
    FILES_MATCHING PATTERN "*.h" PATTERN "postgres.h" EXCLUDE
    PATTERN "sqlite.h" EXCLUDE PATTERN "mysql.h" EXCLUDE)
  if(NOT (TARGET xpg OR TARGET xsqlite OR TARGET xmysql))
    install(FILES libx/x/sql/driver.h DESTINATION "${_x_include}/x/sql" COMPONENT bindings)
  endif()
  if(TARGET xpg)
    xpp_install_headers(sql/postgres.h)
  endif()
  if(TARGET xsqlite)
    xpp_install_headers(sql/sqlite.h)
  endif()
  if(TARGET xmysql)
    xpp_install_headers(sql/mysql.h)
  endif()
endif()

configure_package_config_file(cmake/xConfig.cmake.in "${CMAKE_CURRENT_BINARY_DIR}/xConfig.cmake"
  INSTALL_DESTINATION "${_x_config_dir}")
write_basic_package_version_file("${CMAKE_CURRENT_BINARY_DIR}/xConfigVersion.cmake"
  VERSION "${PROJECT_VERSION}" COMPATIBILITY SameMinorVersion ARCH_INDEPENDENT)
install(FILES "${CMAKE_CURRENT_BINARY_DIR}/xConfig.cmake"
              "${CMAKE_CURRENT_BINARY_DIR}/xConfigVersion.cmake" cmake/XComponents.cmake
        DESTINATION "${_x_config_dir}" COMPONENT metadata)
if(TARGET x AND X_BUILD_STATIC)
  install(FILES cmake/FindLlhttp.cmake cmake/FindNghttp2.cmake cmake/FindMbedTLS.cmake
    DESTINATION "${_x_config_dir}/modules" COMPONENT native)
endif()
install(FILES LICENSE DESTINATION "${CMAKE_INSTALL_DATADIR}/licenses/x" COMPONENT metadata)

if(TARGET xpp-check)
  install(TARGETS xpp-check RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}/${_x_platform}" COMPONENT tools)
  install(FILES tools/xpp-check/include/xpp_check/annotations.h
    DESTINATION "${_x_include}/xpp_check" COMPONENT tools)
  install(FILES tools/xpp-check/cmake/XppCheck.cmake DESTINATION "${_x_config_dir}" COMPONENT tools)
endif()
set(_x_tools "${CMAKE_INSTALL_LIBEXECDIR}/xpp")
if(TARGET xpp::serde OR TARGET xpp-check)
  install(PROGRAMS tools/protoc-gen-xpp/protoc-gen-xpp
    DESTINATION "${_x_tools}/protoc-gen-xpp" COMPONENT tools)
  install(FILES tools/protoc-gen-xpp/messages.py tools/protoc-gen-xpp/services.py
    DESTINATION "${_x_tools}/protoc-gen-xpp" COMPONENT tools)
endif()
if((X_TRACING AND TARGET xpp::tracing) OR TARGET xpp-check)
  install(PROGRAMS tools/flight-recorder/report.py
    DESTINATION "${_x_tools}/flight-recorder" COMPONENT tools)
  install(FILES tools/flight-recorder/report.html
    DESTINATION "${_x_tools}/flight-recorder" COMPONENT tools)
endif()

if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
  include(cmake/XPackages.cmake)
endif()

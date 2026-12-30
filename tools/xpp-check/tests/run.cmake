cmake_minimum_required(VERSION 3.20)
# Build through xpp_check_target. A location-sensitive expectation refers to
# the line immediately following the comment, so formatting can move both.
get_filename_component(ROOT "${TESTS}/../../.." ABSOLUTE)
execute_process(COMMAND "${CMAKE_COMMAND}" -S "${TESTS}" -B "${WORK}" -G "${GENERATOR}"
  "-DCMAKE_CXX_COMPILER=${CXX}" "-DXPP_ROOT=${ROOT}" "-DXPP_CHECK_EXECUTABLE=${CHECKER}"
  COMMAND_ERROR_IS_FATAL ANY OUTPUT_QUIET)
# A negative case must fail before it produces an object, even on a rerun.
execute_process(COMMAND "${CMAKE_COMMAND}" --build "${WORK}" --target clean
  COMMAND_ERROR_IS_FATAL ANY OUTPUT_QUIET)

file(GLOB cases "${TESTS}/cases/*.cpp")
set(failures 0)
foreach(case ${cases})
  get_filename_component(name "${case}" NAME_WE)
  execute_process(COMMAND "${CMAKE_COMMAND}" --build "${WORK}" --target "${name}"
    RESULT_VARIABLE status OUTPUT_VARIABLE out ERROR_VARIABLE err)
  set(output "${out}${err}")
  string(REGEX REPLACE "([.]cpp:[0-9]+:)[0-9]+: (error|note): " "\\1\\2: " diagnostics "${output}")
  file(STRINGS "${case}" source)
  file(GLOB_RECURSE objects "${WORK}/CMakeFiles/${name}.dir/*.o")
  set(problem "case has no expectation")
  set(line_number 0)
  foreach(line IN LISTS source)
    math(EXPR line_number "${line_number} + 1")
    if(line MATCHES "^// expect: (.+)")
      set(text "${CMAKE_MATCH_1}")
    elseif(line MATCHES "^[ ]*// expect-(error|note): (.+)")
      math(EXPR next_line "${line_number} + 1")
      set(text "${name}.cpp:${next_line}:${CMAKE_MATCH_1}: ${CMAKE_MATCH_2}")
    else()
      continue()
    endif()
    set(problem "")
    if(text STREQUAL "pass")
      if(NOT status EQUAL 0 OR NOT objects)
        set(problem "expected the build to succeed")
      endif()
    else()
      string(FIND "${diagnostics}" "${text}" at)
      if(status EQUAL 0 OR objects)
        set(problem "expected the build to fail without an object file")
      elseif(at EQUAL -1)
        set(problem "missing diagnostic: ${text}")
      endif()
    endif()
    if(problem)
      break()
    endif()
  endforeach()
  if(problem)
    math(EXPR failures "${failures} + 1")
    message("FAIL ${name}: ${problem}\n${output}")
  else()
    message("ok   ${name}")
  endif()
endforeach()

# The database must hold the target's own command: no guessing from neighbours.
file(WRITE "${WORK}/stray.cpp" "int main() {}\n")
execute_process(COMMAND "${CHECKER}" --xpp-include=${ROOT}/libxpp -p "${WORK}" "${WORK}/stray.cpp"
  RESULT_VARIABLE status ERROR_VARIABLE err)
if(NOT status EQUAL 2 OR NOT err MATCHES "no compile command")
  math(EXPR failures "${failures} + 1")
  message("FAIL missing compile command: ${status} ${err}")
endif()
execute_process(COMMAND "${CHECKER}" -p "${WORK}/nowhere" "${WORK}/stray.cpp"
  RESULT_VARIABLE status ERROR_QUIET)
if(NOT status EQUAL 2)
  math(EXPR failures "${failures} + 1")
  message("FAIL missing database: ${status}")
endif()

# The two commands would be identical if joined with spaces. The target scan
# must skip the explicit source and still check the second command exactly once.
set(db "${WORK}/argument boundaries")
file(WRITE "${db}/first/work.cpp" "int first;\n")
file(WRITE "${db}/second/work.cpp" [=[
  template <class F> void submit(F) {}
  void second() { submit([] {}); }
]=])
string(CONFIGURE [=[
  [
    {"directory":"@db@/first", "file":"work.cpp",
     "arguments":["@CXX@", "-DX=1 -DY=2", "-c", "work.cpp", "-o", "checked.o"]},
    {"directory":"@db@/second", "file":"work.cpp",
     "arguments":["@CXX@", "-DX=1", "-DY=2", "-c", "work.cpp", "-o", "checked.o"]}
  ]
]=] commands @ONLY)
file(WRITE "${db}/compile_commands.json" "${commands}")
execute_process(COMMAND "${CHECKER}" --xpp-include=${ROOT}/libxpp -p "${db}"
  --entry=submit --output-filter=checked.o "${db}/first/work.cpp"
  RESULT_VARIABLE status OUTPUT_VARIABLE out ERROR_VARIABLE err)
if(NOT status EQUAL 0 OR NOT out MATCHES "1 submission[(]s[)].*in 2 file[(]s[)] passed")
  math(EXPR failures "${failures} + 1")
  message("FAIL argument boundaries: ${status} ${out} ${err}")
endif()

list(LENGTH cases total)
if(failures)
  message(FATAL_ERROR "${failures} failure(s), ${total} cases")
endif()
message("all ${total} cases and database checks passed")

# Sets CHITRA_GIT_COMMIT, the short commit of the source tree, or "" when it isn't known.
# A checkout asks git. A source export has no .git: `git archive` wrote the commit into
# share/commit instead (.gitattributes), and a newer export rewrites the file, which
# configures again so a kept build directory doesn't keep the old commit.
set(CHITRA_GIT_COMMIT "")
find_package(Git QUIET)
if(Git_FOUND AND EXISTS "${CMAKE_SOURCE_DIR}/.git")
  execute_process(
    COMMAND "${GIT_EXECUTABLE}" rev-parse --short HEAD
    WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
    OUTPUT_VARIABLE CHITRA_GIT_COMMIT
    OUTPUT_STRIP_TRAILING_WHITESPACE
    ERROR_QUIET
  )
endif()
if(CHITRA_GIT_COMMIT STREQUAL "")
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${CMAKE_SOURCE_DIR}/share/commit")
  file(STRINGS "${CMAKE_SOURCE_DIR}/share/commit" chitra_exported_commit LIMIT_COUNT 1)
  if(NOT chitra_exported_commit MATCHES "^\\$Format")
    set(CHITRA_GIT_COMMIT "${chitra_exported_commit}")
  endif()
endif()

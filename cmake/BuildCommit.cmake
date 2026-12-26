# chitra_build_commit(OUT DIR): the first 12 digits of the commit of the source in DIR, or ""
# when nothing says. A checkout asks git; a tree from `git archive` (release packages, the
# owner's installer) reads commit.txt, which .gitattributes has the export fill in. A fixed
# length, so one commit has one name in recordings however it was built.
function(chitra_build_commit out dir)
  set(commit "")
  if(EXISTS "${dir}/.git")
    find_package(Git QUIET)
    if(Git_FOUND)
      execute_process(
        COMMAND "${GIT_EXECUTABLE}" rev-parse HEAD
        WORKING_DIRECTORY "${dir}"
        OUTPUT_VARIABLE commit
        OUTPUT_STRIP_TRAILING_WHITESPACE
        ERROR_QUIET
      )
    endif()
  elseif(EXISTS "${dir}/cmake/commit.txt")
    file(STRINGS "${dir}/cmake/commit.txt" commit LIMIT_COUNT 1)
  endif()
  if(NOT commit MATCHES "^[0-9a-f]+$")
    set(commit "")
  endif()
  string(SUBSTRING "${commit}" 0 12 commit)
  set(${out} "${commit}" PARENT_SCOPE)
endfunction()

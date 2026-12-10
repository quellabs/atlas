# Runs a check quietly: its output is shown only if it fails.
#   cmake -DNAME=... -DCMD=prog;arg;... -DSTAMP=file -P RunCheck.cmake
set(ENV{NO_COLOR} 1)
execute_process(COMMAND ${CMD} RESULT_VARIABLE result OUTPUT_VARIABLE out ERROR_VARIABLE out)
if(NOT result EQUAL 0)
  message("${out}")
  message(FATAL_ERROR "${NAME} found problems (or could not run): see above")
endif()
file(TOUCH "${STAMP}")

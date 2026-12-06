file(REMOVE "${DB}")

execute_process(
    COMMAND "${PROBE}" write "${DB}"
    RESULT_VARIABLE write_result
    ERROR_VARIABLE write_error
)
if(NOT write_result EQUAL 0)
    message(FATAL_ERROR "Page writer process failed: ${write_error}")
endif()

execute_process(
    COMMAND "${PROBE}" read "${DB}"
    RESULT_VARIABLE read_result
    ERROR_VARIABLE read_error
)
if(NOT read_result EQUAL 0)
    message(FATAL_ERROR "Page data did not survive process restart: ${read_error}")
endif()

file(REMOVE "${DB}")

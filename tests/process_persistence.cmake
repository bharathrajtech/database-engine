file(REMOVE "${DB}")
file(WRITE "${DB}.put.in" "PUT 6b6579 76616c7565\n")
file(WRITE "${DB}.get.in" "GET 6b6579\n")

execute_process(
    COMMAND "${CLI}" "${DB}"
    INPUT_FILE /dev/null
    OUTPUT_VARIABLE initial_output
    ERROR_VARIABLE initial_error
    RESULT_VARIABLE initial_result
)
if(NOT initial_result EQUAL 0)
    message(FATAL_ERROR "Could not initialize database: ${initial_error}")
endif()

execute_process(
    COMMAND "${CLI}" "${DB}"
    INPUT_FILE "${DB}.put.in"
    OUTPUT_VARIABLE put_output
    ERROR_VARIABLE put_error
    RESULT_VARIABLE put_result
)
if(NOT put_result EQUAL 0 OR NOT put_output STREQUAL "OK\n")
    message(FATAL_ERROR "PUT process failed: ${put_output}${put_error}")
endif()

execute_process(
    COMMAND "${CLI}" "${DB}"
    INPUT_FILE "${DB}.get.in"
    OUTPUT_VARIABLE get_output
    ERROR_VARIABLE get_error
    RESULT_VARIABLE get_result
)
if(NOT get_result EQUAL 0 OR NOT get_output STREQUAL "VALUE 76616c7565\n")
    message(FATAL_ERROR "Value did not survive separate process restart: ${get_output}${get_error}")
endif()

file(REMOVE "${DB}")
file(REMOVE "${DB}.put.in" "${DB}.get.in")

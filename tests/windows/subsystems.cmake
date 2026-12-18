function(check_subsystem executable subsystem)
  execute_process(COMMAND "${OBJDUMP}" -p "${executable}"
    RESULT_VARIABLE result OUTPUT_VARIABLE headers ERROR_VARIABLE error)
  if(NOT result EQUAL 0 OR NOT headers MATCHES "Subsystem[ \t]+${subsystem}[ \t]+")
    message(FATAL_ERROR "Unexpected subsystem for ${executable}: ${error}")
  endif()
endfunction()

check_subsystem("${GUI}" "00000002")
check_subsystem("${CLI}" "00000003")

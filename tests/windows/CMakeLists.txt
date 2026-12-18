add_executable(wincred_smoke wincred_smoke.c)
target_link_libraries(wincred_smoke ${GTK_LIBRARIES})
add_dependencies(wincred_smoke remmina-plugin-wincred)
add_test(NAME windows_credentials COMMAND wincred_smoke $<TARGET_FILE:remmina-plugin-wincred>)
set_tests_properties(windows_credentials PROPERTIES SKIP_RETURN_CODE 77)

if(CMAKE_OBJDUMP)
  add_test(NAME windows_executable_subsystems
    COMMAND ${CMAKE_COMMAND}
      "-DOBJDUMP=${CMAKE_OBJDUMP}"
      "-DGUI=$<TARGET_FILE:remmina>"
      "-DCLI=$<TARGET_FILE:remmina-cli>"
      -P ${CMAKE_CURRENT_SOURCE_DIR}/subsystems.cmake)
endif()

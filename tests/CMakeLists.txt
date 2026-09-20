add_executable(test-screenshot test-screenshot.c ../src/remmina_screenshot.c)
target_include_directories(test-screenshot PRIVATE ../src)
target_link_libraries(test-screenshot ${GTK_LIBRARIES})
add_test(NAME screenshot COMMAND test-screenshot)

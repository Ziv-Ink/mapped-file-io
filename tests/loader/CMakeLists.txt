foreach(plugin IN ITEMS first second)
    add_library(mapped_io_${plugin}_plugin MODULE participant.cpp)
    target_link_libraries(mapped_io_${plugin}_plugin PRIVATE mapped_file_io)
    set_target_properties(mapped_io_${plugin}_plugin PROPERTIES CXX_VISIBILITY_PRESET hidden)
endforeach()
add_library(mapped_io_invalid_plugin MODULE invalid.cpp)
add_executable(mapped_io_loader_test main.cpp participant.cpp)
target_link_libraries(mapped_io_loader_test PRIVATE mapped_file_io ${CMAKE_DL_LIBS} Threads::Threads)
foreach(mode IN ITEMS executable_first plugin_first two_plugins concurrent invalid_layout invalid_size)
    add_test(NAME mapped_file_io.loader_${mode} COMMAND ${CMAKE_COMMAND}
        "-Dexe=$<TARGET_FILE:mapped_io_loader_test>"
        "-Dargs=${mode};$<TARGET_FILE:mapped_io_first_plugin>;$<TARGET_FILE:mapped_io_second_plugin>;$<TARGET_FILE:mapped_io_invalid_plugin>"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/../run.cmake")
    set_tests_properties(mapped_file_io.loader_${mode} PROPERTIES TIMEOUT 25)
endforeach()

# Hold a completed backup's lock during finalization and probe it from a second image.
mapped_file_io_library(mapped_io_admission_archive)
target_include_directories(mapped_io_admission_archive PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
target_compile_definitions(mapped_io_admission_archive PRIVATE MAPPED_FILE_IO_TEST_INTERCEPT="intercept.hpp")
foreach(id IN ITEMS a b)
    add_library(mapped_io_admission_${id} MODULE admission_plugin.cpp)
    target_link_libraries(mapped_io_admission_${id} PRIVATE mapped_io_admission_archive)
    set_target_properties(mapped_io_admission_${id} PROPERTIES CXX_VISIBILITY_PRESET hidden)
endforeach()
add_executable(mapped_io_admission_test admission.cpp)
target_compile_features(mapped_io_admission_test PRIVATE cxx_std_23)
target_link_libraries(mapped_io_admission_test PRIVATE ${CMAKE_DL_LIBS} Threads::Threads)
foreach(mode IN ITEMS locks nested0 nested1 nested2 nested3 nested4 nested5)
    add_test(NAME mapped_file_io.admission_${mode} COMMAND ${CMAKE_COMMAND}
        "-Dexe=$<TARGET_FILE:mapped_io_admission_test>"
        "-Dargs=${mode};$<TARGET_FILE:mapped_io_admission_a>;$<TARGET_FILE:mapped_io_admission_b>"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/../run.cmake")
    set_tests_properties(mapped_file_io.admission_${mode} PROPERTIES TIMEOUT 25)
endforeach()

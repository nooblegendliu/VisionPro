add_executable(visionpro_production_dependency_tests production_dependency_tests.cpp)
target_link_libraries(visionpro_production_dependency_tests PRIVATE
    visionpro_product_catalog visionpro_product_tools visionpro_infrastructure visionpro_build_options)
add_test(NAME app.production_catalog COMMAND visionpro_production_dependency_tests catalog)
add_test(NAME app.production_dependency_smoke COMMAND visionpro_production_dependency_tests workflow)
set_tests_properties(app.production_catalog app.production_dependency_smoke PROPERTIES TIMEOUT 45)

# Paths for the optional PowerShell suites come from the imported targets.
set(regression_runtime "")
if(VISIONPRO_WITH_GUI)
    string(APPEND regression_runtime "$<TARGET_FILE_DIR:Qt6::Core>\n")
endif()
if(VISIONPRO_WITH_OPENCV)
    string(APPEND regression_runtime "$<TARGET_FILE_DIR:opencv_core>\n")
endif()
file(GENERATE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/runtime-$<CONFIG>.txt" CONTENT "${regression_runtime}")

if(VISIONPRO_WITH_OPENCV)
    target_compile_definitions(visionpro_production_dependency_tests PRIVATE VISIONPRO_WITH_OPENCV
        VISIONPRO_BLOB_SAMPLE="${PROJECT_SOURCE_DIR}/samples/blob-analysis")
    set_tests_properties(app.production_catalog app.production_dependency_smoke PROPERTIES
        ENVIRONMENT_MODIFICATION "PATH=path_list_prepend:$<TARGET_FILE_DIR:opencv_core>")
endif()

if(VISIONPRO_WITH_OPENCV)
    find_package(Python3 REQUIRED COMPONENTS Interpreter)
    add_test(NAME app.image_binarization_save COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_CURRENT_SOURCE_DIR}/image_binarization_tests.py"
        $<TARGET_FILE:visionpro_cli> "${PROJECT_SOURCE_DIR}/samples/image-binarization")
    set_tests_properties(app.image_binarization_save PROPERTIES TIMEOUT 90
        ENVIRONMENT_MODIFICATION "PATH=path_list_prepend:$<TARGET_FILE_DIR:opencv_core>")
    add_test(NAME app.condition_branch COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_CURRENT_SOURCE_DIR}/condition_branch_tests.py"
        $<TARGET_FILE:visionpro_cli> "${PROJECT_SOURCE_DIR}/samples/condition-branch")
    set_tests_properties(app.condition_branch PROPERTIES TIMEOUT 90
        ENVIRONMENT_MODIFICATION "PATH=path_list_prepend:$<TARGET_FILE_DIR:opencv_core>")
    add_test(NAME app.condition_status_migration COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_CURRENT_SOURCE_DIR}/condition_status_migration_tests.py"
        $<TARGET_FILE:visionpro_cli> "${PROJECT_SOURCE_DIR}/samples/integer-branch")
    set_tests_properties(app.condition_status_migration PROPERTIES TIMEOUT 90
        ENVIRONMENT_MODIFICATION "PATH=path_list_prepend:$<TARGET_FILE_DIR:opencv_core>")
endif()

foreach(check IN ITEMS camera_route_tests camera_stream_tests device_migration_fixture)
    add_executable(visionpro_${check} EXCLUDE_FROM_ALL ${check}.cpp)
    target_link_libraries(visionpro_${check} PRIVATE visionpro_product_catalog visionpro_product_tools
        visionpro_infrastructure visionpro_build_options Threads::Threads)
endforeach()
target_sources(visionpro_device_migration_fixture PRIVATE ../../source/app/listen_command.cpp ../../source/app/run_summary.cpp)
target_include_directories(visionpro_device_migration_fixture SYSTEM PRIVATE "${PROJECT_SOURCE_DIR}/third_party/nlohmann_json/include")
foreach(check IN ITEMS camera_route_tests camera_stream_tests)
    target_compile_definitions(visionpro_${check} PRIVATE VISIONPRO_CAMERA_DIRECTORY="${PROJECT_SOURCE_DIR}/samples/s6-camera")
endforeach()

add_executable(visionpro_cli_camera_tests EXCLUDE_FROM_ALL cli_tests.cpp)
target_compile_definitions(visionpro_cli_camera_tests PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX
    VISIONPRO_CAMERA_DIRECTORY="${PROJECT_SOURCE_DIR}/samples/s6-camera")
target_include_directories(visionpro_cli_camera_tests SYSTEM PRIVATE "${PROJECT_SOURCE_DIR}/third_party/nlohmann_json/include")
target_link_libraries(visionpro_cli_camera_tests PRIVATE visionpro_product_catalog visionpro_infrastructure visionpro_build_options)
if(MINGW)
    target_link_options(visionpro_cli_camera_tests PRIVATE -municode)
endif()
add_dependencies(visionpro_cli_camera_tests visionpro_cli)

add_executable(visionpro_structured_loop_tests EXCLUDE_FROM_ALL structured_loop_tests.cpp ../fixtures/simulation/simulation.cpp)
target_include_directories(visionpro_structured_loop_tests PRIVATE "${PROJECT_SOURCE_DIR}/tests/fixtures/simulation")
target_link_libraries(visionpro_structured_loop_tests PRIVATE visionpro_product_tools visionpro_infrastructure visionpro_build_options)

add_executable(visionpro_image_summary_tests EXCLUDE_FROM_ALL image_summary_tests.cpp ../../source/app/run_summary.cpp)
target_include_directories(visionpro_image_summary_tests PRIVATE "${PROJECT_SOURCE_DIR}/source/app")
target_include_directories(visionpro_image_summary_tests SYSTEM PRIVATE "${PROJECT_SOURCE_DIR}/third_party/nlohmann_json/include")
target_link_libraries(visionpro_image_summary_tests PRIVATE visionpro_infrastructure visionpro_build_options)

if(VISIONPRO_WITH_OPENCV)
    add_executable(visionpro_image_entry_tests EXCLUDE_FROM_ALL image_entry_tests.cpp)
    target_link_libraries(visionpro_image_entry_tests PRIVATE visionpro_product_catalog visionpro_infrastructure visionpro_build_options)
endif()

if(TARGET visionpro_visual_preview)
    add_executable(visionpro_preview_dependency_tests EXCLUDE_FROM_ALL preview_dependency_tests.cpp)
    target_link_libraries(visionpro_preview_dependency_tests PRIVATE visionpro_visual_preview visionpro_build_options)
endif()

add_executable(visionpro_historical_compatibility_tests EXCLUDE_FROM_ALL historical_compatibility_tests.cpp)
target_link_libraries(visionpro_historical_compatibility_tests PRIVATE
    visionpro_product_catalog visionpro_infrastructure visionpro_build_options)
target_include_directories(visionpro_historical_compatibility_tests SYSTEM PRIVATE
    "${PROJECT_SOURCE_DIR}/third_party/nlohmann_json/include")
target_compile_definitions(visionpro_historical_compatibility_tests PRIVATE
    VISIONPRO_HISTORICAL_SAMPLES="${PROJECT_SOURCE_DIR}/tests/fixtures/historical-samples"
    $<$<BOOL:${VISIONPRO_WITH_OPENCV}>:VISIONPRO_WITH_OPENCV>)

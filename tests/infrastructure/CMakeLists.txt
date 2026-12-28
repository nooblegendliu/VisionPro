# These device and persistence diagnostics are built explicitly by their maintainers.
foreach(check IN ITEMS plc_poll plc_protocol tcp_delimiter communication_policy communication_event_stream
        communication_output communication_debug communication_transports communication_package camera_signal_lifecycle)
    add_executable(visionpro_${check}_tests ${check}_tests.cpp)
    target_compile_definitions(visionpro_${check}_tests PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
    target_link_libraries(visionpro_${check}_tests PRIVATE visionpro_infrastructure visionpro_build_options Threads::Threads ws2_32)
endforeach()
target_link_libraries(visionpro_communication_package_tests PRIVATE visionpro_product_tools)

foreach(check IN ITEMS communication_automation workflow_signal_lifecycle)
    add_executable(visionpro_${check}_tests ${check}_tests.cpp)
    target_compile_definitions(visionpro_${check}_tests PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
    target_link_libraries(visionpro_${check}_tests PRIVATE visionpro_product_tools visionpro_communication_runtime
        visionpro_infrastructure visionpro_build_options Threads::Threads ws2_32)
endforeach()
target_include_directories(visionpro_communication_automation_tests SYSTEM PRIVATE "${PROJECT_SOURCE_DIR}/third_party/nlohmann_json/include")

add_executable(visionpro_communication_lease_tests communication_tests.cpp)
target_compile_definitions(visionpro_communication_lease_tests PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
target_link_libraries(visionpro_communication_lease_tests PRIVATE visionpro_infrastructure visionpro_build_options Threads::Threads ws2_32)

add_executable(visionpro_camera_tests camera_tests.cpp)
target_link_libraries(visionpro_camera_tests PRIVATE visionpro_infrastructure visionpro_product_tools visionpro_build_options Threads::Threads)

foreach(check IN ITEMS solution_file solution_roundtrip solution_save image_archive)
    add_executable(visionpro_${check}_tests ${check}_tests.cpp)
    target_link_libraries(visionpro_${check}_tests PRIVATE visionpro_infrastructure visionpro_build_options)
endforeach()
target_compile_definitions(visionpro_solution_save_tests PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
target_include_directories(visionpro_solution_save_tests SYSTEM PRIVATE "${PROJECT_SOURCE_DIR}/third_party/nlohmann_json/include")
target_include_directories(visionpro_solution_roundtrip_tests SYSTEM PRIVATE "${PROJECT_SOURCE_DIR}/third_party/nlohmann_json/include")
target_link_libraries(visionpro_solution_save_tests PRIVATE visionpro_product_tools Threads::Threads)

if(VISIONPRO_WITH_MVS)
    foreach(check IN ITEMS mvs_inventory mvs_frame)
        add_executable(visionpro_${check}_tests ${check}_tests.cpp)
        target_link_libraries(visionpro_${check}_tests PRIVATE visionpro_infrastructure visionpro_build_options)
    endforeach()
    target_include_directories(visionpro_mvs_inventory_tests PRIVATE "${PROJECT_SOURCE_DIR}/source/infrastructure")
    target_include_directories(visionpro_mvs_frame_tests PRIVATE "${PROJECT_SOURCE_DIR}/source/infrastructure")
    target_include_directories(visionpro_mvs_frame_tests SYSTEM PRIVATE "${VISIONPRO_MVS_INCLUDE_DIR}")
endif()

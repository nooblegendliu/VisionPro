add_executable(visionpro_send_composition_tests send_composition_tests.cpp)
target_link_libraries(visionpro_send_composition_tests PRIVATE visionpro_ui visionpro_build_options Qt6::Widgets)

find_package(Qt6Test 6.11.1 EXACT CONFIG QUIET)
if(TARGET Qt6::Test)
    if(VISIONPRO_WITH_OPENCV)
        add_executable(visionpro_debug_configuration_tests debug_configuration_tests.cpp)
        set_target_properties(visionpro_debug_configuration_tests PROPERTIES AUTOMOC ON)
        target_link_libraries(visionpro_debug_configuration_tests PRIVATE
            visionpro_ui visionpro_product_catalog visionpro_product_tools visionpro_infrastructure visionpro_build_options Qt6::Test)
        target_compile_definitions(visionpro_debug_configuration_tests PRIVATE
            "VISIONPRO_SAMPLES_DIRECTORY=\"${PROJECT_SOURCE_DIR}/samples\"")
        add_executable(visionpro_runtime_view_tests runtime_view_tests.cpp inspection_station_cli.cpp)
        add_dependencies(visionpro_runtime_view_tests visionpro_cli)
        set_target_properties(visionpro_runtime_view_tests PROPERTIES AUTOMOC ON)
        target_link_libraries(visionpro_runtime_view_tests PRIVATE
            visionpro_ui visionpro_product_catalog visionpro_product_tools visionpro_infrastructure visionpro_build_options Qt6::Test)
        target_compile_definitions(visionpro_runtime_view_tests PRIVATE
            "VISIONPRO_TEST_CLI=\"$<TARGET_FILE:visionpro_cli>\""
            "VISIONPRO_SAMPLES_DIRECTORY=\"${PROJECT_SOURCE_DIR}/samples\"")
        if(WIN32)
            target_link_libraries(visionpro_runtime_view_tests PRIVATE ws2_32)
            add_executable(visionpro_switch_settings_tests switch_settings_tests.cpp)
            target_link_libraries(visionpro_switch_settings_tests PRIVATE visionpro_ui visionpro_product_catalog
                visionpro_product_tools visionpro_infrastructure visionpro_build_options Qt6::Widgets ws2_32)
        endif()
        add_executable(visionpro_module_config_tests module_config_tests.cpp)
        foreach(name IN ITEMS formatting_editor formatting_display)
            add_executable(visionpro_${name}_tests ${name}_tests.cpp)
            set_target_properties(visionpro_${name}_tests PROPERTIES AUTOMOC ON)
            target_link_libraries(visionpro_${name}_tests PRIVATE
                visionpro_ui visionpro_product_catalog visionpro_product_tools visionpro_infrastructure
                visionpro_workflow visionpro_build_options Qt6::Test)
        endforeach()
        set_target_properties(visionpro_module_config_tests PROPERTIES AUTOMOC ON)
        target_link_libraries(visionpro_module_config_tests PRIVATE
            visionpro_ui visionpro_product_catalog visionpro_product_tools visionpro_build_options Qt6::Test)
        add_executable(visionpro_node_ui_tests
            node_ui_tests.hpp canvas_fixture.cpp ../fixtures/simulation/simulation.cpp
            editor_tests.cpp inspector_tests.cpp editor_run_tests.cpp visual_tests.cpp workspace_tests.cpp
            context_menu_tests.cpp context_menu_capture.hpp)
        target_include_directories(visionpro_node_ui_tests PRIVATE "${PROJECT_SOURCE_DIR}/tests/fixtures/simulation")
        add_dependencies(visionpro_node_ui_tests visionpro_cli)
        set_target_properties(visionpro_node_ui_tests PROPERTIES AUTOMOC ON)
        target_link_libraries(visionpro_node_ui_tests PRIVATE
            visionpro_ui visionpro_product_catalog visionpro_product_tools visionpro_visual_preview visionpro_build_options Qt6::Test)
        target_compile_definitions(visionpro_node_ui_tests PRIVATE
            "VISIONPRO_TEST_CLI=\"$<TARGET_FILE:visionpro_cli>\""
            "VISIONPRO_SAMPLES_DIRECTORY=\"${PROJECT_SOURCE_DIR}/samples\"")
    endif()

    foreach(check IN ITEMS device_editor device_runtime)
        add_executable(visionpro_${check}_tests ${check}_tests.cpp)
        set_target_properties(visionpro_${check}_tests PROPERTIES AUTOMOC ON)
        target_link_libraries(visionpro_${check}_tests PRIVATE
            visionpro_ui visionpro_product_catalog visionpro_product_tools visionpro_infrastructure visionpro_build_options Qt6::Test)
    endforeach()
    target_sources(visionpro_device_runtime_tests PRIVATE "${PROJECT_SOURCE_DIR}/source/app/run_summary.cpp")
    target_include_directories(visionpro_device_runtime_tests SYSTEM PRIVATE "${PROJECT_SOURCE_DIR}/third_party/nlohmann_json/include")
    add_dependencies(visionpro_device_runtime_tests visionpro_cli)
    target_compile_definitions(visionpro_device_runtime_tests PRIVATE
        "VISIONPRO_TEST_WITH_MVS=$<BOOL:${VISIONPRO_WITH_MVS}>"
        "VISIONPRO_TEST_CLI=\"$<TARGET_FILE:visionpro_cli>\""
        "VISIONPRO_CAMERA_DIRECTORY=\"${PROJECT_SOURCE_DIR}/samples/s6-camera\"")
    find_package(Python3 COMPONENTS Interpreter QUIET)
    if(Python3_Interpreter_FOUND)
        target_compile_definitions(visionpro_device_runtime_tests PRIVATE
            "VISIONPRO_TEST_PYTHON=\"${Python3_EXECUTABLE}\""
            "VISIONPRO_TEST_PEER=\"${PROJECT_SOURCE_DIR}/tests/app/communication_peer.py\"")
    endif()

    add_executable(visionpro_canvas_tests canvas_tests.cpp ../fixtures/simulation/simulation.cpp)
    target_include_directories(visionpro_canvas_tests PRIVATE "${PROJECT_SOURCE_DIR}/tests/fixtures/simulation")
    set_target_properties(visionpro_canvas_tests PROPERTIES AUTOMOC ON)
    target_link_libraries(visionpro_canvas_tests PRIVATE visionpro_ui visionpro_product_tools visionpro_infrastructure visionpro_build_options Qt6::Test)

    foreach(check IN ITEMS image_view run_lifecycle roi_editor)
        add_executable(visionpro_${check}_tests ${check}_tests.cpp)
        set_target_properties(visionpro_${check}_tests PROPERTIES AUTOMOC ON)
        target_link_libraries(visionpro_${check}_tests PRIVATE visionpro_ui visionpro_infrastructure visionpro_build_options Qt6::Test)
    endforeach()
endif()

add_library(visionpro_ui STATIC
    communication_debug.cpp communication_debug.hpp
    communication_workspace.cpp communication_workspace.hpp
    named_send_editor.cpp named_send_editor.hpp send_composition.cpp send_composition.hpp
    communication_package_dialog.cpp communication_package_dialog.hpp
    communication_field_editor.cpp communication_field_editor.hpp
    background_result.hpp camera_editor.cpp camera_editor.hpp
    camera_binding_target.hpp camera_management_dialog.cpp camera_management_dialog.hpp
    camera_management_model.cpp camera_management_model.hpp
    camera_management_forms.cpp camera_management_forms.hpp
    camera_card_forms.cpp camera_card_forms.hpp camera_form_layout.hpp
    camera_feature_widgets.cpp camera_feature_widgets.hpp
    camera_tuning.cpp camera_tuning.hpp
    canvas_overview.cpp canvas_overview.hpp
    binary_editor.cpp binary_editor.hpp endpoint_editor.cpp endpoint_editor.hpp
    blob_result_model.cpp blob_result_model.hpp blob_graphics.cpp blob_graphics.hpp
    display_style_editor.cpp display_style_editor.hpp
    condition_editor.cpp condition_editor.hpp condition_display_settings.cpp
    condition_dialog.cpp condition_dialog.hpp condition_inputs.hpp
    condition_branch_dialog.cpp condition_branch_dialog.hpp
    branch_editor.cpp branch_editor.hpp
    send_data_editor.cpp send_data_editor.hpp
    formatting_dialog.cpp formatting_dialog.hpp
    formatting_editor.cpp formatting_editor.hpp formatting_text.cpp formatting_text.hpp
    formatting_part_dialog.cpp formatting_part_dialog.hpp formatting_source.hpp
    formatting_display.cpp formatting_display.hpp
    condition_result_model.cpp condition_result_model.hpp
    module_preview.cpp module_preview.hpp
    module_config.cpp module_config.hpp module_display.cpp module_display.hpp preview_image.hpp
    parameter_transfer.cpp parameter_transfer.hpp
    module_display_settings.cpp module_display_settings.hpp
    control_graph_model.cpp control_graph_model.hpp
    control_scene.cpp control_scene.hpp
    editor_window.cpp editor_window.hpp editor_documents.cpp editor_runs.cpp empty_solution.cpp empty_solution.hpp
    workspace_toolbox.cpp workspace_toolbox.hpp
    workspace_style.cpp workspace_style.hpp
    workspace_appearance.cpp workspace_appearance.hpp
    workspace_icons.cpp workspace_icons.hpp
    prototype_icons.cpp prototype_icons.hpp
    workspace_ribbon.cpp workspace_ribbon.hpp
    toolbox_catalog.cpp toolbox_catalog.hpp
    editor_inspector.cpp editor_inspector.hpp
    binding_result_tree.cpp binding_result_tree.hpp binding_picker.hpp
    image_panel.cpp image_panel.hpp
    image_comparison.cpp image_comparison.hpp
    image_archive_dialogs.cpp image_archive_dialogs.hpp
    image_output_settings.cpp image_output_settings.hpp
    image_source_fields.hpp image_source_outputs.hpp image_source_strip.cpp image_source_strip.hpp
    image_source_editor.cpp image_source_editor.hpp image_source_number.cpp image_source_number.hpp
    image_view.cpp image_view.hpp
    module_history_panel.cpp module_history_panel.hpp
    workspace_results.cpp workspace_results.hpp data_type_text.hpp
    roi_editor.cpp roi_editor.hpp roi_gestures.cpp roi_gestures.hpp
    run_controller.cpp run_controller.hpp run_triggers.cpp run_camera_routes.cpp run_communication_events.cpp
    solution_resources.cpp device_reference_editor.cpp controller_editor.cpp global_trigger_editor.cpp communication_automation_editor.cpp communication_signal_editor.cpp
    device_migration_dialog.cpp
    plc_address_fields.cpp
    solution_run_actions.cpp solution_run_actions.hpp
    debug_configuration.cpp debug_configuration_widgets.hpp runtime_graph.cpp runtime_view.cpp
    runtime_layout.cpp runtime_layout.hpp solution_device_status.hpp switch_settings.cpp switch_settings.hpp
    solution_overview.cpp
    run_image.cpp run_image.hpp
    run_inputs.cpp run_inputs.hpp
    run_panel.cpp run_panel.hpp
)
set_target_properties(visionpro_ui PROPERTIES AUTOMOC ON)
if(MSVC)
    set_property(SOURCE editor_inspector.cpp APPEND PROPERTY COMPILE_OPTIONS /bigobj)
endif()
target_include_directories(visionpro_ui PUBLIC "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}>")
target_link_libraries(visionpro_ui
    PUBLIC visionpro_workflow Qt6::Widgets QtNodes::QtNodes
    PRIVATE visionpro_build_options visionpro_infrastructure visionpro_product_tools Qt6::Svg
)
qt_add_resources(visionpro_ui workspace_icons
    PREFIX "/workspace"
    FILES
        icons/save.png icons/open.png icons/undo.png icons/redo.png icons/lock.png
        icons/camera.png icons/variables.png icons/communication.png icons/trigger.png
        icons/comm-on.svg icons/comm-off.svg icons/down.svg icons/up.svg
        icons/script.png icons/clear.png icons/run.png icons/repeat.png
        icons/configure.png icons/designer.png
        communication_reference/devices.png communication_reference/create.png
        communication_reference/parse.png communication_reference/compare.png
        communication_reference/bytes.png communication_reference/registers.png
        communication_reference/send.png communication_reference/heartbeat.png communication_reference/response.png
)
if(VISIONPRO_WITH_OPENCV)
    target_compile_definitions(visionpro_ui PRIVATE VISIONPRO_WITH_OPENCV)
    target_link_libraries(visionpro_ui PRIVATE visionpro_visual_preview)
endif()

if(WIN32)
    target_link_libraries(visionpro_ui PRIVATE dwmapi)
endif()

qt_add_executable(visionpro_gui WIN32 main.cpp)
target_link_libraries(visionpro_gui PRIVATE visionpro_ui visionpro_product_catalog visionpro_build_options)

# Explorer launches the build-tree executable without a developer PATH.
# Stage the matching Qt plugins as well as the DLLs needed by the loader.
if(WIN32)
    add_custom_command(TARGET visionpro_gui POST_BUILD
        COMMAND Qt6::windeployqt --release --no-translations --no-compiler-runtime
                --qtpaths "$<TARGET_FILE:Qt6::qtpaths>"
                --dir "$<TARGET_FILE_DIR:visionpro_gui>" "$<TARGET_FILE:visionpro_gui>"
        VERBATIM)
    if(VISIONPRO_WITH_OPENCV)
        # A world build maps all three imported components to the same DLL.
        set(gui_opencv_dlls "$<TARGET_FILE:opencv_core>;$<TARGET_FILE:opencv_imgproc>;$<TARGET_FILE:opencv_imgcodecs>")
        add_custom_command(TARGET visionpro_gui POST_BUILD
            COMMAND "${CMAKE_COMMAND}" -E copy_if_different
                    "$<REMOVE_DUPLICATES:${gui_opencv_dlls}>" "$<TARGET_FILE_DIR:visionpro_gui>"
            COMMAND_EXPAND_LISTS VERBATIM)
    endif()
endif()

# Standard buttons and context menus must also be translated in a portable install.
set(qt_zh_cn "${QT6_INSTALL_PREFIX}/${QT6_INSTALL_TRANSLATIONS}/qtbase_zh_CN.qm")
if(EXISTS "${qt_zh_cn}")
    qt_add_resources(visionpro_gui standard_dialog_translations
        PREFIX "/i18n" BASE "${QT6_INSTALL_PREFIX}/${QT6_INSTALL_TRANSLATIONS}" FILES "${qt_zh_cn}")
else()
    message(WARNING "Qt Simplified Chinese translation unavailable: ${qt_zh_cn}")
endif()

include(GNUInstallDirs)
install(TARGETS visionpro_gui RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}" COMPONENT VisionProGui)
if(VISIONPRO_WITH_OPENCV)
    install(IMPORTED_RUNTIME_ARTIFACTS opencv_core opencv_imgproc opencv_imgcodecs
        RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}" COMPONENT VisionProGui)
endif()
qt_generate_deploy_app_script(
    TARGET visionpro_gui
    OUTPUT_SCRIPT visionpro_gui_deploy_script
    NO_TRANSLATIONS
    NO_COMPILER_RUNTIME
)
install(SCRIPT "${visionpro_gui_deploy_script}" COMPONENT VisionProGui)

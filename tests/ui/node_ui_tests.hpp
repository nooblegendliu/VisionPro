#pragma once

#include <QObject>
#include <QTemporaryDir>

namespace visionpro::ui {

class NodeUiTests final : public QObject {
    Q_OBJECT

private slots:
    void initTestCase();
    void preserves_full_width_values_and_defaults();
    void locates_workflow_input_from_inside_group();
    void edits_and_reloads_workflow_admission();
    void edits_loop_settings_and_collects_a_selected_field();
    void commits_binding_and_group_outlet_through_dialogs();
    void edits_threshold_inline_then_binds_output();
    void keyboard_connects_steps_and_undoes();
    void drag_icon_onto_canvas();
    void canvas_remembers_workflow_and_group_views();
    void saves_explicitly_arranged_positions();
    void imports_reusable_subgraphs_as_undoable_edits();
    void workflow_and_clipboard_share_history();
    void canvas_menu_batch_commands();
    void canvas_menu_placement_and_paste();
    void canvas_menu_disconnect();
    void canvas_menu_permissions();
    void queries_module_instances();
    void transfers_module_parameters();
    void locates_cross_scope_link();
    void condition_status_load_notices();
    void file_operations_use_the_editor_draft();
    void saved_canvas_runs_in_cli_process();
    void edits_previews_and_reopens_formatting_rules();
    void previews_blob_formatting_without_replaying_outputs();
    void edits_and_reopens_send_node();
    void configures_image_output_and_selects_upstream_marks();
    void replays_integer_branch_choices_by_run();
    void replays_formatting_text_and_previews_current_rules();
    void selects_each_iteration_of_the_same_node();
    void workflow_policy_details();
    void canvas_zoom_controls_stay_visible_when_scrolling();
    void toolbox_search_add_and_compact_view();
    void toolbox_floating_grid();
    void toolbox_shortcuts_avoid_existing_cards();
    void toolbox_uses_declared_visual_ports();
    void new_document_creates_empty_workflow();
    void source_entries_and_output_only();
    void browses_and_extracts_image_package();
    void configures_binarization_methods_and_default_roi();
    void edits_integer_branch_routes();
    void repairs_legacy_integer_branch();
    void edits_and_subscribes_condition_rows();
    void edits_condition_branch_rules();
    void reopens_feature_roi_and_display_configuration();
    void subscribes_to_blob_centroid_from_result_tree();
    void configures_blob_analysis();
    void subscribes_to_a_shield_vertex_coordinate();
    void arming_preserves_session_state();
    void runs_and_debugs_selected_group_with_public_inputs();
    void debugs_formatting_optional_list_and_measurement();
    void debugs_dynamic_condition_inputs();
    void debugs_named_tcp_send();
    void debugs_named_plc_send();
    void debugs_constant_named_send_and_rejects_invalid_edits();
    void debugs_shared_send();
    void publishes_draft_and_isolates_debug();
    void blob_analysis_result_history_and_display();
    void upstream_display_uses_selected_invocation();
    void browses_ten_thousand_blob_results();
    void displays_binarized_image_and_roi_mask_separately();
    void shares_rgb_and_gray_origin_across_blob_preview();
    void traces_declared_filter_ports();
    void automatic_visual_configuration_and_history();
    void geometry_value_summaries();
    void automatic_geometry_layers();
    void panels_float_and_redock();
    void workspace_management_commands();
    void toolbar_icons_keep_transparent_margins();
    void remembers_and_resets_workspace_layout();
    void migrates_legacy_toolbar_rows();
    void blob_analysis_workspace_layout();
    void condition_branch_history();
    void condition_detection_history_and_overlay();
    void image_output_keeps_exact_history_and_result_fields();
    void binarization_shield_vertices_display_and_export_coordinates();
    void image_source_workbench();
    void image_source_thumbnail_menu();
    void canvas_status_follows_execution();
    void source_dynamic_result_fields();
    void image_source_sequence_edits();
    void image_source_embedded_edits();
    void image_source_latest_preview();
    void image_source_preview_preserves_manual_and_history();
    void edits_image_result_variables();
    void restricts_image_result_variables_to_direct_group();
    void workflow_context_targets();
    void workflow_policy_context();
    void workflow_policy_guards();
    void overview_blank_menu();
    void context_packages_and_workflow_copy();
    void workflow_removal_references();

private:
    QTemporaryDir settings_directory_;
};

} // namespace visionpro::ui

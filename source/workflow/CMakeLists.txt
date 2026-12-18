add_library(visionpro_workflow STATIC
    named_send.cpp
    binding.cpp
    model.cpp
    communication_signal.cpp
    threshold_migration.cpp
    image_roi.cpp
    image_output_migration.cpp
    snapshot.cpp
    copy.cpp
    run.cpp
    run_handle.cpp
    run_observation.cpp
    tool_execution.cpp
    execution_plan.cpp
    control_schedule.cpp
    scoped_schedule.cpp
    loop_execution.cpp
    node_state_service.cpp
    shared_data.cpp
    correlation_join.cpp
    workflow_engine.cpp
    workflow_session.cpp
    solution_run.cpp
    trigger_control.cpp
    validation.cpp
    validation_values.cpp
    runtime_values.cpp
    result_store.cpp
    resolver.cpp
)
add_library(visionpro::workflow ALIAS visionpro_workflow)

target_include_directories(visionpro_workflow PUBLIC
    "$<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>"
)
target_compile_features(visionpro_workflow PUBLIC cxx_std_20)
target_link_libraries(visionpro_workflow PUBLIC visionpro_core PRIVATE visionpro_build_options Threads::Threads)

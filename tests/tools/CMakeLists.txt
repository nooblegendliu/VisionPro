# Build a single node's executable explicitly when working on its behavior.
foreach(node IN ITEMS image_source condition_branch condition_detection integer_branch formatting send_data)
    add_executable(visionpro_${node}_tests ${node}_tests.cpp)
    target_link_libraries(visionpro_${node}_tests PRIVATE
        visionpro_product_tools visionpro_workflow visionpro_infrastructure visionpro_build_options)
endforeach()
target_compile_definitions(visionpro_send_data_tests PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
target_link_libraries(visionpro_send_data_tests PRIVATE ws2_32)

if(VISIONPRO_WITH_OPENCV)
    target_compile_definitions(visionpro_image_source_tests PRIVATE VISIONPRO_WITH_OPENCV)
    foreach(node IN ITEMS threshold blob_analysis_algorithm blob_analysis_runtime image_output image_read vision_contract
            roi roi_mask roi_runtime image_bridge)
        add_executable(visionpro_${node}_tests ${node}_tests.cpp)
        target_link_libraries(visionpro_${node}_tests PRIVATE
            visionpro_product_tools visionpro_vision_support visionpro_infrastructure
            visionpro_workflow visionpro_build_options)
    endforeach()
    target_link_libraries(visionpro_blob_analysis_algorithm_tests PRIVATE opencv_core opencv_imgproc)
    target_link_libraries(visionpro_image_output_tests PRIVATE opencv_imgcodecs)
    target_link_libraries(visionpro_image_bridge_tests PRIVATE opencv_core)
    add_executable(visionpro_opencv_smoke_tests opencv_smoke_tests.cpp)
    target_link_libraries(visionpro_opencv_smoke_tests PRIVATE opencv_core opencv_imgproc opencv_imgcodecs visionpro_build_options)
endif()

add_library(visionpro_communication_runtime STATIC communication_worker.cpp communication_worker.hpp)
target_include_directories(visionpro_communication_runtime PUBLIC "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}>")
target_link_libraries(visionpro_communication_runtime PUBLIC visionpro_core PRIVATE visionpro_build_options Threads::Threads)

add_library(visionpro_image_pixels STATIC image_source_pixels.cpp image_source_pixels.hpp)
target_link_libraries(visionpro_image_pixels PUBLIC visionpro_core PRIVATE visionpro_build_options)

add_library(visionpro_product_tools STATIC
    image_source.cpp image_source.hpp image_source_model.cpp image_source_model.hpp
    send_data.cpp send_data.hpp send_data_prepare.cpp send_data_model.cpp
    condition_branch.cpp condition_branch.hpp
    condition_detection.cpp condition_detection.hpp condition_detection_model.cpp condition_detection_model.hpp
    integer_branch.cpp integer_branch.hpp formatting.cpp formatting.hpp formatting_model.cpp formatting_model.hpp
)
target_include_directories(visionpro_product_tools PUBLIC "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}>")
target_link_libraries(visionpro_product_tools PUBLIC visionpro_core PRIVATE
    visionpro_communication_runtime visionpro_image_pixels visionpro_infrastructure visionpro_build_options Threads::Threads)

if(VISIONPRO_WITH_OPENCV)
    add_library(visionpro_vision_support STATIC
        vision/image_file_decode.cpp vision/image_file_decode.hpp vision/image_origin_contract.cpp vision/image_origin_contract.hpp
        vision/region_support.cpp vision/region_support.hpp vision/blob_component_contract.cpp vision/blob_component_contract.hpp
        vision/opencv_image.cpp vision/opencv_image.hpp vision/roi.cpp vision/roi.hpp vision/roi_mask.cpp vision/roi_mask.hpp
        vision/region_geometry.cpp vision/region_geometry.hpp vision/segmentation_roi.cpp vision/segmentation_roi.hpp vision/segmentation_fields.hpp
    )
    target_include_directories(visionpro_vision_support PUBLIC "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}>")
    target_link_libraries(visionpro_vision_support PUBLIC visionpro_core PRIVATE visionpro_infrastructure
        opencv_core opencv_imgproc opencv_imgcodecs visionpro_build_options)

    target_sources(visionpro_product_tools PRIVATE
        vision/image_output.cpp vision/image_output.hpp vision/image_output_model.cpp vision/image_output_render.cpp
        vision/threshold.cpp vision/threshold.hpp vision/threshold_model.cpp vision/descriptor_fields.hpp
        vision/blob_analysis.cpp vision/blob_analysis_model.cpp vision/blob_analysis_results.cpp
        vision/blob_analysis_algorithm.cpp vision/blob_analysis_contours.cpp vision/blob_analysis_registration.hpp
        vision/blob_analysis_result_contract.hpp
    )
    target_compile_definitions(visionpro_product_tools PRIVATE VISIONPRO_WITH_OPENCV)
    target_link_libraries(visionpro_product_tools PRIVATE visionpro_vision_support opencv_core opencv_imgproc opencv_imgcodecs gdi32 user32)
endif()

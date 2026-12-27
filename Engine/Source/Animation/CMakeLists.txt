include("${PROJECT_SOURCE_DIR}/cmake/CueOzzAnimation.cmake")

add_library(Cue.Animation STATIC Private/SkeletalAnimation.cpp)
target_include_directories(Cue.Animation PUBLIC Public)
target_compile_features(Cue.Animation PUBLIC cxx_std_20)
target_link_libraries(Cue.Animation PUBLIC Cue.Foundation Cue.RenderData PRIVATE ozz_animation_offline)

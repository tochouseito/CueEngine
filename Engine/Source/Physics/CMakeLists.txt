# Jolt の設定は Physics の実装だけで利用する
if(WIN32)
    # 配布 SDK を使うゲームには、インストール済みの vcpkg Toolchain がなくても同梱 Jolt を解決する
    find_package(Jolt CONFIG REQUIRED HINTS "${PROJECT_SOURCE_DIR}/ThirdParty/vcpkg_installed/x64-windows/share/Jolt")
else()
    find_package(Jolt CONFIG REQUIRED)
endif()
# vcpkg の Release Library を同じ CRT 設定の Development から利用する
set_property(TARGET Jolt::Jolt PROPERTY MAP_IMPORTED_CONFIG_DEVELOPMENT Release)
add_library(Cue.Physics STATIC Private/PhysicsSystem.cpp)
target_include_directories(Cue.Physics PUBLIC Public)
target_link_libraries(Cue.Physics PUBLIC Cue.Runtime PRIVATE Cue.Assets Jolt::Jolt)
target_compile_features(Cue.Physics PUBLIC cxx_std_20)
if(TARGET Cue.TracyXClient)
    target_link_libraries(Cue.Physics PRIVATE "$<$<CONFIG:Debug,Development>:Cue.TracyXClient>")
endif()

if(MSVC)
    target_compile_options(Cue.Physics PRIVATE /utf-8 $<$<CONFIG:Development>:/O2> $<$<CONFIG:Development>:/Zi>)
endif()

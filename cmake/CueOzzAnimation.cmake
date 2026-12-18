include_guard(GLOBAL)

# 公式 Source の Version と Hash を固定し、配布 SDK にある Archive を優先する
set(CUE_OZZ_VERSION "0.16.0" CACHE INTERNAL "Pinned ozz-animation version" FORCE)
set(CUE_OZZ_SHA256 "a7a34322344e9d839eaf637bbc463404c6aed3f52583dea95c856fea580c2693"
    CACHE INTERNAL "Pinned ozz-animation archive hash" FORCE)
set(taskOzzArchiveName "OzzAnimation-${CUE_OZZ_VERSION}.tar.gz")
set(taskOzzBundledArchive "${PROJECT_SOURCE_DIR}/ThirdParty/Packages/${taskOzzArchiveName}")
if(EXISTS "${taskOzzBundledArchive}")
    set(taskOzzArchive "${taskOzzBundledArchive}")
else()
    set(taskOzzArchive "${CMAKE_BINARY_DIR}/ThirdParty/${taskOzzArchiveName}")
    if(NOT EXISTS "${taskOzzArchive}")
        file(MAKE_DIRECTORY "${CMAKE_BINARY_DIR}/ThirdParty")
        set(taskOzzDownload "${taskOzzArchive}.download")
        file(DOWNLOAD
            "https://codeload.github.com/guillaumeblanc/ozz-animation/tar.gz/refs/tags/${CUE_OZZ_VERSION}"
            "${taskOzzDownload}"
            EXPECTED_HASH "SHA256=${CUE_OZZ_SHA256}"
            STATUS taskOzzStatus
            TLS_VERIFY ON
            TIMEOUT 300
            INACTIVITY_TIMEOUT 30
        )
        list(GET taskOzzStatus 0 taskOzzStatusCode)
        if(NOT taskOzzStatusCode EQUAL 0)
            file(REMOVE "${taskOzzDownload}")
            message(FATAL_ERROR "ozz-animation download failed: ${taskOzzStatus}")
        endif()
        file(RENAME "${taskOzzDownload}" "${taskOzzArchive}")
    endif()
endif()
file(SHA256 "${taskOzzArchive}" taskOzzActualHash)
if(NOT taskOzzActualHash STREQUAL CUE_OZZ_SHA256)
    message(FATAL_ERROR "ozz-animation archive hash mismatch: ${taskOzzArchive}")
endif()
set(CUE_OZZ_ARCHIVE "${taskOzzArchive}" CACHE INTERNAL "Verified ozz-animation archive for packaging" FORCE)

# 変換・再生 Library だけを静的に Build し、不要な SDK、GUI、Tools を追加しない
function(cue_add_ozz_animation)
    include(FetchContent)
    set(BUILD_SHARED_LIBS OFF)
    set(ozz_build_tools OFF)
    set(ozz_build_samples OFF)
    set(ozz_build_howtos OFF)
    set(ozz_build_tests OFF)
    set(ozz_build_msvc_rt_dll ON)
    FetchContent_Declare(cue_ozz_animation
        URL "${CUE_OZZ_ARCHIVE}"
        URL_HASH "SHA256=${CUE_OZZ_SHA256}"
        EXCLUDE_FROM_ALL
        SYSTEM
    )
    FetchContent_MakeAvailable(cue_ozz_animation)
endfunction()
cue_add_ozz_animation()

# Editor と製品のどちらも同じ最適化・簡略化を使い、実行時 DLL は追加しない
vcpkg_check_linkage(ONLY_STATIC_LIBRARY)

vcpkg_from_github(
    OUT_SOURCE_PATH sourcePath
    REPO zeux/meshoptimizer
    REF "v${VERSION}"
    SHA512 8083df3cf41b90a472aaede06bcc316ec4c1c2f34775fd1f436dcea11d241087ae9e18aad115d46e7b2aaca2d754dd672872cddb6910db22770c064097b31254
)

vcpkg_cmake_configure(
    SOURCE_PATH "${sourcePath}"
    OPTIONS
        -DMESHOPT_BUILD_DEMO=OFF
        -DMESHOPT_BUILD_GLTFPACK=OFF
        -DMESHOPT_BUILD_SHARED_LIBS=OFF
)
vcpkg_cmake_install()
vcpkg_cmake_config_fixup(CONFIG_PATH lib/cmake/meshoptimizer)
file(REMOVE_RECURSE "${CURRENT_PACKAGES_DIR}/debug/include" "${CURRENT_PACKAGES_DIR}/debug/share")
vcpkg_install_copyright(FILE_LIST "${sourcePath}/LICENSE.md")

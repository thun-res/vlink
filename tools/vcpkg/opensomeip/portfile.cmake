if(VCPKG_TARGET_IS_WINDOWS)
  vcpkg_check_linkage(ONLY_STATIC_LIBRARY)
endif()

set(PATCH_DIR "${CMAKE_CURRENT_LIST_DIR}/../../../packup/patch")
vcpkg_from_github(
  OUT_SOURCE_PATH
  SOURCE_PATH
  REPO
  vtz/opensomeip
  REF
  "v${VERSION}"
  SHA512
  284fa9bd098d4c4e5a8fa1a75540a46300d92a35935c2521c4871d6c9e8b73cf5e6da54a67caeac9d5b1fc58651ce849e89e3100c8ea380cc57a1c7fb6f0be5e
  PATCHES
  "${PATCH_DIR}/opensomeip_0.2.x.patch"
)

vcpkg_cmake_configure(SOURCE_PATH "${SOURCE_PATH}" OPTIONS_DEBUG -DSAFETY_LEVEL=ASIL_A)
vcpkg_cmake_install()
vcpkg_cmake_config_fixup(CONFIG_PATH lib/cmake/opensomeip)
file(REMOVE_RECURSE "${CURRENT_PACKAGES_DIR}/debug/include")
vcpkg_install_copyright(FILE_LIST "${SOURCE_PATH}/LICENSE" "${PATCH_DIR}/opensomeip_0.2.x.NOTICE.md")

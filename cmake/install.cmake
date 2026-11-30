include(GNUInstallDirs)
include(CMakePackageConfigHelpers)

set(pyvec_config_dir "${CMAKE_INSTALL_LIBDIR}/cmake/pyvec")

target_include_directories(pyvec INTERFACE "$<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>")
install(TARGETS pyvec EXPORT pyvecTargets)
install(DIRECTORY include/ DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}")
install(FILES LICENSE DESTINATION "${CMAKE_INSTALL_DATADIR}/licenses/pyvec")
install(DIRECTORY LICENSES/ DESTINATION "${CMAKE_INSTALL_DATADIR}/licenses/pyvec/LICENSES")
install(EXPORT pyvecTargets NAMESPACE pyvec:: DESTINATION "${pyvec_config_dir}")

configure_package_config_file(
    cmake/pyvecConfig.cmake.in "${CMAKE_CURRENT_BINARY_DIR}/pyvecConfig.cmake"
    INSTALL_DESTINATION "${pyvec_config_dir}"
)
write_basic_package_version_file(
    "${CMAKE_CURRENT_BINARY_DIR}/pyvecConfigVersion.cmake"
    COMPATIBILITY SameMinorVersion ARCH_INDEPENDENT
)
install(
    FILES "${CMAKE_CURRENT_BINARY_DIR}/pyvecConfig.cmake"
          "${CMAKE_CURRENT_BINARY_DIR}/pyvecConfigVersion.cmake"
    DESTINATION "${pyvec_config_dir}"
)

if(PROJECT_IS_TOP_LEVEL)
    set(CPACK_GENERATOR TGZ)
    set(CPACK_PACKAGE_FILE_NAME "pyvec-${PROJECT_VERSION}")
    include(CPack)
endif()

# .rpm and .deb packages (docs/adr/0018). They install the GUI and the root
# helper, which lands root-owned in /usr/libexec/indexed where pkexec can run
# it. Build them with packaging/build-package.sh, which configures with the
# linux-gcc-package preset (prefix /usr).

set(CPACK_PACKAGE_NAME "indexed")
set(CPACK_PACKAGE_VENDOR "indexed")
set(CPACK_PACKAGE_CONTACT "Rajesh Subramanian <rajeshsub@users.noreply.github.com>")
set(CPACK_PACKAGE_DESCRIPTION_SUMMARY "Fast file-name search for Linux")
set(CPACK_PACKAGE_DESCRIPTION "Indexes file names and searches them as you type. An \
optional root helper, run through pkexec, indexes and watches the whole system.")
set(CPACK_PACKAGE_HOMEPAGE_URL "https://github.com/rajeshsub/indexed")
set(CPACK_RESOURCE_FILE_LICENSE "${CMAKE_SOURCE_DIR}/LICENSE")
# The same prefix the helper path and polkit policy were built with.
set(CPACK_PACKAGING_INSTALL_PREFIX "${CMAKE_INSTALL_PREFIX}")
set(CPACK_STRIP_FILES ON)

# Only our own files: the gui and helper install components. Fetched
# third-party code installs nothing into the packages.
set(CPACK_COMPONENTS_ALL gui helper)
set(CPACK_COMPONENTS_GROUPING ALL_COMPONENTS_IN_ONE)
set(CPACK_DEB_COMPONENT_INSTALL ON)
set(CPACK_RPM_COMPONENT_INSTALL ON)

set(CPACK_DEBIAN_FILE_NAME DEB-DEFAULT)
set(CPACK_DEBIAN_PACKAGE_SECTION "utils")
set(CPACK_DEBIAN_PACKAGE_SHLIBDEPS ON)
set(CPACK_DEBIAN_PACKAGE_RECOMMENDS "pkexec")

set(CPACK_RPM_FILE_NAME RPM-DEFAULT)
set(CPACK_RPM_PACKAGE_LICENSE "MIT")
set(CPACK_RPM_PACKAGE_REQUIRES "polkit")
# Folders other packages own; the package must not claim them.
set(_indexed_shared_dirs
    /usr/libexec
    /usr/share/applications
    /usr/share/metainfo
    /usr/share/polkit-1
    /usr/share/polkit-1/actions
    /usr/share/icons
    /usr/share/icons/hicolor
    /usr/share/icons/hicolor/scalable
    /usr/share/icons/hicolor/scalable/apps)
foreach(_size 16 32 48 64 128 256 512)
    list(APPEND _indexed_shared_dirs
        /usr/share/icons/hicolor/${_size}x${_size}
        /usr/share/icons/hicolor/${_size}x${_size}/apps)
endforeach()
set(CPACK_RPM_EXCLUDE_FROM_AUTO_FILELIST_ADDITION ${_indexed_shared_dirs})

include(CPack)

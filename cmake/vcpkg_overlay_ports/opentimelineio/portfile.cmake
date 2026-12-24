vcpkg_from_github(
    OUT_SOURCE_PATH SOURCE_PATH
    REPO AcademySoftwareFoundation/OpenTimelineIO
    REF v${VERSION}
    SHA512 136f06ad7f9604b60d0463475f4a177ad8b7a18bc2ac74e5580a3f51fa728fa31cdb6e917c681d170460f685f4d1ec497f5e9ae8ed9952a3525fb69536a9412a
    HEAD_REF main
    PATCHES
        0001-disable-src-deps-subdir.patch
        0002-python-bindings-share-the-cxx-libraries.patch
        # Imath 3.2 makes V2d::length and the normalise calls member
        # templates, so pybind11 cannot take their address: bind lambdas.
        0003-imath-3.2-member-templates-in-lambdas.patch
)

vcpkg_from_github(
    OUT_SOURCE_PATH RAPIDJSON_SOURCE_PATH
    REPO Tencent/rapidjson
    REF 06d58b9e848c650114556a23294d0b6440078c61
    SHA512 f0a7df46234e5b3244a801ddf1daefd26aac7ae5b2c470b8c3898f65c65591f6c9cabac0421800588826da9d3bcccba1f98e1c0c8c15184b3843cf6f3ffbdcad
    HEAD_REF master
)

file(COPY "${RAPIDJSON_SOURCE_PATH}/include"
     DESTINATION "${SOURCE_PATH}/src/deps/rapidjson")

string(COMPARE EQUAL "${VCPKG_LIBRARY_LINKAGE}" "dynamic" OTIO_SHARED)

# Python bindings are built here, against the same OTIO libraries that xStudio
# links, so the embedded python never loads a second copy of OTIO (the PyPI
# wheel carries its own, and on Linux the two copies' identical symbols mix).
# Release only: the debug tree has no use for them. Shared only: modules on
# static libraries would each carry a second OTIO.
set(OTIO_PYTHON OFF)
if(OTIO_SHARED AND (NOT VCPKG_BUILD_TYPE OR VCPKG_BUILD_TYPE STREQUAL "release"))
    set(OTIO_PYTHON ON)
endif()
vcpkg_get_vcpkg_installed_python(PYTHON3)

vcpkg_cmake_configure(
    SOURCE_PATH "${SOURCE_PATH}"
    OPTIONS
        -DOTIO_SHARED_LIBS=${OTIO_SHARED}
        -DOTIO_DEPENDENCIES_INSTALL=OFF
        -DOTIO_FIND_IMATH=ON
        -DOTIO_CXX_INSTALL=ON
        -DOTIO_AUTOMATIC_SUBMODULES=OFF
        -DOTIO_INSTALL_COMMANDLINE_TOOLS=OFF
    OPTIONS_RELEASE
        -DOTIO_PYTHON_INSTALL=${OTIO_PYTHON}
        "-DPython_EXECUTABLE=${PYTHON3}"
        -DOTIO_INSTALL_PYTHON_MODULES=ON
        "-DOTIO_PYTHON_INSTALL_DIR=${CURRENT_PACKAGES_DIR}/${PYTHON3_SITE}"
    OPTIONS_DEBUG
        -DOTIO_PYTHON_INSTALL=OFF
    MAYBE_UNUSED_VARIABLES
        Python_EXECUTABLE
        OTIO_INSTALL_PYTHON_MODULES
        OTIO_PYTHON_INSTALL_DIR
)

vcpkg_cmake_install()

vcpkg_cmake_config_fixup(
    PACKAGE_NAME opentimelineio
    CONFIG_PATH share/opentimelineio
)
vcpkg_cmake_config_fixup(
    PACKAGE_NAME opentime
    CONFIG_PATH share/opentime
)

file(REMOVE_RECURSE "${CURRENT_PACKAGES_DIR}/debug/include")

# OTIO's upstream CMake installs shared libraries (.dll) into lib/ on Windows,
# but vcpkg's convention (and applocal.ps1's search path) expects DLLs in bin/.
# Move them so they get picked up by dependency deployment, and fix up the
# generated CMake targets files so IMPORTED_LOCATION still resolves.
if(VCPKG_TARGET_IS_WINDOWS AND VCPKG_LIBRARY_LINKAGE STREQUAL "dynamic")
    file(MAKE_DIRECTORY "${CURRENT_PACKAGES_DIR}/bin")
    file(MAKE_DIRECTORY "${CURRENT_PACKAGES_DIR}/debug/bin")
    file(GLOB _otio_release_dlls "${CURRENT_PACKAGES_DIR}/lib/*.dll")
    foreach(_dll ${_otio_release_dlls})
        get_filename_component(_name "${_dll}" NAME)
        file(RENAME "${_dll}" "${CURRENT_PACKAGES_DIR}/bin/${_name}")
    endforeach()
    file(GLOB _otio_debug_dlls "${CURRENT_PACKAGES_DIR}/debug/lib/*.dll")
    foreach(_dll ${_otio_debug_dlls})
        get_filename_component(_name "${_dll}" NAME)
        file(RENAME "${_dll}" "${CURRENT_PACKAGES_DIR}/debug/bin/${_name}")
    endforeach()

    # Rewrite the generated Targets-*.cmake files to reference the new DLL
    # locations. Only the .dll paths are changed; .lib (import library) paths
    # stay in lib/ where they belong.
    file(GLOB _otio_targets_files
        "${CURRENT_PACKAGES_DIR}/share/opentime/OpenTimeTargets-*.cmake"
        "${CURRENT_PACKAGES_DIR}/share/opentimelineio/OpenTimelineIOTargets-*.cmake"
    )
    foreach(_file ${_otio_targets_files})
        file(READ "${_file}" _content)
        string(REGEX REPLACE "/lib/([^/\"]*\\.dll)" "/bin/\\1" _content "${_content}")
        file(WRITE "${_file}" "${_content}")
    endforeach()
endif()

if(OTIO_PYTHON)
    # OTIO links the modules to @loader_path/lib<name>.<soversion>.dylib. vcpkg's
    # Mach-O fixup renames the libraries to @rpath/lib<name>.<version>.dylib but
    # skips the modules (Mach-O bundles, not dylibs), so they would not load. Link
    # them to the @rpath names, and add an rpath to Contents/Frameworks for the
    # xStudio app bundle, where the modules sit six levels below Contents.
    if(VCPKG_TARGET_IS_OSX)
        find_program(INSTALL_NAME_TOOL install_name_tool REQUIRED)
        find_program(OTOOL otool REQUIRED)
        find_program(CODESIGN codesign REQUIRED)
        file(GLOB _otio_modules "${CURRENT_PACKAGES_DIR}/${PYTHON3_SITE}/opentimelineio/*.so")
        if(NOT _otio_modules)
            message(FATAL_ERROR "No OTIO python modules found to fix up.")
        endif()
        foreach(_mod IN LISTS _otio_modules)
            execute_process(COMMAND "${OTOOL}" -L "${_mod}" OUTPUT_VARIABLE _deps COMMAND_ERROR_IS_FATAL ANY)
            string(REGEX MATCHALL "@loader_path/lib(opentime|opentimelineio)\\.[^ \t\n]*dylib" _old "${_deps}")
            set(_args "")
            foreach(_dep IN LISTS _old)
                string(REGEX REPLACE "^@loader_path/lib([a-z]+)\\..*$" "\\1" _name "${_dep}")
                if(NOT EXISTS "${CURRENT_PACKAGES_DIR}/lib/lib${_name}.${VERSION}.dylib")
                    message(FATAL_ERROR "lib${_name}.${VERSION}.dylib not found for ${_mod}")
                endif()
                list(APPEND _args -change "${_dep}" "@rpath/lib${_name}.${VERSION}.dylib")
            endforeach()
            execute_process(
                COMMAND "${INSTALL_NAME_TOOL}" ${_args}
                    -add_rpath "@loader_path/../../../../../../Frameworks" "${_mod}"
                COMMAND_ERROR_IS_FATAL ANY)
            execute_process(COMMAND "${CODESIGN}" --force --sign - "${_mod}" COMMAND_ERROR_IS_FATAL ANY)
            execute_process(COMMAND "${OTOOL}" -L "${_mod}" OUTPUT_VARIABLE _deps COMMAND_ERROR_IS_FATAL ANY)
            if(_deps MATCHES "@loader_path/libopentime")
                message(FATAL_ERROR "${_mod} still links OTIO by @loader_path:\n${_deps}")
            endif()
        endforeach()
    endif()

    # The metadata OTIO's setup.py stamps into __init__.py for a wheel; a CMake
    # install leaves it out, and callers read opentimelineio.__version__.
    file(APPEND "${CURRENT_PACKAGES_DIR}/${PYTHON3_SITE}/opentimelineio/__init__.py" "
__version__ = \"${VERSION}\"
__author__ = \"Contributors to the OpenTimelineIO project\"
__author_email__ = \"otio-discussion@lists.aswf.io\"
__license__ = \"Apache 2.0 License\"
")

    # Package metadata, so pip counts this build as opentimelineio and never pulls
    # the PyPI wheel in as a dependency (OpenTimelineIO-Plugins, adapters). No
    # RECORD: pip then refuses to uninstall it, so "pip install -U opentimelineio"
    # stops with an error instead of unpacking the wheel over this build.
    set(_otio_dist "${CURRENT_PACKAGES_DIR}/${PYTHON3_SITE}/opentimelineio-${VERSION}.dist-info")
    file(WRITE "${_otio_dist}/METADATA" "Metadata-Version: 2.1\nName: OpenTimelineIO\nVersion: ${VERSION}\n")
    file(WRITE "${_otio_dist}/INSTALLER" "vcpkg\n")
endif()

vcpkg_install_copyright(FILE_LIST "${SOURCE_PATH}/LICENSE.txt")

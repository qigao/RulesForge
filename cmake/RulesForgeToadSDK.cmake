include_guard(GLOBAL)

# Import the script runtime and plugin headers from the published Slate SDK.
function(rulesforge_import_toad expected_version)
    file(REAL_PATH "$ENV{TOAD_ROOT}" toad_root)
    file(READ "${toad_root}/toad-sdk-manifest.json" toad_manifest)
    string(JSON toad_version GET "${toad_manifest}" version)
    if(NOT toad_version STREQUAL expected_version)
        message(FATAL_ERROR "Expected Toad SDK ${expected_version}, found ${toad_version} at ${toad_root}")
    endif()
    set(Toad_VERSION "${toad_version}" PARENT_SCOPE)

    if(TARGET Toad::Script)
        get_target_property(imported_root Toad::Script RULESFORGE_TOAD_ROOT)
        if(NOT imported_root STREQUAL toad_root)
            message(FATAL_ERROR "Toad::Script already exists for a different SDK")
        endif()
        return()
    endif()

    if(WIN32)
        find_file(toad_runtime NAMES toad_script.dll PATHS "${toad_root}/bin"
                  NO_DEFAULT_PATH NO_CMAKE_FIND_ROOT_PATH NO_CACHE REQUIRED)
        find_file(toad_import NAMES "${CMAKE_IMPORT_LIBRARY_PREFIX}toad_script${CMAKE_IMPORT_LIBRARY_SUFFIX}"
                  PATHS "${toad_root}/lib" NO_DEFAULT_PATH NO_CMAKE_FIND_ROOT_PATH NO_CACHE REQUIRED)
    else()
        find_file(toad_runtime NAMES "${CMAKE_SHARED_LIBRARY_PREFIX}toad_script${CMAKE_SHARED_LIBRARY_SUFFIX}"
                  PATHS "${toad_root}/lib" NO_DEFAULT_PATH NO_CMAKE_FIND_ROOT_PATH NO_CACHE REQUIRED)
    endif()

    add_library(Toad::Script SHARED IMPORTED)
    set_target_properties(Toad::Script PROPERTIES
        IMPORTED_LOCATION "${toad_runtime}"
        INTERFACE_INCLUDE_DIRECTORIES "${toad_root}/include"
        INTERFACE_COMPILE_DEFINITIONS TOAD_SCRIPT_USE_SHARED
        INTERFACE_LINK_LIBRARIES "Salts::Core;CMeta::Plugin;Salts::DataBind"
        RULESFORGE_TOAD_ROOT "${toad_root}")
    if(WIN32)
        set_property(TARGET Toad::Script PROPERTY IMPORTED_IMPLIB "${toad_import}")
    endif()

    add_library(Toad::PluginABI INTERFACE IMPORTED)
    target_include_directories(Toad::PluginABI INTERFACE "${toad_root}/include")
    target_link_libraries(Toad::PluginABI INTERFACE CMeta::PluginABI)
endfunction()

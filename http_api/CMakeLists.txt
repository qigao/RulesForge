set(HTTP_API_LIB rulesforge_http_api)
set(HTTP_API_SERVER rulesforge_http_server)

add_library(${HTTP_API_LIB} STATIC
    src/http_api_service.cpp
    src/http_server.cpp
)

target_include_directories(${HTTP_API_LIB}
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    PRIVATE
        ${CMAKE_SOURCE_DIR}/core/include
        ${CMAKE_SOURCE_DIR}/core/parser/include
)

target_link_libraries(${HTTP_API_LIB}
    PUBLIC
        RulesForge::Parser
        CHttp::App
    PRIVATE
        engine
        Salts::JsonParser
        Salts::Core
)

target_compile_definitions(${HTTP_API_LIB}
    PUBLIC
        RULESFORGE_HTTP_DEFAULT_WEB_ROOT="${CMAKE_CURRENT_SOURCE_DIR}/web"
)

set_target_properties(${HTTP_API_LIB} PROPERTIES
    FOLDER "rulesforge/http_api"
    CXX_STANDARD 20
    CXX_STANDARD_REQUIRED ON
)

add_executable(${HTTP_API_SERVER}
    src/main.cpp
)

target_link_libraries(${HTTP_API_SERVER}
    PRIVATE
        ${HTTP_API_LIB}
)

set_target_properties(${HTTP_API_SERVER} PROPERTIES
    FOLDER "rulesforge/http_api"
    CXX_STANDARD 20
    CXX_STANDARD_REQUIRED ON
)

if(WIN32)
    add_custom_command(
        TARGET ${HTTP_API_SERVER}
        POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                $<TARGET_RUNTIME_DLLS:${HTTP_API_SERVER}>
                $<TARGET_FILE_DIR:${HTTP_API_SERVER}>
        COMMAND_EXPAND_LISTS
    )
endif()

if(BUILD_TESTS)
    add_subdirectory(tests)
endif()

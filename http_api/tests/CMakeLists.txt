add_executable(http_api_test
    http_api_test.cpp
)

target_link_libraries(http_api_test
    PRIVATE
        rulesforge_http_api
        CHttp::Client
        Salts::JsonParser
        Salts::TinyTest
)

set_target_properties(http_api_test PROPERTIES
    FOLDER "rulesforge/http_api/tests"
    CXX_STANDARD 20
    CXX_STANDARD_REQUIRED ON
)

add_test(NAME http_api_test COMMAND http_api_test)

if(WIN32)
    add_custom_command(
        TARGET http_api_test
        POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                $<TARGET_RUNTIME_DLLS:http_api_test>
                $<TARGET_FILE_DIR:http_api_test>
        COMMAND_EXPAND_LISTS
    )
endif()

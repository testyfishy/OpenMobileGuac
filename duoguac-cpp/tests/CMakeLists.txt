function(duoguac_add_test TARGET_NAME SOURCE_FILE LIB_NAME)
    add_executable(${TARGET_NAME} ${SOURCE_FILE})
    target_link_libraries(${TARGET_NAME} PRIVATE ${LIB_NAME} Qt6::Test)
    target_compile_options(${TARGET_NAME}
        PRIVATE
            $<$<CXX_COMPILER_ID:MSVC>:/W4>
            $<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-Wall -Wextra -Wpedantic>
            $<$<AND:$<BOOL:${DUOGUAC_ENABLE_SANITIZERS}>,$<NOT:$<CXX_COMPILER_ID:MSVC>>>:-fsanitize=address,undefined -fno-omit-frame-pointer>
    )
    if(DUOGUAC_ENABLE_SANITIZERS AND NOT MSVC)
        target_link_options(${TARGET_NAME} PRIVATE -fsanitize=address,undefined)
    endif()
    add_test(NAME ${TARGET_NAME} COMMAND ${TARGET_NAME})
endfunction()

duoguac_add_test(test_parser test_parser.cpp duoguac_core)
duoguac_add_test(test_keysyms test_keysyms.cpp duoguac_core)
duoguac_add_test(test_url test_url.cpp duoguac_core)
duoguac_add_test(test_models_and_profiles test_models_and_profiles.cpp duoguac_core)
duoguac_add_test(test_tls_pinstore test_tls_pinstore.cpp duoguac_core)
duoguac_add_test(test_display test_display.cpp duoguac_session)
duoguac_add_test(test_audio_and_client test_audio_and_client.cpp duoguac_session)
duoguac_add_test(test_ui_models test_ui_models.cpp duoguac_ui)
duoguac_add_test(test_e2e_session test_e2e_session.cpp duoguac_ui)
duoguac_add_test(test_multi_server_stress test_multi_server_stress.cpp duoguac_ui)
duoguac_add_test(test_conformance test_conformance.cpp duoguac_ui)
target_compile_definitions(test_conformance PRIVATE
    DUOGUAC_CONFORMANCE_SOURCE_DIR="${CMAKE_SOURCE_DIR}/../protocol-conformance"
)

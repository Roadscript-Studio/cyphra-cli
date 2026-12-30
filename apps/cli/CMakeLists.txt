set(RSE_CLI_SOURCES
    cli_command_spec.cpp
    cli_commands.cpp
    cli_dsl_lexer.cpp
    cli_dsl_lowering.cpp
    cli_dsl_parser.cpp
    cli_dsl_runtime.cpp
    cli_dsl_semantic.cpp
    cli_debug_artifacts.cpp
    cli_diagnostics.cpp
    cli_failure.cpp
    cli_file_safety.cpp
    cli_image_encode.cpp
    cli_image_inspect.cpp
    cli_image_io.cpp
    cli_text_safety.cpp
    cli_ir.cpp
    cli_ir_validation.cpp
    cli_parse.cpp
    cli_print.cpp
    cli_report.cpp
    cli_resource_gate.cpp
    cli_resource_policy.cpp
    cli_system_memory.cpp
    cli_snr.cpp
    main.cpp
)

add_executable(rse ${RSE_CLI_SOURCES})
target_link_libraries(rse PRIVATE Roadscript::rsengine)
target_compile_definitions(rse PRIVATE RS_CLI_VERSION="${PROJECT_VERSION}")
# The Engine does not report its revision, so a release build records it here for `rse version`.
set(RSE_ENGINE_REVISION "" CACHE STRING "Engine revision recorded in this build of rse")
if(RSE_ENGINE_REVISION)
    target_compile_definitions(rse PRIVATE RSE_ENGINE_REVISION="${RSE_ENGINE_REVISION}")
endif()
set_target_properties(rse PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${PROJECT_BINARY_DIR}
)
roadscript_configure_target(rse)

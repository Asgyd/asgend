cmake_minimum_required(VERSION 3.16)
project(agent_orchestrator_c VERSION 1.0.0 LANGUAGES C)
set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS ON)
option(ASGEND_WERROR "Treat compiler warnings as errors" ON)
# Debug builds run with AddressSanitizer + UBSan unless explicitly disabled.
if(CMAKE_BUILD_TYPE STREQUAL "Debug")
  option(ENABLE_SANITIZERS "Build with AddressSanitizer and UBSan" ON)
else()
  option(ENABLE_SANITIZERS "Build with AddressSanitizer and UBSan" OFF)
endif()
if(ASGEND_WERROR)
  add_compile_options(-Werror)
endif()
find_package(PkgConfig REQUIRED)
pkg_check_modules(JSONC REQUIRED IMPORTED_TARGET json-c)
pkg_check_modules(CURL REQUIRED IMPORTED_TARGET libcurl)
pkg_check_modules(SQLITE REQUIRED IMPORTED_TARGET sqlite3)
find_package(Threads REQUIRED)
find_package(OpenSSL REQUIRED COMPONENTS Crypto)
find_package(ZLIB REQUIRED)

# libtui: the terminal / GPU UI library (spec §14).
add_subdirectory(libtui)
set(ASGEND_TEMPLATE_NAMES TEMPLATE_CONFIG_TOML TEMPLATE_MODELS_TOML)
set(ASGEND_TEMPLATE_FILES
    ${CMAKE_SOURCE_DIR}/config/templates/config.toml
    ${CMAKE_SOURCE_DIR}/config/templates/nodes/models.toml)
string(REPLACE ";" "|" ASGEND_TEMPLATE_NAMES_ARG "${ASGEND_TEMPLATE_NAMES}")
string(REPLACE ";" "|" ASGEND_TEMPLATE_FILES_ARG "${ASGEND_TEMPLATE_FILES}")
add_custom_command(
    OUTPUT ${CMAKE_BINARY_DIR}/generated/config_templates.h
    COMMAND ${CMAKE_COMMAND} -DOUTPUT=${CMAKE_BINARY_DIR}/generated/config_templates.h
            "-DNAMES=${ASGEND_TEMPLATE_NAMES_ARG}" "-DFILES=${ASGEND_TEMPLATE_FILES_ARG}"
            -P ${CMAKE_SOURCE_DIR}/cmake/EmbedFiles.cmake
    DEPENDS ${ASGEND_TEMPLATE_FILES} ${CMAKE_SOURCE_DIR}/cmake/EmbedFiles.cmake
    COMMENT "Embedding configuration templates" VERBATIM)
add_custom_target(asgend-config-templates DEPENDS ${CMAKE_BINARY_DIR}/generated/config_templates.h)
# Orchestrator instruction templates (instructions/**.md) are embedded and
# seeded into the user's instructions directory without overwriting edits.
file(GLOB_RECURSE ASGEND_INSTRUCTION_FILES CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/instructions/*.md)
list(SORT ASGEND_INSTRUCTION_FILES)
set(ASGEND_INSTRUCTION_NAMES)
set(ASGEND_INSTRUCTION_PATHS)
set(instruction_index 0)
foreach(instruction_file ${ASGEND_INSTRUCTION_FILES})
  file(RELATIVE_PATH instruction_rel ${CMAKE_SOURCE_DIR}/instructions ${instruction_file})
  list(APPEND ASGEND_INSTRUCTION_NAMES INSTRUCTION_${instruction_index})
  list(APPEND ASGEND_INSTRUCTION_PATHS ${instruction_rel})
  math(EXPR instruction_index "${instruction_index} + 1")
endforeach()
string(REPLACE ";" "|" ASGEND_INSTRUCTION_NAMES_ARG "${ASGEND_INSTRUCTION_NAMES}")
string(REPLACE ";" "|" ASGEND_INSTRUCTION_FILES_ARG "${ASGEND_INSTRUCTION_FILES}")
string(REPLACE ";" "|" ASGEND_INSTRUCTION_PATHS_ARG "${ASGEND_INSTRUCTION_PATHS}")
add_custom_command(
    OUTPUT ${CMAKE_BINARY_DIR}/generated/instruction_templates.h
    COMMAND ${CMAKE_COMMAND} -DOUTPUT=${CMAKE_BINARY_DIR}/generated/instruction_templates.h
            "-DNAMES=${ASGEND_INSTRUCTION_NAMES_ARG}" "-DFILES=${ASGEND_INSTRUCTION_FILES_ARG}"
            "-DPATHS=${ASGEND_INSTRUCTION_PATHS_ARG}" -DTABLE=EMBEDDED_INSTRUCTIONS
            -P ${CMAKE_SOURCE_DIR}/cmake/EmbedFiles.cmake
    DEPENDS ${ASGEND_INSTRUCTION_FILES} ${CMAKE_SOURCE_DIR}/cmake/EmbedFiles.cmake
    COMMENT "Embedding orchestrator instructions" VERBATIM)
add_custom_target(asgend-instruction-templates DEPENDS ${CMAKE_BINARY_DIR}/generated/instruction_templates.h)
# Connector SDK: protocol schemas and built-in Connector manifests, embedded
# so the runtime validates against the same files the SDK publishes.
add_custom_command(
    OUTPUT ${CMAKE_BINARY_DIR}/generated/connector_schemas.h
    COMMAND ${CMAKE_COMMAND} -DOUTPUT=${CMAKE_BINARY_DIR}/generated/connector_schemas.h
            "-DNAMES=SCHEMA_MANIFEST|SCHEMA_PROTOCOL"
            "-DFILES=${CMAKE_SOURCE_DIR}/connector-sdk/schemas/manifest.schema.json|${CMAKE_SOURCE_DIR}/connector-sdk/schemas/protocol.json"
            -P ${CMAKE_SOURCE_DIR}/cmake/EmbedFiles.cmake
    DEPENDS ${CMAKE_SOURCE_DIR}/connector-sdk/schemas/manifest.schema.json ${CMAKE_SOURCE_DIR}/connector-sdk/schemas/protocol.json
            ${CMAKE_SOURCE_DIR}/cmake/EmbedFiles.cmake
    COMMENT "Embedding Connector schemas" VERBATIM)
file(GLOB ASGEND_BUILTIN_CONNECTORS CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/connectors/builtin/*/connector.json)
list(SORT ASGEND_BUILTIN_CONNECTORS)
set(ASGEND_BUILTIN_NAMES)
set(ASGEND_BUILTIN_PATHS)
set(builtin_index 0)
foreach(builtin_file ${ASGEND_BUILTIN_CONNECTORS})
  file(RELATIVE_PATH builtin_rel ${CMAKE_SOURCE_DIR} ${builtin_file})
  list(APPEND ASGEND_BUILTIN_NAMES BUILTIN_CONNECTOR_${builtin_index})
  list(APPEND ASGEND_BUILTIN_PATHS ${builtin_rel})
  math(EXPR builtin_index "${builtin_index} + 1")
endforeach()
string(REPLACE ";" "|" ASGEND_BUILTIN_NAMES_ARG "${ASGEND_BUILTIN_NAMES}")
string(REPLACE ";" "|" ASGEND_BUILTIN_FILES_ARG "${ASGEND_BUILTIN_CONNECTORS}")
string(REPLACE ";" "|" ASGEND_BUILTIN_PATHS_ARG "${ASGEND_BUILTIN_PATHS}")
add_custom_command(
    OUTPUT ${CMAKE_BINARY_DIR}/generated/builtin_connectors.h
    COMMAND ${CMAKE_COMMAND} -DOUTPUT=${CMAKE_BINARY_DIR}/generated/builtin_connectors.h
            "-DNAMES=${ASGEND_BUILTIN_NAMES_ARG}" "-DFILES=${ASGEND_BUILTIN_FILES_ARG}"
            "-DPATHS=${ASGEND_BUILTIN_PATHS_ARG}" -DTABLE=EMBEDDED_CONNECTORS
            -P ${CMAKE_SOURCE_DIR}/cmake/EmbedFiles.cmake
    DEPENDS ${ASGEND_BUILTIN_CONNECTORS} ${CMAKE_SOURCE_DIR}/cmake/EmbedFiles.cmake
    COMMENT "Embedding built-in Connector manifests" VERBATIM)
add_custom_target(asgend-connector-embeds DEPENDS ${CMAKE_BINARY_DIR}/generated/connector_schemas.h
                  ${CMAKE_BINARY_DIR}/generated/builtin_connectors.h)
add_executable(agent-orchestrator
    src/main.c src/config.c src/db.c src/server.c
    src/orchestrator.c src/agent.c src/llm.c src/llm_mock.c src/toml.c src/memplan.c src/net.c src/models.c src/config_editor.c src/mcp.c src/mcp_input.c src/mcp_oauth.c src/resources.c src/instructions.c src/classify.c src/profile.c src/formalize.c src/lsp.c src/artifacts.c src/connector.c src/sandbox_ops.c)
target_include_directories(agent-orchestrator PRIVATE include connector-sdk/include ${CMAKE_BINARY_DIR}/generated)
add_dependencies(agent-orchestrator asgend-config-templates asgend-instruction-templates asgend-connector-embeds)
target_link_libraries(agent-orchestrator PRIVATE PkgConfig::JSONC PkgConfig::CURL PkgConfig::SQLITE OpenSSL::Crypto Threads::Threads asgend_schema asgend_sandbox ${CMAKE_DL_LIBS})
target_compile_definitions(agent-orchestrator PRIVATE _GNU_SOURCE AGEND_VERSION="${PROJECT_VERSION}")
target_compile_options(agent-orchestrator PRIVATE -Wall -Wextra -Wpedantic -Wshadow -Wformat=2 -Wstrict-prototypes -Wmissing-prototypes)
add_library(asgend_schema STATIC src/jsonschema.c)
target_include_directories(asgend_schema PUBLIC include)
target_link_libraries(asgend_schema PUBLIC PkgConfig::JSONC m)
target_compile_options(asgend_schema PRIVATE -Wall -Wextra -Wpedantic -Wshadow -Wformat=2 -Wstrict-prototypes -Wmissing-prototypes)
add_executable(test-jsonschema tests/test_jsonschema.c)
target_link_libraries(test-jsonschema PRIVATE asgend_schema)
target_compile_options(test-jsonschema PRIVATE -Wall -Wextra -Wpedantic -Wshadow -UNDEBUG)
add_test(NAME jsonschema_unit COMMAND $<TARGET_FILE:test-jsonschema> ${CMAKE_SOURCE_DIR}/connector-sdk/schemas)
set_tests_properties(jsonschema_unit PROPERTIES TIMEOUT 20)
# Offscreen renderer of Connector surfaces (asgend-mcp-ui, libtui soft backend).
add_library(asgend_ui_render STATIC src/ui_render/ui_render.c)
target_include_directories(asgend_ui_render PUBLIC src/ui_render libtui/src)
target_link_libraries(asgend_ui_render PUBLIC libtui PkgConfig::JSONC ZLIB::ZLIB OpenSSL::Crypto Threads::Threads)
target_compile_definitions(asgend_ui_render PRIVATE _GNU_SOURCE)
target_compile_options(asgend_ui_render PRIVATE -Wall -Wextra -Wpedantic -Wshadow -Wformat=2 -Wstrict-prototypes -Wmissing-prototypes)
add_executable(test-ui-render tests/test_ui_render.c)
target_link_libraries(test-ui-render PRIVATE asgend_ui_render)
target_compile_options(test-ui-render PRIVATE -Wall -Wextra -Wpedantic -Wshadow -UNDEBUG)
add_test(NAME ui_render_unit COMMAND $<TARGET_FILE:test-ui-render>)
set_tests_properties(ui_render_unit PROPERTIES TIMEOUT 60)
add_test(NAME libtui_unit COMMAND $<TARGET_FILE:test-libtui>)
# Benchmark smoke runs (numbers: docs/LIBTUI.md, docs/BENCHMARKS.md).
add_test(NAME libtui_bench_soft COMMAND $<TARGET_FILE:libtui-demo> --renderer soft --bench 1 --json)
set_tests_properties(libtui_bench_soft PROPERTIES TIMEOUT 60 PASS_REGULAR_EXPRESSION "\"fps\":[1-9]")
set_tests_properties(libtui_unit PROPERTIES TIMEOUT 120)
# Shared execution library: sandbox, checkpoints, rollbacks (spec §13.2).
add_library(asgend_sandbox STATIC src/sandbox/store.c src/sandbox/exec.c src/sandbox/isolate.c src/sandbox/textdiff.c)
target_include_directories(asgend_sandbox PUBLIC include)
target_link_libraries(asgend_sandbox PUBLIC PkgConfig::JSONC OpenSSL::Crypto Threads::Threads)
target_compile_definitions(asgend_sandbox PRIVATE _GNU_SOURCE)
target_compile_options(asgend_sandbox PRIVATE -Wall -Wextra -Wpedantic -Wshadow -Wformat=2 -Wstrict-prototypes -Wmissing-prototypes)
add_executable(asgend-sandbox clients/asgend_sandbox.c)
target_link_libraries(asgend-sandbox PRIVATE asgend_sandbox)
target_compile_definitions(asgend-sandbox PRIVATE _GNU_SOURCE)
target_compile_options(asgend-sandbox PRIVATE -Wall -Wextra -Wpedantic -Wshadow -Wformat=2 -Wstrict-prototypes -Wmissing-prototypes)
add_executable(test-sandbox-unit tests/test_sandbox_unit.c)
target_link_libraries(test-sandbox-unit PRIVATE asgend_sandbox)
target_compile_definitions(test-sandbox-unit PRIVATE _GNU_SOURCE)
target_compile_options(test-sandbox-unit PRIVATE -Wall -Wextra -Wpedantic -Wshadow -UNDEBUG)
add_test(NAME sandbox_unit COMMAND $<TARGET_FILE:test-sandbox-unit>)
set_tests_properties(sandbox_unit PROPERTIES TIMEOUT 60)
add_library(asgend_tui STATIC src/asgend_tui.c)
target_include_directories(asgend_tui PUBLIC include)
target_link_libraries(asgend_tui PUBLIC libtui)
target_compile_options(asgend_tui PRIVATE -Wall -Wextra -Wpedantic -Wshadow -Wformat=2 -Wstrict-prototypes -Wmissing-prototypes)
add_library(asgend_memory STATIC src/memory/index.c src/memory/extract.c src/memory/doc_common.c src/memory/extract_pdf.c src/memory/extract_ooxml.c src/memory/pipeline.c src/memory/plan.c src/memory/embedding.c src/memory/graph.c src/memory/chunks.c src/memory/ann.c src/memory/http.c)
target_include_directories(asgend_memory PUBLIC include)
target_link_libraries(asgend_memory PUBLIC PkgConfig::SQLITE PkgConfig::JSONC PkgConfig::CURL OpenSSL::Crypto ZLIB::ZLIB Threads::Threads m)
target_compile_definitions(asgend_memory PRIVATE _GNU_SOURCE)
target_compile_options(asgend_memory PRIVATE -Wall -Wextra -Wpedantic -Wshadow -Wformat=2 -Wstrict-prototypes -Wmissing-prototypes)
target_link_libraries(agent-orchestrator PRIVATE asgend_memory)
add_executable(asgend-memory clients/asgend-memory.c)
target_include_directories(asgend-memory PRIVATE include)
target_link_libraries(asgend-memory PRIVATE asgend_memory)
target_compile_options(asgend-memory PRIVATE -Wall -Wextra -Wpedantic -Wshadow -Wformat=2 -Wstrict-prototypes -Wmissing-prototypes)
add_executable(asgend-cli clients/asgend_cli.c clients/cli_text.c src/toml.c)
target_include_directories(asgend-cli PRIVATE include)
target_compile_definitions(asgend-cli PRIVATE _GNU_SOURCE)
target_link_libraries(asgend-cli PRIVATE PkgConfig::JSONC Threads::Threads asgend_tui)
target_compile_options(asgend-cli PRIVATE -Wall -Wextra -Wpedantic -Wshadow -Wformat=2 -Wstrict-prototypes -Wmissing-prototypes)
add_library(asgend_mcp_server STATIC asgend-mcp/mcp_server.c)
target_include_directories(asgend_mcp_server PUBLIC asgend-mcp)
target_link_libraries(asgend_mcp_server PUBLIC PkgConfig::JSONC Threads::Threads)
target_compile_definitions(asgend_mcp_server PRIVATE _GNU_SOURCE)
target_compile_options(asgend_mcp_server PRIVATE -Wall -Wextra -Wpedantic -Wshadow -Wformat=2 -Wstrict-prototypes -Wmissing-prototypes)
add_executable(asgend-mcp asgend-mcp/asgend_mcp.c)
target_link_libraries(asgend-mcp PRIVATE asgend_mcp_server)
target_compile_definitions(asgend-mcp PRIVATE _GNU_SOURCE)
target_compile_definitions(asgend-mcp PRIVATE ASGEND_DOCS_DIR_DEFAULT="${CMAKE_INSTALL_PREFIX}/share/asgend/docs/connector-sdk")
install(DIRECTORY docs/connector-sdk/ DESTINATION share/asgend/docs/connector-sdk)
add_executable(asgend-mcp-ui asgend-mcp-ui/asgend_mcp_ui.c)
target_link_libraries(asgend-mcp-ui PRIVATE asgend_mcp_server asgend_ui_render)
target_compile_definitions(asgend-mcp-ui PRIVATE _GNU_SOURCE)
target_compile_options(asgend-mcp-ui PRIVATE -Wall -Wextra -Wpedantic -Wshadow -Wformat=2 -Wstrict-prototypes -Wmissing-prototypes)
install(TARGETS asgend-mcp-ui RUNTIME DESTINATION bin)
install(DIRECTORY connector-sdk/ DESTINATION share/asgend/connector-sdk)
target_compile_options(asgend-mcp PRIVATE -Wall -Wextra -Wpedantic -Wshadow -Wformat=2 -Wstrict-prototypes -Wmissing-prototypes)
# Connector SDK for C and its examples. Example Connectors are built next to
# copies of their manifests in connector-examples/c/<name>/.
add_library(asgend_connector_client STATIC connector-sdk/c/asgend_connector_client.c)
target_include_directories(asgend_connector_client PUBLIC connector-sdk/c connector-sdk/include)
target_link_libraries(asgend_connector_client PUBLIC PkgConfig::JSONC)
target_compile_options(asgend_connector_client PRIVATE -Wall -Wextra -Wpedantic -Wshadow -Wformat=2 -Wstrict-prototypes -Wmissing-prototypes)
set(ASGEND_C_EXAMPLES_DIR ${CMAKE_BINARY_DIR}/connector-examples/c)
foreach(example hello_panel upper_node)
  add_executable(connector-example-${example} connector-sdk/examples/c/${example}/main.c)
  target_link_libraries(connector-example-${example} PRIVATE asgend_connector_client)
  target_compile_options(connector-example-${example} PRIVATE -Wall -Wextra -Wpedantic -Wshadow)
  set_target_properties(connector-example-${example} PROPERTIES OUTPUT_NAME ${example}
                        RUNTIME_OUTPUT_DIRECTORY ${ASGEND_C_EXAMPLES_DIR}/${example})
  configure_file(connector-sdk/examples/c/${example}/connector.json ${ASGEND_C_EXAMPLES_DIR}/${example}/connector.json COPYONLY)
endforeach()
add_library(connector-example-signature_hook MODULE connector-sdk/examples/c/signature_hook/signature_hook.c)
target_include_directories(connector-example-signature_hook PRIVATE connector-sdk/include)
target_link_libraries(connector-example-signature_hook PRIVATE PkgConfig::JSONC)
target_compile_options(connector-example-signature_hook PRIVATE -Wall -Wextra -Wpedantic -Wshadow)
set_target_properties(connector-example-signature_hook PROPERTIES OUTPUT_NAME signature_hook PREFIX lib
                      LIBRARY_OUTPUT_DIRECTORY ${ASGEND_C_EXAMPLES_DIR}/signature_hook)
configure_file(connector-sdk/examples/c/signature_hook/connector.json ${ASGEND_C_EXAMPLES_DIR}/signature_hook/connector.json COPYONLY)
# asgend-connector: new / check / test (mock host). Embeds the SDK files it
# vendors into new Connectors and the same schemas as the host.
add_custom_command(
    OUTPUT ${CMAKE_BINARY_DIR}/generated/connector_sdk_files.h
    COMMAND ${CMAKE_COMMAND} -DOUTPUT=${CMAKE_BINARY_DIR}/generated/connector_sdk_files.h
            "-DNAMES=SDK_PYTHON|SDK_TYPESCRIPT|SDK_C_SOURCE|SDK_C_HEADER"
            "-DFILES=${CMAKE_SOURCE_DIR}/connector-sdk/python/asgend_connector.py|${CMAKE_SOURCE_DIR}/connector-sdk/typescript/asgend_connector.ts|${CMAKE_SOURCE_DIR}/connector-sdk/c/asgend_connector_client.c|${CMAKE_SOURCE_DIR}/connector-sdk/c/asgend_connector_client.h"
            -P ${CMAKE_SOURCE_DIR}/cmake/EmbedFiles.cmake
    DEPENDS ${CMAKE_SOURCE_DIR}/connector-sdk/python/asgend_connector.py ${CMAKE_SOURCE_DIR}/connector-sdk/typescript/asgend_connector.ts
            ${CMAKE_SOURCE_DIR}/connector-sdk/c/asgend_connector_client.c ${CMAKE_SOURCE_DIR}/connector-sdk/c/asgend_connector_client.h
            ${CMAKE_SOURCE_DIR}/cmake/EmbedFiles.cmake
    COMMENT "Embedding Connector SDK files" VERBATIM)
add_custom_target(asgend-connector-sdk-files DEPENDS ${CMAKE_BINARY_DIR}/generated/connector_sdk_files.h)
add_executable(asgend-connector connector-sdk/cli/asgend_connector_cli.c src/toml.c)
target_include_directories(asgend-connector PRIVATE include connector-sdk/include ${CMAKE_BINARY_DIR}/generated)
add_dependencies(asgend-connector asgend-connector-embeds asgend-connector-sdk-files)
target_link_libraries(asgend-connector PRIVATE asgend_schema OpenSSL::Crypto ${CMAKE_DL_LIBS})
target_compile_definitions(asgend-connector PRIVATE _GNU_SOURCE)
target_compile_options(asgend-connector PRIVATE -Wall -Wextra -Wpedantic -Wshadow -Wformat=2 -Wstrict-prototypes -Wmissing-prototypes)
install(TARGETS asgend-connector RUNTIME DESTINATION bin)
add_executable(test-asgend-tui tests/test_tui_library.c)
target_include_directories(test-asgend-tui PRIVATE include)
target_link_libraries(test-asgend-tui PRIVATE asgend_tui)
target_compile_options(test-asgend-tui PRIVATE -Wall -Wextra -Wpedantic -Wshadow -Wformat=2 -UNDEBUG)
target_compile_definitions(test-asgend-tui PRIVATE _GNU_SOURCE)
if(ENABLE_SANITIZERS)
  target_compile_options(agent-orchestrator PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer -g)
  target_link_options(agent-orchestrator PRIVATE -fsanitize=address,undefined)
  target_compile_options(asgend-cli PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer -g)
  target_link_options(asgend-cli PRIVATE -fsanitize=address,undefined)
  target_compile_options(asgend_tui PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer -g)
  target_compile_options(test-asgend-tui PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer -g)
  target_link_options(test-asgend-tui PRIVATE -fsanitize=address,undefined)
  target_compile_options(asgend_memory PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer -g)
  target_compile_options(asgend-memory PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer -g)
  target_link_options(asgend-memory PRIVATE -fsanitize=address,undefined)
endif()
enable_testing()
find_package(Python3 COMPONENTS Interpreter REQUIRED)
add_test(NAME sandbox_acceptance COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/test_sandbox.py $<TARGET_FILE:agent-orchestrator> $<TARGET_FILE:asgend-sandbox> ${CMAKE_SOURCE_DIR})
set_tests_properties(sandbox_acceptance PROPERTIES TIMEOUT 300)
add_test(NAME performance_sandbox_checkpoint_smoke COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/test_benchmark_sandbox.py $<TARGET_FILE:asgend-sandbox> ${CMAKE_SOURCE_DIR})
set_tests_properties(performance_sandbox_checkpoint_smoke PROPERTIES TIMEOUT 300)
add_test(NAME integration COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration.py $<TARGET_FILE:agent-orchestrator> ${CMAKE_SOURCE_DIR})
# Spec §16.2 regressions: one script per defect; exit 77 = skipped (no browser).
foreach(regression IN ITEMS
        "01_webui_e2e:r1_webui_e2e:120"
        "02_thinking_timeouts:r2_thinking_timeouts:120"
        "03_multi_questions:r3_multi_questions:180"
        "04_final_answer_render:r4_final_answer_render:120"
        "05_uma_profiles:r5_uma_profiles:120"
        "06_tui_stream_navigation:r6_tui_stream_navigation:180")
  string(REPLACE ":" ";" parts "${regression}")
  list(GET parts 0 regression_name)
  list(GET parts 1 regression_script)
  list(GET parts 2 regression_timeout)
  add_test(NAME regression_${regression_name}
           COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/regressions/${regression_script}.py
                   $<TARGET_FILE:agent-orchestrator> ${CMAKE_SOURCE_DIR})
  set_tests_properties(regression_${regression_name} PROPERTIES
                       LABELS "regression" SKIP_RETURN_CODE 77 TIMEOUT ${regression_timeout})
endforeach()
add_test(NAME node_agent_c_core_e2e COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/server/tests/test_node_agent_c_core_e2e.py $<TARGET_FILE:agent-orchestrator>)
add_test(NAME release_gate_smoke COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/test_release_gate.py)
add_test(NAME performance_inventory COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/test_performance_inventory.py)
add_test(NAME performance_benchmark_methodology COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/test_benchmark_memory_vectors.py)
add_test(NAME performance_load_probe_smoke COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/test_smoke_control_plane_load.py)
set_tests_properties(performance_load_probe_smoke PROPERTIES TIMEOUT 15)
add_test(NAME performance_core_rpc_lifecycle_smoke COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/test_benchmark_core_rpc_lifecycle.py $<TARGET_FILE:agent-orchestrator> ${CMAKE_SOURCE_DIR})
set_tests_properties(performance_core_rpc_lifecycle_smoke PROPERTIES TIMEOUT 90)
add_test(NAME performance_sqlite_artifacts_smoke COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/test_benchmark_sqlite_artifacts.py $<TARGET_FILE:agent-orchestrator> ${CMAKE_SOURCE_DIR})
set_tests_properties(performance_sqlite_artifacts_smoke PROPERTIES TIMEOUT 90)
add_test(NAME performance_task_list_sql_ab_smoke COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/test_task_list_sql_ab.py $<TARGET_FILE:test-task-list-reference> ${CMAKE_SOURCE_DIR})
set_tests_properties(performance_task_list_sql_ab_smoke PROPERTIES TIMEOUT 60)
add_test(NAME performance_task_list_index_cost_smoke COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/test_task_list_index_cost.py)
set_tests_properties(performance_task_list_index_cost_smoke PROPERTIES TIMEOUT 90)
set_tests_properties(performance_benchmark_methodology PROPERTIES TIMEOUT 10)
set_tests_properties(performance_inventory PROPERTIES TIMEOUT 10)
add_test(NAME release_workflow_coverage COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/test_release_workflow_coverage.py)
add_test(NAME client_workflow_contract_triggers COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/test_client_workflow_contract_triggers.py)
add_test(NAME client_workflow_test_coverage COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/test_client_workflow_test_coverage.py)
add_test(NAME core_rpc_contract_inventory COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/test_core_rpc_contract_inventory.py ${CMAKE_SOURCE_DIR})
add_test(NAME core_rpc_runtime_contract COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/test_core_rpc_runtime_contract.py $<TARGET_FILE:agent-orchestrator> ${CMAKE_SOURCE_DIR})
set_tests_properties(core_rpc_runtime_contract PROPERTIES TIMEOUT 45)
add_test(NAME core_rpc_state_transitions COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/test_core_rpc_state_transitions.py $<TARGET_FILE:agent-orchestrator> ${CMAKE_SOURCE_DIR})
set_tests_properties(core_rpc_state_transitions PROPERTIES TIMEOUT 75)
add_test(NAME core_artifacts COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/test_core_artifacts.py $<TARGET_FILE:agent-orchestrator> ${CMAKE_SOURCE_DIR})
add_test(NAME core_db_atomicity COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/test_core_db_atomicity.py $<TARGET_FILE:agent-orchestrator> ${CMAKE_SOURCE_DIR})
add_executable(test-core-db-faults tests/test_core_db_faults.c src/db.c src/config.c src/toml.c)
target_include_directories(test-core-db-faults PRIVATE include)
target_link_libraries(test-core-db-faults PRIVATE PkgConfig::JSONC PkgConfig::SQLITE Threads::Threads)
target_compile_definitions(test-core-db-faults PRIVATE _GNU_SOURCE)
target_compile_options(test-core-db-faults PRIVATE -Wall -Wextra -Wpedantic -Wshadow -Wformat=2 -Wstrict-prototypes -Wmissing-prototypes)
add_test(NAME core_db_fault_injection COMMAND $<TARGET_FILE:test-core-db-faults>)
add_executable(test-task-list-c-api-benchmark tests/task_list_c_api_benchmark.c src/db.c src/config.c src/toml.c)
target_include_directories(test-task-list-c-api-benchmark PRIVATE include)
target_link_libraries(test-task-list-c-api-benchmark PRIVATE PkgConfig::JSONC PkgConfig::SQLITE Threads::Threads)
target_compile_definitions(test-task-list-c-api-benchmark PRIVATE _GNU_SOURCE ASGEND_DB_PERF_BENCHMARK)
target_compile_options(test-task-list-c-api-benchmark PRIVATE -Wall -Wextra -Wpedantic -Wshadow -Wformat=2 -Wstrict-prototypes -Wmissing-prototypes)
add_test(NAME performance_task_list_c_api_smoke COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/test_task_list_c_api_benchmark.py $<TARGET_FILE:test-task-list-c-api-benchmark> ${CMAKE_SOURCE_DIR})
set_tests_properties(performance_task_list_c_api_smoke PROPERTIES TIMEOUT 60)
add_executable(test-task-list-reference tests/task_list_reference.c src/db.c src/config.c src/toml.c)
target_include_directories(test-task-list-reference PRIVATE include)
target_link_libraries(test-task-list-reference PRIVATE PkgConfig::JSONC PkgConfig::SQLITE Threads::Threads)
target_compile_definitions(test-task-list-reference PRIVATE _GNU_SOURCE)
target_compile_options(test-task-list-reference PRIVATE -Wall -Wextra -Wpedantic -Wshadow -Wformat=2 -Wstrict-prototypes -Wmissing-prototypes)
set_tests_properties(core_db_fault_injection PROPERTIES TIMEOUT 10)
add_test(NAME core_shutdown_idle_client COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/test_core_shutdown.py $<TARGET_FILE:agent-orchestrator> ${CMAKE_SOURCE_DIR})
add_test(NAME core_config_strings COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/test_core_config_strings.py $<TARGET_FILE:agent-orchestrator> ${CMAKE_SOURCE_DIR})
add_test(NAME core_config_safe_update COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/test_core_config_safe_update.py $<TARGET_FILE:agent-orchestrator> ${CMAKE_SOURCE_DIR})
set_tests_properties(core_config_safe_update PROPERTIES TIMEOUT 20)
add_test(NAME core_provider_error_privacy COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/test_core_provider_error_privacy.py $<TARGET_FILE:agent-orchestrator> ${CMAKE_SOURCE_DIR})
add_test(NAME core_llm_sse_watchdog COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/test_core_llm_sse_watchdog.py $<TARGET_FILE:agent-orchestrator> ${CMAKE_SOURCE_DIR})
set_tests_properties(core_llm_sse_watchdog PROPERTIES TIMEOUT 90)
add_test(NAME core_http_status_mapping COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/test_core_http_status_mapping.py $<TARGET_FILE:agent-orchestrator> ${CMAKE_SOURCE_DIR})
add_test(NAME core_mcp_launcher_smoke COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/test_core_mcp_launcher.py $<TARGET_FILE:agent-orchestrator> ${CMAKE_SOURCE_DIR})
set_tests_properties(core_mcp_launcher_smoke PROPERTIES TIMEOUT 60)
if(ENABLE_SANITIZERS)
  set_tests_properties(core_mcp_launcher_smoke PROPERTIES ENVIRONMENT ASGEND_SANITIZED=1)
endif()
add_test(NAME ui_asset_upgrade COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/test_ui_asset_upgrade.py)
add_test(NAME cowork_pwa_contract COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/test_cowork_pwa_contract.py)
add_test(NAME voice_gateway_contract COMMAND ${Python3_EXECUTABLE} -m unittest discover -s ${CMAKE_SOURCE_DIR}/tests/voice_gateway -v)
add_test(NAME voice_model_role_guard COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/test_voice_model_role_guard.py $<TARGET_FILE:agent-orchestrator> ${CMAKE_SOURCE_DIR})
set_tests_properties(voice_gateway_contract PROPERTIES TIMEOUT 30 WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
set_tests_properties(voice_model_role_guard PROPERTIES TIMEOUT 40)
add_test(NAME tui_library_smoke COMMAND $<TARGET_FILE:test-asgend-tui>)
add_test(NAME tui_view_bench COMMAND $<TARGET_FILE:test-asgend-tui> --bench soft 1)
set_tests_properties(tui_view_bench PROPERTIES TIMEOUT 60 PASS_REGULAR_EXPRESSION "\"frames\":[1-9]")
add_test(NAME tui_terminal_layout COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/test_tui_terminal_layout.py $<TARGET_FILE:test-asgend-tui>)
add_test(NAME cli_terminal_layout COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/test_cli_terminal_layout.py $<TARGET_FILE:asgend-cli>)
add_test(NAME cli_stream_state_contract COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/test_cli_stream_state_contract.py ${CMAKE_SOURCE_DIR})
add_test(NAME cli_watch_reliability COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/test_cli_watch_reliability.py ${CMAKE_SOURCE_DIR})
add_test(NAME cli_rpc_timeout_contract COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/test_cli_rpc_timeout_contract.py ${CMAKE_SOURCE_DIR})
add_test(NAME cli_preview_stream_state_contract COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/test_cli_preview_stream_state_contract.py ${CMAKE_SOURCE_DIR})
add_test(NAME cli_secret_input_contract COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/test_cli_secret_input_contract.py $<TARGET_FILE:asgend-cli> ${CMAKE_SOURCE_DIR})
add_test(NAME cli_stream_event_contract COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/test_cli_stream_event_contract.py $<TARGET_FILE:agent-orchestrator> ${CMAKE_SOURCE_DIR})
add_test(NAME cli_session_contract COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/test_cli_session_contract.py ${CMAKE_SOURCE_DIR})
add_test(NAME cli_orchestrator_group_contract COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/test_cli_orchestrator_group_contract.py ${CMAKE_SOURCE_DIR})
add_test(NAME tui_visual_contract COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/test_tui_visual_contract.py ${CMAKE_SOURCE_DIR})
add_test(NAME memory_index_smoke COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/test_memory_index.py $<TARGET_FILE:asgend-memory>)
add_test(NAME memory_pipeline_smoke COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/test_memory_pipeline.py $<TARGET_FILE:asgend-memory>)
add_test(NAME memory_embedding_smoke COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/test_memory_embedding.py $<TARGET_FILE:asgend-memory>)
add_test(NAME memory_graph_smoke COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/test_memory_graph.py $<TARGET_FILE:asgend-memory>)
add_test(NAME memory_chunk_query_smoke COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/test_memory_chunk_query.py $<TARGET_FILE:asgend-memory>)
add_test(NAME memory_rerank_smoke COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/test_memory_rerank.py $<TARGET_FILE:asgend-memory>)
add_test(NAME memory_query_plan_smoke COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/test_memory_query_plan.py $<TARGET_FILE:asgend-memory>)
add_test(NAME retrieval_quality_smoke COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/test_retrieval_eval.py $<TARGET_FILE:asgend-memory> ${CMAKE_SOURCE_DIR})
add_test(NAME query_plan_eval_smoke COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/test_query_plan_eval.py $<TARGET_FILE:asgend-memory> ${CMAKE_SOURCE_DIR})
add_test(NAME memory_ann_smoke COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/test_memory_ann.py $<TARGET_FILE:asgend-memory>)
add_test(NAME memory_gc_smoke COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/test_memory_gc.py $<TARGET_FILE:asgend-memory>)
add_test(NAME memory_pdf_smoke COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/test_memory_pdf.py $<TARGET_FILE:asgend-memory>)
add_test(NAME memory_ooxml_smoke COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/test_memory_ooxml.py $<TARGET_FILE:asgend-memory>)
add_test(NAME performance_memory_scan_timeout_guard COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/test_memory_scan_timeout.py)
set_tests_properties(performance_memory_scan_timeout_guard PROPERTIES TIMEOUT 10)
add_test(NAME performance_memory_ann_quality_benchmark_smoke
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/scripts/benchmark_memory_ann_quality.py
    --binary $<TARGET_FILE:asgend-memory>
    --dataset ${CMAKE_SOURCE_DIR}/tests/fixtures/ann_quality_judged_dataset.json
    --output-json ${CMAKE_BINARY_DIR}/performance-memory-ann-quality-smoke.json
    --output-md ${CMAKE_BINARY_DIR}/performance-memory-ann-quality-smoke.md
    --output-manifest ${CMAKE_BINARY_DIR}/performance-memory-ann-quality-smoke-manifest.json
    --fixture-archive ${CMAKE_BINARY_DIR}/performance-memory-ann-quality-smoke-fixtures.tar.gz
    --smoke --timeout-seconds 45)
set_tests_properties(performance_memory_ann_quality_benchmark_smoke PROPERTIES TIMEOUT 120 FIXTURES_SETUP ann_quality_benchmark)
add_test(NAME performance_memory_ann_quality_verifier_smoke
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/scripts/verify_memory_ann_quality.py
    --result-json ${CMAKE_BINARY_DIR}/performance-memory-ann-quality-smoke.json
    --dataset ${CMAKE_SOURCE_DIR}/tests/fixtures/ann_quality_judged_dataset.json
    --manifest ${CMAKE_BINARY_DIR}/performance-memory-ann-quality-smoke-manifest.json
    --binary $<TARGET_FILE:asgend-memory>
    --harness ${CMAKE_SOURCE_DIR}/scripts/benchmark_memory_ann_quality.py
    --fixture-archive ${CMAKE_BINARY_DIR}/performance-memory-ann-quality-smoke-fixtures.tar.gz
    --output-json ${CMAKE_BINARY_DIR}/performance-memory-ann-quality-smoke-verification.json)
set_tests_properties(performance_memory_ann_quality_verifier_smoke PROPERTIES TIMEOUT 30 FIXTURES_REQUIRED ann_quality_benchmark)
set_tests_properties(integration PROPERTIES TIMEOUT 300)
set_tests_properties(node_agent_c_core_e2e PROPERTIES TIMEOUT 30)
set_tests_properties(cli_stream_event_contract PROPERTIES TIMEOUT 40)

# Every CTest case must have a finite timeout so an unexpected deadlock or
# orphaned child cannot occupy a runner indefinitely. Preserve the explicit,
# larger budgets configured above for long integration/SSE/MCP tests.
get_property(ASGEND_REGISTERED_TESTS DIRECTORY PROPERTY TESTS)
foreach(ASGEND_TEST_NAME IN LISTS ASGEND_REGISTERED_TESTS)
  get_test_property("${ASGEND_TEST_NAME}" TIMEOUT ASGEND_TEST_TIMEOUT)
  # get_test_property may report a <variable>-NOTFOUND sentinel.
  if(NOT ASGEND_TEST_TIMEOUT OR "${ASGEND_TEST_TIMEOUT}" MATCHES "NOTFOUND$" OR
     "${ASGEND_TEST_TIMEOUT}" STREQUAL "")
    set_tests_properties("${ASGEND_TEST_NAME}" PROPERTIES TIMEOUT 60)
  endif()
endforeach()
install(TARGETS agent-orchestrator RUNTIME DESTINATION bin)
install(TARGETS asgend-cli RUNTIME DESTINATION bin)
install(TARGETS asgend-memory RUNTIME DESTINATION bin)
install(TARGETS asgend-mcp RUNTIME DESTINATION bin)
install(TARGETS asgend_memory ARCHIVE DESTINATION lib)
install(TARGETS asgend_tui ARCHIVE DESTINATION lib)
install(FILES include/asgend_tui.h include/asgend_memory.h DESTINATION include)
install(PROGRAMS scripts/evaluate_memory_retrieval.py DESTINATION bin RENAME asgend-memory-evaluate)
install(PROGRAMS scripts/benchmark_memory_vectors.py DESTINATION bin RENAME asgend-memory-benchmark-vectors)
install(FILES scripts/performance_metrics.py DESTINATION bin)
install(DIRECTORY ui/ DESTINATION share/agent-orchestrator-c/ui)
install(DIRECTORY instructions/ DESTINATION share/agent-orchestrator-c/instructions)
add_executable(test-toml tests/test_toml.c src/toml.c)
target_include_directories(test-toml PRIVATE include)
target_link_libraries(test-toml PRIVATE PkgConfig::JSONC m)
target_compile_definitions(test-toml PRIVATE _GNU_SOURCE)
target_compile_options(test-toml PRIVATE -Wall -Wextra -Wpedantic -Wshadow -Wformat=2 -UNDEBUG)
add_test(NAME toml_config_unit COMMAND $<TARGET_FILE:test-toml>)
add_test(NAME jsonrpc_protocol_mock_acceptance COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/test_jsonrpc_protocol.py $<TARGET_FILE:agent-orchestrator> ${CMAKE_SOURCE_DIR})
set_tests_properties(jsonrpc_protocol_mock_acceptance PROPERTIES TIMEOUT 90)
add_executable(test-orchestration tests/test_orchestration.c tests/connector_stubs.c src/instructions.c src/classify.c src/resources.c src/formalize.c)
target_include_directories(test-orchestration PRIVATE include ${CMAKE_BINARY_DIR}/generated)
add_dependencies(test-orchestration asgend-instruction-templates)
target_link_libraries(test-orchestration PRIVATE PkgConfig::JSONC PkgConfig::SQLITE Threads::Threads)
target_compile_definitions(test-orchestration PRIVATE _GNU_SOURCE)
target_compile_options(test-orchestration PRIVATE -Wall -Wextra -Wpedantic -Wshadow -Wformat=2 -UNDEBUG)
add_test(NAME orchestration_unit COMMAND $<TARGET_FILE:test-orchestration>)
set_tests_properties(orchestration_unit PROPERTIES TIMEOUT 20)
add_test(NAME flexible_profile_acceptance COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/test_flexible_profile.py $<TARGET_FILE:agent-orchestrator> ${CMAKE_SOURCE_DIR})
set_tests_properties(flexible_profile_acceptance PROPERTIES TIMEOUT 240)
add_test(NAME task_pipeline_acceptance COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/test_pipeline.py $<TARGET_FILE:agent-orchestrator> ${CMAKE_SOURCE_DIR})
set_tests_properties(task_pipeline_acceptance PROPERTIES TIMEOUT 300)
# MCP 2026-07-28 conformance against the official SDK reference server; skipped (77)
# when the SDK is absent. ASGEND_MCP_PYTHON names an interpreter that has it.
add_test(NAME mcp_conformance COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/test_mcp_conformance.py $<TARGET_FILE:agent-orchestrator> ${CMAKE_SOURCE_DIR})
set_tests_properties(mcp_conformance PROPERTIES TIMEOUT 300 SKIP_RETURN_CODE 77)
add_test(NAME asgend_mcp_conformance COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/test_asgend_mcp.py $<TARGET_FILE:agent-orchestrator> $<TARGET_FILE:asgend-mcp> ${CMAKE_SOURCE_DIR})
set_tests_properties(asgend_mcp_conformance PROPERTIES TIMEOUT 300 SKIP_RETURN_CODE 77)
add_test(NAME connector_runtime_acceptance COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/test_connectors.py $<TARGET_FILE:agent-orchestrator> $<TARGET_FILE:asgend-cli> ${CMAKE_SOURCE_DIR})
set_tests_properties(connector_runtime_acceptance PROPERTIES TIMEOUT 300)
add_test(NAME connector_sdk_examples COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/test_connector_sdk_examples.py $<TARGET_FILE:agent-orchestrator> ${CMAKE_BINARY_DIR} ${CMAKE_SOURCE_DIR})
set_tests_properties(connector_sdk_examples PROPERTIES TIMEOUT 300)
add_test(NAME connector_tool COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/test_connector_tool.py ${CMAKE_BINARY_DIR} ${CMAKE_SOURCE_DIR})
set_tests_properties(connector_tool PROPERTIES TIMEOUT 600)
add_test(NAME connector_docs COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/test_connector_docs.py ${CMAKE_BINARY_DIR} ${CMAKE_SOURCE_DIR})
set_tests_properties(connector_docs PROPERTIES TIMEOUT 300)
add_test(NAME asgend_mcp_ui COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/test_asgend_mcp_ui.py $<TARGET_FILE:agent-orchestrator> $<TARGET_FILE:asgend-mcp-ui> ${CMAKE_BINARY_DIR} ${CMAKE_SOURCE_DIR})
set_tests_properties(asgend_mcp_ui PROPERTIES TIMEOUT 300)
add_test(NAME mcp_ui_agent_loop COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/test_mcp_ui_agent_loop.py ${CMAKE_BINARY_DIR} ${CMAKE_SOURCE_DIR})
set_tests_properties(mcp_ui_agent_loop PROPERTIES TIMEOUT 200)
add_test(NAME mcp_oauth COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/test_mcp_oauth.py $<TARGET_FILE:agent-orchestrator> ${CMAKE_SOURCE_DIR})
set_tests_properties(mcp_oauth PROPERTIES TIMEOUT 120)
add_test(NAME memory_eviction_e2e COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/test_memory_eviction.py $<TARGET_FILE:agent-orchestrator> ${CMAKE_SOURCE_DIR})
set_tests_properties(memory_eviction_e2e PROPERTIES TIMEOUT 90)
set_tests_properties(toml_config_unit PROPERTIES TIMEOUT 10)
add_executable(test-memplan tests/test_memplan.c src/memplan.c)
target_include_directories(test-memplan PRIVATE include)
target_compile_options(test-memplan PRIVATE -Wall -Wextra -Wpedantic -Wshadow -Wformat=2 -UNDEBUG)
add_test(NAME memplan_unit COMMAND $<TARGET_FILE:test-memplan>)
set_tests_properties(memplan_unit PROPERTIES TIMEOUT 10)
add_executable(test-cli-text tests/test_cli_text.c clients/cli_text.c)
target_include_directories(test-cli-text PRIVATE clients)
target_compile_definitions(test-cli-text PRIVATE _GNU_SOURCE)
target_link_libraries(test-cli-text PRIVATE libtui)
target_compile_options(test-cli-text PRIVATE -Wall -Wextra -Wpedantic -Wshadow -Wformat=2 -UNDEBUG)
add_test(NAME cli_text_unit COMMAND $<TARGET_FILE:test-cli-text>)
set_tests_properties(cli_text_unit PROPERTIES TIMEOUT 20 LABELS "regression")

# Sanitizer builds: suppress leaks owned by system libraries (fontconfig, Mesa)
# for every test; leaks in ASGEND code still fail.
if(ENABLE_SANITIZERS)
  get_property(_asgend_tests DIRECTORY PROPERTY TESTS)
  foreach(_test ${_asgend_tests})
    set_property(TEST ${_test} APPEND PROPERTY ENVIRONMENT
      "LSAN_OPTIONS=suppressions=${CMAKE_SOURCE_DIR}/libtui/tests/lsan.supp:print_suppressions=0")
  endforeach()
endif()

find_package(Python3 REQUIRED COMPONENTS Interpreter)
if(NOT IS_DIRECTORY "${LEX480_GENERATED}")
    message(FATAL_ERROR "Set LEX480_GENERATED to the locally prepared full AU catalog")
endif()
set(LEX480_NEUTRAL "${CMAKE_CURRENT_BINARY_DIR}/factory-tables")
set(factory_generator "${CMAKE_CURRENT_LIST_DIR}/../tools/prepare_verb86_tables.py")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${factory_generator}"
    "${LEX480_GENERATED}/factory-banks.inc" "${LEX480_GENERATED}/factory-reverbs.inc"
    "${LEX480_GENERATED}/larc-scales.inc")
execute_process(COMMAND "${Python3_EXECUTABLE}" -B "${factory_generator}" "${LEX480_GENERATED}" "${LEX480_NEUTRAL}"
    COMMAND_ERROR_IS_FATAL ANY)

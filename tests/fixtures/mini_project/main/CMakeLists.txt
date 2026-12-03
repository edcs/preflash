idf_component_register(SRCS "main.cpp"
                       INCLUDE_DIRS ".")
target_compile_features(${COMPONENT_LIB} PRIVATE cxx_std_20)
# thing is added after main, and answers all the same.
idf_component_get_property(thing_dir thing COMPONENT_DIR)
get_filename_component(thing_dir_name "${thing_dir}" NAME)
target_compile_definitions(${COMPONENT_LIB} PRIVATE "THING_DIR_NAME=\"${thing_dir_name}\"")
idf_component_get_property(header_only_alias header_only COMPONENT_ALIAS)
target_link_libraries(${COMPONENT_LIB} PRIVATE ${header_only_alias})

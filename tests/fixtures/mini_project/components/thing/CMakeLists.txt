if(ESP_PLATFORM)
    idf_component_register(SRCS "thing.c" "startup.c"
                           INCLUDE_DIRS "include"
                           REQUIRES esp_timer
                           EMBED_FILES "../../assets/hello.txt"
                           EMBED_TXTFILES "../../assets/notes.txt")
    target_compile_features(${COMPONENT_LIB} PUBLIC c_std_11)
    # Embedded after registering, under a name of its own.
    target_add_binary_data(${COMPONENT_LIB} "../../assets/notes.txt" TEXT RENAME_TO later.txt)
else()
    message(FATAL_ERROR "ESP_PLATFORM is not set")
endif()

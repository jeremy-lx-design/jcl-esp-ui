# jcl-esp-ui: on-device UI engine (views, settings menus, button / touch). ESP-IDF.
cmake_minimum_required(VERSION 3.16)
if(ESP_PLATFORM)
    idf_component_register(SRCS "src/jcl_ui.c"
                           INCLUDE_DIRS "include"
                           REQUIRES jcl-settings jcl-json jcl-esp-base jcl-esp-connect esp_driver_gpio esp_timer)
    return()
endif()

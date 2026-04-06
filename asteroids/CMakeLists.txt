idf_component_register(
    SRCS        "asteroids.c"
    INCLUDE_DIRS "include"
    REQUIRES    display buttons freertos esp_timer log newlib
)

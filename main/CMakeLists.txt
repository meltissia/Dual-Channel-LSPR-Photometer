idf_component_register(
    SRCS
        "main.c"
        "ads1220.c"
        "photometer.c"
        "photometer_output.c"
    INCLUDE_DIRS "."
    PRIV_REQUIRES
        esp_driver_spi
        esp_driver_gpio
        esp_timer
)
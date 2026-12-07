#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#include "ads1220.h"

#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "esp_rom_sys.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#define ADS1220_CMD_RDATA 0x10
#define ADS1220_CMD_POWERDOWN 0x02
#define ADS1220_CMD_RESET 0x06
#define ADS1220_CMD_RREG 0x20
#define ADS1220_CMD_START_SYNC 0x08
#define ADS1220_CMD_WREG 0x40

#define ADS1220_REGISTER_COUNT 4
#define ADS1220_REGISTER_0 0
#define ADS1220_REG0_NON_MUX_MASK 0x0F
#define ADS1220_REG0_MUX_SHIFT 4

#define ADS1220_CS_GPIO 5
#define ADS1220_DRDY_GPIO 16
#define ADS1220_SCLK_GPIO 18
#define ADS1220_MISO_GPIO 19
#define ADS1220_MOSI_GPIO 23

#define ADS1220_SPI_HOST SPI3_HOST
#define ADS1220_SPI_CLOCK_HZ 100000

#define ADS1220_RESET_DELAY_US 200
#define ADS1220_READY_POLL_DELAY_US 100

#define ADS1220_INTERNAL_REFERENCE_UV 2048000.0
#define ADS1220_FULL_SCALE_COUNTS 8388608.0
#define ADS1220_CONFIGURED_GAIN 1.0

#define ADS1220_RAW_POSITIVE_FULL_SCALE 8388607
#define ADS1220_RAW_NEGATIVE_FULL_SCALE (-8388608)

static spi_device_handle_t ads1220_handle = NULL;

/*
 * Hardware SPI transfer.
 * All buffers remain valid until spi_device_transmit() returns.
 */
static esp_err_t ads1220_spi_transfer(const uint8_t *tx, uint8_t *rx, size_t byte_count)
{
    if (ads1220_handle == NULL)
    {
        return ESP_ERR_INVALID_STATE;
    }

    if (tx == NULL || byte_count == 0 || byte_count > 4)
    {
        return ESP_ERR_INVALID_ARG;
    }

    spi_transaction_t transaction = {.length = byte_count * 8,
                                     .rxlength = rx != NULL ? byte_count * 8 : 0,
                                     .tx_buffer = tx,
                                     .rx_buffer = rx};

    return spi_device_transmit(ads1220_handle, &transaction);
}

/*
 * CS stays low across the command and optional data transfer.
 * SCLK, MOSI and MISO are controlled by the SPI peripheral.
 *
 * This driver is intended to be called from one task.
 */
static esp_err_t ads1220_exchange(uint8_t command, const uint8_t *tx_data, uint8_t *rx_data,
                                  size_t data_size, uint32_t command_delay_us)
{
    if (ads1220_handle == NULL)
    {
        return ESP_ERR_INVALID_STATE;
    }

    if (data_size > 3 || (data_size != 0 && tx_data == NULL))
    {
        return ESP_ERR_INVALID_ARG;
    }

    esp_err_t result = spi_device_acquire_bus(ads1220_handle, portMAX_DELAY);

    if (result != ESP_OK)
    {
        return result;
    }

    result = gpio_set_level(ADS1220_CS_GPIO, 0);

    if (result == ESP_OK)
    {
        esp_rom_delay_us(10);

        result = ads1220_spi_transfer(&command, NULL, 1);

        if (result == ESP_OK && data_size != 0)
        {
            if (command_delay_us != 0)
            {
                esp_rom_delay_us(command_delay_us);
            }

            result = ads1220_spi_transfer(tx_data, rx_data, data_size);
        }

        esp_rom_delay_us(10);
    }

    /* Release CS even if a transfer failed. */
    esp_err_t cs_result = gpio_set_level(ADS1220_CS_GPIO, 1);

    spi_device_release_bus(ads1220_handle);

    if (result != ESP_OK)
    {
        return result;
    }

    return cs_result;
}

static esp_err_t ads1220_send_command(uint8_t command)
{
    return ads1220_exchange(command, NULL, NULL, 0, 0);
}

static esp_err_t ads1220_wait_drdy(uint32_t timeout_ms)
{
    const int64_t start_us = esp_timer_get_time();
    const int64_t timeout_us = (int64_t)timeout_ms * 1000;

    /* Preserve the original high-then-low waiting sequence. */
    while (gpio_get_level(ADS1220_DRDY_GPIO) == 0)
    {
        if ((esp_timer_get_time() - start_us) > timeout_us)
        {
            return ESP_ERR_TIMEOUT;
        }

        esp_rom_delay_us(10);
    }

    while (gpio_get_level(ADS1220_DRDY_GPIO) != 0)
    {
        if ((esp_timer_get_time() - start_us) > timeout_us)
        {
            return ESP_ERR_TIMEOUT;
        }

        esp_rom_delay_us(50);
    }

    return ESP_OK;
}

esp_err_t ads1220_start_conversion(void) { return ads1220_send_command(ADS1220_CMD_START_SYNC); }

esp_err_t ads1220_power_down(void) { return ads1220_send_command(ADS1220_CMD_POWERDOWN); }

esp_err_t ads1220_reset(void)
{
    esp_err_t result = ads1220_send_command(ADS1220_CMD_RESET);

    if (result != ESP_OK)
    {
        return result;
    }

    esp_rom_delay_us(ADS1220_RESET_DELAY_US);

    return ESP_OK;
}

esp_err_t ads1220_recover(const uint8_t register_values[4])
{
    if (register_values == NULL)
    {
        return ESP_ERR_INVALID_ARG;
    }

    esp_err_t result = ads1220_reset();

    if (result != ESP_OK)
    {
        return result;
    }

    return ads1220_configure(register_values);
}

esp_err_t ads1220_wait_ready(uint32_t timeout_ms)
{
    const int64_t start_us = esp_timer_get_time();
    const int64_t timeout_us = (int64_t)timeout_ms * 1000;

    while (1)
    {
        if (gpio_get_level(ADS1220_DRDY_GPIO) == 0)
        {
            return ESP_OK;
        }

        if ((esp_timer_get_time() - start_us) >= timeout_us)
        {
            return ESP_ERR_TIMEOUT;
        }

        esp_rom_delay_us(ADS1220_READY_POLL_DELAY_US);
    }
}

esp_err_t ads1220_read_register(uint8_t register_address, uint8_t *register_value)
{
    if (register_value == NULL || register_address >= ADS1220_REGISTER_COUNT)
    {
        return ESP_ERR_INVALID_ARG;
    }

    const uint8_t command = (uint8_t)(ADS1220_CMD_RREG | (register_address << 2));

    const uint8_t dummy = 0x00;
    uint8_t received = 0;

    esp_err_t result = ads1220_exchange(command, &dummy, &received, 1, 0);

    if (result == ESP_OK)
    {
        *register_value = received;
    }

    return result;
}

esp_err_t ads1220_write_register(uint8_t register_address, uint8_t register_value)
{
    if (register_address >= ADS1220_REGISTER_COUNT)
    {
        return ESP_ERR_INVALID_ARG;
    }

    const uint8_t command = (uint8_t)(ADS1220_CMD_WREG | (register_address << 2));

    return ads1220_exchange(command, &register_value, NULL, 1, 0);
}

esp_err_t ads1220_select_input(ads1220_input_t input)
{
    if (input != ADS1220_INPUT_AIN0_AIN1 && input != ADS1220_INPUT_AIN2_AIN3)
    {
        return ESP_ERR_INVALID_ARG;
    }

    uint8_t reg_val = 0;

    esp_err_t result = ads1220_read_register(ADS1220_REGISTER_0, &reg_val);

    if (result != ESP_OK)
    {
        return result;
    }

    reg_val = (uint8_t)((reg_val & ADS1220_REG0_NON_MUX_MASK) |
                        ((uint8_t)input << ADS1220_REG0_MUX_SHIFT));

    result = ads1220_write_register(ADS1220_REGISTER_0, reg_val);

    if (result != ESP_OK)
    {
        return result;
    }

    uint8_t readback = 0;

    result = ads1220_read_register(ADS1220_REGISTER_0, &readback);

    if (result != ESP_OK)
    {
        return result;
    }

    if (readback != reg_val)
    {
        return ESP_ERR_INVALID_RESPONSE;
    }

    return ESP_OK;
}

esp_err_t ads1220_read_data(int32_t *conversion_value)
{
    if (conversion_value == NULL)
    {
        return ESP_ERR_INVALID_ARG;
    }

    const int max_reads = 6;
    int32_t previous_value = 0;
    bool have_previous = false;

    for (int read_index = 0; read_index < max_reads; read_index++)
    {
        const uint8_t tx_data[3] = {0x00, 0x00, 0x00};
        uint8_t rx_data[3] = {0};

        esp_err_t result =
            ads1220_exchange(ADS1220_CMD_RDATA, tx_data, rx_data, sizeof(tx_data), 10);

        if (result != ESP_OK)
        {
            return result;
        }

        const uint32_t raw_value =
            ((uint32_t)rx_data[0] << 16) | ((uint32_t)rx_data[1] << 8) | (uint32_t)rx_data[2];

        const int32_t current_value =
            (raw_value & 0x00800000U) ? (int32_t)raw_value - 16777216 : (int32_t)raw_value;

        /* Preserve the original repeated-read check. */
        if (have_previous && current_value == previous_value)
        {
            *conversion_value = current_value;
            return ESP_OK;
        }

        previous_value = current_value;
        have_previous = true;

        esp_rom_delay_us(100);
    }

    return ESP_ERR_INVALID_RESPONSE;
}

esp_err_t ads1220_read_single(int32_t *conversion_value, uint32_t timeout_ms)
{
    if (conversion_value == NULL)
    {
        return ESP_ERR_INVALID_ARG;
    }

    esp_err_t result = ads1220_start_conversion();

    if (result != ESP_OK)
    {
        return result;
    }

    result = ads1220_wait_drdy(timeout_ms);

    if (result != ESP_OK)
    {
        return result;
    }

    esp_rom_delay_us(1000);

    return ads1220_read_data(conversion_value);
}

esp_err_t ads1220_read_average(ads1220_input_t input, int32_t *average_value, uint32_t sample_count,
                               uint32_t timeout_ms, bool *saturated)
{
    if (average_value == NULL || saturated == NULL || sample_count == 0)
    {
        return ESP_ERR_INVALID_ARG;
    }

    *saturated = false;

    esp_err_t result = ads1220_select_input(input);

    if (result != ESP_OK)
    {
        return result;
    }

    int64_t sample_sum = 0;

    for (uint32_t i = 0; i < sample_count; i++)
    {
        int32_t sample_value = 0;

        result = ads1220_read_single(&sample_value, timeout_ms);

        if (result != ESP_OK)
        {
            return result;
        }

        if (sample_value == ADS1220_RAW_POSITIVE_FULL_SCALE ||
            sample_value == ADS1220_RAW_NEGATIVE_FULL_SCALE)
        {
            *saturated = true;
        }

        sample_sum += sample_value;
    }

    *average_value = (int32_t)(sample_sum / (int64_t)sample_count);

    return ESP_OK;
}

double ads1220_raw_to_microvolts(int32_t raw_value)
{
    return ((double)raw_value * ADS1220_INTERNAL_REFERENCE_UV) /
           (ADS1220_CONFIGURED_GAIN * ADS1220_FULL_SCALE_COUNTS);
}

esp_err_t ads1220_configure(const uint8_t register_values[4])
{
    if (register_values == NULL)
    {
        return ESP_ERR_INVALID_ARG;
    }

    for (uint8_t addr = 0; addr < ADS1220_REGISTER_COUNT; addr++)
    {
        esp_err_t result = ads1220_write_register(addr, register_values[addr]);

        if (result != ESP_OK)
        {
            return result;
        }

        uint8_t readback = 0;

        result = ads1220_read_register(addr, &readback);

        if (result != ESP_OK)
        {
            return result;
        }

        if (readback != register_values[addr])
        {
            printf("ADS1220 register %u mismatch: "
                   "expected 0x%02X, read 0x%02X\n",
                   (unsigned int)addr, (unsigned int)register_values[addr], (unsigned int)readback);

            return ESP_ERR_INVALID_RESPONSE;
        }

        printf("ADS1220 register %u verified: 0x%02X\n", (unsigned int)addr,
               (unsigned int)readback);
    }

    return ESP_OK;
}

esp_err_t ads1220_init(void)
{
    if (ads1220_handle != NULL)
    {
        return ESP_ERR_INVALID_STATE;
    }

    esp_err_t result = gpio_reset_pin(ADS1220_CS_GPIO);

    if (result != ESP_OK)
    {
        return result;
    }

    /* Preload the inactive CS level before enabling the output. */
    result = gpio_set_level(ADS1220_CS_GPIO, 1);

    if (result != ESP_OK)
    {
        return result;
    }

    const gpio_config_t cs_config = {.pin_bit_mask = 1ULL << ADS1220_CS_GPIO,
                                     .mode = GPIO_MODE_INPUT_OUTPUT,
                                     .pull_up_en = GPIO_PULLUP_DISABLE,
                                     .pull_down_en = GPIO_PULLDOWN_DISABLE,
                                     .intr_type = GPIO_INTR_DISABLE};

    result = gpio_config(&cs_config);

    if (result != ESP_OK)
    {
        return result;
    }

    result = gpio_set_level(ADS1220_CS_GPIO, 1);

    if (result != ESP_OK)
    {
        return result;
    }

    const gpio_config_t drdy_config = {.pin_bit_mask = 1ULL << ADS1220_DRDY_GPIO,
                                       .mode = GPIO_MODE_INPUT,
                                       .pull_up_en = GPIO_PULLUP_DISABLE,
                                       .pull_down_en = GPIO_PULLDOWN_DISABLE,
                                       .intr_type = GPIO_INTR_DISABLE};

    result = gpio_config(&drdy_config);

    if (result != ESP_OK)
    {
        return result;
    }

    const spi_bus_config_t bus_config = {.mosi_io_num = ADS1220_MOSI_GPIO,
                                         .miso_io_num = ADS1220_MISO_GPIO,
                                         .sclk_io_num = ADS1220_SCLK_GPIO,
                                         .quadwp_io_num = -1,
                                         .quadhd_io_num = -1,
                                         .max_transfer_sz = 4};

    result = spi_bus_initialize(ADS1220_SPI_HOST, &bus_config, SPI_DMA_DISABLED);

    if (result != ESP_OK)
    {
        return result;
    }

    const spi_device_interface_config_t device_config = {.clock_speed_hz = ADS1220_SPI_CLOCK_HZ,
                                                         .mode = 1,
                                                         .spics_io_num =
                                                             -1, /* CS is controlled manually. */
                                                         .queue_size = 1};

    result = spi_bus_add_device(ADS1220_SPI_HOST, &device_config, &ads1220_handle);

    if (result != ESP_OK)
    {
        spi_bus_free(ADS1220_SPI_HOST);
        return result;
    }

    printf("ADS1220 hardware SPI: SPI3_HOST, mode 1, %d Hz\n", ADS1220_SPI_CLOCK_HZ);

    printf("INIT CS BEFORE RESET = %d\n", gpio_get_level(ADS1220_CS_GPIO));

    esp_rom_delay_us(1000);

    result = ads1220_reset();

    printf("INIT CS AFTER RESET = %d\n", gpio_get_level(ADS1220_CS_GPIO));

    if (result != ESP_OK)
    {
        spi_bus_remove_device(ads1220_handle);
        ads1220_handle = NULL;
        spi_bus_free(ADS1220_SPI_HOST);
    }

    return result;
}
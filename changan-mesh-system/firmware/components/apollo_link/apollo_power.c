#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "driver/i2c_master.h"
#include "driver/gpio.h"
#include "apollo_power.h"

/* Power Deck C6: INA226 on I2C0, SDA=GPIO19, SCL=GPIO18, address 0x40. */
#define APOLLO_POWER_SDA_GPIO   19
#define APOLLO_POWER_SCL_GPIO   18
#define INA226_ADDRESS          0x40

#define INA226_REG_CONFIG       0x00
#define INA226_REG_SHUNT_VOLT   0x01
#define INA226_REG_BUS_VOLT     0x02
#define INA226_REG_POWER        0x03
#define INA226_REG_CURRENT      0x04
#define INA226_REG_CALIBRATION  0x05
#define INA226_REG_MASK_ENABLE  0x06
#define INA226_REG_MANUFACTURER 0xFE
#define INA226_REG_DIE_ID       0xFF

/* Rshunt=10mOhm, Current_LSB=1mA; CAL=0.00512/(0.01*0.001)=512. */
#define INA226_CALIBRATION      512U

#define I2C_TIMEOUT_MS          100

static const char *TAG = "apollo_power";
static i2c_master_bus_handle_t s_bus;
static i2c_master_dev_handle_t s_dev;

static esp_err_t reg_read(uint8_t reg, uint16_t *value) {
    uint8_t buf[2];
    esp_err_t err = i2c_master_transmit_receive(s_dev, &reg, 1, buf, sizeof(buf), I2C_TIMEOUT_MS);
    if (err == ESP_OK) {
        *value = ((uint16_t)buf[0] << 8) | buf[1];
    }
    return err;
}

static esp_err_t reg_write(uint8_t reg, uint16_t value) {
    uint8_t buf[3] = {reg, (uint8_t)(value >> 8), (uint8_t)value};
    return i2c_master_transmit(s_dev, buf, sizeof(buf), I2C_TIMEOUT_MS);
}

static void power_cleanup(void) {
    if (s_dev) {
        i2c_master_bus_rm_device(s_dev);
        s_dev = NULL;
    }
    if (s_bus) {
        i2c_del_master_bus(s_bus);
        s_bus = NULL;
    }
}

bool apollo_power_init(void) {
    if (s_dev) return true;

    const i2c_master_bus_config_t bus_cfg = {
        .i2c_port = I2C_NUM_0,
        .sda_io_num = APOLLO_POWER_SDA_GPIO,
        .scl_io_num = APOLLO_POWER_SCL_GPIO,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    esp_err_t err = i2c_new_master_bus(&bus_cfg, &s_bus);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "I2C bus init failed: %s", esp_err_to_name(err));
        s_bus = NULL;
        return false;
    }

    err = i2c_master_probe(s_bus, INA226_ADDRESS, I2C_TIMEOUT_MS);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "INA226 not found at 0x40 (SDA=GPIO%d SCL=GPIO%d)",
                 APOLLO_POWER_SDA_GPIO, APOLLO_POWER_SCL_GPIO);
        power_cleanup();
        return false;
    }

    const i2c_device_config_t dev_cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = INA226_ADDRESS,
        .scl_speed_hz = 100000,
    };
    err = i2c_master_bus_add_device(s_bus, &dev_cfg, &s_dev);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "INA226 device add failed: %s", esp_err_to_name(err));
        power_cleanup();
        return false;
    }

    uint16_t manufacturer = 0;
    uint16_t die = 0;
    if (reg_read(INA226_REG_MANUFACTURER, &manufacturer) != ESP_OK ||
        reg_read(INA226_REG_DIE_ID, &die) != ESP_OK ||
        manufacturer != 0x5449U || (die & 0xFFF0U) != 0x2260U) {
        ESP_LOGW(TAG, "INA226 identity check failed (manufacturer=0x%04X die=0x%04X)",
                 manufacturer, die);
        power_cleanup();
        return false;
    }

    if (reg_write(INA226_REG_CONFIG, 0x8000U) != ESP_OK) {
        ESP_LOGW(TAG, "INA226 reset failed");
        power_cleanup();
        return false;
    }
    vTaskDelay(pdMS_TO_TICKS(10) + 1);

    if (reg_write(INA226_REG_MASK_ENABLE, 0x0000U) != ESP_OK ||
        reg_write(INA226_REG_CALIBRATION, INA226_CALIBRATION) != ESP_OK ||
        reg_write(INA226_REG_CONFIG, 0x4127U) != ESP_OK) {
        ESP_LOGW(TAG, "INA226 configuration failed");
        power_cleanup();
        return false;
    }
    vTaskDelay(pdMS_TO_TICKS(10) + 1);

    ESP_LOGI(TAG, "INA226 ready: continuous measurement, 10mOhm, 1mA/LSB");
    return true;
}

bool apollo_power_read(float *vbus_v, float *shunt_mv, float *current_ma, float *power_mw) {
    if (!s_dev) return false;

    uint16_t bus = 0;
    uint16_t shunt = 0;
    uint16_t current = 0;
    uint16_t power = 0;
    if (reg_read(INA226_REG_BUS_VOLT, &bus) != ESP_OK ||
        reg_read(INA226_REG_SHUNT_VOLT, &shunt) != ESP_OK ||
        reg_read(INA226_REG_CURRENT, &current) != ESP_OK ||
        reg_read(INA226_REG_POWER, &power) != ESP_OK) {
        return false;
    }

    *vbus_v = (float)bus * 0.00125f;
    *shunt_mv = (float)(int16_t)shunt * 0.0025f;
    *current_ma = (float)(int16_t)current;
    *power_mw = (float)power * 25.0f;
    return true;
}

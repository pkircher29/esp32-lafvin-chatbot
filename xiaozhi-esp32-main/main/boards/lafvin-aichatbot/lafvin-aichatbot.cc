#include "wifi_board.h"
#include "codecs/box_audio_codec.h"
#include "display/lcd_display.h"
#include "display/emote_display.h"
#include "application.h"
#include "button.h"
#include "config.h"
#include "i2c_device.h"
#include "mcp_server.h"

#include <esp_log.h>
#include <esp_lcd_panel_vendor.h>
#include <driver/i2c_master.h>
#include <driver/spi_common.h>
#include <esp_lcd_touch_ft5x06.h>
#include <esp_lvgl_port.h>
#include <lvgl.h>
#include <mqtt_client.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#define TAG "LichuangDevBoard"

// ===== Chuck Custom: Grove Vision + MQTT =====
//
// The Grove Vision module hangs off the SAME physical I2C bus as the audio
// codec: GPIO 17 (SDA) / GPIO 18 (SCL), silkscreen-confirmed on the Lafvin
// board. There is one bus here, not two, so this code does NOT open its own
// I2C port -- it borrows the handle InitializeI2c() already created.
//
// Opening a second bus was the bootloop: i2c_new_master_bus() on an already
// registered port returns ESP_ERR_INVALID_STATE, the handle stayed NULL, and
// the reader task faulted on it.
#define GROVE_I2C_ADDR      0x50
#define GROVE_I2C_FREQ      400000

// MQTT settings are build-time configuration, never source constants.
// Set them in sdkconfig.defaults, or pass -D on the command line, e.g.
//
//   idf.py build -DCHUCK_MQTT_URI='"mqtt://192.168.1.2:1883"' \
//                -DCHUCK_MQTT_USER='"paul"' \
//                -DCHUCK_MQTT_PASS='"..."'
//
// With no URI configured the MQTT client is simply not started, so a stock
// build of this board is functional without a broker.
#ifndef CHUCK_MQTT_URI
#define CHUCK_MQTT_URI      ""
#endif
#ifndef CHUCK_MQTT_USER
#define CHUCK_MQTT_USER     ""
#endif
#ifndef CHUCK_MQTT_PASS
#define CHUCK_MQTT_PASS     ""
#endif

#define MQTT_SUB_TOPIC      "home/chuck/command"
#define MQTT_PUB_TOPIC      "home/chuck/state"
#define MQTT_PUB_PRESENCE   "home/chuck/presence"

static esp_mqtt_client_handle_t mqtt_client = NULL;
static i2c_master_bus_handle_t grove_i2c_bus = NULL;
static bool chuck_online = false;

// Forward declarations for Chuck extensions
static void chuck_mqtt_init(void);
static void chuck_i2c_init(i2c_master_bus_handle_t shared_bus);
static void chuck_i2c_task(void *arg);
static void mqtt_event_handler(void *handler_args, esp_event_base_t base, int32_t event_id, void *event_data);

// class Pca9557 : public I2cDevice {
// public:
//     Pca9557(i2c_master_bus_handle_t i2c_bus, uint8_t addr) : I2cDevice(i2c_bus, addr) {
//         WriteReg(0x01, 0x03);
//         WriteReg(0x03, 0xf8);
//     }

//     void SetOutputState(uint8_t bit, uint8_t level) {
//         uint8_t data = ReadReg(0x01);
//         data = (data & ~(1 << bit)) | (level << bit);
//         WriteReg(0x01, data);
//     }
// };

class CustomAudioCodec : public BoxAudioCodec {
private:
    gpio_num_t pa_en_pin_;

public:
    CustomAudioCodec(i2c_master_bus_handle_t i2c_bus, gpio_num_t pa_en_pin) 
        : BoxAudioCodec(i2c_bus, 
                       AUDIO_INPUT_SAMPLE_RATE, 
                       AUDIO_OUTPUT_SAMPLE_RATE,
                       AUDIO_I2S_GPIO_MCLK, 
                       AUDIO_I2S_GPIO_BCLK, 
                       AUDIO_I2S_GPIO_WS, 
                       AUDIO_I2S_GPIO_DOUT, 
                       AUDIO_I2S_GPIO_DIN,
                        pa_en_pin, // Use our own PA enable pin
                       AUDIO_CODEC_ES8311_ADDR, 
                       AUDIO_CODEC_ES7210_ADDR, 
                       AUDIO_INPUT_REFERENCE),
          pa_en_pin_(pa_en_pin) {
    }

    virtual void EnableOutput(bool enable) override {
        BoxAudioCodec::EnableOutput(enable);
        // Control PA enable directly via GPIO
        gpio_set_level(pa_en_pin_, enable ? 1 : 0);
    }
};

class LichuangDevBoard : public WifiBoard {
private:
    i2c_master_bus_handle_t i2c_bus_;
    // i2c_master_dev_handle_t pca9557_handle_;
    Button boot_button_;
    Display* display_;
    Camera* camera_ = nullptr;
    // Pca9557* pca9557_;

    const gpio_num_t lcd_cs_pin_ = GPIO_NUM_26;    // GPIO 47 is PSRAM CS on OPI boards — can't use
    const gpio_num_t pa_en_pin_ = GPIO_NUM_27;     // GPIO 48 is PSRAM CLK on OPI boards — can't use


    void InitializeI2c() {
        ESP_LOGI(TAG, "DEBUG: I2C bus recovery start");
        // GPIO 17/18 are used for I2C — do bus recovery first in case SDA is stuck low
        gpio_config_t io_conf = {};
        io_conf.intr_type = GPIO_INTR_DISABLE;
        io_conf.mode = GPIO_MODE_OUTPUT;
        io_conf.pin_bit_mask = (1ULL << AUDIO_CODEC_I2C_SDA_PIN) | (1ULL << AUDIO_CODEC_I2C_SCL_PIN);
        io_conf.pull_up_en = GPIO_PULLUP_ENABLE;
        io_conf.pull_down_en = GPIO_PULLDOWN_DISABLE;
        gpio_config(&io_conf);
        
        // Clock SCL up to 9 times to release any stuck device
        gpio_set_level(AUDIO_CODEC_I2C_SCL_PIN, 1);
        gpio_set_level(AUDIO_CODEC_I2C_SDA_PIN, 1);
        for (int i = 0; i < 9; i++) {
            gpio_set_level(AUDIO_CODEC_I2C_SCL_PIN, 0);
            esp_rom_delay_us(5);
            gpio_set_level(AUDIO_CODEC_I2C_SCL_PIN, 1);
            esp_rom_delay_us(5);
        }
        // Send STOP condition
        gpio_set_level(AUDIO_CODEC_I2C_SDA_PIN, 0);
        esp_rom_delay_us(5);
        gpio_set_level(AUDIO_CODEC_I2C_SCL_PIN, 1);
        esp_rom_delay_us(5);
        gpio_set_level(AUDIO_CODEC_I2C_SDA_PIN, 1);
        esp_rom_delay_us(5);
        
        ESP_LOGI(TAG, "DEBUG: I2C config start");
        // NOTE: this claims I2C port 1 for GPIO 17/18. Nothing else may call
        // i2c_new_master_bus() for port 1 again -- see chuck_i2c_init().
        i2c_master_bus_config_t i2c_bus_cfg = {
            .i2c_port = (i2c_port_t)1,
            .sda_io_num = AUDIO_CODEC_I2C_SDA_PIN,
            .scl_io_num = AUDIO_CODEC_I2C_SCL_PIN,
            .clk_source = I2C_CLK_SRC_DEFAULT,
            .glitch_ignore_cnt = 7,
            .intr_priority = 0,
            .trans_queue_depth = 0,
            .flags = {
                .enable_internal_pullup = 1,
            },
        };
        ESP_LOGI(TAG, "DEBUG: i2c_new_master_bus call");
        esp_err_t ret = i2c_new_master_bus(&i2c_bus_cfg, &i2c_bus_);
        ESP_LOGI(TAG, "DEBUG: i2c_new_master_bus returned %d", ret);
        ESP_ERROR_CHECK(ret);
        
        // Initialize LCD CS pin and PA enable pin
        ESP_LOGI(TAG, "DEBUG: GPIO config start");
        gpio_config_t io_conf2 = {};
        io_conf2.intr_type = GPIO_INTR_DISABLE;
        io_conf2.mode = GPIO_MODE_OUTPUT;
        io_conf2.pin_bit_mask = (1ULL << lcd_cs_pin_) | (1ULL << pa_en_pin_);
        io_conf2.pull_down_en = GPIO_PULLDOWN_DISABLE;
        io_conf2.pull_up_en = GPIO_PULLUP_DISABLE;
        gpio_config(&io_conf2);
        
        // Set LCD CS pin high by default (deselected)
        gpio_set_level(lcd_cs_pin_, 1);
        
        // Set PA enable pin low by default (disable speaker output)
        gpio_set_level(pa_en_pin_, 0);
        ESP_LOGI(TAG, "DEBUG: InitializeI2c done");
    }

    void InitializeSpi() {
        spi_bus_config_t buscfg = {};
        buscfg.mosi_io_num = GPIO_NUM_40;
        buscfg.miso_io_num = GPIO_NUM_NC;
        buscfg.sclk_io_num = GPIO_NUM_41;
        buscfg.quadwp_io_num = GPIO_NUM_NC;
        buscfg.quadhd_io_num = GPIO_NUM_NC;
        buscfg.max_transfer_sz = DISPLAY_WIDTH * DISPLAY_HEIGHT * sizeof(uint16_t);
        ESP_ERROR_CHECK(spi_bus_initialize(SPI3_HOST, &buscfg, SPI_DMA_CH_AUTO));
    }

    void InitializeButtons() {
        boot_button_.OnClick([this]() {
            auto& app = Application::GetInstance();
            // During startup (before connected), pressing BOOT button enters Wi-Fi config mode without reboot
            if (app.GetDeviceState() == kDeviceStateStarting) {
                EnterWifiConfigMode();
                return;
            }
            app.ToggleChatState();
        });

#if CONFIG_USE_DEVICE_AEC
        boot_button_.OnDoubleClick([this]() {
            auto& app = Application::GetInstance();
            if (app.GetDeviceState() == kDeviceStateIdle) {
                app.SetAecMode(app.GetAecMode() == kAecOff ? kAecOnDeviceSide : kAecOff);
            }
        });
#endif
    }

    void InitializeSt7789Display() {
        esp_lcd_panel_io_handle_t panel_io = nullptr;
        esp_lcd_panel_handle_t panel = nullptr;
        // Initialize LCD panel IO
        ESP_LOGD(TAG, "Install panel IO");
        esp_lcd_panel_io_spi_config_t io_config = {};
        io_config.cs_gpio_num = lcd_cs_pin_; // Use our own CS pin
        io_config.dc_gpio_num = GPIO_NUM_39;
        io_config.spi_mode = 0;
        io_config.pclk_hz = 40 * 1000 * 1000;
        io_config.trans_queue_depth = 10;
        io_config.lcd_cmd_bits = 8;
        io_config.lcd_param_bits = 8;
        ESP_ERROR_CHECK(esp_lcd_new_panel_io_spi(SPI3_HOST, &io_config, &panel_io));

        // Initialize ST7789 LCD driver
        ESP_LOGD(TAG, "Install LCD driver");
        esp_lcd_panel_dev_config_t panel_config = {};
        panel_config.reset_gpio_num = GPIO_NUM_4;
        panel_config.rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB;
        panel_config.bits_per_pixel = 16;
        ESP_ERROR_CHECK(esp_lcd_new_panel_st7789(panel_io, &panel_config, &panel));
        
        esp_lcd_panel_reset(panel);
        // pca9557_->SetOutputState(0, 0);

        esp_lcd_panel_init(panel);
        esp_lcd_panel_invert_color(panel, true);
        esp_lcd_panel_swap_xy(panel, DISPLAY_SWAP_XY);
        esp_lcd_panel_mirror(panel, DISPLAY_MIRROR_X, DISPLAY_MIRROR_Y);
        esp_lcd_panel_disp_on_off(panel, true);

#if CONFIG_USE_EMOTE_MESSAGE_STYLE
        display_ = new emote::EmoteDisplay(panel, panel_io, DISPLAY_WIDTH, DISPLAY_HEIGHT);
#else
        display_ = new SpiLcdDisplay(panel_io, panel,
            DISPLAY_WIDTH, DISPLAY_HEIGHT, DISPLAY_OFFSET_X, DISPLAY_OFFSET_Y, DISPLAY_MIRROR_X, DISPLAY_MIRROR_Y, DISPLAY_SWAP_XY);
#endif
    }

    // void InitializeTouch()
    // {
    //     esp_lcd_touch_handle_t tp;
    //     esp_lcd_touch_config_t tp_cfg = {
    //         .x_max = DISPLAY_HEIGHT,
    //         .y_max = DISPLAY_WIDTH,
    //         .rst_gpio_num = GPIO_NUM_NC, // Shared with LCD reset
    //         .int_gpio_num = GPIO_NUM_NC, 
    //         .levels = {
    //             .reset = 0,
    //             .interrupt = 0,
    //         },
    //         .flags = {
    //             .swap_xy = 1,
    //             .mirror_x = 1,
    //             .mirror_y = 0,
    //         },
    //     };
    //     esp_lcd_panel_io_handle_t tp_io_handle = NULL;
    //     esp_lcd_panel_io_i2c_config_t tp_io_config = ESP_LCD_TOUCH_IO_I2C_FT5x06_CONFIG();
    //     tp_io_config.scl_speed_hz = 400000;

    //     esp_lcd_new_panel_io_i2c(i2c_bus_, &tp_io_config, &tp_io_handle);
    //     esp_lcd_touch_new_i2c_ft5x06(tp_io_handle, &tp_cfg, &tp);
    //     assert(tp);

    //     /* Add touch input (for selected screen) */
    //     const lvgl_port_touch_cfg_t touch_cfg = {
    //         .disp = lv_display_get_default(), 
    //         .handle = tp,
    //     };

    //     if(touch_cfg.disp) {
    //         lvgl_port_add_touch(&touch_cfg);
    //     } else {
    //         ESP_LOGE(TAG, "Touch display is not initialized");
    //     }
    // }

    // NOTE before re-enabling: CAMERA_PIN_D3 is GPIO 17 and CAMERA_PIN_D1 is
    // GPIO 18 -- the same two pads the audio codec I2C bus uses. The camera
    // cannot be brought up as configured while that bus is live. Move the
    // camera data lines (or the codec bus) first; see HARDWARE.md.
    // void InitializeCamera() {
    //     // Open camera power
    //     pca9557_->SetOutputState(2, 0);

    //     camera_config_t config = {};
    //     config.ledc_channel = LEDC_CHANNEL_2;
    //     config.ledc_timer = LEDC_TIMER_2;
    //     config.pin_d0 = CAMERA_PIN_D0;
    //     config.pin_d1 = CAMERA_PIN_D1;
    //     config.pin_d2 = CAMERA_PIN_D2;
    //     config.pin_d3 = CAMERA_PIN_D3;
    //     config.pin_d4 = CAMERA_PIN_D4;
    //     config.pin_d5 = CAMERA_PIN_D5;
    //     config.pin_d6 = CAMERA_PIN_D6;
    //     config.pin_d7 = CAMERA_PIN_D7;
    //     config.pin_xclk = CAMERA_PIN_XCLK;
    //     config.pin_pclk = CAMERA_PIN_PCLK;
    //     config.pin_vsync = CAMERA_PIN_VSYNC;
    //     config.pin_href = CAMERA_PIN_HREF;
    //     config.pin_sccb_sda = -1;
    //     config.pin_sccb_scl = CAMERA_PIN_SIOC;
    //     config.sccb_i2c_port = 1;
    //     config.pin_pwdn = CAMERA_PIN_PWDN;
    //     config.pin_reset = CAMERA_PIN_RESET;
    //     config.xclk_freq_hz = XCLK_FREQ_HZ;
    //     config.pixel_format = PIXFORMAT_RGB565;
    //     config.frame_size = FRAMESIZE_QVGA;
    //     config.jpeg_quality = 12;
    //     config.fb_count = 1;
    //     config.fb_location = CAMERA_FB_IN_PSRAM;
    //     config.grab_mode = CAMERA_GRAB_WHEN_EMPTY;

    //     camera_ = new Esp32Camera(config);
    // }

    void InitializeTools() {
        auto &mcp_server = McpServer::GetInstance();
        mcp_server.AddTool("self.system.reconfigure_wifi",
            "End this conversation and enter WiFi configuration mode.\n"
            "**CAUTION** You must ask the user to confirm this action.",
            PropertyList(), [this](const PropertyList& properties) {
                EnterWifiConfigMode();
                return true;
            });
    }

public:
    LichuangDevBoard() : boot_button_(BOOT_BUTTON_GPIO) {
        ESP_LOGI(TAG, "DEBUG: InitializeI2c start");
        InitializeI2c();
        ESP_LOGI(TAG, "DEBUG: InitializeSpi start");
        InitializeSpi();
        ESP_LOGI(TAG, "DEBUG: InitializeSt7789Display start");
        InitializeSt7789Display();
        ESP_LOGI(TAG, "DEBUG: InitializeButtons start");
        InitializeButtons();
        ESP_LOGI(TAG, "DEBUG: InitializeTools start");
        InitializeTools();
        ESP_LOGI(TAG, "DEBUG: chuck_i2c_init start");
        // Share the bus created above rather than opening a second one.
        chuck_i2c_init(i2c_bus_);
        ESP_LOGI(TAG, "DEBUG: chuck_mqtt_init start");
        chuck_mqtt_init();
        ESP_LOGI(TAG, "DEBUG: RestoreBrightness start");
        GetBacklight()->RestoreBrightness();
        ESP_LOGI(TAG, "DEBUG: Board constructor done");
    }

    virtual AudioCodec* GetAudioCodec() override {
        static CustomAudioCodec audio_codec(
            i2c_bus_, 
            pa_en_pin_);
        return &audio_codec;
    }

    virtual Display* GetDisplay() override {
        return display_;
    }
    
    virtual Backlight* GetBacklight() override {
        static PwmBacklight backlight(DISPLAY_BACKLIGHT_PIN, DISPLAY_BACKLIGHT_OUTPUT_INVERT);
        return &backlight;
    }

    virtual Camera* GetCamera() override {
        return camera_;
    }
};

// ===== Chuck Custom: Grove Vision I2C Implementation =====
//
// Takes the bus handle the board already owns. Opening a second master bus on
// I2C port 1 -- which is what this function used to do -- fails with
// ESP_ERR_INVALID_STATE because InitializeI2c() registered that port first,
// and the resulting NULL handle then panicked the reader task on every boot.
static void chuck_i2c_init(i2c_master_bus_handle_t shared_bus) {
    if (shared_bus == NULL) {
        ESP_LOGE(TAG, "Chuck: no shared I2C bus; Grove Vision disabled");
        return;
    }
    grove_i2c_bus = shared_bus;
    ESP_LOGI(TAG, "Chuck: Grove Vision sharing codec I2C bus (SDA=%d, SCL=%d)",
             AUDIO_CODEC_I2C_SDA_PIN, AUDIO_CODEC_I2C_SCL_PIN);

    // Only now is it safe to start the reader.
    xTaskCreate(chuck_i2c_task, "chuck_i2c", 4096, NULL, 5, NULL);
}

static void chuck_i2c_task(void *arg) {
    ESP_LOGI(TAG, "Chuck: Grove Vision reader task started");
    uint8_t data[6];

    // Defensive: the task must never outlive a valid bus handle.
    if (grove_i2c_bus == NULL) {
        ESP_LOGE(TAG, "Chuck: Grove I2C bus is NULL; reader task exiting");
        vTaskDelete(NULL);
        return;
    }
    
    // First, run a bus scan to help debug
    vTaskDelay(pdMS_TO_TICKS(2000));
    ESP_LOGI(TAG, "Chuck: Scanning Grove Vision bus...");
    for (uint8_t addr = 0x08; addr <= 0x77; addr++) {
        esp_err_t ret = i2c_master_probe(grove_i2c_bus, addr, 100);
        if (ret == ESP_OK) {
            ESP_LOGI(TAG, "Chuck: Found I2C device at 0x%02x", addr);
        }
    }
    
    // Add the Grove Vision device to the bus
    i2c_master_dev_handle_t dev_handle = NULL;
    i2c_device_config_t dev_cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = GROVE_I2C_ADDR,
        .scl_speed_hz = GROVE_I2C_FREQ,
    };
    esp_err_t ret = i2c_master_bus_add_device(grove_i2c_bus, &dev_cfg, &dev_handle);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Chuck: Failed to add Grove Vision device to I2C bus: %s", esp_err_to_name(ret));
        vTaskDelete(NULL);
        return;
    }
    ESP_LOGI(TAG, "Chuck: Grove Vision device added to I2C bus");
    
    while (1) {
        // Try to read from Grove Vision AI V2
        // Protocol TBD — start with a generic read to see what responds
        ret = i2c_master_receive(dev_handle, data, sizeof(data), 1000);
        if (ret == ESP_OK) {
            ESP_LOGI(TAG, "Chuck: Grove data: %02x %02x %02x %02x %02x %02x",
                     data[0], data[1], data[2], data[3], data[4], data[5]);
            
            if (mqtt_client != NULL && chuck_online) {
                // Publish raw data to MQTT for HA to parse
                char payload[64];
                snprintf(payload, sizeof(payload),
                         "{\"raw\":\"%02x%02x%02x%02x%02x%02x\"}",
                         data[0], data[1], data[2], data[3], data[4], data[5]);
                esp_mqtt_client_publish(mqtt_client, MQTT_PUB_TOPIC, payload, 0, 1, 0);
            }
        } else {
            ESP_LOGD(TAG, "Chuck: No Grove data this cycle (%s)", esp_err_to_name(ret));
        }
        vTaskDelay(pdMS_TO_TICKS(3000)); // Poll every 3 seconds to be gentle
    }
}

// ===== Chuck Custom: MQTT Implementation =====
static void mqtt_event_handler(void *handler_args, esp_event_base_t base, int32_t event_id, void *event_data) {
    esp_mqtt_event_handle_t event = (esp_mqtt_event_handle_t)event_data;
    
    switch ((esp_mqtt_event_id_t)event_id) {
    case MQTT_EVENT_CONNECTED: {
        ESP_LOGI(TAG, "Chuck: MQTT connected to HA broker");
        chuck_online = true;
        esp_mqtt_client_subscribe(mqtt_client, MQTT_SUB_TOPIC, 1);
        // Publish presence
        esp_mqtt_client_publish(mqtt_client, MQTT_PUB_PRESENCE, 
                               "{\"status\":\"online\",\"device\":\"chuck\"}", 0, 1, 0);
        // Publish birth announcement for HA auto-discovery
        const char *birth_msg = "{"
            "\"name\":\"Chuck\","
            "\"unique_id\":\"chuck_lafvin\","
            "\"state_topic\":\"" MQTT_PUB_TOPIC "\","
            "\"availability_topic\":\"" MQTT_PUB_PRESENCE "\","
            "\"device\":{\"identifiers\":[\"chuck_lafvin\"],\"name\":\"Chuck-in-a-Box\",\"manufacturer\":\"Lafvin+Xiaozhi\"}"
            "}";
        esp_mqtt_client_publish(mqtt_client, "homeassistant/sensor/chuck/config", 
                               birth_msg, 0, 1, true); // retained
        break;
    }
    case MQTT_EVENT_DISCONNECTED:
        ESP_LOGW(TAG, "Chuck: MQTT disconnected from HA broker");
        chuck_online = false;
        break;
    case MQTT_EVENT_DATA: {
        ESP_LOGI(TAG, "Chuck: Received command on %.*s: %.*s",
                 event->topic_len, event->topic,
                 event->data_len, event->data);
        char msg[256];
        snprintf(msg, sizeof(msg), "%.*s", event->data_len, event->data);
        auto& app = Application::GetInstance();
        app.Alert("mqtt", msg, "happy", "");
        break;
    }
    case MQTT_EVENT_ERROR:
        ESP_LOGE(TAG, "Chuck: MQTT error — transport type: %d", 
                 event->error_handle->error_type);
        break;
    case MQTT_EVENT_SUBSCRIBED:
    case MQTT_EVENT_UNSUBSCRIBED:
    case MQTT_EVENT_PUBLISHED:
    case MQTT_EVENT_BEFORE_CONNECT:
    case MQTT_EVENT_DELETED:
    case MQTT_USER_EVENT:
    default:
        break;
    }
}

static void chuck_mqtt_init(void) {
    // No broker configured -> no MQTT. A stock build must not depend on one
    // person's home network being reachable.
    if (CHUCK_MQTT_URI[0] == '\0') {
        ESP_LOGI(TAG, "Chuck: no CHUCK_MQTT_URI configured; MQTT disabled");
        return;
    }

    ESP_LOGI(TAG, "Chuck: Initializing MQTT client");
    
    esp_mqtt_client_config_t mqtt_cfg = {
        .broker = {
            .address = {
                .uri = CHUCK_MQTT_URI,
            },
        },
        .credentials = {
            .username = CHUCK_MQTT_USER,
            .authentication = {
                .password = CHUCK_MQTT_PASS,
            },
        },
        .session = {
            .keepalive = 60,
        },
    };
    
    mqtt_client = esp_mqtt_client_init(&mqtt_cfg);
    if (mqtt_client == NULL) {
        ESP_LOGE(TAG, "Chuck: Failed to create MQTT client");
        return;
    }
    
    esp_mqtt_client_register_event(mqtt_client, (esp_mqtt_event_id_t)ESP_EVENT_ANY_ID, mqtt_event_handler, NULL);
    esp_err_t ret = esp_mqtt_client_start(mqtt_client);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Chuck: Failed to start MQTT client: %s", esp_err_to_name(ret));
        return;
    }
    
    ESP_LOGI(TAG, "Chuck: MQTT client started, will connect to " CHUCK_MQTT_URI);
}

DECLARE_BOARD(LichuangDevBoard);

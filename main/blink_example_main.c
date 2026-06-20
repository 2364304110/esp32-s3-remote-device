#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "driver/gpio.h"
#include "esp_event.h"
#include "esp_crt_bundle.h"
#include "esp_https_ota.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "mqtt_client.h"
#include "esp_netif.h"
#include "esp_rom_sys.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"
#include "nvs_flash.h"

#define DHT22_GPIO GPIO_NUM_4
#define BUZZER_GPIO GPIO_NUM_5
#define DHT22_READ_INTERVAL_MS 3000
#define WIFI_CONNECTED_BIT BIT0
#define MQTT_CONNECTED_BIT BIT1
#define MQTT_BROKER_URI "mqtt://broker.emqx.io:1883"
#define FIRMWARE_VERSION "2.0.1"

static const char *TAG = "DHT22";
static portMUX_TYPE dht22_mux = portMUX_INITIALIZER_UNLOCKED;
static EventGroupHandle_t wifi_event_group;
static esp_mqtt_client_handle_t mqtt_client;
static char mqtt_topic[80];
static char mqtt_command_topic[80];
static char mqtt_ota_topic[80];
static bool buzzer_on;
static bool ota_running;

static void buzzer_beep_task(void *arg)
{
    gpio_set_level(BUZZER_GPIO, 1);
    vTaskDelay(pdMS_TO_TICKS(200));
    gpio_set_level(BUZZER_GPIO, buzzer_on ? 1 : 0);
    vTaskDelete(NULL);
}

static void ota_task(void *arg)
{
    char *url = arg;
    ESP_LOGI(TAG, "OTA started: %s", url);

    esp_http_client_config_t http_config = {
        .url = url,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .timeout_ms = 15000,
        .keep_alive_enable = true,
    };
    esp_https_ota_config_t ota_config = {
        .http_config = &http_config,
    };

    esp_err_t result = esp_https_ota(&ota_config);
    if (result == ESP_OK) {
        ESP_LOGI(TAG, "OTA successful, restarting...");
        free(url);
        vTaskDelay(pdMS_TO_TICKS(1000));
        esp_restart();
    }

    ESP_LOGE(TAG, "OTA failed: %s", esp_err_to_name(result));
    ota_running = false;
    free(url);
    vTaskDelete(NULL);
}

static void mqtt_event_handler(void *handler_args, esp_event_base_t base,
                               int32_t event_id, void *event_data)
{
    esp_mqtt_event_handle_t event = event_data;

    switch ((esp_mqtt_event_id_t)event_id) {
    case MQTT_EVENT_CONNECTED:
        ESP_LOGI(TAG, "MQTT connected");
        ESP_LOGI(TAG, "Publishing topic: %s", mqtt_topic);
        ESP_LOGI(TAG, "Buzzer command topic: %s", mqtt_command_topic);
        ESP_LOGI(TAG, "OTA command topic: %s", mqtt_ota_topic);
        esp_mqtt_client_subscribe(mqtt_client, mqtt_command_topic, 1);
        esp_mqtt_client_subscribe(mqtt_client, mqtt_ota_topic, 1);
        xEventGroupSetBits(wifi_event_group, MQTT_CONNECTED_BIT);
        break;
    case MQTT_EVENT_DATA:
        if (event->topic_len == strlen(mqtt_command_topic) &&
            strncmp(event->topic, mqtt_command_topic, event->topic_len) == 0) {
            if (event->data_len == 2 && strncmp(event->data, "ON", 2) == 0) {
                buzzer_on = true;
                gpio_set_level(BUZZER_GPIO, 1);
                ESP_LOGI(TAG, "Remote command: buzzer ON");
            } else if (event->data_len == 3 &&
                       strncmp(event->data, "OFF", 3) == 0) {
                buzzer_on = false;
                gpio_set_level(BUZZER_GPIO, 0);
                ESP_LOGI(TAG, "Remote command: buzzer OFF");
            } else if (event->data_len == 4 &&
                       strncmp(event->data, "BEEP", 4) == 0) {
                xTaskCreate(buzzer_beep_task, "buzzer_beep", 2048, NULL, 5, NULL);
                ESP_LOGI(TAG, "Remote command: buzzer BEEP");
            } else {
                ESP_LOGW(TAG, "Unknown buzzer command; use ON, OFF or BEEP");
            }
        } else if (event->topic_len == strlen(mqtt_ota_topic) &&
                   strncmp(event->topic, mqtt_ota_topic, event->topic_len) == 0) {
            if (ota_running) {
                ESP_LOGW(TAG, "OTA already running");
                break;
            }

            char *url = calloc(1, event->data_len + 1);
            if (url == NULL) {
                ESP_LOGE(TAG, "Not enough memory for OTA URL");
                break;
            }
            memcpy(url, event->data, event->data_len);

            if (strncmp(url, "https://", 8) != 0) {
                ESP_LOGW(TAG, "OTA URL must start with https://");
                free(url);
                break;
            }

            ota_running = true;
            if (xTaskCreate(ota_task, "ota_task", 8192, url, 5, NULL) != pdPASS) {
                ESP_LOGE(TAG, "Could not start OTA task");
                ota_running = false;
                free(url);
            }
        }
        break;
    case MQTT_EVENT_DISCONNECTED:
        ESP_LOGW(TAG, "MQTT disconnected");
        xEventGroupClearBits(wifi_event_group, MQTT_CONNECTED_BIT);
        break;
    case MQTT_EVENT_ERROR:
        ESP_LOGE(TAG, "MQTT error");
        break;
    default:
        break;
    }
}

static void mqtt_start(void)
{
    if (mqtt_client != NULL) {
        return;
    }

    uint8_t mac[6];
    ESP_ERROR_CHECK(esp_read_mac(mac, ESP_MAC_WIFI_STA));
    snprintf(mqtt_topic, sizeof(mqtt_topic),
             "esp32/neve/%02X%02X%02X/telemetry",
             mac[3], mac[4], mac[5]);
    snprintf(mqtt_command_topic, sizeof(mqtt_command_topic),
             "esp32/neve/%02X%02X%02X/buzzer/set",
             mac[3], mac[4], mac[5]);
    snprintf(mqtt_ota_topic, sizeof(mqtt_ota_topic),
             "esp32/neve/%02X%02X%02X/ota/set",
             mac[3], mac[4], mac[5]);

    esp_mqtt_client_config_t mqtt_config = {
        .broker.address.uri = MQTT_BROKER_URI,
    };

    mqtt_client = esp_mqtt_client_init(&mqtt_config);
    ESP_ERROR_CHECK(esp_mqtt_client_register_event(
        mqtt_client, ESP_EVENT_ANY_ID, mqtt_event_handler, NULL));
    ESP_ERROR_CHECK(esp_mqtt_client_start(mqtt_client));
}

static void wifi_event_handler(void *arg, esp_event_base_t event_base,
                               int32_t event_id, void *event_data)
{
    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        ESP_LOGW(TAG, "Wi-Fi disconnected, reconnecting...");
        esp_wifi_connect();
        xEventGroupClearBits(wifi_event_group, WIFI_CONNECTED_BIT);
    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *event = (ip_event_got_ip_t *)event_data;
        ESP_LOGI(TAG, "Wi-Fi connected, IP: " IPSTR, IP2STR(&event->ip_info.ip));
        xEventGroupSetBits(wifi_event_group, WIFI_CONNECTED_BIT);
        mqtt_start();
    }
}

static void wifi_init(void)
{
    wifi_event_group = xEventGroupCreate();

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();

    wifi_init_config_t config = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&config));

    ESP_ERROR_CHECK(esp_event_handler_register(
        WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(
        IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_handler, NULL));

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));

    wifi_config_t saved_config = {0};
    ESP_ERROR_CHECK(esp_wifi_get_config(WIFI_IF_STA, &saved_config));
    if (saved_config.sta.ssid[0] == '\0') {
        ESP_LOGE(TAG, "No saved Wi-Fi configuration in NVS");
        return;
    }

    ESP_ERROR_CHECK(esp_wifi_start());
    ESP_LOGI(TAG, "Connecting with Wi-Fi configuration stored in NVS");
}

static bool wait_for_level(int level, int timeout_us)
{
    int64_t start = esp_timer_get_time();

    while (gpio_get_level(DHT22_GPIO) != level) {
        if (esp_timer_get_time() - start > timeout_us) {
            return false;
        }
    }

    return true;
}

static bool dht22_read(float *temperature, float *humidity)
{
    uint8_t data[5] = {0};
    bool ok = true;

    gpio_set_direction(DHT22_GPIO, GPIO_MODE_OUTPUT);
    gpio_set_level(DHT22_GPIO, 0);
    esp_rom_delay_us(1200);
    gpio_set_level(DHT22_GPIO, 1);
    esp_rom_delay_us(30);
    gpio_set_direction(DHT22_GPIO, GPIO_MODE_INPUT);

    portENTER_CRITICAL(&dht22_mux);

    if (!wait_for_level(0, 100) ||
        !wait_for_level(1, 100) ||
        !wait_for_level(0, 100)) {
        ok = false;
    }

    for (int bit = 0; ok && bit < 40; bit++) {
        if (!wait_for_level(1, 80)) {
            ok = false;
            break;
        }

        int64_t high_start = esp_timer_get_time();
        if (!wait_for_level(0, 120)) {
            ok = false;
            break;
        }

        int high_time = (int)(esp_timer_get_time() - high_start);
        data[bit / 8] <<= 1;
        if (high_time > 50) {
            data[bit / 8] |= 1;
        }
    }

    portEXIT_CRITICAL(&dht22_mux);

    if (!ok) {
        return false;
    }

    uint8_t checksum = data[0] + data[1] + data[2] + data[3];
    if (checksum != data[4]) {
        return false;
    }

    uint16_t raw_humidity = ((uint16_t)data[0] << 8) | data[1];
    uint16_t raw_temperature = ((uint16_t)(data[2] & 0x7F) << 8) | data[3];

    *humidity = raw_humidity / 10.0f;
    *temperature = raw_temperature / 10.0f;
    if (data[2] & 0x80) {
        *temperature = -*temperature;
    }

    return true;
}

void app_main(void)
{
    esp_err_t nvs_result = nvs_flash_init();
    if (nvs_result == ESP_ERR_NVS_NO_FREE_PAGES ||
        nvs_result == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ESP_ERROR_CHECK(nvs_flash_init());
    } else {
        ESP_ERROR_CHECK(nvs_result);
    }

    gpio_config_t io_config = {
        .pin_bit_mask = 1ULL << DHT22_GPIO,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&io_config));

    gpio_config_t buzzer_config = {
        .pin_bit_mask = 1ULL << BUZZER_GPIO,
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&buzzer_config));
    gpio_set_level(BUZZER_GPIO, 0);
    buzzer_on = false;

    ESP_LOGI(TAG, "Firmware version: %s", FIRMWARE_VERSION);
    ESP_LOGI(TAG, "DHT22 started on GPIO4; active-high buzzer on GPIO5");
    wifi_init();

    while (1) {
        float temperature = 0.0f;
        float humidity = 0.0f;

        if (dht22_read(&temperature, &humidity)) {
            ESP_LOGI(TAG, "Temperature: %.1f C, Humidity: %.1f %%", temperature, humidity);

            EventBits_t bits = xEventGroupGetBits(wifi_event_group);
            if ((bits & MQTT_CONNECTED_BIT) != 0) {
                char payload[160];
                long long uptime_seconds = esp_timer_get_time() / 1000000;
                snprintf(payload, sizeof(payload),
                         "{\"version\":\"%s\",\"temperature\":%.1f,"
                         "\"humidity\":%.1f,\"buzzer\":\"%s\","
                         "\"uptime_seconds\":%lld}",
                         FIRMWARE_VERSION, temperature, humidity,
                         buzzer_on ? "ON" : "OFF", uptime_seconds);
                int message_id = esp_mqtt_client_publish(
                    mqtt_client, mqtt_topic, payload, 0, 1, 0);
                ESP_LOGI(TAG, "MQTT published, message_id=%d: %s",
                         message_id, payload);
            }
        } else {
            ESP_LOGW(TAG, "Read failed. Check 3V3, GND and GPIO4 wiring.");
        }

        vTaskDelay(pdMS_TO_TICKS(DHT22_READ_INTERVAL_MS));
    }
}

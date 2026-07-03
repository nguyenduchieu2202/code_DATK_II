/*
 * SPDX-FileCopyrightText: 2021-2025 Espressif Systems (Shanghai) CO LTD
 * SPDX-License-Identifier: CC0-1.0
 * OpenThread Child Node - Real DHT11 (Temp & Humid) & Send CoAP
 */

#include <stdio.h>
#include <unistd.h>
#include <string.h>

#include "sdkconfig.h"
#include "esp_err.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_netif_types.h"
#include "esp_openthread.h"
#include "esp_openthread_lock.h"
#include "esp_openthread_netif_glue.h"
#include "esp_openthread_types.h"
#include "esp_ot_config.h"
#include "esp_vfs_eventfd.h"
#include "nvs_flash.h"
#include "ot_examples_common.h"

// THƯ VIỆN REPL CONSOLE
#include "esp_console.h"

// THƯ VIỆN COAP OPENTHREAD
#include "openthread/instance.h"
#include "openthread/coap.h"        
#include "openthread/message.h"     

// THƯ VIỆN ĐIỀU KHIỂN CHÂN GPIO & THỜI GIAN CHO DHT11
#include "driver/gpio.h"
#include "esp_rom_sys.h"

#if CONFIG_OPENTHREAD_STATE_INDICATOR_ENABLE
#include "ot_led_strip.h"
#endif

#if CONFIG_OPENTHREAD_CLI_ESP_EXTENSION
#include "esp_ot_cli_extension.h"
#endif 

#define TAG "ot_esp_child"

// =============================================================================
// CẤU HÌNH ĐỊA CHỈ IPV6 VÀ CHÂN CẢM BIẾN
// =============================================================================
#define BORDER_ROUTER_IPV6_ADDR "fdde:ad00:beef:0:2a5d:8e7d:e45a:b4e2" 
#define DHT11_PIN GPIO_NUM_4 // Chân DATA của DHT11 cắm vào GPIO 4

static portMUX_TYPE mux = portMUX_INITIALIZER_UNLOCKED;

// =============================================================================
// HÀM ĐỌC CẢM BIẾN DHT11 (CẢ NHIỆT ĐỘ & ĐỘ ẨM)
// =============================================================================
static int read_dht11(int *temperature, int *humidity) {
    uint8_t data[5] = {0, 0, 0, 0, 0};
    uint8_t last_state = 1;
    uint8_t counter = 0;
    uint8_t j = 0;

    // Đánh thức DHT11: Kéo chân DATA xuống mức thấp trong 20ms
    gpio_set_direction(DHT11_PIN, GPIO_MODE_OUTPUT);
    gpio_set_level(DHT11_PIN, 0);
    vTaskDelay(pdMS_TO_TICKS(20)); 
    
    // Nhả chân DATA lên mức cao và chuẩn bị đọc xung
    gpio_set_level(DHT11_PIN, 1);
    esp_rom_delay_us(40);
    gpio_set_direction(DHT11_PIN, GPIO_MODE_INPUT);

    // Tắt ngắt tạm thời để đọc chuỗi xung tốc độ cao chính xác
    portENTER_CRITICAL(&mux); 
    for (int i = 0; i < 85; i++) {
        counter = 0;
        while (gpio_get_level(DHT11_PIN) == last_state) {
            counter++;
            esp_rom_delay_us(1);
            if (counter == 255) break;
        }
        last_state = gpio_get_level(DHT11_PIN);
        if (counter == 255) break;

        // Bỏ qua 3 tín hiệu đầu tiên, bắt đầu dịch bit
        if ((i >= 4) && (i % 2 == 0)) {
            data[j / 8] <<= 1;
            if (counter > 40) {
                data[j / 8] |= 1; // Xung dài hơn 40 micro-giây là bit '1'
            }
            j++;
        }
    }
    portEXIT_CRITICAL(&mux); // Mở lại ngắt cho hệ thống FreeRTOS

    // Kiểm tra tính toàn vẹn của dữ liệu (Checksum)
    if ((j >= 40) && (data[4] == ((data[0] + data[1] + data[2] + data[3]) & 0xFF))) {
        *humidity    = data[0]; // Trích xuất mảng số 0 (Độ ẩm)
        *temperature = data[2]; // Trích xuất mảng số 2 (Nhiệt độ)
        return 0; // Thành công
    }
    return -1; // Đọc lỗi hoặc sai Checksum
}

// =============================================================================
// TASK FREERTOS: ĐỌC DHT11 VÀ BẮN COAP CHU KỲ 5 GIÂY
// =============================================================================
static void send_coap_dht11_data_task(void *pvParameters) {
    // Đợi 15 giây ban đầu để mạch kết nối parent ổn định
    vTaskDelay(pdMS_TO_TICKS(15000)); 

    // Khởi động dịch vụ CoAP Client
    otInstance *init_instance = esp_openthread_get_instance();
    if (init_instance != NULL) {
        esp_openthread_lock_acquire(portMAX_DELAY);
        otCoapStart(init_instance, OT_DEFAULT_COAP_PORT); 
        esp_openthread_lock_release();
    }

    while (1) {
        otInstance *instance = esp_openthread_get_instance();
        
        if (instance != NULL && otThreadGetDeviceRole(instance) >= OT_DEVICE_ROLE_CHILD) {
            int real_temp = 0;
            int real_hum = 0;
            
            // 🌟 Gọi hàm đọc DHT11 (Truyền cả biến nhiệt độ và độ ẩm vào)
            if (read_dht11(&real_temp, &real_hum) == 0) {
                char payload[32]; // Tăng kích thước mảng để chứa chuỗi dài hơn
                
                // Đóng gói 2 thông số vào 1 chuỗi hiển thị đẹp mắt (VD: "31 C | 65 %")
                sprintf(payload, "%d C | %d %%", real_temp, real_hum); 

                esp_openthread_lock_acquire(portMAX_DELAY);

                otMessage *message = otCoapNewMessage(instance, NULL);
                if (message != NULL) {
                    otCoapMessageInit(message, OT_COAP_TYPE_NON_CONFIRMABLE, OT_COAP_CODE_POST);
                    otCoapMessageAppendUriPathOptions(message, "temperature");
                    otCoapMessageSetPayloadMarker(message);
                    otMessageAppend(message, (const uint8_t *)payload, strlen(payload));

                    otMessageInfo messageInfo;
                    memset(&messageInfo, 0, sizeof(messageInfo));
                    otIp6AddressFromString(BORDER_ROUTER_IPV6_ADDR, &messageInfo.mPeerAddr);
                    messageInfo.mPeerPort = OT_DEFAULT_COAP_PORT; 

                    otError error = otCoapSendRequest(instance, message, &messageInfo, NULL, NULL);
                    
                    if (error == OT_ERROR_NONE) {
                        ESP_LOGI(TAG, "--------------------------------------------------");
                        ESP_LOGI(TAG, "-> [HIẾU MESH] ĐÃ GỬI COAP: NHIỆT ĐỘ %d°C - ĐỘ ẨM %d%%", real_temp, real_hum);
                    } else {
                        ESP_LOGE(TAG, "Loi tao request CoAP: %s", otThreadErrorToString(error));
                        otMessageFree(message); 
                    }
                }
                esp_openthread_lock_release();
            } else {
                ESP_LOGE(TAG, "⚠️ Lỗi đọc cảm biến DHT11. Bỏ qua lượt gửi này...");
            }
        } else {
            ESP_LOGW(TAG, "Trang thai Mesh: Mach chua join mang Thread... Dang doi hieu go lenh...");
        }

        vTaskDelay(pdMS_TO_TICKS(5000)); 
    }
}

// =============================================================================
// HÀM MAIN CHÍNH
// =============================================================================
void app_main(void)
{
    esp_vfs_eventfd_config_t eventfd_config = {
        .max_fds = 3,
    };

    ESP_ERROR_CHECK(nvs_flash_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_vfs_eventfd_register(&eventfd_config));

#if CONFIG_OPENTHREAD_CLI
    ot_console_start();
#endif

    static esp_openthread_config_t config = {
        .netif_config = ESP_NETIF_DEFAULT_OPENTHREAD(),
        .platform_config = {
            .radio_config = ESP_OPENTHREAD_DEFAULT_RADIO_CONFIG(),
            .host_config = ESP_OPENTHREAD_DEFAULT_HOST_CONFIG(),
            .port_config = ESP_OPENTHREAD_DEFAULT_PORT_CONFIG(),
        },
    };

    ESP_ERROR_CHECK(esp_openthread_start(&config));

#if CONFIG_OPENTHREAD_CLI_ESP_EXTENSION
    esp_cli_custom_command_init();
#endif

#if CONFIG_OPENTHREAD_NETWORK_AUTO_START
    ot_network_auto_start();
#endif

    // Kích hoạt Task đọc DHT11 và gửi dữ liệu
    xTaskCreate(send_coap_dht11_data_task, "coap_sender_task", 4096, NULL, 5, NULL);
}
//ot dataset active -x
//ot dataset set active 0e080000000000000000000300000b4a0300000b35060004001fffe00208dead00beef00cafe0708fddead00beef00000510e9d113219c7247b313123363bb4126e5030a4f70656e5468726561640102159e041086670b8f0ef3806c9928acc48baaf8030c0402a0f7f8
//ot dataset commit active
//ot mode r s n
//ot ifconfig up
//ot thread start

//netstat -ano | findstr :1883
//taskkill /PID <PID> /F
//mosquitto -c "C:\Program Files\mosquitto\mosquitto.conf" -v

//fdde:ad00:beef:0:2a5d:8e7d:e45a:b4e2
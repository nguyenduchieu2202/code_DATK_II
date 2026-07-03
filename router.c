/*
 * SPDX-FileCopyrightText: 2021-2025 Espressif Systems (Shanghai) CO LTD
 * SPDX-License-Identifier: CC0-1.0
 * OpenThread Border Router + CoAP to MQTT Gateway
 */

#include <stdio.h>
#include <string.h>

#include "sdkconfig.h"
#include "esp_check.h"
//#include "esp_coexist.h"
#include "esp_err.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_wifi.h"               // THÊM: Thư viện Wi-Fi
#include "mqtt_client.h"             // THÊM: Thư viện MQTT
#include "openthread/coap.h"        // THÊM: Thư viện CoAP của OpenThread
#include "esp_openthread.h"
#include "esp_openthread_lock.h"
#include "esp_openthread_netif_glue.h"
#include "esp_openthread_spinel.h"
#include "esp_openthread_types.h"
#if CONFIG_OPENTHREAD_CLI_ESP_EXTENSION
#include "esp_ot_cli_extension.h"
#endif 
#include "esp_ot_config.h"
#include "esp_vfs_dev.h"
#include "esp_vfs_eventfd.h"
#include "mdns.h"
#include "nvs_flash.h"
#include "ot_examples_br.h"
#include "ot_examples_common.h"

#if CONFIG_OPENTHREAD_STATE_INDICATOR_ENABLE
#include "ot_led_strip.h"
#endif

#define TAG "esp_ot_br_gateway"

// =============================================================================
// CẤU HÌNH THÔNG SỐ (Hiếu sửa lại cho đúng với mạng nhà bạn nhé)
// =============================================================================
#define WIFI_SSID           "IoT_Network"
#define WIFI_PASS           "12345678"
#define MOSQUITTO_BROKER_URL "mqtt://192.168.137.1:1883" // Thay 111.222.33.44 bằng IP máy tính của bạn
#define MQTT_TOPIC          "bkhn/iot/test"

static esp_mqtt_client_handle_t mqtt_client = NULL;
static bool wifi_connected = false;
static bool mqtt_connected = false;

// =============================================================================
// 1. QUẢN LÝ SỰ KIỆN WI-FI
// =============================================================================
static void wifi_event_handler(void* arg, esp_event_base_t event_base, int32_t event_id, void* event_data) {
    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        ESP_LOGI(TAG, "Wi-Fi mat ket noi, dang thu ket noi lai...");
        wifi_connected = false;
        esp_wifi_connect();
    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t* event = (ip_event_got_ip_t*) event_data;
        ESP_LOGI(TAG, "Da lay duoc IP tu Wi-Fi: " IPSTR, IP2STR(&event->ip_info.ip));
        wifi_connected = true;
    }
}

static void init_wifi(void) {
    esp_netif_create_default_wifi_sta();
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    esp_event_handler_instance_t instance_any_id;
    esp_event_handler_instance_t instance_got_ip;
    ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, NULL, &instance_any_id));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_handler, NULL, &instance_got_ip));

    wifi_config_t wifi_config = {
        .sta = {
            .ssid = WIFI_SSID,
            .password = WIFI_PASS,
        },
    };
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_config));
    ESP_ERROR_CHECK(esp_wifi_start());

    esp_wifi_set_ps(WIFI_PS_NONE);
}

// =============================================================================
// 2. QUẢN LÝ SỰ KIỆN MQTT
// =============================================================================
static void mqtt_event_handler(void *handler_args, esp_event_base_t event_base, int32_t event_id, void *event_data) {
    esp_mqtt_event_handle_t event = event_data;
    switch ((esp_mqtt_event_id_t)event_id) {
        case MQTT_EVENT_CONNECTED:
            ESP_LOGI(TAG, "Da ket noi thanh cong toi Mosquitto Broker trên máy tính!");
            mqtt_connected = true;
            break;
        case MQTT_EVENT_DISCONNECTED:
            ESP_LOGI(TAG, "Mat ket noi toi Mosquitto Broker");
            mqtt_connected = false;
            break;
        default:
            break;
    }
}

static void init_mqtt(void) {
    esp_mqtt_client_config_t mqtt_cfg = {
        .broker.address.uri = MOSQUITTO_BROKER_URL,
    };
    mqtt_client = esp_mqtt_client_init(&mqtt_cfg);
    esp_mqtt_client_register_event(mqtt_client, ESP_EVENT_ANY_ID, mqtt_event_handler, NULL);
    esp_mqtt_client_start(mqtt_client);
}

// =============================================================================
// 3. COAP SERVER HANDLER (ĐÃ GỠ LỖI DEADLOCK)
// =============================================================================
static void temperature_coap_handler(void *aContext, otMessage *aMessage, const otMessageInfo *aMessageInfo) {
    char payload_buf[32] = {0}; 
    uint16_t length = otMessageGetLength(aMessage) - otMessageGetOffset(aMessage);
    
    if (length > sizeof(payload_buf) - 1) {
        length = sizeof(payload_buf) - 1;
    }

    // 1. Đọc nội dung số nhiệt độ từ gói CoAP
    otMessageRead(aMessage, otMessageGetOffset(aMessage), payload_buf, length);
    payload_buf[length] = '\0'; 
    ESP_LOGI(TAG, "======> [GATEWAY] NHAN DU LIEU COAP THANH CONG: [%s]", payload_buf);

    // KHÔNG CẦN KHÓA LUỒNG Ở ĐÂY VÌ ĐÃ NẰM SẴN TRONG LÕI OPENTHREAD!
    
    //otMessage *response = otCoapNewMessage((otInstance *)aContext, NULL);
    //if (response != NULL) {
        //otCoapMessageInitResponse(response, aMessage, OT_COAP_TYPE_ACKNOWLEDGMENT, OT_COAP_CODE_CHANGED);
        //otError error = otCoapSendResponse((otInstance *)aContext, response, aMessageInfo);
        //if (error != OT_ERROR_NONE) {
            //ESP_LOGE(TAG, "Gửi phản hồi ACK CoAP thất bại: %s", otThreadErrorToString(error));
           // otMessageFree(response); 
        //}
    //}

    // 2. Thực hiện dịch giao thức: Đẩy chuỗi lên Mosquitto Broker qua Wi-Fi
    if (mqtt_connected && mqtt_client != NULL) {
        // QoS bằng 0 để không bị nghẽn mạng
        int msg_id = esp_mqtt_client_publish(mqtt_client, MQTT_TOPIC, payload_buf, 0, 0, 0);
        if (msg_id >= 0) {
            ESP_LOGI(TAG, "Da doi sang MQTT va Publish len Topic [%s]", MQTT_TOPIC);
        } else {
            ESP_LOGE(TAG, "Lỗi gửi MQTT Publish thất bại!");
        }
    } else {
        ESP_LOGE(TAG, "Loi: Khong the chuyen sang MQTT vi chua ket noi den Broker.");
    }
}

static void start_coap_server(otInstance *aInstance) {
    static otCoapResource temp_resource;
    memset(&temp_resource, 0, sizeof(temp_resource));
    
    // Đăng ký đường dẫn URL nhận tin là: "temperature"
    temp_resource.mUriPath = "temperature";
    temp_resource.mHandler = temperature_coap_handler;
    temp_resource.mContext = aInstance;

    otCoapStart(aInstance, OT_DEFAULT_COAP_PORT);
    otCoapAddResource(aInstance, &temp_resource);
    ESP_LOGI(TAG, "CoAP Server đã khởi động thành công trên Port: %d", OT_DEFAULT_COAP_PORT);
}

// =============================================================================
// 4. HÀM MAIN CHÍNH CỦA HỆ THỐNG
// =============================================================================
void app_main(void)
{
    size_t max_eventfd = 3;

#if CONFIG_OPENTHREAD_RADIO_NATIVE || CONFIG_OPENTHREAD_RADIO_SPINEL_SPI
    max_eventfd++;
#endif
#if CONFIG_OPENTHREAD_RADIO_TREL
    max_eventfd++;
#endif
    esp_vfs_eventfd_config_t eventfd_config = {
        .max_fds = max_eventfd,
    };
    ESP_ERROR_CHECK(esp_vfs_eventfd_register(&eventfd_config));
    
    // Khởi tạo các thành phần phần cứng nền tảng
    ESP_ERROR_CHECK(nvs_flash_init());
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    
    // -------------------------------------------------------------------------
    // Khởi động Wi-Fi và MQTT Client kết nối tới máy tính trước
    // -------------------------------------------------------------------------
    ESP_LOGI(TAG, "Dang khoi dong ket noi Wi-Fi STA...");
    init_wifi();
    
    ESP_LOGI(TAG, "Dang khoi dong MQTT Client...");
    init_mqtt();

    ESP_ERROR_CHECK(mdns_init());
    ESP_ERROR_CHECK(mdns_hostname_set("esp-ot-br"));

#if CONFIG_OPENTHREAD_CLI
    ot_console_start();
#endif

#if CONFIG_ESP_COEX_EXTERNAL_COEXIST_ENABLE
    ot_external_coexist_init();
#endif

    static esp_openthread_config_t config = {
        .netif_config = ESP_NETIF_DEFAULT_OPENTHREAD(),
        .platform_config = {
            .radio_config = ESP_OPENTHREAD_DEFAULT_RADIO_CONFIG(),
            .host_config = ESP_OPENTHREAD_DEFAULT_HOST_CONFIG(),
            .port_config = ESP_OPENTHREAD_DEFAULT_PORT_CONFIG(),
        },
    };

    // Khởi động OpenThread Stack
    ESP_ERROR_CHECK(esp_openthread_start(&config));
    esp_netif_set_default_netif(esp_openthread_get_netif());

#if CONFIG_OPENTHREAD_CLI_ESP_EXTENSION
    esp_cli_custom_command_init();
#endif

#if CONFIG_OPENTHREAD_BORDER_ROUTER_AUTO_START
    ESP_ERROR_CHECK(esp_openthread_border_router_start());
#if CONFIG_ESP_COEX_SW_COEXIST_ENABLE && CONFIG_SOC_IEEE802154_SUPPORTED
    //ESP_ERROR_CHECK(esp_coex_wifi_i154_enable());
#endif
#endif

#if CONFIG_OPENTHREAD_NETWORK_AUTO_START
    ot_network_auto_start();
#endif

    // -------------------------------------------------------------------------
    // Khởi động CoAP Server lồng vào luồng bảo vệ (Lock) của OpenThread
    // -------------------------------------------------------------------------
    esp_openthread_lock_acquire(portMAX_DELAY);
    start_coap_server(esp_openthread_get_instance());
    esp_openthread_lock_release();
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
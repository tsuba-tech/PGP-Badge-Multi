#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"
#include "freertos/queue.h"
#include "driver/uart.h"
#include "driver/gpio.h"
#include "esp32/aes.h"

#define EX_UART_NUM UART_NUM_0


#include "esp_system.h"
#include "esp_log.h"
#include "nvs_flash.h"
#include "esp_bt.h"

#include "esp_gap_ble_api.h"
#include "esp_gatts_api.h"
#include "esp_bt_main.h"
#include "pgpemu.h"
#include "pgp-cert.h"
#include "secrets.h"
#include "pgp-diag.h"
#include "pgp-guard.h"
#include "pgp-led.h"
#include "pgp-button.h"
#include "pgp-auto.h"
#include "nvs.h"
#include "esp_timer.h"
#include "esp_gatt_common_api.h"

#define GATTS_TABLE_TAG "PGPEMU"

#define PROFILE_NUM                 1
#define PROFILE_APP_IDX             0
#define ESP_APP_ID                  0x55
#define PGP_DEVICE_NAME          "Pokemon GO Plus"
//#define PGP_DEVICE_NAME          "Pokemon PBP"
/* #define SVC_INST_ID                 0 */
/* #define BATTERY_INST_ID                 1 */
/* #define LED_BUTTON_INST_ID                 2 */


#define BATTERY_INST_ID                 0
#define LED_BUTTON_INST_ID              1
#define CERT_INST_ID              2


/* The max length of characteristic value. When the gatt client write or prepare write,
*  the data length must be less than MAX_VALUE_LENGTH.
*/
#define MAX_VALUE_LENGTH 500
#define PREPARE_BUF_MAX_SIZE        1024
#define CHAR_DECLARATION_SIZE       (sizeof(uint8_t))

#define ADV_CONFIG_FLAG             (1 << 0)
#define SCAN_RSP_CONFIG_FLAG        (1 << 1)
#define MAX_PGP_CLIENTS             3
#define STATUS_LED_GPIO             GPIO_NUM_2
#define STATUS_LED_ACTIVE_LEVEL     1
/* Resends of one authentication notification before the link is recovered. */
#define CERT_RESEND_LIMIT           3

_Static_assert(MAX_PGP_CLIENTS == PGP_GUARD_CLIENTS, "Guard slot count must match");

#if CONFIG_BTDM_CTRL_BLE_MAX_CONN < MAX_PGP_CLIENTS
#error "CONFIG_BTDM_CTRL_BLE_MAX_CONN must be at least 3"
#endif

static uint8_t adv_config_done       = 0;
static bool advertising = false;
static bool advertising_start_pending = false;
static unsigned advertising_failures;


uint16_t battery_handle_table[BATTERY_LAST_IDX];
uint16_t led_button_handle_table[LED_BUTTON_LAST_IDX];
uint16_t certificate_handle_table[CERT_LAST_IDX];

//in ESP32, bt_mac is base_mac + 2
uint8_t mac[6];
uint8_t bt_mac[6];

//uint8_t mac[] = {0x98, 0xB6, 0xE9, 0x13, 0xB5, 0x91};
//uint8_t bt_mac[] = {0x98, 0xB6, 0xE9, 0x13, 0xB5, 0x93};


typedef struct {
	uint16_t handle;
    uint8_t                 *prepare_buf;
    int                     prepare_len;
} prepare_type_env_t;

typedef struct {
    bool used;
    uint16_t conn_id;
    esp_gatt_if_t gatts_if;
    esp_bd_addr_t remote_bda;
    int cert_state;
    uint8_t session_key[16];
    uint8_t cert_buffer[378];
    uint16_t cert_len;
    uint8_t reconnect_challenge[32];
    bool has_reconnect_key;
    bool cert_notify_enabled;
    bool button_notify_enabled;
    bool congested;
    uint32_t generation;
    /* Last authentication notification, resent if the stack reports a send failure. */
    uint8_t last_cert_notify[4];
    uint8_t last_cert_len;
    uint8_t cert_resends;
    prepare_type_env_t prepare_write_env;
} pgp_client_t;

typedef struct {
    bool used;
    uint16_t conn_id;
    esp_gatt_if_t gatts_if;
    uint32_t generation;
    bool cert_enabled;
    bool button_enabled;
    bool congested;
    int cert_state;
} notification_client_t;

typedef struct {
    notification_client_t target;
    bool certificate;
    uint8_t len;
    uint8_t data[4];
    int64_t expires_us;
} notification_event_t;

static pgp_client_t clients[MAX_PGP_CLIENTS];

static QueueHandle_t notification_queues[MAX_PGP_CLIENTS];
static notification_client_t notification_clients[MAX_PGP_CLIENTS];
static portMUX_TYPE notification_lock = portMUX_INITIALIZER_UNLOCKED;
static uint32_t connection_generation;
typedef struct {
    uint32_t generation;
    uint32_t sent_button, sent_cert;
    uint32_t requests, caught, fled, spun, errors, off, unknown;
    uint32_t missed, merged, rearmed, window_ms;
    uint32_t skipped;   /* requests not pressed because of settings or restocking */
} client_counters_t;
static client_counters_t client_counters[MAX_PGP_CLIENTS];
/* Guarded by notification_lock: written by BLE callbacks and the notification task. */
static pgp_button_request_t button_requests[MAX_PGP_CLIENTS];
static pgp_button_request_t button_last_sent[MAX_PGP_CLIENTS];
static QueueHandle_t status_led_queue;
/* Automation policy. auto_lock guards the settings and per-client state, which
 * BLE callbacks and the UART command task both touch. */
static portMUX_TYPE auto_lock = portMUX_INITIALIZER_UNLOCKED;
static pgp_auto_settings_t auto_settings = {
    .catch_enabled = true, .spin_enabled = true, .press_mode = PGP_PRESS_FAST,
    .restock_spins = PGP_AUTO_RESTOCK_DEFAULT,
};
static pgp_auto_client_t auto_clients[MAX_PGP_CLIENTS];
static volatile uint8_t status_alerts;
static int active_client_count(void);
static bool queue_notification(int slot, bool certificate, const uint8_t *data, size_t len);
static void request_button(int slot, pgp_led_event_t event, const uint8_t *data, size_t len,
                           uint32_t delay_ms, uint32_t window_ms);
static void rearm_button_after_failure(int slot, uint32_t generation);
static void reset_button_slot(int slot);

static void sync_notification_client(pgp_client_t *client)
{
    int slot = client - clients;
    portENTER_CRITICAL(&notification_lock);
    notification_clients[slot] = (notification_client_t) {
        .used = client->used, .conn_id = client->conn_id,
        .gatts_if = client->gatts_if, .generation = client->generation,
        .cert_enabled = client->cert_notify_enabled,
        .button_enabled = client->button_notify_enabled,
        .congested = client->congested,
        .cert_state = client->cert_state,
    };
    portEXIT_CRITICAL(&notification_lock);
    pgp_guard_client(slot, client->used, client->conn_id, client->remote_bda,
                     client->generation, client->cert_state, client->cert_notify_enabled);
}

static bool queue_certificate(esp_gatt_if_t gatts_if, uint16_t conn_id,
                              uint16_t handle, uint16_t len, uint8_t *data, bool confirm)
{
    /* All callers use the certificate notification characteristic. */
    (void)gatts_if;
    (void)handle;
    (void)confirm;
    for (int i = 0; i < MAX_PGP_CLIENTS; ++i) {
        if (clients[i].used && clients[i].conn_id == conn_id) {
            bool queued = queue_notification(i, true, data, len);
            if (queued && len <= sizeof(clients[i].last_cert_notify)) {
                memcpy(clients[i].last_cert_notify, data, len);
                clients[i].last_cert_len = len;
                clients[i].cert_resends = 0;
            }
            if (!queued) pgp_diag_log("CERT_QUEUE_REJECT conn=%u state=%d", conn_id, clients[i].cert_state);
            return queued;
        }
    }
    return false;
}

static void update_status_led(void)
{
    uint8_t alerts = 0;
    portENTER_CRITICAL(&auto_lock);
    for (int i = 0; i < MAX_PGP_CLIENTS; ++i) {
        alerts |= clients[i].used ? auto_clients[i].alerts : 0;
    }
    portEXIT_CRITICAL(&auto_lock);
    status_alerts = alerts;
    if (status_led_queue != NULL) {
        uint8_t count = active_client_count();
        xQueueOverwrite(status_led_queue, &count);
    }
}

static uint8_t raw_adv_data[] = {
        /* flags */
        0x02, 0x01, 0x06,
        /* device name */
	0x10, 0x09, 'P', 'o', 'k', 'e', 'm', 'o', 'n', ' ', 'G', 'O', ' ','P', 'l', 'u','s',
        //0x0c, 0x09, 'P', 'o', 'k', 'e', 'm', 'o', 'n', ' ', 'P', 'B', 'P',
	0x06, 0x20, 0x62, 0x04, 0xC5, 0x21, 0x00
};
static uint8_t raw_scan_rsp_data[] = {
        /* flags */
        0x02, 0x01, 0x06,
        /* tx power */
        0x02, 0x0a, 0xeb,
        /* service uuid */
        0x03, 0x03, 0xFF,0x00
};


/* Keep discovery available while reducing radio use with zero clients. */
static esp_ble_adv_params_t adv_params_idle = {
    .adv_int_min         = 0x320,  /* 500 ms */
    .adv_int_max         = 0x3e8,  /* 625 ms */
    .adv_type            = ADV_TYPE_IND,
    .own_addr_type       = BLE_ADDR_TYPE_PUBLIC,
    .channel_map         = ADV_CHNL_ALL,
    .adv_filter_policy   = ADV_FILTER_ALLOW_SCAN_ANY_CON_ANY,
};
static esp_ble_adv_params_t adv_params_connected = {
    .adv_int_min         = 0xA0,
    .adv_int_max         = 0x140,
    .adv_type            = ADV_TYPE_IND,
    .own_addr_type       = BLE_ADDR_TYPE_PUBLIC,
    .channel_map         = ADV_CHNL_ALL,
    .adv_filter_policy   = ADV_FILTER_ALLOW_SCAN_ANY_CON_ANY,
};
static bool advertising_idle;

struct gatts_profile_inst {
    esp_gatts_cb_t gatts_cb;
    uint16_t gatts_if;
    uint16_t app_id;
    uint16_t conn_id;
    uint16_t service_handle;
    esp_gatt_srvc_id_t service_id;
    uint16_t char_handle;
    esp_bt_uuid_t char_uuid;
    esp_gatt_perm_t perm;
    esp_gatt_char_prop_t property;
    uint16_t descr_handle;
    esp_bt_uuid_t descr_uuid;
};

static void gatts_profile_event_handler(esp_gatts_cb_event_t event,
					esp_gatt_if_t gatts_if, esp_ble_gatts_cb_param_t *param);

/* One gatt-based profile one app_id and one gatts_if, this array will store the gatts_if returned by ESP_GATTS_REG_EVT */
static struct gatts_profile_inst pgp_profile_tab[PROFILE_NUM] = {
    [PROFILE_APP_IDX] = {
        .gatts_cb = gatts_profile_event_handler,
        .gatts_if = ESP_GATT_IF_NONE,       /* Not get the gatt_if, so initial is ESP_GATT_IF_NONE */
    },
};

/* Service */
static const uint16_t primary_service_uuid         = ESP_GATT_UUID_PRI_SERVICE;
static const uint16_t character_declaration_uuid   = ESP_GATT_UUID_CHAR_DECLARE;
static const uint16_t character_client_config_uuid = ESP_GATT_UUID_CHAR_CLIENT_CONFIG;
static const uint8_t char_prop_read                =  ESP_GATT_CHAR_PROP_BIT_READ;
static const uint8_t char_prop_write               = ESP_GATT_CHAR_PROP_BIT_WRITE;
static const uint8_t char_prop_read_notify   = ESP_GATT_CHAR_PROP_BIT_READ | ESP_GATT_CHAR_PROP_BIT_NOTIFY;
static const uint8_t char_prop_notify   = ESP_GATT_CHAR_PROP_BIT_NOTIFY;
static const uint8_t dummy_value[2]      = {0x00, 0x00};
static uint8_t cert_initial_value[378];


static const uint16_t GATTS_SERVICE_UUID_BATTERY      = 0x180f;
static const uint16_t GATTS_CHAR_UUID_BATTERY_LEVEL = 0x2a19;
static const uint8_t battery_char_value[1]                 = {0x60};


static const esp_gatts_attr_db_t gatt_db_battery[BATTERY_LAST_IDX] = {

    // Service Declaration
    [IDX_BATTERY_SVC]        =
    {{ESP_GATT_AUTO_RSP}, {ESP_UUID_LEN_16, (uint8_t *)&primary_service_uuid, ESP_GATT_PERM_READ,
      sizeof(uint16_t), sizeof(GATTS_SERVICE_UUID_BATTERY), (uint8_t *)&GATTS_SERVICE_UUID_BATTERY}},

    /* Characteristic Declaration */
    [IDX_CHAR_BATTERY_LEVEL]     =
    {{ESP_GATT_AUTO_RSP}, {ESP_UUID_LEN_16, (uint8_t *)&character_declaration_uuid, ESP_GATT_PERM_READ,
      CHAR_DECLARATION_SIZE, CHAR_DECLARATION_SIZE, (uint8_t *)&char_prop_read_notify}},
    /* Characteristic Value */
    [IDX_CHAR_BATTERY_LEVEL_VAL] =
    {{ESP_GATT_AUTO_RSP}, {ESP_UUID_LEN_16, (uint8_t *)&GATTS_CHAR_UUID_BATTERY_LEVEL, ESP_GATT_PERM_READ,
      MAX_VALUE_LENGTH, sizeof(battery_char_value), (uint8_t *)battery_char_value}},

    /* Client Characteristic Configuration Descriptor */
    [IDX_CHAR_BATTERY_LEVEL_CFG]  =
    {{ESP_GATT_AUTO_RSP}, {ESP_UUID_LEN_16, (uint8_t *)&character_client_config_uuid, ESP_GATT_PERM_READ|ESP_GATT_PERM_WRITE,
      sizeof(uint16_t), sizeof(dummy_value), (uint8_t *)dummy_value}},
};



//uuid in reversed order
uint8_t GATTS_SERVICE_UUID_LED_BUTTON[ESP_UUID_LEN_128] = {0xeb, 0x9a, 0x93, 0xb9, 0xb5, 0x82, 0x4c, 0x5c, 0xa3, 0x63, 0xcb, 0x67, 0x62, 0x4, 0xc5, 0x21};
uint8_t GATTS_CHAR_UUID_LED[ESP_UUID_LEN_128] = {0xec, 0x9a, 0x93, 0xb9, 0xb5, 0x82, 0x4c, 0x5c, 0xa3, 0x63, 0xcb, 0x67, 0x62, 0x4, 0xc5, 0x21};
uint8_t GATTS_CHAR_UUID_BUTTON[ESP_UUID_LEN_128] = {0xed, 0x9a, 0x93, 0xb9, 0xb5, 0x82, 0x4c, 0x5c, 0xa3, 0x63, 0xcb, 0x67, 0x62, 0x4, 0xc5, 0x21};
uint8_t GATTS_CHAR_UUID_UNKNOWN[ESP_UUID_LEN_128] = {0xee, 0x9a, 0x93, 0xb9, 0xb5, 0x82, 0x4c, 0x5c, 0xa3, 0x63, 0xcb, 0x67, 0x62, 0x4, 0xc5, 0x21};
uint8_t GATTS_CHAR_UUID_UPDATE_REQUEST[ESP_UUID_LEN_128] = {0xef, 0x9a, 0x93, 0xb9, 0xb5, 0x82, 0x4c, 0x5c, 0xa3, 0x63, 0xcb, 0x67, 0x62, 0x4, 0xc5, 0x21};
uint8_t GATTS_CHAR_UUID_FW_VERSION[ESP_UUID_LEN_128] = {0xf0, 0x9a, 0x93, 0xb9, 0xb5, 0x82, 0x4c, 0x5c, 0xa3, 0x63, 0xcb, 0x67, 0x62, 0x4, 0xc5, 0x21};

static const uint8_t led_char_value[100];

static const uint8_t button_value[2];

uint8_t GATTS_SERVICE_UUID_CERTIFICATE[ESP_UUID_LEN_128] = {0x37, 0x8e, 0xd, 0xef, 0x8e, 0x8b, 0x7f, 0xab, 0x33, 0x44, 0x89, 0x5b, 0x9, 0x77, 0xe8, 0xbb};
uint8_t GATTS_CHAR_UUID_CENTRAL_TO_SFIDA[ESP_UUID_LEN_128] =  {0x38, 0x8e, 0xd, 0xef, 0x8e, 0x8b, 0x7f, 0xab, 0x33, 0x44, 0x89, 0x5b, 0x9, 0x77, 0xe8, 0xbb};
uint8_t GATTS_CHAR_UUID_SFIDA_COMMANDS[ESP_UUID_LEN_128] =  {0x39, 0x8e, 0xd, 0xef, 0x8e, 0x8b, 0x7f, 0xab, 0x33, 0x44, 0x89, 0x5b, 0x9, 0x77, 0xe8, 0xbb};
uint8_t GATTS_CHAR_UUID_SFIDA_TO_CENTRAL[ESP_UUID_LEN_128] =  {0x3a, 0x8e, 0xd, 0xef, 0x8e, 0x8b, 0x7f, 0xab, 0x33, 0x44, 0x89, 0x5b, 0x9, 0x77, 0xe8, 0xbb};
/*
  {ESP_GATT_AUTO_RSP/ESP_GATT_RSP_BY_APP},
  {uuid_length, uuid_val, attribute permission, max length of element, current length of element, element value array}
*/

static const esp_gatts_attr_db_t gatt_db_led_button[LED_BUTTON_LAST_IDX] = {
    // Service Declaration
    [IDX_LED_BUTTON_SVC]        =
    {{ESP_GATT_AUTO_RSP}, {ESP_UUID_LEN_16, (uint8_t *)&primary_service_uuid, ESP_GATT_PERM_READ,
       ESP_UUID_LEN_128, ESP_UUID_LEN_128, (uint8_t *)&GATTS_SERVICE_UUID_LED_BUTTON}},

    /* Characteristic Declaration */
    [IDX_CHAR_LED]     =
    {{ESP_GATT_AUTO_RSP}, {ESP_UUID_LEN_16, (uint8_t *)&character_declaration_uuid, ESP_GATT_PERM_READ,
      CHAR_DECLARATION_SIZE, CHAR_DECLARATION_SIZE, (uint8_t *)&char_prop_write}},
    [IDX_CHAR_LED_VAL] =
    {{ESP_GATT_AUTO_RSP}, {ESP_UUID_LEN_128, (uint8_t *)&GATTS_CHAR_UUID_LED, ESP_GATT_PERM_READ|ESP_GATT_PERM_WRITE,
      MAX_VALUE_LENGTH, sizeof(led_char_value), (uint8_t *)led_char_value}},


    [IDX_CHAR_BUTTON]     =
    {{ESP_GATT_AUTO_RSP}, {ESP_UUID_LEN_16, (uint8_t *)&character_declaration_uuid, ESP_GATT_PERM_READ,
      CHAR_DECLARATION_SIZE, CHAR_DECLARATION_SIZE, (uint8_t *)&char_prop_notify}},
    [IDX_CHAR_BUTTON_VAL] =
    {{ESP_GATT_AUTO_RSP}, {ESP_UUID_LEN_128, (uint8_t *)&GATTS_CHAR_UUID_BUTTON, ESP_GATT_PERM_READ,
      MAX_VALUE_LENGTH, sizeof(button_value), (uint8_t *)button_value}},

    /* Client Characteristic Configuration Descriptor */
    [IDX_CHAR_BUTTON_CFG]  =
    {{ESP_GATT_RSP_BY_APP}, {ESP_UUID_LEN_16, (uint8_t *)&character_client_config_uuid, ESP_GATT_PERM_READ | ESP_GATT_PERM_WRITE,
      sizeof(uint16_t), sizeof(dummy_value), (uint8_t *)dummy_value}},

    /* Characteristic Declaration */
    [IDX_CHAR_UNKNOWN]     =
    {{ESP_GATT_AUTO_RSP}, {ESP_UUID_LEN_16, (uint8_t *)&character_declaration_uuid, ESP_GATT_PERM_READ,
      CHAR_DECLARATION_SIZE, CHAR_DECLARATION_SIZE, (uint8_t *)&char_prop_write}},
    [IDX_CHAR_UNKNOWN_VAL] =
    {{ESP_GATT_AUTO_RSP}, {ESP_UUID_LEN_128, (uint8_t *)&GATTS_CHAR_UUID_UNKNOWN, ESP_GATT_PERM_READ,
      MAX_VALUE_LENGTH, sizeof(led_char_value), (uint8_t *)led_char_value}},

    /* Characteristic Declaration */
    [IDX_CHAR_UPDATE_REQUEST]     =
    {{ESP_GATT_AUTO_RSP}, {ESP_UUID_LEN_16, (uint8_t *)&character_declaration_uuid, ESP_GATT_PERM_READ,
      CHAR_DECLARATION_SIZE, CHAR_DECLARATION_SIZE, (uint8_t *)&char_prop_write}},
    [IDX_CHAR_UPDATE_REQUEST_VAL] =
    {{ESP_GATT_AUTO_RSP}, {ESP_UUID_LEN_128, (uint8_t *)&GATTS_CHAR_UUID_UPDATE_REQUEST, ESP_GATT_PERM_READ,
      MAX_VALUE_LENGTH, sizeof(led_char_value), (uint8_t *)led_char_value}},

    /* Characteristic Declaration */
    [IDX_CHAR_FW_VERSION]     =
    {{ESP_GATT_AUTO_RSP}, {ESP_UUID_LEN_16, (uint8_t *)&character_declaration_uuid, ESP_GATT_PERM_READ,
      CHAR_DECLARATION_SIZE, CHAR_DECLARATION_SIZE, (uint8_t *)&char_prop_read}},
    [IDX_CHAR_FW_VERSION_VAL] =
    {{ESP_GATT_AUTO_RSP}, {ESP_UUID_LEN_128, (uint8_t *)&GATTS_CHAR_UUID_FW_VERSION, ESP_GATT_PERM_READ,
      MAX_VALUE_LENGTH, sizeof(led_char_value), (uint8_t *)led_char_value}},

};


static const esp_gatts_attr_db_t gatt_db_certificate[CERT_LAST_IDX] = {
    // Service Declaration
    [IDX_CERT_SVC]        =
    {{ESP_GATT_AUTO_RSP}, {ESP_UUID_LEN_16, (uint8_t *)&primary_service_uuid, ESP_GATT_PERM_READ,
       ESP_UUID_LEN_128, ESP_UUID_LEN_128, (uint8_t *)&GATTS_SERVICE_UUID_CERTIFICATE}},

    /* Characteristic Declaration */
    [IDX_CHAR_CENTRAL_TO_SFIDA]     =
    {{ESP_GATT_AUTO_RSP}, {ESP_UUID_LEN_16, (uint8_t *)&character_declaration_uuid, ESP_GATT_PERM_READ,
      CHAR_DECLARATION_SIZE, CHAR_DECLARATION_SIZE, (uint8_t *)&char_prop_write}},
    [IDX_CHAR_CENTRAL_TO_SFIDA_VAL] =
    {{ESP_GATT_AUTO_RSP}, {ESP_UUID_LEN_128, (uint8_t *)&GATTS_CHAR_UUID_CENTRAL_TO_SFIDA, ESP_GATT_PERM_READ|ESP_GATT_PERM_WRITE,
      MAX_VALUE_LENGTH, sizeof(led_char_value), (uint8_t *)led_char_value}},


    [IDX_CHAR_SFIDA_COMMANDS]     =
    {{ESP_GATT_AUTO_RSP}, {ESP_UUID_LEN_16, (uint8_t *)&character_declaration_uuid, ESP_GATT_PERM_READ,
      CHAR_DECLARATION_SIZE, CHAR_DECLARATION_SIZE, (uint8_t *)&char_prop_notify}},
    [IDX_CHAR_SFIDA_COMMANDS_VAL] =
    {{ESP_GATT_AUTO_RSP}, {ESP_UUID_LEN_128, (uint8_t *)&GATTS_CHAR_UUID_SFIDA_COMMANDS, ESP_GATT_PERM_READ,
      MAX_VALUE_LENGTH, sizeof(led_char_value), (uint8_t *)led_char_value}},

    /* Client Characteristic Configuration Descriptor */
    [IDX_CHAR_SFIDA_COMMANDS_CFG]  =
    {{ESP_GATT_RSP_BY_APP}, {ESP_UUID_LEN_16, (uint8_t *)&character_client_config_uuid, ESP_GATT_PERM_READ | ESP_GATT_PERM_WRITE,
      sizeof(uint16_t), sizeof(dummy_value), (uint8_t *)dummy_value}},

    /* Characteristic Declaration */
    [IDX_CHAR_SFIDA_TO_CENTRAL]     =
    {{ESP_GATT_AUTO_RSP}, {ESP_UUID_LEN_16, (uint8_t *)&character_declaration_uuid, ESP_GATT_PERM_READ,
      CHAR_DECLARATION_SIZE, CHAR_DECLARATION_SIZE, (uint8_t *)&char_prop_read}},
    [IDX_CHAR_SFIDA_TO_CENTRAL_VAL] =
    {{ESP_GATT_RSP_BY_APP}, {ESP_UUID_LEN_128, (uint8_t *)&GATTS_CHAR_UUID_SFIDA_TO_CENTRAL, ESP_GATT_PERM_READ,
      MAX_VALUE_LENGTH, sizeof(cert_initial_value), (uint8_t *)cert_initial_value}},
};

const char *battery_char_names[] =  {
  "BATTERY_SVC",
  "CHAR_BATTERY_LEVEL",
  "CHAR_BATTERY_LEVEL_VAL",
  "CHAR_BATTERY_LEVEL_CFG",
};

const char *led_button_char_names[] =  {
  "LED_BUTTON_SVC",
  "CHAR_LED",
  "CHAR_LED_VAL",
  "CHAR_BUTTON",
  "CHAR_BUTTON_VAL",
  "CHAR_BUTTON_CFG",
  "CHAR_UNKNOWN",
  "CHAR_UNKNOWN_VAL",
  "CHAR_UPDATE_REQUEST",
  "CHAR_UPDATE_REQUEST_VAL",
  "CHAR_FW_VERSION",
  "CHAR_FW_VERSION_VAL"
};

const char *cert_char_names[] =  {
  "CERT_SVC",
  "CHAR_CENTRAL_TO_SFIDA",
  "CHAR_CENTRAL_TO_SFIDA_VAL",
  "CHAR_SFIDA_COMMANDS",
  "CHAR_SFIDA_COMMANDS_VAL",
  "CHAR_SFIDA_COMMANDS_CFG",
  "CHAR_SFIDA_TO_CENTRAL",
  "CHAR_SFIDA_TO_CENTRAL_VAL"
};

const char *UNKNOWN_HANDLE_NAME = "<UNKNOWN HANDLE NAME>";

static int find_handle_index(uint16_t handle, uint16_t *handle_table, int count)
{
	for (int i =0; i < count; i++) {
		if (handle_table[i] == handle)
			return i;
	}
	return -1;
}

//for debugging
static const char *char_name_from_handle(uint16_t handle)
{
	int idx;
	idx = find_handle_index(handle, battery_handle_table, BATTERY_LAST_IDX);
	if (idx >= 0)
		return battery_char_names[idx];
	idx = find_handle_index(handle, led_button_handle_table, LED_BUTTON_LAST_IDX);
	if (idx >= 0)
		return led_button_char_names[idx];

	idx = find_handle_index(handle, certificate_handle_table, CERT_LAST_IDX);
	if (idx >= 0)
		return cert_char_names[idx];

	return UNKNOWN_HANDLE_NAME;
}

static int client_slot(const pgp_client_t *client)
{
    return (int)(client - clients);
}

static pgp_client_t *get_client(uint16_t conn_id)
{
    for (int i = 0; i < MAX_PGP_CLIENTS; i++) {
        if (clients[i].used && clients[i].conn_id == conn_id) {
            return &clients[i];
        }
    }
    return NULL;
}

static pgp_client_t *create_client(uint16_t conn_id, esp_gatt_if_t gatts_if,
                                   const esp_bd_addr_t remote_bda)
{
    pgp_client_t *client = get_client(conn_id);
    if (client != NULL) {
        return client;
    }
    for (int i = 0; i < MAX_PGP_CLIENTS; i++) {
        if (!clients[i].used) {
            memset(&clients[i], 0, sizeof(clients[i]));
            clients[i].used = true;
            clients[i].conn_id = conn_id;
            clients[i].gatts_if = gatts_if;
            clients[i].generation = ++connection_generation;
            portENTER_CRITICAL(&notification_lock);
            client_counters[i] = (client_counters_t){.generation = clients[i].generation};
            portEXIT_CRITICAL(&notification_lock);
            reset_button_slot(i);
            portENTER_CRITICAL(&auto_lock);
            pgp_auto_reset(&auto_clients[i], &auto_settings);
            portEXIT_CRITICAL(&auto_lock);
            memcpy(clients[i].remote_bda, remote_bda, sizeof(esp_bd_addr_t));
            xQueueReset(notification_queues[i]);
            sync_notification_client(&clients[i]);
            return &clients[i];
        }
    }
    return NULL;
}

static int active_client_count(void)
{
    int count = 0;
    for (int i = 0; i < MAX_PGP_CLIENTS; i++) {
        count += clients[i].used ? 1 : 0;
    }
    return count;
}

static int delete_client(uint16_t conn_id)
{
    pgp_client_t *client = get_client(conn_id);
    if (client == NULL) {
        return -1;
    }
    int slot = client_slot(client);
    portENTER_CRITICAL(&notification_lock);
    client_counters_t summary = client_counters[slot];
    portEXIT_CRITICAL(&notification_lock);
    pgp_diag_log("CLIENT_SUMMARY conn=%u gen=%lu button=%lu cert=%lu request=%lu caught=%lu fled=%lu spun=%lu error=%lu off=%lu unknown=%lu miss=%lu dup=%lu rearm=%lu skip=%lu",
        conn_id, (unsigned long)summary.generation, (unsigned long)summary.sent_button,
        (unsigned long)summary.sent_cert, (unsigned long)summary.requests,
        (unsigned long)summary.caught, (unsigned long)summary.fled, (unsigned long)summary.spun,
        (unsigned long)summary.errors, (unsigned long)summary.off, (unsigned long)summary.unknown,
        (unsigned long)summary.missed, (unsigned long)summary.merged, (unsigned long)summary.rearmed,
        (unsigned long)summary.skipped);
    if (client->prepare_write_env.prepare_buf != NULL) {
        free(client->prepare_write_env.prepare_buf);
    }
    memset(client, 0, sizeof(*client));
    sync_notification_client(client);
    xQueueReset(notification_queues[slot]);
    reset_button_slot(slot);
    portENTER_CRITICAL(&auto_lock);
    auto_clients[slot].alerts = 0;
    auto_clients[slot].restock_remaining = 0;
    portEXIT_CRITICAL(&auto_lock);
    return slot;
}

static void start_advertising_if_available(const char *reason)
{
    if (adv_config_done != 0 || advertising || advertising_start_pending ||
        active_client_count() >= MAX_PGP_CLIENTS) {
        return;
    }
    bool idle = active_client_count() == 0;
    esp_err_t err = esp_ble_gap_start_advertising(idle ? &adv_params_idle : &adv_params_connected);
    pgp_diag_log("ADV_REQUEST clients=%d idle=%d result=%s", active_client_count(), idle,
                 esp_err_to_name(err));
    if (err == ESP_OK) {
        advertising_idle = idle;
        advertising_start_pending = true;
        ESP_LOGI(GATTS_TABLE_TAG, "Advertising restarted %s", reason);
    } else {
        ESP_LOGW(GATTS_TABLE_TAG, "Advertising start request failed: %s", esp_err_to_name(err));
    }
}

static void switch_to_idle_advertising(void)
{
    if (active_client_count() == 0 && advertising && !advertising_idle &&
        !advertising_start_pending) {
        /* The stop callback will start advertising with the idle parameters. */
        esp_err_t err = esp_ble_gap_stop_advertising();
        pgp_diag_log("ADV_IDLE_SWITCH result=%s", esp_err_to_name(err));
    }
}

static void log_cert_transition(pgp_client_t *client, int next_state)
{
    pgp_diag_log("CERT conn=%u gen=%lu state=%d->%d", client->conn_id,
                 (unsigned long)client->generation, client->cert_state, next_state);
    ESP_LOGI(GATTS_TABLE_TAG, "conn_id=%u cert_state=%d -> %d",
             client->conn_id, client->cert_state, next_state);
    client->cert_state = next_state;
    sync_notification_client(client);
}

static void generate_first_challenge(pgp_client_t *client)
{
    //fill in cert_buffer
    uint8_t the_challenge[16];
    memset(the_challenge, 0x41, 16);
    uint8_t main_nonce[16];
    memset(main_nonce, 0x42, 16);

    //use fixed key for easier debugging
    memset(client->session_key, 0x43, 16);
    uint8_t outer_nonce[16];
    memset(outer_nonce, 0x44, 16);
    generate_chal_0(bt_mac, the_challenge, main_nonce, client->session_key, outer_nonce,
		    (struct challenge_data *)client->cert_buffer);
    client->cert_len = sizeof(client->cert_buffer);
}

static void gap_event_handler(esp_gap_ble_cb_event_t event, esp_ble_gap_cb_param_t *param)
{
    pgp_guard_ble_enter();
    pgp_diag_ble_event();
    switch (event) {
        case ESP_GAP_BLE_ADV_DATA_RAW_SET_COMPLETE_EVT:
            adv_config_done &= (~ADV_CONFIG_FLAG);
            start_advertising_if_available("after advertising data setup");
            break;
        case ESP_GAP_BLE_SCAN_RSP_DATA_RAW_SET_COMPLETE_EVT:
            adv_config_done &= (~SCAN_RSP_CONFIG_FLAG);
            start_advertising_if_available("after scan response setup");
            break;
        case ESP_GAP_BLE_ADV_START_COMPLETE_EVT:
            advertising_start_pending = false;
            pgp_diag_log("ADV_COMPLETE status=%d clients=%d", param->adv_start_cmpl.status,
                         active_client_count());
            /* advertising start complete event to indicate advertising start successfully or failed */
            if (param->adv_start_cmpl.status != ESP_BT_STATUS_SUCCESS) {
                if (advertising) {
                    /* A duplicate start (e.g. the guard's retry racing ours) failed
                     * while the earlier start is still advertising. Only connect and
                     * stop events end advertising, so keep the known-good state. */
                    ESP_LOGW(GATTS_TABLE_TAG, "duplicate advertising start ignored");
                } else {
                    ESP_LOGE(GATTS_TABLE_TAG, "advertising start failed");
                    if (++advertising_failures <= 3) {
                        start_advertising_if_available("after failed start");
                    }
                }
            }else{
                advertising_failures = 0;
                advertising = true;
                ESP_LOGI(GATTS_TABLE_TAG, "advertising start successfully");
                switch_to_idle_advertising();
            }
            break;
        case ESP_GAP_BLE_ADV_STOP_COMPLETE_EVT:
            advertising = false;
            if (param->adv_stop_cmpl.status != ESP_BT_STATUS_SUCCESS) {
                ESP_LOGE(GATTS_TABLE_TAG, "Advertising stop failed");
            }
            else {
                ESP_LOGI(GATTS_TABLE_TAG, "Stop adv successfully\n");
            }
            start_advertising_if_available("after advertising stopped");
            break;
        case ESP_GAP_BLE_UPDATE_CONN_PARAMS_EVT:
            pgp_diag_log("CONN_PARAMS status=%d interval=%d latency=%d timeout=%d",
                         param->update_conn_params.status, param->update_conn_params.conn_int,
                         param->update_conn_params.latency, param->update_conn_params.timeout);
            ESP_LOGI(GATTS_TABLE_TAG, "update connection params status = %d, min_int = %d, max_int = %d,conn_int = %d,latency = %d, timeout = %d",
                  param->update_conn_params.status,
                  param->update_conn_params.min_int,
                  param->update_conn_params.max_int,
                  param->update_conn_params.conn_int,
                  param->update_conn_params.latency,
                  param->update_conn_params.timeout);
            break;
        case ESP_GAP_BLE_AUTH_CMPL_EVT:
            pgp_diag_log("LINK_AUTH success=%d reason=%d", param->ble_security.auth_cmpl.success,
                         param->ble_security.auth_cmpl.fail_reason);
            break;
        case ESP_GAP_BLE_SEC_REQ_EVT: {
            bool known = false;
            for (int i = 0; i < MAX_PGP_CLIENTS; ++i) {
                known |= clients[i].used &&
                    memcmp(clients[i].remote_bda, param->ble_security.ble_req.bd_addr, 6) == 0;
            }
            esp_err_t err = esp_ble_gap_security_rsp(param->ble_security.ble_req.bd_addr, known);
            pgp_diag_log("SECURITY_REQUEST known=%d result=%s", known, esp_err_to_name(err));
            break;
        }
        default:
            break;
    }
    pgp_diag_status(active_client_count(), advertising, advertising_start_pending);
    pgp_guard_advertising(adv_config_done == 0, advertising, advertising_start_pending,
                          active_client_count());
    pgp_guard_ble_exit();
}

void pgp_prepare_write_event_env(esp_gatt_if_t gatts_if, prepare_type_env_t *prepare_write_env, esp_ble_gatts_cb_param_t *param)
{
    ESP_LOGI(GATTS_TABLE_TAG, "prepare write conn_id=%u handle=%d value_len=%d",
             param->write.conn_id, param->write.handle, param->write.len);
    pgp_diag_log("PREP conn=%u handle=%u offset=%u len=%u", param->write.conn_id,
                 param->write.handle, param->write.offset, param->write.len);
    esp_gatt_status_t status = ESP_GATT_OK;
    if (param->write.offset > PREPARE_BUF_MAX_SIZE ||
        param->write.offset > prepare_write_env->prepare_len) {
        status = ESP_GATT_INVALID_OFFSET;
    } else if (param->write.len > ESP_GATT_MAX_ATTR_LEN ||
               param->write.len > PREPARE_BUF_MAX_SIZE - param->write.offset) {
        status = ESP_GATT_INVALID_ATTR_LEN;
    } else if (prepare_write_env->prepare_buf == NULL) {
	    prepare_write_env->handle = param->write.handle;
        prepare_write_env->prepare_buf = (uint8_t *)calloc(PREPARE_BUF_MAX_SIZE, sizeof(uint8_t));
        prepare_write_env->prepare_len = 0;
        if (prepare_write_env->prepare_buf == NULL) {
            ESP_LOGE(GATTS_TABLE_TAG, "%s, Gatt_server prep no mem", __func__);
            status = ESP_GATT_NO_RESOURCES;
        }
    } else {
        if (prepare_write_env->handle != param->write.handle) {
            status = ESP_GATT_INVALID_HANDLE;
        } else if(param->write.offset > PREPARE_BUF_MAX_SIZE) {
            status = ESP_GATT_INVALID_OFFSET;
        } else if ((param->write.offset + param->write.len) > PREPARE_BUF_MAX_SIZE) {
            status = ESP_GATT_INVALID_ATTR_LEN;
        }
    }
    /*send response when param->write.need_rsp is true */
    if (param->write.need_rsp){
        esp_gatt_rsp_t gatt_rsp;
        memset(&gatt_rsp, 0, sizeof(gatt_rsp));
        gatt_rsp.attr_value.len = status == ESP_GATT_OK ? param->write.len : 0;
        gatt_rsp.attr_value.handle = param->write.handle;
        gatt_rsp.attr_value.offset = param->write.offset;
        gatt_rsp.attr_value.auth_req = ESP_GATT_AUTH_REQ_NONE;
        if (status == ESP_GATT_OK) {
            memcpy(gatt_rsp.attr_value.value, param->write.value, param->write.len);
        }
        esp_err_t response_err = esp_ble_gatts_send_response(
            gatts_if, param->write.conn_id, param->write.trans_id, status, &gatt_rsp);
        if (response_err != ESP_OK){
            pgp_diag_log("PREP_RESPONSE_FAIL conn=%u error=%s", param->write.conn_id,
                         esp_err_to_name(response_err));
            ESP_LOGE(GATTS_TABLE_TAG, "Prepare write response error: %s",
                     esp_err_to_name(response_err));
        }
    }
    if (status != ESP_GATT_OK){
        pgp_diag_log("PREP_REJECT conn=%u offset=%u len=%u status=%d",
                     param->write.conn_id, param->write.offset, param->write.len, status);
        return;
    }
    memcpy(prepare_write_env->prepare_buf + param->write.offset,
           param->write.value,
           param->write.len);
    int end = param->write.offset + param->write.len;
    if (end > prepare_write_env->prepare_len) {
        prepare_write_env->prepare_len = end;
    }

}

//prepare_write_env->prepare_buf
//param->write.len
//param->write.conn_id
void handle_protocol(esp_gatt_if_t gatts_if,
                    const uint8_t *prepare_buf, int datalen,
                    int conn_id)
{
    pgp_client_t *client = get_client(conn_id);
    if (client == NULL) {
        ESP_LOGE(GATTS_TABLE_TAG, "Protocol data for unknown conn_id=%d", conn_id);
        return;
    }
    switch (client->cert_state) {

	case 0:
        {
		if (datalen == 20) { //just assume server responds correctly
			uint8_t notify_data[4];
			memset(notify_data, 0, 4);
			notify_data[0] = 0x01;

			uint8_t nonce[16];

			memset(nonce, 0x42, 16);

			uint8_t temp[52];

			struct next_challenge* chal = (struct next_challenge*)temp;
			memset(temp, 0, sizeof(temp));
			generate_next_chal(0, client->session_key, nonce, chal);
			temp[0] = 0x01;

			memcpy(client->cert_buffer, temp, 52);
			client->cert_len = 52;

			//esp_log_buffer_hex(GATTS_TABLE_TAG, temp, sizeof(temp));

			//esp_log_buffer_hex(GATTS_TABLE_TAG, client->cert_buffer, 52);

			if (queue_certificate(gatts_if, conn_id, certificate_handle_table[IDX_CHAR_SFIDA_COMMANDS_VAL], sizeof(notify_data), notify_data, false)) {
            log_cert_transition(client, 1);
        }
		} else {
		        ESP_LOGE(GATTS_TABLE_TAG, "App sends incorrect len=%d", datalen);
		}
                    break;
        }
	case 1:
        {
        if (datalen < sizeof(struct next_challenge)) {
            pgp_diag_log("CERT_SHORT conn=%u state=1 len=%d", conn_id, datalen);
            break;
        }
		//we need to decrypt and send challenge data from APP
		ESP_LOGI(GATTS_TABLE_TAG, "Received: %d", datalen);
		uint8_t temp[20];
		memset(temp, 0, sizeof(temp));
		decrypt_next(prepare_buf, client->session_key, temp+4);
		temp[0] = 0x02;
		uint8_t notify_data[4];
		memset(notify_data, 0, 4);
		notify_data[0] = 0x02;

		ESP_LOGI(GATTS_TABLE_TAG, "Sending response");
		esp_log_buffer_hex(GATTS_TABLE_TAG, temp, sizeof(temp));

		memcpy(client->cert_buffer, temp, 20);
		client->cert_len = 20;
		if (queue_certificate(gatts_if, conn_id, certificate_handle_table[IDX_CHAR_SFIDA_COMMANDS_VAL], sizeof(notify_data), notify_data, false)) {
            log_cert_transition(client, 2);
        }
            break;
        }
	case 2:
        {
        if (datalen < sizeof(struct next_challenge)) {
            pgp_diag_log("CERT_SHORT conn=%u state=2 len=%d", conn_id, datalen);
            break;
        }
		//TODO: what do we use the data for?
		ESP_LOGI(GATTS_TABLE_TAG, "Cert state==2 Received: %d", datalen);
		uint8_t temp[20];
		memset(temp, 0, sizeof(temp));
		decrypt_next(prepare_buf, client->session_key, temp+4);
		ESP_LOGI(GATTS_TABLE_TAG, "DEBUG:");
		esp_log_buffer_hex(GATTS_TABLE_TAG, temp, sizeof(temp));

		client->has_reconnect_key = true;
		//should be random, but this is easier for debugging
		memset(client->reconnect_challenge, 0x46, 32);

		uint8_t notify_data[4] =  {0x04, 0x00, 0x23, 0x00 };
		if (queue_certificate(gatts_if,
					    conn_id,
					    certificate_handle_table[IDX_CHAR_SFIDA_COMMANDS_VAL],
					    sizeof(notify_data), notify_data, false)) {
            log_cert_transition(client, 6);
        }
		break;
        }
        case 3:
        {
		if (datalen == 20) { //just assume server responds correctly
			esp_log_buffer_hex(GATTS_TABLE_TAG, prepare_buf,
					   datalen);
			uint8_t notify_data[4] = {0x04, 0x00, 0x01, 0x00};
			if (queue_certificate(gatts_if,
				    conn_id,
				    certificate_handle_table[IDX_CHAR_SFIDA_COMMANDS_VAL],
				    sizeof(notify_data), notify_data, false)) {
            log_cert_transition(client, 4);
        }
		}
		break;
        }
	case 4:
        {
        /* State byte(s) plus the 32-byte challenge read by generate_reconnect_response. */
        if (datalen < 36) {
            pgp_diag_log("CERT_SHORT conn=%u state=4 len=%d", conn_id, datalen);
            break;
        }
		memset(client->cert_buffer, 0, 4);
		generate_reconnect_response(client->session_key, prepare_buf+4, client->cert_buffer + 4);
		client->cert_buffer[0] = 5;
		client->cert_len = 20;

		esp_log_buffer_hex(GATTS_TABLE_TAG, client->cert_buffer, 20);
			
		uint8_t notify_data[4];
		memset(notify_data, 0, 4);
		notify_data[0] = 0x05;
			
		if (queue_certificate(gatts_if, conn_id, certificate_handle_table[IDX_CHAR_SFIDA_COMMANDS_VAL], sizeof(notify_data), notify_data, false)) {
            log_cert_transition(client, 5);
        }
            break;
        }
	case 5:
        {
		if (datalen == 5) { //just assume server responsds correctly
			uint8_t notify_data[4] = {0x04, 0x00, 0x02, 0x00};
			if (queue_certificate(gatts_if,
				conn_id,
				certificate_handle_table[IDX_CHAR_SFIDA_COMMANDS_VAL],
				sizeof(notify_data), notify_data, false)) {
            log_cert_transition(client, 6);
        }
		}
                break;
        }
        default:
		ESP_LOGE(GATTS_TABLE_TAG, "Unhandled state: %d", client->cert_state);
		break;
    }
}

void handle_led_notify_from_app(uint16_t conn_id, const uint8_t *buffer, size_t len)
{
    pgp_client_t *client = get_client(conn_id);
    pgp_led_event_t event = pgp_led_classify(buffer, len);
    if (client == NULL || event == PGP_LED_INVALID) {
        pgp_diag_log("LED_INVALID conn=%u len=%u", conn_id, (unsigned)len);
        return;
    }
    int slot = client_slot(client);
    portENTER_CRITICAL(&notification_lock);
    client_counters_t *counts = &client_counters[slot];
    if (event == PGP_LED_UNKNOWN) ++counts->unknown;
    else if (pgp_led_needs_button(event)) ++counts->requests;
    else if (event == PGP_LED_CAUGHT) ++counts->caught;
    else if (event == PGP_LED_FLED) ++counts->fled;
    else if (event == PGP_LED_SPUN) ++counts->spun;
    else if (event == PGP_LED_OFF) ++counts->off;
    else ++counts->errors;
    portEXIT_CRITICAL(&notification_lock);
    if (event == PGP_LED_UNKNOWN) {
        char hex[195];
        size_t logged_len = len < 97 ? len : 97;
        for (size_t i = 0; i < logged_len; ++i) snprintf(hex + 2 * i, 3, "%02x", buffer[i]);
        hex[2 * logged_len] = 0;
        pgp_diag_log("LED_UNKNOWN conn=%u len=%u data=%s", conn_id, (unsigned)len, hex);
    }
    ESP_LOGD(GATTS_TABLE_TAG, "LED conn=%u event=%s", conn_id, pgp_led_event_name(event));
    portENTER_CRITICAL(&auto_lock);
    pgp_auto_client_t *automation = &auto_clients[slot];
    uint8_t alerts_before = automation->alerts;
    uint8_t restock_before = automation->restock_remaining;
    bool press = pgp_auto_on_led(automation, &auto_settings, event, esp_timer_get_time());
    uint8_t alerts_after = automation->alerts;
    uint8_t restock_after = automation->restock_remaining;
    portEXIT_CRITICAL(&auto_lock);
    if (alerts_before != alerts_after || restock_before != restock_after) {
        pgp_diag_log("AUTO conn=%u event=%s alerts=%u->%u restock=%u->%u", conn_id,
                     pgp_led_event_name(event), alerts_before, alerts_after,
                     restock_before, restock_after);
        if (alerts_before != alerts_after) update_status_led();
    }
    if (press) {
        portENTER_CRITICAL(&auto_lock);
        uint8_t mode = auto_settings.press_mode;
        portEXIT_CRITICAL(&auto_lock);
        uint8_t button[2] = {0x03, 0xff};
        uint32_t delay_ms = 0;
        if (mode != PGP_PRESS_INSTANT) {
            /* Like other open-source catchers: a random delay and hold length
             * instead of an instant, identical press every time. */
            pgp_button_random_press(esp_random(), esp_random(), button);
            delay_ms = mode == PGP_PRESS_NORMAL ? 1000 + esp_random() % 1501 :
                                                  300 + esp_random() % 501;
        }
        /* The press only counts while the app still shows this LED pattern. */
        uint32_t window_ms = pgp_led_press_window_ms(buffer, len);
        if (delay_ms + 500 > window_ms) {
            delay_ms = window_ms / 2;
        }
        request_button(slot, event, button, sizeof(button), delay_ms, window_ms);
    } else if (pgp_led_needs_button(event)) {
        portENTER_CRITICAL(&notification_lock);
        if (client_counters[slot].generation == client->generation) ++client_counters[slot].skipped;
        portEXIT_CRITICAL(&notification_lock);
    }
}

void pgp_exec_write_event_env(esp_gatt_if_t gatts_if, prepare_type_env_t *prepare_write_env, esp_ble_gatts_cb_param_t *param){
    ESP_LOGI(GATTS_TABLE_TAG, "exec write conn_id=%u prepared_len=%d",
             param->exec_write.conn_id, prepare_write_env->prepare_len);
    pgp_diag_log("EXEC conn=%u len=%d execute=%d", param->exec_write.conn_id,
                 prepare_write_env->prepare_len, param->exec_write.exec_write_flag);
    esp_ble_gatts_send_response(gatts_if, param->exec_write.conn_id,
                                param->exec_write.trans_id, ESP_GATT_OK, NULL);
    if (param->exec_write.exec_write_flag == ESP_GATT_PREP_WRITE_EXEC && prepare_write_env->prepare_buf){
        ESP_LOG_BUFFER_HEX_LEVEL(GATTS_TABLE_TAG, prepare_write_env->prepare_buf,
                                 prepare_write_env->prepare_len, ESP_LOG_DEBUG);

	//it seems that this will be called only by Android version of the Pokemon Go App
	ESP_LOGI(GATTS_TABLE_TAG, "WRITE EVT");

	if (certificate_handle_table[IDX_CHAR_CENTRAL_TO_SFIDA_VAL] == prepare_write_env->handle) {

    handle_protocol(gatts_if,
                    prepare_write_env->prepare_buf,
                    prepare_write_env->prepare_len,
                    param->exec_write.conn_id);


		} else if (led_button_handle_table[IDX_CHAR_LED_VAL] == prepare_write_env->handle) {
            handle_led_notify_from_app(param->exec_write.conn_id, prepare_write_env->prepare_buf,
                                       prepare_write_env->prepare_len);

	}

    }else{
        ESP_LOGI(GATTS_TABLE_TAG,"ESP_GATT_PREP_WRITE_CANCEL");
    }
    if (prepare_write_env->prepare_buf) {
        free(prepare_write_env->prepare_buf);
        prepare_write_env->prepare_buf = NULL;
    }
    prepare_write_env->prepare_len = 0;
}

static void gatts_profile_event_handler(esp_gatts_cb_event_t event, esp_gatt_if_t gatts_if, esp_ble_gatts_cb_param_t *param)
{
    switch (event) {
        case ESP_GATTS_REG_EVT:{
            esp_err_t set_dev_name_ret = esp_ble_gap_set_device_name(PGP_DEVICE_NAME);
            if (set_dev_name_ret){
                ESP_LOGE(GATTS_TABLE_TAG, "set device name failed, error code = %x", set_dev_name_ret);
            }
            esp_err_t raw_adv_ret = esp_ble_gap_config_adv_data_raw(raw_adv_data, sizeof(raw_adv_data));
            if (raw_adv_ret){
                ESP_LOGE(GATTS_TABLE_TAG, "config raw adv data failed, error code = %x ", raw_adv_ret);
            }
            adv_config_done |= ADV_CONFIG_FLAG;

            esp_err_t raw_scan_ret = esp_ble_gap_config_scan_rsp_data_raw(raw_scan_rsp_data, sizeof(raw_scan_rsp_data));
            if (raw_scan_ret){
                ESP_LOGE(GATTS_TABLE_TAG, "config raw scan rsp data failed, error code = %x", raw_scan_ret);
            }
            adv_config_done |= SCAN_RSP_CONFIG_FLAG;
            /* esp_err_t create_attr_ret = esp_ble_gatts_create_attr_tab(gatt_db, gatts_if, HRS_IDX_NB, SVC_INST_ID); */
            /* if (create_attr_ret){ */
            /*     ESP_LOGE(GATTS_TABLE_TAG, "create attr table failed, error code = %x", create_attr_ret); */
            /* } */
            esp_err_t create_attr_ret = esp_ble_gatts_create_attr_tab(gatt_db_battery, gatts_if, BATTERY_LAST_IDX, BATTERY_INST_ID);
            if (create_attr_ret){
                ESP_LOGE(GATTS_TABLE_TAG, "create attr table for battery failed, error code = %x", create_attr_ret);
            }

            create_attr_ret = esp_ble_gatts_create_attr_tab(gatt_db_led_button, gatts_if, LED_BUTTON_LAST_IDX, LED_BUTTON_INST_ID);
            if (create_attr_ret){
                ESP_LOGE(GATTS_TABLE_TAG, "create attr table for led button failed, error code = %x", create_attr_ret);
            }

            create_attr_ret = esp_ble_gatts_create_attr_tab(gatt_db_certificate, gatts_if, CERT_LAST_IDX, CERT_INST_ID);
            if (create_attr_ret){
                ESP_LOGE(GATTS_TABLE_TAG, "create attr table for cert  failed, error code = %x", create_attr_ret);
            }
        }
        	    break;
        case ESP_GATTS_READ_EVT:
		{
			pgp_client_t *client = get_client(param->read.conn_id);
			ESP_LOGD(GATTS_TABLE_TAG, "ESP_GATTS_READ_EVT conn_id=%u state=%d %s",
				 param->read.conn_id, client ? client->cert_state : -1,
				 char_name_from_handle(param->read.handle));
			if (param->read.handle == certificate_handle_table[IDX_CHAR_SFIDA_TO_CENTRAL_VAL]) {
                pgp_diag_log("CERT_READ conn=%u state=%d offset=%u len=%u", param->read.conn_id,
                             client ? client->cert_state : -1, param->read.offset,
                             client ? client->cert_len : 0);
				esp_gatt_rsp_t rsp;
				memset(&rsp, 0, sizeof(rsp));
				rsp.attr_value.handle = param->read.handle;
				rsp.attr_value.offset = param->read.offset;
				if (client == NULL || param->read.offset > client->cert_len) {
					esp_ble_gatts_send_response(gatts_if, param->read.conn_id, param->read.trans_id,
						client ? ESP_GATT_INVALID_OFFSET : ESP_GATT_ERROR, NULL);
				} else {
					rsp.attr_value.len = client->cert_len - param->read.offset;
					memcpy(rsp.attr_value.value, client->cert_buffer + param->read.offset,
					       rsp.attr_value.len);
					esp_ble_gatts_send_response(gatts_if, param->read.conn_id, param->read.trans_id,
						ESP_GATT_OK, &rsp);
				}

            } else if (param->read.handle == certificate_handle_table[IDX_CHAR_SFIDA_COMMANDS_CFG] ||
                       param->read.handle == led_button_handle_table[IDX_CHAR_BUTTON_CFG]) {
                esp_gatt_rsp_t rsp = {0};
                rsp.attr_value.handle = param->read.handle;
                rsp.attr_value.offset = param->read.offset;
                if (client == NULL || param->read.offset > 2) {
                    esp_ble_gatts_send_response(gatts_if, param->read.conn_id,
                        param->read.trans_id, client ? ESP_GATT_INVALID_OFFSET : ESP_GATT_ERROR, NULL);
                } else {
                    bool enabled = param->read.handle == certificate_handle_table[IDX_CHAR_SFIDA_COMMANDS_CFG] ?
                        client->cert_notify_enabled : client->button_notify_enabled;
                    const uint8_t value[2] = {enabled ? 1 : 0, 0};
                    rsp.attr_value.len = 2 - param->read.offset;
                    memcpy(rsp.attr_value.value, value + param->read.offset, rsp.attr_value.len);
                    esp_ble_gatts_send_response(gatts_if, param->read.conn_id,
                        param->read.trans_id, ESP_GATT_OK, &rsp);
                }
			}
		}
		break;
        case ESP_GATTS_WRITE_EVT:
		{
		pgp_client_t *client = get_client(param->write.conn_id);
		if (client == NULL) {
			ESP_LOGE(GATTS_TABLE_TAG, "Write for unknown conn_id=%u", param->write.conn_id);
			if (param->write.need_rsp) {
				esp_ble_gatts_send_response(gatts_if, param->write.conn_id, param->write.trans_id,
					ESP_GATT_ERROR, NULL);
			}
			break;
		}
		ESP_LOGD(GATTS_TABLE_TAG, "ESP_GATTS_WRITE_EVT: %s", char_name_from_handle(param->write.handle));
		if (!param->write.is_prep){
			// the data length of gattc write  must be less than MAX_VALUE_LENGTH.
			ESP_LOGD(GATTS_TABLE_TAG, "GATT_WRITE_EVT (conn_id=%u state=%d), handle = %d, value len = %d", param->write.conn_id, client->cert_state, param->write.handle, param->write.len);
            ESP_LOG_BUFFER_HEX_LEVEL(GATTS_TABLE_TAG, param->write.value,
                                     param->write.len, ESP_LOG_DEBUG);

			if (certificate_handle_table[IDX_CHAR_SFIDA_COMMANDS_CFG] == param->write.handle) {

				uint16_t descr_value = param->write.len >= 2 ?
					(param->write.value[1]<<8 | param->write.value[0]) : 0;
				if (descr_value == 0x0001 && !client->cert_notify_enabled){
                    /* A new authentication attempt invalidates queued work from the old one. */
                    client->generation = ++connection_generation;
                    portENTER_CRITICAL(&notification_lock);
                    client_counters[client_slot(client)] = (client_counters_t){.generation = client->generation};
                    portEXIT_CRITICAL(&notification_lock);
                    xQueueReset(notification_queues[client_slot(client)]);
					client->cert_notify_enabled = true;
                    sync_notification_client(client);
                    pgp_diag_log("CCCD conn=%u cert=1", client->conn_id);

					uint8_t notify_data[4];
					memset(notify_data, 0, 4);
                    int next_cert_state = client->has_reconnect_key ? 3 : 0;

					if (client->has_reconnect_key) {
						memset(client->cert_buffer, 0, 36);
						client->cert_buffer[0] = 3;
						notify_data[0] = 3;

						memcpy(client->cert_buffer + 4, client->reconnect_challenge, 32);
						client->cert_len = 36;

					} else {
						generate_first_challenge(client);
					}

					ESP_LOGI(GATTS_TABLE_TAG, "start CERT PAIRING len = %d", param->write.len);
					ESP_LOGI(GATTS_TABLE_TAG, "notify enable");
					//the size of notify_data[] need less than MTU size
                    if (queue_certificate(gatts_if, param->write.conn_id, certificate_handle_table[IDX_CHAR_SFIDA_COMMANDS_VAL],
                                          sizeof(notify_data), notify_data, false)) {
                        log_cert_transition(client, next_cert_state);
                    }


				} else if (descr_value == 0x000) {
					client->cert_notify_enabled = false;
                    sync_notification_client(client);
                    pgp_diag_log("CCCD conn=%u cert=0", client->conn_id);
					ESP_LOGI(GATTS_TABLE_TAG, "notify disable");
				}
			} else if (led_button_handle_table[IDX_CHAR_BUTTON_CFG] == param->write.handle) {
				uint16_t descr_value = param->write.len >= 2 ?
					(param->write.value[1]<<8 | param->write.value[0]) : 0;
				client->button_notify_enabled = (descr_value == 0x0001);
                sync_notification_client(client);
                pgp_diag_log("CCCD conn=%u button=%d", client->conn_id, client->button_notify_enabled);
				ESP_LOGI(GATTS_TABLE_TAG, "Button notify conn_id=%u %s", client->conn_id,
					client->button_notify_enabled ? "enabled" : "disabled");
			} else if (certificate_handle_table[IDX_CHAR_CENTRAL_TO_SFIDA_VAL] == param->write.handle) {
                pgp_diag_log("CERT_WRITE conn=%u state=%d len=%u", client->conn_id,
                             client->cert_state, param->write.len);
				ESP_LOGI(GATTS_TABLE_TAG, "Write CENTRAL TO SFIDA: conn_id=%u state=%d len=%d", client->conn_id, client->cert_state, param->write.len);

		                handle_protocol(gatts_if,
		                    param->write.value,
		                    param->write.len,
		                    param->write.conn_id);
			} else if (led_button_handle_table[IDX_CHAR_LED_VAL] == param->write.handle) {
				handle_led_notify_from_app(param->write.conn_id, param->write.value,
                                                   param->write.len);
			} else {
				ESP_LOGE(GATTS_TABLE_TAG, "unhandled data: handle: %d", param->write.handle);
				for (int i =0; i < CERT_LAST_IDX; i++) {
					ESP_LOGE(GATTS_TABLE_TAG, "handle: %d=%s",
						certificate_handle_table[i],
						char_name_from_handle(certificate_handle_table[i]));
				}
			}

			/* send response when param->write.need_rsp is true*/
			if (param->write.need_rsp){
				esp_ble_gatts_send_response(gatts_if, param->write.conn_id, param->write.trans_id, ESP_GATT_OK, NULL);
			}

		}else{
			/* handle prepare write */
			pgp_prepare_write_event_env(gatts_if, &client->prepare_write_env, param);
		}
		}
       	    break;
        case ESP_GATTS_EXEC_WRITE_EVT:
            // the length of gattc prapare write data must be less than MAX_VALUE_LENGTH.
            ESP_LOGI(GATTS_TABLE_TAG, "ESP_GATTS_EXEC_WRITE_EVT");
            {
                pgp_client_t *client = get_client(param->exec_write.conn_id);
                if (client != NULL) {
                    pgp_exec_write_event_env(gatts_if, &client->prepare_write_env, param);
                } else {
                    ESP_LOGE(GATTS_TABLE_TAG, "Exec write for unknown conn_id=%u", param->exec_write.conn_id);
                }
            }
            break;
        case ESP_GATTS_MTU_EVT:
            ESP_LOGI(GATTS_TABLE_TAG, "ESP_GATTS_MTU_EVT, MTU %d", param->mtu.mtu);
            break;
        case ESP_GATTS_CONF_EVT:
            if (param->conf.status != ESP_GATT_OK) {
                pgp_diag_log("NOTIFY_ASYNC_FAIL conn=%u handle=%u status=%d", param->conf.conn_id,
                             param->conf.handle, param->conf.status);
                pgp_client_t *client = get_client(param->conf.conn_id);
                if (client != NULL) {
                    int slot = client_slot(client);
                    if (param->conf.handle == certificate_handle_table[IDX_CHAR_SFIDA_COMMANDS_VAL]) {
                        /* Resend before recovering: a disconnect usually needs the user
                         * to reconnect in the app. The protocol state already advanced. */
                        if (client->last_cert_len && client->cert_resends < CERT_RESEND_LIMIT &&
                            queue_notification(slot, true, client->last_cert_notify,
                                               client->last_cert_len)) {
                            ++client->cert_resends;
                            pgp_diag_log("CERT_RESEND conn=%u gen=%lu attempt=%u", client->conn_id,
                                         (unsigned long)client->generation, client->cert_resends);
                        } else {
                            pgp_guard_tx_failure(slot, client->generation, true);
                        }
                    } else if (param->conf.handle == led_button_handle_table[IDX_CHAR_BUTTON_VAL]) {
                        rearm_button_after_failure(slot, client->generation);
                    }
                }
            }
            ESP_LOGD(GATTS_TABLE_TAG, "ESP_GATTS_CONF_EVT, status = %d", param->conf.status);
            break;
        case ESP_GATTS_START_EVT:
            ESP_LOGI(GATTS_TABLE_TAG, "SERVICE_START_EVT, status %d, service_handle %d", param->start.status, param->start.service_handle);
            break;
        case ESP_GATTS_CONNECT_EVT:
            advertising_failures = 0;
            advertising = false;
            advertising_start_pending = false;
            pgp_client_t *client = create_client(param->connect.conn_id, gatts_if,
                                                 param->connect.remote_bda);
            if (client == NULL) {
                ESP_LOGE(GATTS_TABLE_TAG, "No client slot for conn_id=%u; closing connection",
                         param->connect.conn_id);
                esp_ble_gatts_close(gatts_if, param->connect.conn_id);
                break;
            }
            ESP_LOGI(GATTS_TABLE_TAG, "Client connected: conn_id=%u slot=%d",
                     client->conn_id, client_slot(client));
            ESP_LOGI(GATTS_TABLE_TAG, "Active clients: %d/%d",
                     active_client_count(), MAX_PGP_CLIENTS);
            pgp_diag_log("CONNECT conn=%u slot=%d gen=%lu clients=%d", client->conn_id,
                         client_slot(client), (unsigned long)client->generation, active_client_count());
            update_status_led();
            esp_log_buffer_hex(GATTS_TABLE_TAG, param->connect.remote_bda, 6);
            esp_ble_conn_update_params_t conn_params = {0};
            memcpy(conn_params.bda, param->connect.remote_bda, sizeof(esp_bd_addr_t));
            /* For the IOS system, please reference the apple official documents about the ble connection parameters restrictions. */
            /* 30-60 ms (multiples of 15 ms, as iOS requires) leaves room for three
             * links plus advertising; a press has seconds of slack. */
            conn_params.latency = 0;
            conn_params.max_int = 0x30;    // max_int = 0x30*1.25ms = 60ms
            conn_params.min_int = 0x18;    // min_int = 0x18*1.25ms = 30ms
            conn_params.timeout = 400;    // timeout = 400*10ms = 4000ms
            //start sent the update connection parameters to the peer device.
            esp_ble_gap_update_conn_params(&conn_params);
	    
            /* Honor AUTH_BOND / IO_CAP_NONE instead of requiring unavailable MITM input. */
            esp_err_t security_err = esp_ble_set_encryption(param->connect.remote_bda, ESP_BLE_SEC_ENCRYPT);
            pgp_diag_log("ENCRYPT_REQUEST conn=%u result=%s", client->conn_id,
                         esp_err_to_name(security_err));
            start_advertising_if_available("for next client");
            break;
        case ESP_GATTS_DISCONNECT_EVT:
            {
            advertising_failures = 0;
            int slot = delete_client(param->disconnect.conn_id);
            pgp_diag_log("DISCONNECT conn=%u slot=%d reason=%d clients=%d",
                         param->disconnect.conn_id, slot, param->disconnect.reason, active_client_count());
            ESP_LOGI(GATTS_TABLE_TAG, "Client disconnected: conn_id=%u slot=%d reason=%d",
                     param->disconnect.conn_id, slot, param->disconnect.reason);
            ESP_LOGI(GATTS_TABLE_TAG, "Active clients: %d/%d",
                     active_client_count(), MAX_PGP_CLIENTS);
            update_status_led();
            switch_to_idle_advertising();
            /* Disconnect does not stop an already running advertisement. */
            start_advertising_if_available("after disconnect");
            }
            break;
        case ESP_GATTS_CREAT_ATTR_TAB_EVT:{
            if (param->add_attr_tab.status != ESP_GATT_OK){
                ESP_LOGE(GATTS_TABLE_TAG, "create attribute table failed, error code=0x%x", param->add_attr_tab.status);
            }
	    int found = 0;
            if (param->add_attr_tab.svc_uuid.len == ESP_UUID_LEN_16){

		if (param->add_attr_tab.svc_uuid.uuid.uuid16 == GATTS_SERVICE_UUID_BATTERY ) {
	               memcpy(battery_handle_table, param->add_attr_tab.handles, sizeof(battery_handle_table));
	               esp_ble_gatts_start_service(battery_handle_table[IDX_BATTERY_SVC]);
	               ESP_LOGI(GATTS_TABLE_TAG, "create  battery attribute table successfully, the number handle = %d\n",param->add_attr_tab.num_handle);
			found = 1;
		}
	    }

	    if (param->add_attr_tab.svc_uuid.len == ESP_UUID_LEN_128){
		    if (memcmp(param->add_attr_tab.svc_uuid.uuid.uuid128, GATTS_SERVICE_UUID_LED_BUTTON, ESP_UUID_LEN_128)==0) {
	               memcpy(led_button_handle_table, param->add_attr_tab.handles, sizeof(led_button_handle_table));
	               esp_err_t response_err = esp_ble_gatts_start_service(led_button_handle_table[IDX_LED_BUTTON_SVC]);
		       if (response_err != ESP_OK) {
			       ESP_LOGE(GATTS_TABLE_TAG, "failed starting service: %d", response_err);
		       }
	               ESP_LOGI(GATTS_TABLE_TAG, "create  led button attribute table successfully, the number handle = %d\n",param->add_attr_tab.num_handle);
		       found = 1;
		    }
		    if (memcmp(param->add_attr_tab.svc_uuid.uuid.uuid128, GATTS_SERVICE_UUID_CERTIFICATE, ESP_UUID_LEN_128)==0) {
	               memcpy(certificate_handle_table, param->add_attr_tab.handles, sizeof(certificate_handle_table));
	               esp_err_t response_err = esp_ble_gatts_start_service(certificate_handle_table[IDX_CERT_SVC]);
		       if (response_err != ESP_OK) {
			       ESP_LOGE(GATTS_TABLE_TAG, "failed starting service: %d", response_err);
		       }
	               ESP_LOGI(GATTS_TABLE_TAG, "create  cert attribute table successfully, the number handle = %d\n",param->add_attr_tab.num_handle);
		       found = 1;
		    }
	    }

		if (!found) {
			ESP_LOGE(GATTS_TABLE_TAG, "service not found");
		}
            break;
        }
        case ESP_GATTS_STOP_EVT:
        case ESP_GATTS_OPEN_EVT:
        case ESP_GATTS_CANCEL_OPEN_EVT:
        case ESP_GATTS_CLOSE_EVT:
        case ESP_GATTS_LISTEN_EVT:
        case ESP_GATTS_UNREG_EVT:
        case ESP_GATTS_DELETE_EVT:
        default:
		ESP_LOGE(GATTS_TABLE_TAG, "unhandled event");
            break;
        case ESP_GATTS_CONGEST_EVT: {
            pgp_client_t *client = get_client(param->congest.conn_id);
            if (client != NULL) {
                client->congested = param->congest.congested;
                sync_notification_client(client);
            }
            pgp_diag_log("CONGEST conn=%u active=%d", param->congest.conn_id, param->congest.congested);
            break;
        }
    }
}


static void gatts_event_handler(esp_gatts_cb_event_t event, esp_gatt_if_t gatts_if, esp_ble_gatts_cb_param_t *param)
{
    pgp_guard_ble_enter();
    pgp_diag_ble_event();

    /* If event is register event, store the gatts_if for each profile */
    if (event == ESP_GATTS_REG_EVT) {
        if (param->reg.status == ESP_GATT_OK) {
            pgp_profile_tab[PROFILE_APP_IDX].gatts_if = gatts_if;
        } else {
            ESP_LOGE(GATTS_TABLE_TAG, "reg app failed, app_id %04x, status %d",
                    param->reg.app_id,
                    param->reg.status);
            pgp_guard_ble_exit();
            return;
        }
    }
    do {
        int idx;
        for (idx = 0; idx < PROFILE_NUM; idx++) {
            /* ESP_GATT_IF_NONE, not specify a certain gatt_if, need to call every profile cb function */
            if (gatts_if == ESP_GATT_IF_NONE || gatts_if == pgp_profile_tab[idx].gatts_if) {
                if (pgp_profile_tab[idx].gatts_cb) {
                    pgp_profile_tab[idx].gatts_cb(event, gatts_if, param);
                }
            }
        }
    } while (0);
    pgp_diag_status(active_client_count(), advertising, advertising_start_pending);
    pgp_guard_advertising(adv_config_done == 0, advertising, advertising_start_pending,
                          active_client_count());
    pgp_guard_ble_exit();
}




static notification_client_t notification_snapshot(int slot)
{
    portENTER_CRITICAL(&notification_lock);
    notification_client_t snapshot = notification_clients[slot];
    portEXIT_CRITICAL(&notification_lock);
    return snapshot;
}

static bool queue_notification(int slot, bool certificate, const uint8_t *data, size_t len)
{
    notification_client_t target = notification_snapshot(slot);
    bool enabled = certificate ? target.cert_enabled : target.button_enabled;
    if (!target.used || !enabled || len > 4) {
        if (target.used && enabled && certificate) pgp_guard_tx_failure(slot, target.generation, true);
        pgp_diag_log("NOTIFY_SKIP slot=%d conn=%u cert=%d used=%d enabled=%d",
                     slot, target.conn_id, certificate, target.used, enabled);
        return false;
    }
    notification_event_t event = {
        .target = target, .certificate = certificate, .len = len,
        .expires_us = esp_timer_get_time() + (certificate ? 8000000LL : 2000000LL),
    };
    memcpy(event.data, data, len);
    if (xQueueSend(notification_queues[slot], &event, 0) != pdTRUE) {
        pgp_guard_tx_failure(slot, target.generation, certificate);
        pgp_diag_log("NOTIFY_QUEUE_FULL conn=%u gen=%lu cert=%d", target.conn_id,
                     (unsigned long)target.generation, certificate);
        ESP_LOGW(GATTS_TABLE_TAG, "Notification queue full conn_id=%u", target.conn_id);
        return false;
    }
    return true;
}

static void reset_button_slot(int slot)
{
    portENTER_CRITICAL(&notification_lock);
    button_requests[slot].pending = false;
    button_last_sent[slot].pending = false;
    portEXIT_CRITICAL(&notification_lock);
}

/* Button presses bypass the FIFO: one outstanding press per client, merged
 * with duplicates, retried under congestion until its LED pattern ends. */
static void request_button(int slot, pgp_led_event_t event, const uint8_t *data, size_t len,
                           uint32_t delay_ms, uint32_t window_ms)
{
    notification_client_t target = notification_snapshot(slot);
    if (!target.used || !target.button_enabled || len > sizeof(button_requests[0].data)) {
        pgp_diag_log("NOTIFY_SKIP slot=%d conn=%u cert=0 used=%d enabled=%d",
                     slot, target.conn_id, target.used, target.button_enabled);
        return;
    }
    int64_t now = esp_timer_get_time();
    int64_t expires_us = now + (int64_t)window_ms * 1000;
    portENTER_CRITICAL(&notification_lock);
    bool merged = pgp_button_request(&button_requests[slot], target.generation,
                                     event, now,
                                     data, (uint8_t)len, now + (int64_t)delay_ms * 1000,
                                     expires_us);
    client_counters_t *counts = &client_counters[slot];
    if (counts->generation == target.generation) {
        counts->merged += merged ? 1 : 0;
        counts->window_ms = window_ms;
    }
    portEXIT_CRITICAL(&notification_lock);
}

/* The stack accepted a press but later reported it unsent: press again while
 * its LED pattern is still showing, unless a newer press is already pending. */
static void rearm_button_after_failure(int slot, uint32_t generation)
{
    int64_t now = esp_timer_get_time();
    bool rearmed = false;
    portENTER_CRITICAL(&notification_lock);
    pgp_button_request_t *sent = &button_last_sent[slot];
    if (sent->pending && sent->generation == generation && now < sent->expires_us &&
        !button_requests[slot].pending) {
        /* The original delay already passed: press again right away. */
        pgp_button_request(&button_requests[slot], generation, sent->event, now,
                           sent->data, sent->len,
                           now, sent->expires_us);
        sent->pending = false;
        if (client_counters[slot].generation == generation) {
            ++client_counters[slot].rearmed;
        }
        rearmed = true;
    }
    portEXIT_CRITICAL(&notification_lock);
    pgp_diag_log("BUTTON_REARM slot=%d gen=%lu rearmed=%d", slot,
                 (unsigned long)generation, rearmed);
}

static void broadcast_button(const uint8_t *data, size_t len)
{
    for (int i = 0; i < MAX_PGP_CLIENTS; i++) {
        if (notification_snapshot(i).used) {
            request_button(i, PGP_LED_INVALID, data, len, 0, PGP_LED_PRESS_MIN_MS);
        }
    }
}

static unsigned button_attempts[MAX_PGP_CLIENTS];
static int64_t button_retry_at[MAX_PGP_CLIENTS];
static uint32_t button_sequence_seen[MAX_PGP_CLIENTS];

static void service_button(int slot, int64_t now)
{
    notification_client_t current = notification_snapshot(slot);
    const char *drop_reason = NULL;
    portENTER_CRITICAL(&notification_lock);
    pgp_button_request_t *pending = &button_requests[slot];
    pgp_button_request_t request = *pending;
    if (pending->pending) {
        if (!current.used || pending->generation != current.generation) {
            drop_reason = "stale_connection";
        } else if (!current.button_enabled) {
            drop_reason = "cccd_disabled";
        } else if (now >= pending->expires_us) {
            drop_reason = "expired";
            if (client_counters[slot].generation == pending->generation) {
                ++client_counters[slot].missed;
            }
        }
        if (drop_reason != NULL) {
            pending->pending = false;
        }
    }
    portEXIT_CRITICAL(&notification_lock);
    if (!request.pending) {
        return;
    }
    if (request.sequence != button_sequence_seen[slot]) {
        button_sequence_seen[slot] = request.sequence;
        button_attempts[slot] = 0;
        button_retry_at[slot] = 0;
    }
    if (drop_reason != NULL) {
        /* Never a link fault: a missed press is counted, not disconnected. */
        pgp_diag_log("NOTIFY_DROP conn=%u gen=%lu cert=0 reason=%s attempts=%u",
                     current.conn_id, (unsigned long)request.generation, drop_reason,
                     button_attempts[slot]);
        return;
    }
    if (now < request.not_before_us || now < button_retry_at[slot]) {
        return;
    }
    esp_err_t err = esp_ble_gatts_send_indicate(current.gatts_if, current.conn_id,
        led_button_handle_table[IDX_CHAR_BUTTON_VAL], request.len, request.data, false);
    ++button_attempts[slot];
    if (err == ESP_OK) {
        portENTER_CRITICAL(&notification_lock);
        pgp_button_complete(&button_requests[slot], request.sequence);
        button_last_sent[slot] = request;
        if (client_counters[slot].generation == request.generation) {
            ++client_counters[slot].sent_button;
        }
        portEXIT_CRITICAL(&notification_lock);
        if (button_attempts[slot] > 1) {
            pgp_diag_log("NOTIFY_SENT conn=%u gen=%lu cert=0 attempts=%u", current.conn_id,
                         (unsigned long)request.generation, button_attempts[slot]);
        }
        button_attempts[slot] = 0;
        button_retry_at[slot] = 0;
    } else {
        if (button_attempts[slot] == 1 || button_attempts[slot] % 10 == 0) {
            pgp_diag_log("NOTIFY_RETRY conn=%u gen=%lu cert=0 error=%s attempts=%u",
                         current.conn_id, (unsigned long)request.generation,
                         esp_err_to_name(err), button_attempts[slot]);
        }
        button_retry_at[slot] = now + (current.congested ? 200000 : 100000);
    }
}

static void notification_task(void *pvParameters)
{
    pgp_guard_watch_current_task();
    notification_event_t pending[MAX_PGP_CLIENTS];
    bool occupied[MAX_PGP_CLIENTS] = {0};
    unsigned attempts[MAX_PGP_CLIENTS] = {0};
    int64_t retry_at[MAX_PGP_CLIENTS] = {0};
    int64_t report_at = esp_timer_get_time() + 60000000LL;
    for (;;) {
        int64_t now = esp_timer_get_time();
        for (int slot = 0; slot < MAX_PGP_CLIENTS; ++slot) {
            /* Authentication messages go first; presses wait for an idle slot. */
            if (!occupied[slot]) {
                if (xQueueReceive(notification_queues[slot], &pending[slot], 0) != pdTRUE) {
                    service_button(slot, now);
                    continue;
                }
                occupied[slot] = true;
                attempts[slot] = 0;
                retry_at[slot] = 0;
            }
            notification_event_t *event = &pending[slot];
            notification_client_t current = notification_snapshot(slot);
            const char *drop_reason = NULL;
            if (!current.used || current.generation != event->target.generation) {
                drop_reason = "stale_connection";
            } else if (!(event->certificate ? current.cert_enabled : current.button_enabled)) {
                drop_reason = "cccd_disabled";
            } else if (now >= event->expires_us) {
                drop_reason = "expired";
            }
            if (drop_reason != NULL) {
                if (strcmp(drop_reason, "expired") == 0) {
                    pgp_guard_tx_failure(slot, event->target.generation, event->certificate);
                }
                pgp_diag_log("NOTIFY_DROP conn=%u gen=%lu cert=%d reason=%s attempts=%u",
                             event->target.conn_id, (unsigned long)event->target.generation,
                             event->certificate, drop_reason, attempts[slot]);
                occupied[slot] = false;
                continue;
            }
            /* Let the API recheck congestion after backoff: a missed "clear" event
             * must not permanently stop this client. Other clients keep their turns. */
            if (now < retry_at[slot]) {
                continue;
            }
            uint16_t handle = event->certificate ?
                certificate_handle_table[IDX_CHAR_SFIDA_COMMANDS_VAL] :
                led_button_handle_table[IDX_CHAR_BUTTON_VAL];
            if (attempts[slot] == 0 && event->certificate) {
                pgp_diag_log("NOTIFY_TRY conn=%u gen=%lu cert=%d", event->target.conn_id,
                             (unsigned long)event->target.generation, event->certificate);
            }
            esp_err_t err = esp_ble_gatts_send_indicate(event->target.gatts_if,
                event->target.conn_id, handle, event->len, event->data, false);
            ++attempts[slot];
            if (err == ESP_OK) {
                portENTER_CRITICAL(&notification_lock);
                client_counters_t *counts = &client_counters[slot];
                if (counts->generation == event->target.generation) {
                    if (event->certificate) ++counts->sent_cert;
                    else ++counts->sent_button;
                }
                portEXIT_CRITICAL(&notification_lock);
                if (event->certificate || attempts[slot] > 1) pgp_diag_log("NOTIFY_SENT conn=%u gen=%lu cert=%d attempts=%u",
                             event->target.conn_id, (unsigned long)event->target.generation,
                             event->certificate, attempts[slot]);
                occupied[slot] = false;
            } else {
                if (attempts[slot] == 1 || attempts[slot] % 10 == 0) {
                    pgp_diag_log("NOTIFY_RETRY conn=%u gen=%lu cert=%d error=%s attempts=%u",
                                 event->target.conn_id, (unsigned long)event->target.generation,
                                 event->certificate, esp_err_to_name(err), attempts[slot]);
                }
                retry_at[slot] = now + (current.congested ? 200000 : 100000);
            }
        }
        if (now >= report_at) {
            for (int slot = 0; slot < MAX_PGP_CLIENTS; ++slot) {
                notification_client_t state = notification_snapshot(slot);
                if (!state.used) continue;
                portENTER_CRITICAL(&notification_lock);
                client_counters_t counts = client_counters[slot];
                portEXIT_CRITICAL(&notification_lock);
                if (counts.generation != state.generation) continue;
                pgp_diag_log("TX_HEALTH slot=%d conn=%u gen=%lu cc=%d/%d busy=%d q=%u p=%d sent=%lu req=%lu caught=%lu fled=%lu spun=%lu err=%lu off=%lu unk=%lu miss=%lu dup=%lu rearm=%lu win=%lu skip=%lu",
                             slot, state.conn_id, (unsigned long)state.generation,
                             state.cert_enabled, state.button_enabled, state.congested,
                             (unsigned)uxQueueMessagesWaiting(notification_queues[slot]), occupied[slot],
                             (unsigned long)counts.sent_button, (unsigned long)counts.requests,
                             (unsigned long)counts.caught, (unsigned long)counts.fled,
                             (unsigned long)counts.spun, (unsigned long)counts.errors,
                             (unsigned long)counts.off, (unsigned long)counts.unknown,
                             (unsigned long)counts.missed, (unsigned long)counts.merged,
                             (unsigned long)counts.rearmed, (unsigned long)counts.window_ms,
                             (unsigned long)counts.skipped);
            }
            report_at = now + 60000000LL;
        }
        pgp_guard_task_progress();
        vTaskDelay(pdMS_TO_TICKS(20));
    }
}

/* Connection-count cycle: N short blue flashes, then one long flash. While a
 * phone reports a problem, the end of each 3-s cycle (ticks 18-29) blinks:
 * box full = fast (100 ms), no balls = medium (200 ms), bag full = slow (300 ms). */
static bool alert_led_on(uint8_t alerts, unsigned tick)
{
    if (tick < 18 || alerts == 0) return false;
    unsigned period = (alerts & PGP_ALERT_BOX_FULL) ? 2 :
                      (alerts & PGP_ALERT_NO_BALLS) ? 4 : 6;
    return (tick - 18) % period < period / 2;
}

static void status_led_task(void *pvParameters)
{
    uint8_t connected = 0;
    unsigned tick = 0;
    TickType_t wait = 0;
    for (;;) {
        uint8_t latest;
        if (xQueueReceive(status_led_queue, &latest, wait) == pdTRUE) {
            connected = latest;
            tick = 0;
        }
        bool on;
        if (connected == 0) {
            on = tick == 0;
            tick = on ? 1 : 0;
            wait = pdMS_TO_TICKS(on ? 100 : 2900);
        } else {
            on = (tick < 2 * connected && tick % 2 == 0) ||
                 (tick >= 2 * connected + 2 && tick < 2 * connected + 8) ||
                 alert_led_on(status_alerts, tick);
            tick = (tick + 1) % 30;
            wait = pdMS_TO_TICKS(100);
        }
        gpio_set_level(STATUS_LED_GPIO, on ? STATUS_LED_ACTIVE_LEVEL :
                      !STATUS_LED_ACTIVE_LEVEL);
    }
}


#define BUF_SIZE (1024)
#define RD_BUF_SIZE (BUF_SIZE)
static QueueHandle_t uart0_queue;
static const char *TAG = "uart_events";


#define SETTINGS_NAMESPACE "pgp_auto"
static const char *const press_mode_names[PGP_PRESS_MODE_COUNT] = {
    "fast(0.3-0.8s)", "normal(1.0-2.5s)", "instant",
};

static void settings_load(void)
{
    nvs_handle_t handle;
    if (nvs_open(SETTINGS_NAMESPACE, NVS_READONLY, &handle) != ESP_OK) {
        return;   /* Nothing saved yet: keep the defaults. */
    }
    uint8_t value;
    pgp_auto_settings_t loaded = auto_settings;
    if (nvs_get_u8(handle, "catch", &value) == ESP_OK) loaded.catch_enabled = value != 0;
    if (nvs_get_u8(handle, "spin", &value) == ESP_OK) loaded.spin_enabled = value != 0;
    if (nvs_get_u8(handle, "press", &value) == ESP_OK && value < PGP_PRESS_MODE_COUNT) {
        loaded.press_mode = value;
    }
    if (nvs_get_u8(handle, "restock", &value) == ESP_OK && value <= PGP_AUTO_RESTOCK_MAX) {
        loaded.restock_spins = value;
    }
    nvs_close(handle);
    auto_settings = loaded;
}

static void settings_save(void)
{
    portENTER_CRITICAL(&auto_lock);
    pgp_auto_settings_t current = auto_settings;
    portEXIT_CRITICAL(&auto_lock);
    nvs_handle_t handle;
    esp_err_t err = nvs_open(SETTINGS_NAMESPACE, NVS_READWRITE, &handle);
    if (err == ESP_OK) {
        nvs_set_u8(handle, "catch", current.catch_enabled);
        nvs_set_u8(handle, "spin", current.spin_enabled);
        nvs_set_u8(handle, "press", current.press_mode);
        nvs_set_u8(handle, "restock", current.restock_spins);
        err = nvs_commit(handle);
        nvs_close(handle);
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Saving settings failed: %s", esp_err_to_name(err));
    }
}

static void log_settings(const char *prefix)
{
    portENTER_CRITICAL(&auto_lock);
    pgp_auto_settings_t current = auto_settings;
    portEXIT_CRITICAL(&auto_lock);
    ESP_LOGI(TAG, "%s catch=%s spin=%s press=%s restock=%u", prefix,
             current.catch_enabled ? "on" : "off", current.spin_enabled ? "on" : "off",
             press_mode_names[current.press_mode], current.restock_spins);
    pgp_diag_log("SETTINGS catch=%d spin=%d press=%u restock=%u", current.catch_enabled,
                 current.spin_enabled, current.press_mode, current.restock_spins);
}

static void print_help(void)
{
    ESP_LOGI(TAG, "Commands (type, then Enter). Defaults are saved and survive restarts:");
    ESP_LOGI(TAG, "  l       list phones: slot, auth, catch/spin, restock, alerts, counts");
    ESP_LOGI(TAG, "  c / s   toggle catching / Pokestop spinning (default and all phones)");
    ESP_LOGI(TAG, "  1c 2s   toggle for one phone slot only (until it disconnects)");
    ESP_LOGI(TAG, "  m       press timing: fast(0.3-0.8s) -> normal(1.0-2.5s) -> instant");
    ESP_LOGI(TAG, "  n10     out of balls: spin this many stops before catching (0 = off)");
    ESP_LOGI(TAG, "  1r      slot 1: stop waiting for spins and catch again now");
    ESP_LOGI(TAG, "  a       clear box/bag/ball alerts on the LED");
    ESP_LOGI(TAG, "  q / w   press / release the button on all phones (no Enter needed)");
}

static void list_clients(void)
{
    log_settings("Defaults:");
    for (int slot = 0; slot < MAX_PGP_CLIENTS; ++slot) {
        notification_client_t state = notification_snapshot(slot);
        if (!state.used) {
            ESP_LOGI(TAG, "slot %d: free", slot + 1);
            continue;
        }
        portENTER_CRITICAL(&auto_lock);
        pgp_auto_client_t automation = auto_clients[slot];
        portEXIT_CRITICAL(&auto_lock);
        portENTER_CRITICAL(&notification_lock);
        client_counters_t counts = client_counters[slot];
        portEXIT_CRITICAL(&notification_lock);
        ESP_LOGI(TAG, "slot %d: conn=%u auth=%s catch=%s spin=%s restock_left=%u alerts=%s%s%s",
                 slot + 1, state.conn_id, state.cert_state == 6 ? "done" : "in_progress",
                 automation.catch_enabled ? "on" : "off", automation.spin_enabled ? "on" : "off",
                 automation.restock_remaining,
                 automation.alerts & PGP_ALERT_BOX_FULL ? "box_full " : "",
                 automation.alerts & PGP_ALERT_BAG_FULL ? "bag_full " : "",
                 automation.alerts & PGP_ALERT_NO_BALLS ? "no_balls" : "");
        ESP_LOGI(TAG, "        pressed=%lu caught=%lu fled=%lu spun=%lu missed=%lu skipped=%lu",
                 (unsigned long)counts.sent_button, (unsigned long)counts.caught,
                 (unsigned long)counts.fled, (unsigned long)counts.spun,
                 (unsigned long)counts.missed, (unsigned long)counts.skipped);
    }
}

/* 'c'/'s' toggle a setting for one slot (0-2) or, with slot -1, the saved
 * default plus every connected phone. */
static void toggle_setting(int slot, char which)
{
    portENTER_CRITICAL(&auto_lock);
    bool value;
    if (slot < 0) {
        bool *setting = which == 'c' ? &auto_settings.catch_enabled : &auto_settings.spin_enabled;
        *setting = !*setting;
        value = *setting;
        for (int i = 0; i < MAX_PGP_CLIENTS; ++i) {
            if (which == 'c') auto_clients[i].catch_enabled = value;
            else auto_clients[i].spin_enabled = value;
        }
    } else {
        bool *setting = which == 'c' ? &auto_clients[slot].catch_enabled :
                                       &auto_clients[slot].spin_enabled;
        *setting = !*setting;
        value = *setting;
    }
    portEXIT_CRITICAL(&auto_lock);
    ESP_LOGI(TAG, "%s %s: %s", slot < 0 ? "All phones" : "This slot",
             which == 'c' ? "catching" : "spinning", value ? "on" : "off");
    if (slot < 0) {
        settings_save();
        log_settings("Saved:");
    }
}

static void handle_command(const char *line)
{
    size_t length = strlen(line);
    if (length == 0) {
        return;
    }
    int slot = -1;
    if (line[0] >= '1' && line[0] <= '0' + MAX_PGP_CLIENTS && length == 2) {
        slot = line[0] - '1';
        line++;
        length = 1;
    }
    char command = line[0];
    if (slot >= 0 && (command == 'c' || command == 's')) {
        toggle_setting(slot, command);
    } else if (slot >= 0 && command == 'r') {
        portENTER_CRITICAL(&auto_lock);
        auto_clients[slot].restock_remaining = 0;
        auto_clients[slot].alerts &= ~PGP_ALERT_NO_BALLS;
        portEXIT_CRITICAL(&auto_lock);
        update_status_led();
        ESP_LOGI(TAG, "slot %d: catching resumes now", slot + 1);
    } else if (slot >= 0) {
        ESP_LOGW(TAG, "Unknown command; type h for help");
    } else if (length == 1 && (command == 'c' || command == 's')) {
        toggle_setting(-1, command);
    } else if (length == 1 && command == 'm') {
        portENTER_CRITICAL(&auto_lock);
        auto_settings.press_mode = (auto_settings.press_mode + 1) % PGP_PRESS_MODE_COUNT;
        portEXIT_CRITICAL(&auto_lock);
        settings_save();
        log_settings("Saved:");
    } else if (command == 'n' && length >= 2 && length <= 3) {
        char *end = NULL;
        long spins = strtol(line + 1, &end, 10);
        if (end && *end == 0 && spins >= 0 && spins <= PGP_AUTO_RESTOCK_MAX) {
            portENTER_CRITICAL(&auto_lock);
            auto_settings.restock_spins = (uint8_t)spins;
            portEXIT_CRITICAL(&auto_lock);
            settings_save();
            log_settings("Saved:");
        } else {
            ESP_LOGW(TAG, "Use n0 to n%d", PGP_AUTO_RESTOCK_MAX);
        }
    } else if (length == 1 && command == 'a') {
        portENTER_CRITICAL(&auto_lock);
        for (int i = 0; i < MAX_PGP_CLIENTS; ++i) auto_clients[i].alerts = 0;
        portEXIT_CRITICAL(&auto_lock);
        update_status_led();
        ESP_LOGI(TAG, "Alerts cleared");
    } else if (length == 1 && command == 'l') {
        list_clients();
    } else if (length == 1 && (command == 'h' || command == '?')) {
        print_help();
    } else {
        ESP_LOGW(TAG, "Unknown command; type h for help");
    }
}

static void manual_button(bool pressed)
{
    ESP_LOGI(TAG, "%s", pressed ? "[push button]" : "[unpush button]");
    const uint8_t notify_data[2] = {pressed ? 0x03 : 0x00, pressed ? 0xff : 0x00};
    broadcast_button(notify_data, sizeof(notify_data));
}

static void uart_event_task(void *pvParameters)
{
    char line[16];
    size_t line_length = 0;
    uart_event_t event;

    uint8_t* dtmp = (uint8_t*) malloc(RD_BUF_SIZE);
    for(;;) {
        //Waiting for UART event.
        if(xQueueReceive(uart0_queue, (void * )&event, (portTickType)portMAX_DELAY)) {
            bzero(dtmp, RD_BUF_SIZE);
            ESP_LOGI(TAG, "uart[%d] event:", EX_UART_NUM);
            switch(event.type) {
                //Event of UART receving data
                /*We'd better handler data event fast, there would be much more data events than
                other types of events. If we take too much time on data event, the queue might
                be full.*/
                case UART_DATA:
                    ESP_LOGI(TAG, "[UART DATA]: %d", event.size);
                    uart_read_bytes(EX_UART_NUM, dtmp, event.size, portMAX_DELAY);
                    ESP_LOGI(TAG, "[DATA EVT]:");
                    uart_write_bytes(EX_UART_NUM, (const char*) dtmp, event.size);
                    for (size_t i = 0; i < event.size && i < RD_BUF_SIZE; ++i) {
                        char ch = (char)dtmp[i];
                        if (line_length == 0 && (ch == 'q' || ch == 'w')) {
                            manual_button(ch == 'q');   /* legacy one-key commands */
                        } else if (ch == '\r' || ch == '\n') {
                            line[line_length] = 0;
                            handle_command(line);
                            line_length = 0;
                        } else if (line_length + 1 < sizeof(line)) {
                            line[line_length++] = ch;
                        }
                    }

                    break;
                //Event of HW FIFO overflow detected
                case UART_FIFO_OVF:
                    ESP_LOGI(TAG, "hw fifo overflow");
                    // If fifo overflow happened, you should consider adding flow control for your application.
                    // The ISR has already reset the rx FIFO,
                    // As an example, we directly flush the rx buffer here in order to read more data.
                    uart_flush_input(EX_UART_NUM);
                    xQueueReset(uart0_queue);
                    break;
                //Event of UART ring buffer full
                case UART_BUFFER_FULL:
                    ESP_LOGI(TAG, "ring buffer full");
                    // If buffer full happened, you should consider encreasing your buffer size
                    // As an example, we directly flush the rx buffer here in order to read more data.
                    uart_flush_input(EX_UART_NUM);
                    xQueueReset(uart0_queue);
                    break;
                //Event of UART RX break detected
                case UART_BREAK:
                    ESP_LOGI(TAG, "uart rx break");
                    break;
                //Event of UART parity check error
                case UART_PARITY_ERR:
                    ESP_LOGI(TAG, "uart parity error");
                    break;
                //Event of UART frame error
                case UART_FRAME_ERR:
                    ESP_LOGI(TAG, "uart frame error");
                    break;
                //Others
                default:
                    ESP_LOGI(TAG, "uart event type: %d", event.type);
                    break;
            }
        }
    }
    free(dtmp);
    dtmp = NULL;
    vTaskDelete(NULL);
}


void app_main()
{
    esp_err_t ret;

    /* Initialize NVS. */
    ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK( ret );
    settings_load();


    /* Configure parameters of an UART driver,
     * communication pins and install the driver */
    uart_config_t uart_config = {
        .baud_rate = 115200,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE
    };

    uart_param_config(EX_UART_NUM, &uart_config);

    //Set UART log level
    esp_log_level_set(TAG, ESP_LOG_INFO);
    //Set UART pins (using UART0 default pins ie no changes.)
    uart_set_pin(EX_UART_NUM, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE);
    //Install UART driver, and get the queue.
    uart_driver_install(EX_UART_NUM, BUF_SIZE * 2, BUF_SIZE * 2, 20, &uart0_queue, 0);

    for (int i = 0; i < MAX_PGP_CLIENTS; ++i) {
        notification_queues[i] = xQueueCreate(16, sizeof(notification_event_t));
        configASSERT(notification_queues[i] != NULL);
    }
    pgp_diag_init();
    pgp_guard_init(&adv_params_idle, &adv_params_connected);
    log_settings("Settings:");
    ESP_LOGI(TAG, "Type h and Enter on this serial port for commands");
    status_led_queue = xQueueCreate(1, sizeof(uint8_t));
    configASSERT(status_led_queue != NULL);
    gpio_config_t status_led_config = {
        .pin_bit_mask = 1ULL << STATUS_LED_GPIO,
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&status_led_config));
    gpio_set_level(STATUS_LED_GPIO, !STATUS_LED_ACTIVE_LEVEL);
    xTaskCreate(status_led_task, "status_led_task", 2048, NULL, 5, NULL);

   //Create a task to handler UART event from ISR
    xTaskCreate(uart_event_task, "uart_event_task", 2048, NULL, 12, NULL);

    BaseType_t notification_task_result = xTaskCreate(notification_task, "notification", 4096, NULL, 8, NULL);
    ESP_ERROR_CHECK(notification_task_result == pdPASS ? ESP_OK : ESP_ERR_NO_MEM);

    ESP_ERROR_CHECK(esp_bt_controller_mem_release(ESP_BT_MODE_CLASSIC_BT));

    memcpy(bt_mac, MAC, 6);
    memcpy(mac, MAC, 6);

    mac[5] -= 2; //TODO: check what happens if last byte is 0 or 1
    
    esp_base_mac_addr_set(mac);

    esp_bt_controller_config_t bt_cfg = BT_CONTROLLER_INIT_CONFIG_DEFAULT();
    ret = esp_bt_controller_init(&bt_cfg);
    if (ret) {
        ESP_LOGE(GATTS_TABLE_TAG, "%s enable controller failed: %s", __func__, esp_err_to_name(ret));
        return;
    }




    ret = esp_bt_controller_enable(ESP_BT_MODE_BLE);
    if (ret) {
        ESP_LOGE(GATTS_TABLE_TAG, "%s enable controller failed: %s", __func__, esp_err_to_name(ret));
        return;
    }

    ret = esp_bluedroid_init();
    if (ret) {
        ESP_LOGE(GATTS_TABLE_TAG, "%s init bluetooth failed: %s", __func__, esp_err_to_name(ret));
        return;
    }

    ret = esp_bluedroid_enable();
    if (ret) {
        ESP_LOGE(GATTS_TABLE_TAG, "%s enable bluetooth failed: %s", __func__, esp_err_to_name(ret));
        return;
    }

    ret = esp_ble_gatts_register_callback(gatts_event_handler);
    if (ret){
        ESP_LOGE(GATTS_TABLE_TAG, "gatts register error, error code = %x", ret);
        return;
    }

    ret = esp_ble_gap_register_callback(gap_event_handler);
    if (ret){
        ESP_LOGE(GATTS_TABLE_TAG, "gap register error, error code = %x", ret);
        return;
    }

    ret = esp_ble_gatts_app_register(ESP_APP_ID);
    if (ret){
        ESP_LOGE(GATTS_TABLE_TAG, "gatts app register error, error code = %x", ret);
        return;
    }

    /* set the security iocap & auth_req & key size & init key response key parameters to the stack*/
    esp_ble_auth_req_t auth_req = ESP_LE_AUTH_BOND;     //bonding with peer device after authentication
    esp_ble_io_cap_t iocap = ESP_IO_CAP_NONE;           //set the IO capability to No output No input
    uint8_t key_size = 16;      //the key size should be 7~16 bytes
    uint8_t init_key = ESP_BLE_ENC_KEY_MASK | ESP_BLE_ID_KEY_MASK;
    uint8_t rsp_key = ESP_BLE_ENC_KEY_MASK | ESP_BLE_ID_KEY_MASK;
    esp_ble_gap_set_security_param(ESP_BLE_SM_AUTHEN_REQ_MODE, &auth_req, sizeof(uint8_t));
    esp_ble_gap_set_security_param(ESP_BLE_SM_IOCAP_MODE, &iocap, sizeof(uint8_t));
    esp_ble_gap_set_security_param(ESP_BLE_SM_MAX_KEY_SIZE, &key_size, sizeof(uint8_t));
    /* If your BLE device act as a Slave, the init_key means you hope which types of key of the master should distribut to you,
    and the response key means which key you can distribut to the Master;
    If your BLE device act as a master, the response key means you hope which types of key of the slave should distribut to you,
    and the init key means which key you can distribut to the slave. */
    esp_ble_gap_set_security_param(ESP_BLE_SM_SET_INIT_KEY, &init_key, sizeof(uint8_t));
    esp_ble_gap_set_security_param(ESP_BLE_SM_SET_RSP_KEY, &rsp_key, sizeof(uint8_t));


    esp_err_t local_mtu_ret = esp_ble_gatt_set_local_mtu(500);
    if (local_mtu_ret){
        ESP_LOGE(GATTS_TABLE_TAG, "set local  MTU failed, error code = %x", local_mtu_ret);
    }
}

// Copyright (c) 2026 SourceLab.org (https://github.com/SourceLabOrg/meshtastic-esp32-bt-bridge)
// SPDX-License-Identifier: MIT

#include "mqtt_net.h"
#include "bridge.h"
#include "build_options.h"
#include <mqtt_client.h>
#include <esp_crt_bundle.h>
#include <pb_decode.h>
#include <pb_encode.h>
#include "meshtastic/mesh.pb.h"
#include "meshtastic/admin.pb.h"
#include "meshtastic/channel.pb.h"
#include "meshtastic/config.pb.h"
#include "meshtastic/module_config.pb.h"
#include "meshtastic/portnums.pb.h"
#include "utils.h"
#include <atomic>
#include <cstring>

/**
 * Embedded Mozilla Root CA Bundle
 * Generated during build process.
 */
extern const uint8_t rootca_crt_bundle_start[] asm("_binary_data_cert_x509_crt_bundle_bin_start");

/**
 * Atomic flag for wait-free status queries in fast loops.
 * True if mqtt subsystem feature flag is enabled, false if disabled.
 * NOTE: Does NOT tell you the state of the client (connected vs disconnected etc...)
 */
static std::atomic<bool> s_mqtt_enabled{false};

/**
 * Atomic message telemetry counters (wait-free, zero lock contention).
 */
static std::atomic<uint32_t> s_msgs_published{0};
static std::atomic<uint32_t> s_msgs_received{0};
static std::atomic<uint32_t> s_msgs_filtered{0};
static std::atomic<uint32_t> s_msgs_invalid{0};

void mqtt_net_record_invalid() {
    s_msgs_invalid.fetch_add(1, std::memory_order_relaxed);
}

/**
 * Callback to disable certificate validation for self-signed or insecure TLS
 */
static esp_err_t mqtt_tls_insecure_attach(void *conf) {
    if (conf) {
        mbedtls_ssl_config *ssl_conf = (mbedtls_ssl_config *)conf;
        mbedtls_ssl_conf_authmode(ssl_conf, MBEDTLS_SSL_VERIFY_NONE);
    }
    return ESP_OK;
}

static constexpr size_t MESHTASTIC_MAX_CHANNELS = 8;
static constexpr size_t MQTT_MAX_SUB_TOPICS = 18; // Up to 8 /2/e/ + 8 /2/json/ + 1 /2/e/PKI/+ + 1 spare
static constexpr size_t MQTT_MAX_TOPIC_FILTER_LEN = 80;

/**
 * Cached per-channel MQTT downlink configuration auto-synced from FromRadio.channel.
 */
struct SyncedRadioChannel {
    bool valid = false;
    meshtastic_Channel_Role role = meshtastic_Channel_Role_DISABLED;
    bool uplink_enabled = false;
    bool downlink_enabled = false;
    char name[16] = {0}; // ChannelSettings.name max_size is 12
};

/**
 * Active Broker Session Definition for change detection and live subscription tracking.
 */
struct ActiveBrokerSession {
    String server = "";
    uint16_t port = 0;
    String user = "";
    String pass = "";
    String root = "";
    bool tls = false;
    bool tls_insecure = false;
    String custom_ca = "";
    bool is_active = false;
    bool broker_connected = false;
    char subscribed_topics[MQTT_MAX_SUB_TOPICS][MQTT_MAX_TOPIC_FILTER_LEN] = {{0}};
    size_t subscribed_count = 0;
};

static SyncedRadioChannel s_radio_channels[MESHTASTIC_MAX_CHANNELS];
static bool s_lora_use_preset = true;
static meshtastic_Config_LoRaConfig_ModemPreset s_lora_modem_preset =
    meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST;
static bool s_radio_json_enabled = false;
static uint32_t s_local_node_num = 0;

// Static scratch buffers protected by mqttMutex to avoid large protobuf structs on Core 1's BLE task stack.
static meshtastic_ToRadio s_to_radio_scratch;
static meshtastic_AdminMessage s_admin_scratch;


/**
 * MQTT Proxy Settings from WebUI.
 */
static MqttConfig currentConfig;

/**
 * MqttStatus contains the live telemetry properties (radio_server, radio_user, radio_root, active_server, etc.)
 * queried for /status.
 */
static MqttStatus currentStatus;

/**
 * The mqtt broker password configured on the radio is excluded from MqttStatus explicitly
 * to avoid leaking it via the telemetry end points.
 */
static String radioPassword = "";

/**
 * Details about the currently connected mqtt client.
 * Generally, this matches the values in MqttStatus, but if the user
 * updates the mqtt settings on the radio, this is how we detect that change.
 */
static ActiveBrokerSession currentSession;

/**
 * Internal State & Recursive Mutex
 */
static SemaphoreHandle_t mqttMutex = NULL;
static esp_mqtt_client_handle_t mqttClient = NULL;
static MqttDownlinkCallback downlinkCallback = nullptr;

/**
 * Bluetooth Disconnect Grace Period Tracking
 */
static std::atomic<uint32_t> s_ble_disconnected_at{0};
static std::atomic<bool> s_in_grace_period{false};

/**
 * Resets grace timer state (assumes caller holds mqttMutex / MqttLockGuard).
 */
static inline void mqtt_net_reset_grace_timer() {
    s_in_grace_period.store(false, std::memory_order_relaxed);
    s_ble_disconnected_at.store(0, std::memory_order_relaxed);
}

/**
 * RAII Lock Guard for deterministic recursive mutex ownership with optional timeout
 */
class MqttLockGuard {
public:
    MqttLockGuard(TickType_t timeout = portMAX_DELAY) {
        if (mqttMutex) {
            acquired = (xSemaphoreTakeRecursive(mqttMutex, timeout) == pdTRUE);
        }
    }
    ~MqttLockGuard() {
        if (mqttMutex && acquired) {
            xSemaphoreGiveRecursive(mqttMutex);
        }
    }
    bool is_locked() const { return acquired; }
private:
    bool acquired = false;
};

/**
 * State mapping helper.
 * @param state The state to get the string/human readable representation from
 * @return The human readable state value.
 */
static const char* mqtt_state_to_str(MqttState state) {
    switch (state) {
        case MQTT_STATE_DISABLED: return "Disabled";
        case MQTT_STATE_WAITING_RADIO_CONFIG: return "Waiting for Radio Config";
        case MQTT_STATE_CONNECTING: return "Connecting...";
        case MQTT_STATE_CONNECTED: return "Connected";
        case MQTT_STATE_DISCONNECTED: return "Disconnected";
        case MQTT_STATE_ERROR: return "Error";
        default: return "Unknown";
    }
}

// Update state and log transition
static void mqtt_net_set_state(MqttState newState, const String& errorMsg = "") {
    MqttLockGuard lock;
    currentStatus.state = newState;
    currentStatus.state_str = mqtt_state_to_str(newState);
    if (!errorMsg.isEmpty()) {
        currentStatus.last_error = errorMsg;
    } else if (newState == MQTT_STATE_CONNECTED) {
        currentStatus.last_error = "";
    }
    log_i("[MQTT] State -> %s %s", currentStatus.state_str.c_str(), errorMsg.isEmpty() ? "" : errorMsg.c_str());
}

/**
 * Parses detailed error diagnostics from an MQTT_EVENT_ERROR event.
 * Logs hex codes to serial and returns a user-friendly status message.
 */
static String mqtt_net_parse_error_details(esp_mqtt_event_handle_t event) {
    String errorMsg = "Socket error / Broker unreachable";
    if (!event || !event->error_handle) {
        return errorMsg;
    }

    if (event->error_handle->error_type == MQTT_ERROR_TYPE_TCP_TRANSPORT) {
        log_e(
            "[MQTT] Transport/TLS error (esp_tls_last_esp_err: 0x%x, esp_tls_stack_err: 0x%x, cert_flags: 0x%x)",
            event->error_handle->esp_tls_last_esp_err,
            event->error_handle->esp_tls_stack_err,
            event->error_handle->esp_tls_cert_verify_flags
        );
        if (event->error_handle->esp_tls_cert_verify_flags != 0) {
            errorMsg = "TLS Certificate validation failed";
        } else if (event->error_handle->esp_tls_last_esp_err != 0) {
            errorMsg = "TLS handshake / Socket error";
        }
    } else if (event->error_handle->error_type == MQTT_ERROR_TYPE_CONNECTION_REFUSED) {
        log_e("[MQTT] Broker refused connection (code: %d)", event->error_handle->connect_return_code);
        switch (event->error_handle->connect_return_code) {
            case MQTT_CONNECTION_REFUSE_BAD_USERNAME:
                errorMsg = "Auth failed (Bad Username/Password)";
                break;
            case MQTT_CONNECTION_REFUSE_NOT_AUTHORIZED:
                errorMsg = "Rejected by broker (Not Authorized)";
                break;
            case MQTT_CONNECTION_REFUSE_SERVER_UNAVAILABLE:
                errorMsg = "Broker server unavailable";
                break;
            case MQTT_CONNECTION_REFUSE_PROTOCOL:
                errorMsg = "Broker rejected MQTT protocol version";
                break;
            case MQTT_CONNECTION_REFUSE_ID_REJECTED:
                errorMsg = "Broker rejected Client ID";
                break;
            default:
                errorMsg = "Broker connection refused";
                break;
        }
    }
    return errorMsg;
}

/**
 * Maps Meshtastic's LoRaConfig.modem_preset (or custom non-preset config) to the canonical
 * default channel name used by Meshtastic firmware (Channels::getName / MQTT::sendSubscriptions)
 * when ChannelSettings.name is empty.
 */
static const char* mqtt_modem_preset_to_channel_name(
    bool usePreset,
    meshtastic_Config_LoRaConfig_ModemPreset preset
) {
    if (!usePreset) {
        return "Custom";
    }
    switch (preset) {
        case meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST:      return "LongFast";
        case meshtastic_Config_LoRaConfig_ModemPreset_LONG_SLOW:      return "LongSlow";
        case meshtastic_Config_LoRaConfig_ModemPreset_VERY_LONG_SLOW: return "VLongSlow";
        case meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_SLOW:    return "MediumSlow";
        case meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_FAST:    return "MediumFast";
        case meshtastic_Config_LoRaConfig_ModemPreset_SHORT_SLOW:     return "ShortSlow";
        case meshtastic_Config_LoRaConfig_ModemPreset_SHORT_FAST:     return "ShortFast";
        case meshtastic_Config_LoRaConfig_ModemPreset_LONG_MODERATE:  return "LongMod";
        case meshtastic_Config_LoRaConfig_ModemPreset_SHORT_TURBO:    return "ShortTurbo";
        case meshtastic_Config_LoRaConfig_ModemPreset_LONG_TURBO:     return "LongTurbo";
        case meshtastic_Config_LoRaConfig_ModemPreset_LITE_FAST:      return "LiteFast";
        case meshtastic_Config_LoRaConfig_ModemPreset_LITE_SLOW:      return "LiteSlow";
        case meshtastic_Config_LoRaConfig_ModemPreset_NARROW_FAST:    return "NarrowFast";
        case meshtastic_Config_LoRaConfig_ModemPreset_NARROW_SLOW:    return "NarrowSlow";
        case meshtastic_Config_LoRaConfig_ModemPreset_TINY_FAST:      return "TinyFast";
        case meshtastic_Config_LoRaConfig_ModemPreset_TINY_SLOW:      return "TinySlow";
        case meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_TURBO:   return "MediumTurbo";
        default:                                                      return "LongFast";
    }
}

/**
 * Resolves the effective MQTT topic channel name for a synced radio channel.
 * Caller must hold mqttMutex.
 */
static const char* mqtt_resolve_channel_name_locked(const SyncedRadioChannel& ch) {
    if (ch.name[0] != '\0') {
        return ch.name;
    }
    return mqtt_modem_preset_to_channel_name(s_lora_use_preset, s_lora_modem_preset);
}

/**
 * Normalizes a Meshtastic MQTT root topic by defaulting empty roots to "msh" and
 * stripping any trailing '/' characters so topic assembly never produces "//".
 */
static void mqtt_normalize_root(const String& rawRoot, char* outBuf, size_t outSize) {
    if (outSize == 0) {
        return;
    }
    const char* src = rawRoot.isEmpty() ? "msh" : rawRoot.c_str();
    strncpy(outBuf, src, outSize - 1);
    outBuf[outSize - 1] = '\0';

    size_t len = strlen(outBuf);
    while (len > 0 && outBuf[len - 1] == '/') {
        outBuf[--len] = '\0';
    }
    if (len == 0) {
        strncpy(outBuf, "msh", outSize - 1);
        outBuf[outSize - 1] = '\0';
    }
}

static bool mqtt_topic_list_contains(
    const char topics[][MQTT_MAX_TOPIC_FILTER_LEN],
    size_t count,
    const char* candidate
) {
    for (size_t i = 0; i < count; i++) {
        if (strcmp(topics[i], candidate) == 0) {
            return true;
        }
    }
    return false;
}

static void mqtt_topic_list_add_unique(
    char topics[][MQTT_MAX_TOPIC_FILTER_LEN],
    size_t& count,
    size_t maxTopics,
    const char* candidate
) {
    if (count >= maxTopics || candidate[0] == '\0') {
        return;
    }
    if (!mqtt_topic_list_contains(topics, count, candidate)) {
        strncpy(topics[count], candidate, MQTT_MAX_TOPIC_FILTER_LEN - 1);
        topics[count][MQTT_MAX_TOPIC_FILTER_LEN - 1] = '\0';
        count++;
    }
}

/**
 * Builds the exact list of MQTT topic filters matching native Meshtastic MQTT::sendSubscriptions():
 *   - <root>/2/e/<channel>/+    for every active channel with downlink_enabled == true
 *   - <root>/2/json/<channel>/+ for every active channel with downlink_enabled == true (only when json_enabled == true)
 *   - <root>/2/e/PKI/+          whenever at least one channel has downlink_enabled == true (for 1-to-1 PKI DMs)
 *
 * Non-packet topics (<root>/2/map/..., <root>/2/stat/...) and channels without downlink_enabled
 * are never subscribed. Caller must hold mqttMutex.
 */
static size_t mqtt_build_desired_topics_locked(
    const char* normRoot,
    char outTopics[][MQTT_MAX_TOPIC_FILTER_LEN],
    size_t maxTopics
) {
    size_t count = 0;
    bool hasDownlink = false;
    char buf[MQTT_MAX_TOPIC_FILTER_LEN];

    for (size_t i = 0; i < MESHTASTIC_MAX_CHANNELS; i++) {
        const SyncedRadioChannel& ch = s_radio_channels[i];
        if (!ch.valid || ch.role == meshtastic_Channel_Role_DISABLED || !ch.downlink_enabled) {
            continue;
        }
        hasDownlink = true;
        const char* chName = mqtt_resolve_channel_name_locked(ch);

        int n = snprintf(buf, sizeof(buf), "%s/2/e/%s/+", normRoot, chName);
        if (n > 0 && (size_t)n < sizeof(buf)) {
            mqtt_topic_list_add_unique(outTopics, count, maxTopics, buf);
        }

        if (s_radio_json_enabled) {
            n = snprintf(buf, sizeof(buf), "%s/2/json/%s/+", normRoot, chName);
            if (n > 0 && (size_t)n < sizeof(buf)) {
                mqtt_topic_list_add_unique(outTopics, count, maxTopics, buf);
            }
        }
    }

    if (hasDownlink) {
        int n = snprintf(buf, sizeof(buf), "%s/2/e/PKI/+", normRoot);
        if (n > 0 && (size_t)n < sizeof(buf)) {
            mqtt_topic_list_add_unique(outTopics, count, maxTopics, buf);
        }
    }

    return count;
}

/**
 * Formats currentSession.subscribed_topics into currentStatus.subscribed_topics for /status & WebUI.
 * Caller must hold mqttMutex.
 */
static void mqtt_update_subscribed_status_locked() {
    if (!currentSession.broker_connected || currentSession.subscribed_count == 0) {
        currentStatus.subscribed_topics = "";
        return;
    }
    String joined = "";
    for (size_t i = 0; i < currentSession.subscribed_count; i++) {
        if (i > 0) {
            joined += ", ";
        }
        joined += currentSession.subscribed_topics[i];
    }
    currentStatus.subscribed_topics = joined;
}

/**
 * Reconciles active broker subscriptions against the radio's synced channels and MQTT settings.
 * Computes the unsubscribe/subscribe diff under mqttMutex, then invokes ESP-IDF subscribe/unsubscribe
 * calls outside mqttMutex to avoid any lock-order inversion with esp_mqtt_task.
 */
static void mqtt_sync_subscriptions(esp_mqtt_client_handle_t explicitClient = NULL, bool resetExisting = false) {
    char toUnsub[MQTT_MAX_SUB_TOPICS][MQTT_MAX_TOPIC_FILTER_LEN];
    size_t unsubCount = 0;
    char toSub[MQTT_MAX_SUB_TOPICS][MQTT_MAX_TOPIC_FILTER_LEN];
    size_t subCount = 0;
    size_t desiredCount = 0;
    esp_mqtt_client_handle_t client = NULL;

    {
        MqttLockGuard lock;
        if (resetExisting) {
            currentSession.subscribed_count = 0;
        }

        client = explicitClient ? explicitClient : mqttClient;
        if (!client || !currentSession.broker_connected) {
            mqtt_update_subscribed_status_locked();
            return;
        }

        char normRoot[40];
        mqtt_normalize_root(currentStatus.active_root, normRoot, sizeof(normRoot));

        char desired[MQTT_MAX_SUB_TOPICS][MQTT_MAX_TOPIC_FILTER_LEN];
        desiredCount = mqtt_build_desired_topics_locked(normRoot, desired, MQTT_MAX_SUB_TOPICS);

        for (size_t i = 0; i < currentSession.subscribed_count; i++) {
            if (!mqtt_topic_list_contains(desired, desiredCount, currentSession.subscribed_topics[i])) {
                strncpy(toUnsub[unsubCount], currentSession.subscribed_topics[i], MQTT_MAX_TOPIC_FILTER_LEN - 1);
                toUnsub[unsubCount][MQTT_MAX_TOPIC_FILTER_LEN - 1] = '\0';
                unsubCount++;
            }
        }

        for (size_t i = 0; i < desiredCount; i++) {
            if (!mqtt_topic_list_contains(currentSession.subscribed_topics, currentSession.subscribed_count, desired[i])) {
                strncpy(toSub[subCount], desired[i], MQTT_MAX_TOPIC_FILTER_LEN - 1);
                toSub[subCount][MQTT_MAX_TOPIC_FILTER_LEN - 1] = '\0';
                subCount++;
            }
        }

        currentSession.subscribed_count = desiredCount;
        for (size_t i = 0; i < desiredCount; i++) {
            strncpy(currentSession.subscribed_topics[i], desired[i], MQTT_MAX_TOPIC_FILTER_LEN - 1);
            currentSession.subscribed_topics[i][MQTT_MAX_TOPIC_FILTER_LEN - 1] = '\0';
        }
        mqtt_update_subscribed_status_locked();
    }

    for (size_t i = 0; i < unsubCount; i++) {
        int msg_id = esp_mqtt_client_unsubscribe(client, toUnsub[i]);
        log_i("[MQTT] Unsubscribed from topic '%s' (msg_id: %d)", toUnsub[i], msg_id);
    }

    for (size_t i = 0; i < subCount; i++) {
        int msg_id = esp_mqtt_client_subscribe(client, toSub[i], 0);
        log_i("[MQTT] Subscribed to topic '%s' (msg_id: %d)", toSub[i], msg_id);
    }

    if (resetExisting && desiredCount == 0) {
        log_i("[MQTT] Connected with 0 downlink subscriptions (uplink-only or awaiting radio channel sync).");
    }
}

/**
 * Defense-in-depth downlink topic filter.
 * Ensures only valid packet topics matching an active downlink_enabled channel (or PKI DMs)
 * are forwarded over BLE to ToRadio, rejecting /2/map/, /2/stat/, disabled /2/json/, and
 * unsubscribed foreign channels even during transient resubscription windows.
 */
static bool mqtt_should_forward_downlink_topic(const char* topic, size_t topicLen) {
    if (!topic || topicLen == 0) {
        return false;
    }

    MqttLockGuard lock;
    char normRoot[40];
    mqtt_normalize_root(currentStatus.active_root, normRoot, sizeof(normRoot));
    size_t rootLen = strlen(normRoot);

    // Must start with "<normRoot>/2/"
    if (topicLen <= rootLen + 3 ||
        memcmp(topic, normRoot, rootLen) != 0 ||
        memcmp(topic + rootLen, "/2/", 3) != 0) {
        return false;
    }

    const char* sub = topic + rootLen + 3;
    size_t subLen = topicLen - (rootLen + 3);

    bool isEncryptedPath = false;
    const char* rest = NULL;
    size_t restLen = 0;

    if (subLen > 2 && memcmp(sub, "e/", 2) == 0) {
        isEncryptedPath = true;
        rest = sub + 2;
        restLen = subLen - 2;
    } else if (s_radio_json_enabled && subLen > 5 && memcmp(sub, "json/", 5) == 0) {
        isEncryptedPath = false;
        rest = sub + 5;
        restLen = subLen - 5;
    } else {
        // Reject /2/map/..., /2/stat/..., and /2/json/... when json_enabled == false
        return false;
    }

    // Remaining path must match "<channel>/<gateway_id>" (single-level '+' wildcard)
    const char* slash = (const char*)memchr(rest, '/', restLen);
    if (!slash) {
        return false;
    }
    size_t chLen = (size_t)(slash - rest);
    size_t gwLen = restLen - chLen - 1;
    if (chLen == 0 || gwLen == 0 || memchr(slash + 1, '/', gwLen) != NULL) {
        return false;
    }

    bool anyDownlink = false;
    for (size_t i = 0; i < MESHTASTIC_MAX_CHANNELS; i++) {
        const SyncedRadioChannel& ch = s_radio_channels[i];
        if (!ch.valid || ch.role == meshtastic_Channel_Role_DISABLED || !ch.downlink_enabled) {
            continue;
        }
        anyDownlink = true;
        const char* resolvedName = mqtt_resolve_channel_name_locked(ch);
        if (strlen(resolvedName) == chLen && memcmp(rest, resolvedName, chLen) == 0) {
            return true;
        }
    }

    if (anyDownlink && isEncryptedPath && chLen == 3 && memcmp(rest, "PKI", 3) == 0) {
        return true;
    }

    return false;
}

/**
 * Event handler for ESP-IDF MQTT Client.
 * @param event The event to process.
 * @return
 */
static esp_err_t mqtt_event_handler(esp_mqtt_event_handle_t event) {
    switch (event->event_id) {
        // On Connect.
        case MQTT_EVENT_CONNECTED: {
            log_i("[MQTT] Connected to broker successfully.");
            {
                MqttLockGuard lock;
                currentSession.broker_connected = true;
                currentSession.subscribed_count = 0;
            }
            mqtt_net_set_state(MQTT_STATE_CONNECTED);

            // Subscribe strictly to active downlink_enabled channels + PKI (matching Meshtastic MQTT.cpp)
            mqtt_sync_subscriptions(event->client, true);
            break;
        }

        // On Disconnect.
        case MQTT_EVENT_DISCONNECTED: {
            log_w("[MQTT] Disconnected from broker.");
            bool isEnabled = false;
            {
                MqttLockGuard lock;
                currentSession.broker_connected = false;
                currentSession.subscribed_count = 0;
                mqtt_update_subscribed_status_locked();
                isEnabled = currentConfig.enabled;
            }
            mqtt_net_set_state(isEnabled ? MQTT_STATE_DISCONNECTED : MQTT_STATE_DISABLED);
            break;
        }

        case MQTT_EVENT_SUBSCRIBED: {
            log_d("[MQTT] Subscription confirmed (msg_id: %d)", event->msg_id);
            break;
        }

        case MQTT_EVENT_DATA: {
            if (event->current_data_offset != 0 || event->data_len != event->total_data_len) {
                log_w("[MQTT] Dropping fragmented/oversized MQTT downlink (%d/%d bytes, offset=%d)",
                      event->data_len, event->total_data_len, event->current_data_offset);
                mqtt_net_record_invalid();
                break;
            }
            if (!event->topic || event->topic_len <= 0) {
                log_w("[MQTT] Dropping MQTT downlink with empty topic (%d bytes)", event->data_len);
                mqtt_net_record_invalid();
                break;
            }

            if (!mqtt_should_forward_downlink_topic(event->topic, (size_t)event->topic_len)) {
                s_msgs_filtered.fetch_add(1, std::memory_order_relaxed);
                log_d("[MQTT] Filtered non-downlink topic '%.*s' (%d bytes)", event->topic_len, event->topic, event->data_len);
                break;
            }

            // Log and increment received counter for accepted downlink packets
            log_d("[MQTT] Received message on topic '%.*s' (%d bytes)", event->topic_len, event->topic, event->data_len);
            s_msgs_received.fetch_add(1, std::memory_order_relaxed);

            if (!downlinkCallback) {
                log_w("[MQTT] Received MQTT message but no downlink callback is defined!");
                break;
            }

            // Construct Meshtastic ToRadio envelope with MqttClientProxyMessage
            meshtastic_ToRadio to_radio = meshtastic_ToRadio_init_default;
            to_radio.which_payload_variant = meshtastic_ToRadio_mqttClientProxyMessage_tag;

            meshtastic_MqttClientProxyMessage* proxy_msg = &to_radio.mqttClientProxyMessage;

            if (event->topic_len >= (int)sizeof(proxy_msg->topic)) {
                log_e("[MQTT] ERROR: Downlink topic exceeds protobuf capacity (%d >= %zu bytes). Dropping packet.",
                      event->topic_len, sizeof(proxy_msg->topic));
                mqtt_net_record_invalid();
                break;
            }
            if ((size_t)event->data_len > sizeof(proxy_msg->payload_variant.data.bytes)) {
                log_e("[MQTT] ERROR: Downlink payload exceeds protobuf capacity (%d > %zu bytes). Dropping packet.",
                      event->data_len, sizeof(proxy_msg->payload_variant.data.bytes));
                mqtt_net_record_invalid();
                break;
            }

            size_t topicLen = event->topic_len;
            memcpy(proxy_msg->topic, event->topic, topicLen);
            proxy_msg->topic[topicLen] = '\0';
            proxy_msg->retained = (event->retain != 0);

            proxy_msg->which_payload_variant = meshtastic_MqttClientProxyMessage_data_tag;
            size_t copyLen = (size_t)event->data_len;
            memcpy(proxy_msg->payload_variant.data.bytes, event->data, copyLen);
            proxy_msg->payload_variant.data.size = copyLen;

            /*
             * Encode into stack buffer.
             * Sized to MESHTASTIC_MAX_PACKET_SIZE to comfortably fit the full ToRadio envelope:
             *   - Max payload: 512 bytes
             *   - Topic string: up to 32 bytes
             *   - Retained flag: 2 bytes
             *   - Protobuf tags & length headers: ~10 bytes
             * Total encoded ToRadio envelope can reach ~556 bytes.
             */
            uint8_t to_radio_buf[MESHTASTIC_MAX_PACKET_SIZE];
            pb_ostream_t stream = pb_ostream_from_buffer(to_radio_buf, sizeof(to_radio_buf));
            if (pb_encode(&stream, meshtastic_ToRadio_fields, &to_radio)) {
                downlinkCallback(to_radio_buf, stream.bytes_written);
            } else {
                log_e("[MQTT] ERROR: Failed to encode ToRadio protobuf for downlink (%s)", PB_GET_ERROR(&stream));
                mqtt_net_record_invalid();
            }
            break;
        }

        // On Errors
        case MQTT_EVENT_ERROR: {
            String errorMsg = mqtt_net_parse_error_details(event);
            log_e("[MQTT] Connection error: %s", errorMsg.c_str());
            mqtt_net_set_state(MQTT_STATE_ERROR, errorMsg);
            break;
        }

        // All other event types ignored.
        default:
            break;
    }
    return ESP_OK;
}

/**
 * Safely stops and destroys the active ESP-IDF MQTT client handle.
 */
static void mqtt_net_destroy_client() {
    esp_mqtt_client_handle_t clientToDestroy = NULL;
    {
        MqttLockGuard lock;
        if (mqttClient) {
            clientToDestroy = mqttClient;
            mqttClient = NULL;
        }
    }
    if (clientToDestroy) {
        log_i("[MQTT] Stopping and destroying MQTT client...");
        esp_mqtt_client_stop(clientToDestroy);
        esp_mqtt_client_destroy(clientToDestroy);
    }
}

// Client starter (releases lock before destroying old client or starting new MQTT task to prevent deadlocks)
static void mqtt_net_start_client(const String& server, uint16_t port, const String& user, const String& pass, bool tls, bool tls_insecure, const String& custom_ca) {
    // Destroy any existing client outside mqttMutex so esp_mqtt_client_stop() never stalls
    // if esp_mqtt_task is waiting on mqttMutex inside MQTT_EVENT_DATA.
    mqtt_net_destroy_client();

    esp_mqtt_client_config_t mqtt_cfg = {};
    esp_mqtt_client_handle_t newClient = NULL;
    {
        MqttLockGuard lock;

        // Sanity check config.
        if (server.isEmpty()) {
            log_e("[MQTT] No broker address is configured on radio, cannot start.");
            mqtt_net_set_state(MQTT_STATE_ERROR, "No broker address configured on radio");
            return;
        }

        // Copy detail into the current status entry
        currentStatus.active_server = server;
        currentStatus.active_port = port;
        currentStatus.active_tls = tls;
        currentStatus.active_root = currentStatus.radio_root.isEmpty() ? "msh" : currentStatus.radio_root;

        // Track active session for seamless reconnect comparison
        currentSession.server = server;
        currentSession.port = port;
        currentSession.user = user;
        currentSession.pass = pass;
        currentSession.root = currentStatus.active_root;
        currentSession.tls = tls;
        currentSession.tls_insecure = tls_insecure;
        currentSession.custom_ca = custom_ca;
        currentSession.is_active = true;
        currentSession.broker_connected = false;
        currentSession.subscribed_count = 0;
        mqtt_update_subscribed_status_locked();

        // Reset the disconnect grace timer on connect.
        mqtt_net_reset_grace_timer();

        // Update state to connecting...
        mqtt_net_set_state(MQTT_STATE_CONNECTING);

        // Build out the underlying mqtt client
        mqtt_cfg.host = server.c_str();
        mqtt_cfg.port = port;
        if (!user.isEmpty()) {
            mqtt_cfg.username = user.c_str();
        }
        if (!pass.isEmpty()) {
            mqtt_cfg.password = pass.c_str();
        }
        mqtt_cfg.transport = tls ? MQTT_TRANSPORT_OVER_SSL : MQTT_TRANSPORT_OVER_TCP;

        // 3-Tier TLS Security Configuration
        if (tls) {
            if (tls_insecure) {
                // Tier 3: Insecure bypass (self-signed, local IP, or CN mismatch)
                mqtt_cfg.crt_bundle_attach = mqtt_tls_insecure_attach;
                mqtt_cfg.skip_cert_common_name_check = true;
            } else if (!custom_ca.isEmpty()) {
                // Tier 2: Custom / Private Root CA or Server Certificate PEM
                mqtt_cfg.cert_pem = custom_ca.c_str();
                mqtt_cfg.crt_bundle_attach = NULL;
            } else {
                // Tier 1: Embedded Mozilla Root CA Bundle (Let's Encrypt, DigiCert, etc.)
                mqtt_cfg.crt_bundle_attach = arduino_esp_crt_bundle_attach;
            }
        }

        mqtt_cfg.buffer_size = MQTT_CLIENT_BUFFER_SIZE;
        mqtt_cfg.out_buffer_size = MQTT_CLIENT_BUFFER_SIZE;
        mqtt_cfg.keepalive = MQTT_CLIENT_KEEPALIVE_SECONDS;
        mqtt_cfg.reconnect_timeout_ms = MQTT_RECONNECT_TIME_MS;
        mqtt_cfg.task_prio = 2; // Keep below AsyncTCP (3) and LwIP (18) so WebUI and network sockets are never starved
        mqtt_cfg.task_stack = 8192; // 8KB stack for Nanopb encode/decode and TLS handshake safety
        mqtt_cfg.event_handle = mqtt_event_handler;

        log_i(
            "[MQTT] Starting client -> %s:%u (TLS: %s, Insecure: %s, Custom CA: %s)",
            server.c_str(),
            port,
            tls ? "Yes" : "No",
            tls_insecure ? "Yes" : "No",
            custom_ca.isEmpty() ? "No" : "Yes"
        );

        newClient = esp_mqtt_client_init(&mqtt_cfg);
        mqttClient = newClient;
    } // Lock is safely released HERE before esp_mqtt_client_start!

    if (newClient) {
        esp_err_t err = esp_mqtt_client_start(newClient);
        if (err != ESP_OK) {
            log_e("[MQTT] Failed to start MQTT client (error %d)", err);
            mqtt_net_set_state(MQTT_STATE_ERROR, "Failed to start client");
        }
    } else {
        log_e("[MQTT] Failed to initialize MQTT client struct");
        mqtt_net_set_state(MQTT_STATE_ERROR, "Init failed");
    }
}

/**
 * Stops and destroys the connected client and updates all relevant state.
 */
static void mqtt_net_stop_client() {
    {
        MqttLockGuard lock;
        currentSession.is_active = false;
        currentSession.broker_connected = false;
        currentSession.subscribed_count = 0;
        mqtt_update_subscribed_status_locked();
        mqtt_net_reset_grace_timer();
        mqtt_net_set_state(MQTT_STATE_DISABLED);
    }
    mqtt_net_destroy_client();
}

// Starts or restarts the MQTT client using the active synced radio configuration
static void mqtt_net_start_synced_client() {
    String server;
    uint16_t port = 1883;
    String user = "";
    String pass = "";
    bool tls = false;
    bool tls_insec = false;
    String custom_ca = "";

    {
        MqttLockGuard lock;
        if (!currentConfig.enabled) {
            log_i("[MQTT] Refusing to start MQTT client, MQTT Gateway feature is disabled.");
            return;
        }
        if (!currentStatus.radio_proxy_enabled) {
            log_i("[MQTT] Refusing to start MQTT client, MQTT Proxy is disabled on radio.");
            return;
        }
        server = currentStatus.radio_server.isEmpty() ? "mqtt.meshtastic.org" : currentStatus.radio_server;
        port = currentStatus.radio_port;
        user = currentStatus.radio_user;
        pass = radioPassword;
        tls = currentStatus.radio_tls;
        tls_insec = currentConfig.tls_insecure;
        custom_ca = currentConfig.custom_ca;
    }

    mqtt_net_start_client(server, port, user, pass, tls, tls_insec, custom_ca);
}

void mqtt_net_init() {
    if (!mqttMutex) {
        mqttMutex = xSemaphoreCreateRecursiveMutex();
    }
    arduino_esp_crt_bundle_set(rootca_crt_bundle_start);
}

void mqtt_net_loop() {
    // Fast lock-free check: if not in grace period or 60s has not elapsed, return immediately.
    if (!s_in_grace_period.load(std::memory_order_relaxed) ||
        (millis() - s_ble_disconnected_at.load(std::memory_order_relaxed) < (uint32_t)MQTT_BLE_GRACE_PERIOD_SECONDS * 1000)) {
        return;
    }

    /*
     * Lock acquired only on expiration to serialize against simultaneous BLE reconnect
     */
    MqttLockGuard lock;
    if (s_in_grace_period.load(std::memory_order_relaxed) && !bridge_is_ble_connected()) {
        if (millis() - s_ble_disconnected_at.load(std::memory_order_relaxed) >= (uint32_t)MQTT_BLE_GRACE_PERIOD_SECONDS * 1000) {
            log_w("[MQTT] BLE device has been disconnected for longer than grace period (%ds). Disconnecting from MQTT broker and clearing queue.", MQTT_BLE_GRACE_PERIOD_SECONDS);
            mqtt_net_reset_grace_timer();
            mqtt_net_stop_client();
            bridge_clear_mqtt_to_ble_queue();
            mqtt_net_set_state(MQTT_STATE_WAITING_RADIO_CONFIG, "BLE disconnected (grace expired)");
        }
    }
}

/**
 * Asks the connected Meshtastic radio to send its configuration (ModuleConfig, NodeInfo, Channels)
 * by sending a ToRadio packet with a random want_config_id nonce.
 */
static void mqtt_net_request_radio_config() {
    meshtastic_ToRadio req = meshtastic_ToRadio_init_default;
    req.which_payload_variant = meshtastic_ToRadio_want_config_id_tag;
    uint32_t nonce = esp_random();
    req.want_config_id = (nonce != 0) ? nonce : 1;

    uint8_t buf[16];
    pb_ostream_t stream = pb_ostream_from_buffer(buf, sizeof(buf));
    if (pb_encode(&stream, meshtastic_ToRadio_fields, &req)) {
        if (downlinkCallback) {
            log_i("[MQTT] Requesting radio configuration (want_config_id: %u)...", req.want_config_id);
            downlinkCallback(buf, stream.bytes_written);
        } else {
            log_w("[MQTT] Cannot request radio config: no downlink callback registered to push message to.");
        }
    } else {
        log_e("[MQTT] Failed to encode want_config_id protobuf: %s", PB_GET_ERROR(&stream));
    }
}

/**
 * Updates the MQTT Gateway configuration from the webui.
 * @param cfg The configuration to apply.
 */
void mqtt_net_apply_config(const MqttConfig& cfg) {
    mqtt_net_init();
    s_mqtt_enabled.store(cfg.enabled, std::memory_order_relaxed);
    MqttLockGuard lock;
    currentConfig = cfg;

    if (!currentConfig.enabled) {
        log_i("[MQTT] Feature disabled in configuration, shutting down mqtt client...");
        mqtt_net_stop_client();
        bridge_clear_mqtt_to_ble_queue();
        return;
    }

    // If radio config is not yet discovered or proxy is disabled on radio
    if (currentStatus.radio_server.isEmpty()) {
        log_i("[MQTT] Enabled. Waiting for radio ModuleConfig.mqtt packets over Bluetooth...");
        mqtt_net_set_state(MQTT_STATE_WAITING_RADIO_CONFIG);
        if (bridge_is_ble_connected()) {
            mqtt_net_request_radio_config();
        }
    } else if (!currentStatus.radio_proxy_enabled) {
        log_w("[MQTT] Radio configuration detected, but MQTT proxy is inactive on the radio.");
        mqtt_net_stop_client();
        bridge_clear_mqtt_to_ble_queue();
        mqtt_net_set_state(MQTT_STATE_DISABLED, "Radio Proxy Disabled (Enable 'MQTT' & 'Proxy' in App)");
    } else if (bridge_is_ble_connected()) {
        log_i(
            "[MQTT] Applying Auto-Sync MQTT configuration -> %s:%u (Root: %s)",
            currentStatus.radio_server.c_str(), currentStatus.radio_port, currentStatus.radio_root.c_str()
        );
        mqtt_net_start_synced_client();
    } else {
        log_i("[MQTT] Radio configuration ready. Waiting for Bluetooth connection before connecting to broker...");
        mqtt_net_set_state(MQTT_STATE_WAITING_RADIO_CONFIG);
    }
}

/**
 * Check state of the mqtt subsystem.
 * NOTE: only tells if its enabled/disabled, not the connected state or anything like that.
 *
 * @return Returns true if MQTT Gateway feature is enabled (atomic, wait-free fast path)
 */
bool mqtt_net_is_enabled() {
    return s_mqtt_enabled.load(std::memory_order_relaxed);
}

/**
 * Called when the BLE device is connected.
 */
void mqtt_net_on_ble_connected() {
    // Fast wait-free check: do nothing if MQTT Gateway is disabled
    if (!mqtt_net_is_enabled()) {
        return;
    }

    MqttLockGuard lock;
    mqtt_net_reset_grace_timer();

    // If we are already connected to the broker (during grace period) and session is active, keep it!
    if (mqttClient && currentSession.is_active) {
        log_i("[MQTT] Bluetooth radio reconnected within grace period! Preserving active broker session.");
    } else if (currentStatus.radio_proxy_enabled && !currentStatus.radio_server.isEmpty() && !mqttClient) {
        // Connect to broker if radio configuration is ready and proxy is enabled
        log_i(
            "[MQTT] Bluetooth radio connected! Connecting to Synced MQTT broker -> %s:%u",
            currentStatus.radio_server.c_str(), currentStatus.radio_port
        );
        mqtt_net_start_synced_client();
    }

    // Always query the radio on connect to ensure any changed settings (swapped radio, updated credentials) are detected
    mqtt_net_request_radio_config();
}

/**
 * Called when the BLE device is disconnected.
 * It starts a timer where we queue messages coming from the mqtt broker while
 * waiting for the BLE device to reconnect.
 *
 * If the queue fills, we start dropping mqtt packets.
 * If the BLE device reconnects before the timer runs out, we push those messages to the BLE device.
 * If the timer expires, we disconnect from the mqtt broker and clear the queue.
 */
void mqtt_net_on_ble_disconnected() {
    MqttLockGuard lock;
    if (!currentConfig.enabled || !mqttClient) {
        return;
    }
    log_w("[MQTT] BLE disconnected. Starting %d-second grace timer...", MQTT_BLE_GRACE_PERIOD_SECONDS);
    s_ble_disconnected_at.store(millis(), std::memory_order_relaxed);
    s_in_grace_period.store(true, std::memory_order_relaxed);
}

/**
 * Sets the callback fired when a mqtt message comes in.
 * @param cb The callback to register
 */
void mqtt_net_set_downlink_callback(MqttDownlinkCallback cb) {
    MqttLockGuard lock;
    downlinkCallback = cb;
}

bool mqtt_net_publish(const char* topic, const uint8_t* payload, size_t len, bool retained) {
    MqttLockGuard lock;
    if (!mqttClient) {
        log_w("[MQTT] Unable to publish message, no mqttClient!");
        return false;
    }

    int msg_id = esp_mqtt_client_publish(mqttClient, topic, (const char*)payload, len, 0, retained ? 1 : 0);
    if (msg_id >= 0) {
        s_msgs_published.fetch_add(1, std::memory_order_relaxed);
        log_d("[MQTT] Published %zu bytes to '%s' (retained: %d)", len, topic, retained);
        return true;
    } else {
        log_e("[MQTT] Failed to publish message to topic '%s'", topic);
        return false;
    }
}

static bool mqtt_apply_channel_locked(const meshtastic_Channel& ch) {
    if (ch.index < 0 || ch.index >= (int8_t)MESHTASTIC_MAX_CHANNELS) {
        return false;
    }

    SyncedRadioChannel& slot = s_radio_channels[ch.index];
    meshtastic_Channel_Role newRole = ch.role;
    bool newUplink = (ch.role != meshtastic_Channel_Role_DISABLED && ch.has_settings)
                         ? ch.settings.uplink_enabled
                         : false;
    bool newDownlink = (ch.role != meshtastic_Channel_Role_DISABLED && ch.has_settings)
                           ? ch.settings.downlink_enabled
                           : false;
    char newName[sizeof(slot.name)] = {0};
    if (ch.role != meshtastic_Channel_Role_DISABLED && ch.has_settings) {
        strncpy(newName, ch.settings.name, sizeof(newName) - 1);
        newName[sizeof(newName) - 1] = '\0';
    }

    bool changed = (!slot.valid ||
                    slot.role != newRole ||
                    slot.uplink_enabled != newUplink ||
                    slot.downlink_enabled != newDownlink ||
                    strcmp(slot.name, newName) != 0);

    slot.valid = true;
    slot.role = newRole;
    slot.uplink_enabled = newUplink;
    slot.downlink_enabled = newDownlink;
    memcpy(slot.name, newName, sizeof(slot.name));

    if (newRole != meshtastic_Channel_Role_DISABLED) {
        log_i(
            "[MQTT] Synced radio channel[%d]: role=%d, name='%s' (topic='%s'), uplink=%d, downlink=%d",
            (int)ch.index,
            (int)newRole,
            newName,
            mqtt_resolve_channel_name_locked(slot),
            (int)newUplink,
            (int)newDownlink
        );
    } else {
        log_d("[MQTT] Synced radio channel[%d]: DISABLED", (int)ch.index);
    }

    return changed;
}

static bool mqtt_apply_lora_config_locked(const meshtastic_Config_LoRaConfig& lora_cfg) {
    bool changed = (s_lora_use_preset != lora_cfg.use_preset ||
                    s_lora_modem_preset != lora_cfg.modem_preset);
    s_lora_use_preset = lora_cfg.use_preset;
    s_lora_modem_preset = lora_cfg.modem_preset;
    log_i(
        "[MQTT] Synced radio LoRa preset: use_preset=%d, modem_preset=%d (default_channel='%s')",
        (int)lora_cfg.use_preset,
        (int)lora_cfg.modem_preset,
        mqtt_modem_preset_to_channel_name(lora_cfg.use_preset, lora_cfg.modem_preset)
    );
    return changed;
}

static void mqtt_apply_mqtt_config(const meshtastic_ModuleConfig_MQTTConfig& mqtt_cfg) {
    log_i(
        "[MQTT] Discovered ModuleConfig.mqtt from Radio: enabled=%d, proxy_enabled=%d, json=%d, server='%s', root='%s', tls=%d",
        mqtt_cfg.enabled,
        mqtt_cfg.proxy_to_client_enabled,
        mqtt_cfg.json_enabled,
        mqtt_cfg.address,
        mqtt_cfg.root,
        mqtt_cfg.tls_enabled
    );

    bool shouldStart = false;
    bool jsonChangedWhileConnected = false;
    {
        MqttLockGuard lock;
        String rawAddress = String(mqtt_cfg.address);
        bool prevJson = s_radio_json_enabled;
        s_radio_json_enabled = mqtt_cfg.json_enabled;
        currentStatus.radio_json_enabled = mqtt_cfg.json_enabled;
        currentStatus.radio_proxy_enabled = (mqtt_cfg.enabled && mqtt_cfg.proxy_to_client_enabled);
        currentStatus.radio_root = String(mqtt_cfg.root).isEmpty() ? "msh" : String(mqtt_cfg.root);
        currentStatus.radio_tls = mqtt_cfg.tls_enabled;
        currentStatus.radio_user = String(mqtt_cfg.username);
        radioPassword = String(mqtt_cfg.password);

        String server = rawAddress.isEmpty() ? "mqtt.meshtastic.org" : rawAddress;
        uint16_t port = currentStatus.radio_tls ? 8883 : 1883;

        // If the radio address explicitly specifies a port (e.g. "160.16.104.222:1883" or "broker.local:8883")
        int colonIdx = server.indexOf(':');
        if (colonIdx > 0) {
            String portStr = server.substring(colonIdx + 1);
            server = server.substring(0, colonIdx);
            int parsedPort = portStr.toInt();
            if (parsedPort > 0 && parsedPort <= 65535) {
                port = (uint16_t)parsedPort;
            }
        }

        currentStatus.radio_server = server;
        currentStatus.radio_port = port;

        if (!currentStatus.radio_proxy_enabled) {
            const char* reason = !mqtt_cfg.enabled ? "MQTT Disabled on Radio (Enable 'MQTT' in App)" : "Radio Proxy Disabled (Enable 'Proxy to Client' in App)";
            log_w("[MQTT] Radio MQTT proxy is inactive (%s). Stopping client.", reason);
            mqtt_net_stop_client();
            bridge_clear_mqtt_to_ble_queue();
            mqtt_net_set_state(MQTT_STATE_DISABLED, reason);
            return;
        }

        if (currentConfig.enabled && bridge_is_ble_connected()) {
            currentStatus.active_root = currentStatus.radio_root;

            bool configChanged = (!currentSession.is_active ||
                                  currentSession.server != currentStatus.radio_server ||
                                  currentSession.port != currentStatus.radio_port ||
                                  currentSession.user != currentStatus.radio_user ||
                                  currentSession.pass != radioPassword ||
                                  currentSession.root != currentStatus.active_root ||
                                  currentSession.tls != currentStatus.radio_tls ||
                                  currentSession.tls_insecure != currentConfig.tls_insecure ||
                                  currentSession.custom_ca != currentConfig.custom_ca);

            if (configChanged || !mqttClient) {
                if (currentSession.is_active) {
                    log_i("[MQTT] Radio configuration changed while connected. Reconnecting broker...");
                    bridge_clear_mqtt_to_ble_queue();
                }
                shouldStart = true;
            } else {
                jsonChangedWhileConnected = (prevJson != s_radio_json_enabled);
                log_d("[MQTT] Received identical radio ModuleConfig.mqtt - maintaining existing session.");
            }
        }
    }

    if (shouldStart) {
        mqtt_net_start_synced_client();
    } else if (jsonChangedWhileConnected) {
        mqtt_sync_subscriptions();
    }
}

static void mqtt_apply_admin_packet(const meshtastic_MeshPacket& pkt, bool isFromRadio) {
    if (pkt.which_payload_variant != meshtastic_MeshPacket_decoded_tag ||
        pkt.decoded.portnum != meshtastic_PortNum_ADMIN_APP ||
        pkt.decoded.payload.size == 0) {
        return;
    }

    // Ignore remote-node admin traffic relayed across the mesh; only track edits/responses for the connected radio.
    uint32_t peerNode = isFromRadio ? pkt.from : pkt.to;
    {
        MqttLockGuard lock;
        if (s_local_node_num != 0 && peerNode != 0 && peerNode != s_local_node_num) {
            return;
        }
    }

    bool syncSubs = false;
    bool applyMqtt = false;
    meshtastic_ModuleConfig_MQTTConfig mqttCfgCopy = meshtastic_ModuleConfig_MQTTConfig_init_default;

    {
        MqttLockGuard lock;
        s_admin_scratch = meshtastic_AdminMessage_init_default;
        pb_istream_t stream = pb_istream_from_buffer(pkt.decoded.payload.bytes, pkt.decoded.payload.size);
        if (!pb_decode(&stream, meshtastic_AdminMessage_fields, &s_admin_scratch)) {
            return;
        }

        switch (s_admin_scratch.which_payload_variant) {
            case meshtastic_AdminMessage_set_channel_tag:
                syncSubs = mqtt_apply_channel_locked(s_admin_scratch.set_channel);
                break;
            case meshtastic_AdminMessage_get_channel_response_tag:
                syncSubs = mqtt_apply_channel_locked(s_admin_scratch.get_channel_response);
                break;
            case meshtastic_AdminMessage_set_config_tag:
                if (s_admin_scratch.set_config.which_payload_variant == meshtastic_Config_lora_tag) {
                    syncSubs = mqtt_apply_lora_config_locked(s_admin_scratch.set_config.payload_variant.lora);
                }
                break;
            case meshtastic_AdminMessage_get_config_response_tag:
                if (s_admin_scratch.get_config_response.which_payload_variant == meshtastic_Config_lora_tag) {
                    syncSubs = mqtt_apply_lora_config_locked(s_admin_scratch.get_config_response.payload_variant.lora);
                }
                break;
            case meshtastic_AdminMessage_set_module_config_tag:
                if (s_admin_scratch.set_module_config.which_payload_variant == meshtastic_ModuleConfig_mqtt_tag) {
                    mqttCfgCopy = s_admin_scratch.set_module_config.payload_variant.mqtt;
                    applyMqtt = true;
                }
                break;
            case meshtastic_AdminMessage_get_module_config_response_tag:
                if (s_admin_scratch.get_module_config_response.which_payload_variant == meshtastic_ModuleConfig_mqtt_tag) {
                    mqttCfgCopy = s_admin_scratch.get_module_config_response.payload_variant.mqtt;
                    applyMqtt = true;
                }
                break;
            default:
                break;
        }
    }

    if (applyMqtt) {
        mqtt_apply_mqtt_config(mqttCfgCopy);
    }
    if (syncSubs) {
        mqtt_sync_subscriptions();
    }
}

bool mqtt_net_handle_from_radio(const uint8_t* data, size_t len) {
    if (!data || len == 0) {
        return false;
    }

    // Decode FromRadio protobuf using Nanopb
    meshtastic_FromRadio radio_msg = meshtastic_FromRadio_init_default;
    pb_istream_t stream = pb_istream_from_buffer(data, len);

    if (!pb_decode(&stream, meshtastic_FromRadio_fields, &radio_msg)) {
        // Not a valid FromRadio packet or decoding failed
        log_d("[MQTT] FromRadio pb_decode skipped/failed (len=%zu, err=%s)", len, PB_GET_ERROR(&stream));
        return false;
    }

    // Track connected radio's own node number to distinguish local vs remote AdminMessage packets
    if (radio_msg.which_payload_variant == meshtastic_FromRadio_my_info_tag) {
        MqttLockGuard lock;
        s_local_node_num = radio_msg.my_info.my_node_num;
        return false;
    }

    // 1. Auto-sync per-channel downlink configuration (FromRadio.channel, sent during want_config_id)
    if (radio_msg.which_payload_variant == meshtastic_FromRadio_channel_tag) {
        bool changed = false;
        {
            MqttLockGuard lock;
            changed = mqtt_apply_channel_locked(radio_msg.channel);
        }
        if (changed) {
            mqtt_sync_subscriptions();
        }
        return false;
    }

    // 2. Auto-sync LoRa modem preset (FromRadio.config.lora, resolves default "" channel name e.g. "LongFast")
    if (radio_msg.which_payload_variant == meshtastic_FromRadio_config_tag) {
        if (radio_msg.config.which_payload_variant == meshtastic_Config_lora_tag) {
            bool changed = false;
            {
                MqttLockGuard lock;
                changed = mqtt_apply_lora_config_locked(radio_msg.config.payload_variant.lora);
            }
            if (changed) {
                mqtt_sync_subscriptions();
            }
        }
        return false;
    }

    // 3. Check for ModuleConfig.mqtt packets (Auto-Sync from Radio)
    if (radio_msg.which_payload_variant == meshtastic_FromRadio_moduleConfig_tag) {
        if (radio_msg.moduleConfig.which_payload_variant == meshtastic_ModuleConfig_mqtt_tag) {
            mqtt_apply_mqtt_config(radio_msg.moduleConfig.payload_variant.mqtt);
        }
        return false;
    }

    // 3b. Inspect AdminMessage responses from the local radio (e.g., get_channel_response)
    if (radio_msg.which_payload_variant == meshtastic_FromRadio_packet_tag) {
        mqtt_apply_admin_packet(radio_msg.packet, true);
        return false;
    }

    // 4. Check for MqttClientProxyMessage (Uplink from Radio to MQTT)
    if (radio_msg.which_payload_variant == meshtastic_FromRadio_mqttClientProxyMessage_tag) {
        const meshtastic_MqttClientProxyMessage& proxy_msg = radio_msg.mqttClientProxyMessage;
        log_d("[MQTT] Intercepted MqttClientProxyMessage for topic '%s'", proxy_msg.topic);

        if (s_mqtt_enabled.load(std::memory_order_relaxed)) {
            if (proxy_msg.which_payload_variant == meshtastic_MqttClientProxyMessage_data_tag) {
                mqtt_net_publish(proxy_msg.topic, proxy_msg.payload_variant.data.bytes, proxy_msg.payload_variant.data.size, proxy_msg.retained);
            } else if (proxy_msg.which_payload_variant == meshtastic_MqttClientProxyMessage_text_tag) {
                size_t textLen = strlen(proxy_msg.payload_variant.text);
                mqtt_net_publish(proxy_msg.topic, (const uint8_t*)proxy_msg.payload_variant.text, textLen, proxy_msg.retained);
            }
            // Always consume when MQTT gateway is enabled so phone apps never receive raw proxy messages
            return true;
        }
    }

    return false;
}

void mqtt_net_handle_to_radio(const uint8_t* data, size_t len) {
    if (!data || len == 0 || !s_mqtt_enabled.load(std::memory_order_relaxed)) {
        return;
    }

    bool hasAdminPacket = false;
    meshtastic_MeshPacket pktCopy = meshtastic_MeshPacket_init_default;
    {
        MqttLockGuard lock;
        s_to_radio_scratch = meshtastic_ToRadio_init_default;
        pb_istream_t stream = pb_istream_from_buffer(data, len);
        if (!pb_decode(&stream, meshtastic_ToRadio_fields, &s_to_radio_scratch)) {
            return;
        }
        if (s_to_radio_scratch.which_payload_variant == meshtastic_ToRadio_packet_tag &&
            s_to_radio_scratch.packet.which_payload_variant == meshtastic_MeshPacket_decoded_tag &&
            s_to_radio_scratch.packet.decoded.portnum == meshtastic_PortNum_ADMIN_APP) {
            pktCopy = s_to_radio_scratch.packet;
            hasAdminPacket = true;
        }
    }

    if (hasAdminPacket) {
        mqtt_apply_admin_packet(pktCopy, false);
    }
}

MqttStatus mqtt_net_get_status() {
    MqttStatus st;
    {
        MqttLockGuard lock(pdMS_TO_TICKS(100));
        if (lock.is_locked()) {
            st = currentStatus;
        }
    }
    st.msgs_published = s_msgs_published.load(std::memory_order_relaxed);
    st.msgs_received = s_msgs_received.load(std::memory_order_relaxed);
    st.msgs_filtered = s_msgs_filtered.load(std::memory_order_relaxed);
    st.msgs_invalid = s_msgs_invalid.load(std::memory_order_relaxed);
    return st;
}

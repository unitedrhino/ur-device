// 串口换网：无回显二进制帧作为既有换网事务的候选来源，仅正式固件编译。
// 本文件分三段：串口读取任务解析帧并在正常运行时受理 begin；独占换网 worker 用临时 STA
// 验证候选后提交；对外接口负责驱动安装与两类任务的启动。
// 串口硬件按板型区分：坦克用芯片原生 USB Serial/JTAG，Watcher 用 UART0（经 USB-UART 桥）。
#include "ur_serial_provision.h"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>

#if CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG
#include <driver/usb_serial_jtag.h>
#define UR_SERIAL_VIA_USB_JTAG 1
#else
// Watcher 无原生 USB 控制台：UART0 已被日志控制台占用，安装 driver 会与 console
// 冲突而使监听起不来，因此直接轮询 UART 硬件 FIFO 读取接收字节，日志 TX 不受影响。
#include <driver/uart.h>
#include <hal/uart_ll.h>
#define UR_SERIAL_UART_NUM UART_NUM_0
#define UR_SERIAL_UART_POLL_MS 20      // 无数据时的轮询间隔，远小于帧内字节间隔。
#endif
#include <esp_event.h>
#include <esp_log.h>
#include <esp_netif.h>
#include <esp_random.h>
#include <esp_system.h>
#include <esp_timer.h>
#include <esp_wifi.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include "ur_bridge.h"
#include "ur_network.h"
#include "ur_serial_frame.h"

namespace {

constexpr const char* kTag = "ur_serial_wifi";
#ifdef UR_SERIAL_VIA_USB_JTAG
constexpr size_t kSerialRxBuffer = 512;  // 至少容纳一整帧，主机一次只发一帧。
constexpr size_t kSerialTxBuffer = 64;  // 驱动要求非零；日志不经过该缓冲。
#endif
constexpr uint32_t kRestartDelayMs = 300;  // 重启前留出日志经 USB 发出的时间。
constexpr uint32_t kWorkerSliceMs = 250;  // 独占 worker 的检查节拍，总窗口由事务层约束。
constexpr uint32_t kNotifyGotIp = 1u << 0;  // 临时 STA 取得 IP。
constexpr uint32_t kNotifyDisconnected = 1u << 1;  // 临时 STA 断开，需要重连。

std::atomic_bool s_started{false};  // 串口驱动与读取任务已就绪，防止重复安装驱动。
std::atomic_bool s_exclusive{false};  // 本次启动为独占换网，candidate 帧才被受理。
std::atomic_bool s_connect_requested{false};  // 已用候选发起连接，之后的重复 candidate 不再改写配置。
TaskHandle_t s_worker = nullptr;  // 独占换网 worker，Wi-Fi 事件经任务通知投递。
std::mutex s_mailbox_mutex;  // 保护单槽候选信箱，信箱同时最多保存一份凭据副本。
watcher::SerialFrame s_mailbox;  // 读取任务投递、worker 取走的候选帧。
bool s_mailbox_ready = false;  // 信箱是否持有尚未取走的候选。

// Restart 让日志先经 USB 发出再重启；只用于事务已经落盘为终态之后，受理 begin 后的那次
// 重启必须改用 ur_network_restart，否则下次启动不会延续换网。
void Restart() {
    vTaskDelay(pdMS_TO_TICKS(kRestartDelayMs));
    esp_restart();
}

// HandleBegin 在正常运行时受理换网请求：通过 OTA/相机互斥后持久化旧网络快照，再受控重启。
void HandleBegin() {
    char request[17] = {};
    for (size_t i = 0; i < 8; ++i)
        std::snprintf(request + i * 2, 3, "%02x", static_cast<unsigned>(esp_random() & 0xFF));
    if (!ur_bridge_begin_network_change(request)) {
        // 只输出非敏感的互斥状态，区分 OTA/相机占用与换网事务或存储拒绝。
        ur_ota_status_t ota{};
        ur_bridge_get_ota_status(&ota);
        ESP_LOGW(kTag, "begin rejected ota=%d protected=%d", ota.state,
                 ur_network_protect_credentials() ? 1 : 0);
        return;
    }
    ESP_LOGI(kTag, "begin accepted request=%s", request);
    // 受理后必须走事务模块的受控重启：它留下只在本轮软件复位后有效的标记，下次启动据此进入
    // 独占换网。普通重启会被判定为换网被中断，启动时直接恢复旧网络。
    vTaskDelay(pdMS_TO_TICKS(kRestartDelayMs));
    ur_network_restart();
}

// Dispatch 按当前启动模式分流：begin 只在正常运行时受理，candidate 只在独占换网时投递。
void Dispatch(const watcher::SerialFrame& frame) {
    if (frame.type == watcher::SerialFrameType::Begin) {
        if (!s_exclusive) HandleBegin();
        return;
    }
    if (!s_exclusive) {
        ESP_LOGW(kTag, "candidate ignored: begin is required first");
        return;
    }
    if (s_connect_requested) {
        ESP_LOGW(kTag, "candidate ignored: connection already requested");
        return;
    }
    std::lock_guard<std::mutex> lock(s_mailbox_mutex);
    if (s_mailbox_ready) {
        ESP_LOGW(kTag, "candidate ignored: a candidate is already waiting");
        return;
    }
    s_mailbox = frame;
    s_mailbox_ready = true;
}

// ReaderTask 是串口输入的唯一消费者：驱动不经 VFS，输入既不回显也不进入命令历史。
void ReaderTask(void*) {
    uint8_t bytes[128];
    watcher::SerialFrameParser parser;
    watcher::SerialFrame frame;
    int64_t partial_since_us = 0;  // 半截帧首个字节的时刻，0 表示当前没有半截帧。
    for (;;) {
#ifdef UR_SERIAL_VIA_USB_JTAG
        const int count = usb_serial_jtag_read_bytes(bytes, sizeof(bytes), pdMS_TO_TICKS(200));
#else
        // 轮询硬件 FIFO：不安装驱动，避免与控制台抢占同一 UART 的中断与缓冲。
        auto* uart_hw = UART_LL_GET_HW(UR_SERIAL_UART_NUM);
        const uint32_t available = uart_ll_get_rxfifo_len(uart_hw);
        const size_t received =
            available < sizeof(bytes) ? static_cast<size_t>(available) : sizeof(bytes);
        if (received != 0) {
            uart_ll_read_rxfifo(uart_hw, bytes, received);
            ESP_LOGD(kTag, "uart rx %u bytes", static_cast<unsigned>(received));
        } else {
            // 每 5 秒输出一次 FIFO 与外设状态，用于现场区分"数据未到达"和"解析失败"；
            // 用调试级别，正式包默认不刷日志，需要时把本模块日志级别调到 DEBUG。
            static int64_t next_diag_us = 0;
            const int64_t now_us = esp_timer_get_time();
            if (now_us >= next_diag_us) {
                next_diag_us = now_us + 5000000;
                ESP_LOGD(kTag, "uart diag fifo=%u enabled=%d",
                         static_cast<unsigned>(available), uart_ll_is_enabled(UR_SERIAL_UART_NUM) ? 1 : 0);
            }
            vTaskDelay(pdMS_TO_TICKS(UR_SERIAL_UART_POLL_MS));
        }
        const int count = static_cast<int>(received);
#endif
        if (count <= 0) {
            // 半截帧长时间没有后续字节说明主机已放弃，丢弃以免之后的帧被拼到它后面。
            if (partial_since_us != 0 &&
                esp_timer_get_time() - partial_since_us >=
                    static_cast<int64_t>(watcher::kSerialIdleTimeoutMs) * 1000) {
                parser.Reset();
                partial_since_us = 0;
                ESP_LOGW(kTag, "partial frame discarded");
            }
            continue;
        }
        const uint8_t* next = bytes;
        size_t remaining = static_cast<size_t>(count);
        while (remaining != 0) {
            const size_t handled = parser.Feed(next, remaining, frame);
            if (handled == 0) break;
            next += handled;
            remaining -= handled;
            Dispatch(frame);
            frame.Clear();
        }
        std::memset(bytes, 0, sizeof(bytes));
        if (parser.Busy()) {
            if (partial_since_us == 0) partial_since_us = esp_timer_get_time();
        } else {
            partial_since_us = 0;
        }
    }
}

// OnWifiEvent 只处理临时 STA 的断开与取得 IP；事件在系统事件任务中投递，不在回调里写 NVS。
void OnWifiEvent(void*, esp_event_base_t base, int32_t id, void* event_data) {
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        // 只记录驱动数值原因，不输出事件内的名称或凭据。
        const auto* event = static_cast<const wifi_event_sta_disconnected_t*>(event_data);
        ESP_LOGW(kTag, "station disconnected reason=%d", event != nullptr ? event->reason : -1);
        if (s_worker != nullptr) xTaskNotify(s_worker, kNotifyDisconnected, eSetBits);
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        const auto* event = static_cast<const ip_event_got_ip_t*>(event_data);
        ESP_LOGI(kTag, "station got ip: " IPSTR, IP2STR(&event->ip_info.ip));
        if (s_worker != nullptr) xTaskNotify(s_worker, kNotifyGotIp, eSetBits);
    }
}

// StartTemporaryStation 建立独占换网专用的 STA：配置只存 RAM，正式 Wi-Fi 列表仅由事务提交写入。
esp_err_t StartTemporaryStation() {
    esp_err_t error = esp_netif_init();
    if (error != ESP_OK && error != ESP_ERR_INVALID_STATE) return error;
    error = esp_event_loop_create_default();
    if (error != ESP_OK && error != ESP_ERR_INVALID_STATE) return error;
    if (esp_netif_get_handle_from_ifkey("WIFI_STA_DEF") == nullptr &&
        esp_netif_create_default_wifi_sta() == nullptr)
        return ESP_FAIL;
    // 独占换网不启动 WifiManager，驱动在这里首次初始化；已初始化则无法确认其存储方式，直接失败。
    wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    error = esp_wifi_init(&init);
    if (error != ESP_OK) return error;
    error = esp_wifi_set_storage(WIFI_STORAGE_RAM);
    if (error == ESP_OK) error = esp_wifi_set_mode(WIFI_MODE_STA);
    if (error == ESP_OK)
        error = esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, OnWifiEvent, nullptr);
    if (error == ESP_OK)
        error = esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, OnWifiEvent, nullptr);
    return error == ESP_OK ? esp_wifi_start() : error;
}

// ApplyCandidate 受理候选并发起连接；事务受理后驱动若失败，立即按网络失败回滚而不让设备空等。
void ApplyCandidate(const watcher::SerialFrame& frame) {
    watcher::SerialCandidate candidate;
    if (!watcher::DecodeCandidate(frame, candidate)) {
        ESP_LOGW(kTag, "candidate rejected: invalid name or password length");
        return;
    }
    wifi_config_t config = {};
    std::memcpy(config.sta.ssid, candidate.ssid, std::strlen(candidate.ssid));
    std::memcpy(config.sta.password, candidate.password, std::strlen(candidate.password));
    config.sta.threshold.authmode = candidate.password[0] ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
    config.sta.pmf_cfg.capable = true;
    const bool accepted = ur_network_accept(candidate.ssid, candidate.password);
    const bool configured = accepted && esp_wifi_set_config(WIFI_IF_STA, &config) == ESP_OK;
    const uint8_t name_length = static_cast<uint8_t>(std::strlen(candidate.ssid));
    std::memset(&config, 0, sizeof(config));
    candidate.Clear();
    if (!accepted) {
        ESP_LOGW(kTag, "candidate rejected by transaction");
        return;
    }
    s_connect_requested = true;
    if (!configured || esp_wifi_connect() != ESP_OK) {
        ESP_LOGW(kTag, "station configure or connect request failed");
        if (ur_network_fail(UR_NETWORK_ERROR_NETWORK) == UR_NETWORK_ROLLBACK) Restart();
        s_connect_requested = false;
        return;
    }
    ESP_LOGI(kTag, "credentials accepted name_length=%u", name_length);
}

// StopWorker 在存储故障后终止独占换网：关闭候选接收并抹除信箱，设备保持离线直到重启。
void StopWorker() {
    s_connect_requested = false;
    s_exclusive = false;
    {
        std::lock_guard<std::mutex> lock(s_mailbox_mutex);
        s_mailbox.Clear();
        s_mailbox_ready = false;
    }
    esp_wifi_disconnect();
}

// CommitAssociated 在取得 IP 后核对实际关联的网络：只有与候选一致才提交正式列表。
void CommitAssociated() {
    if (!s_connect_requested) return;
    wifi_ap_record_t ap = {};
    char connected[watcher::kSerialSsidMax + 1] = {};
    const bool associated = esp_wifi_sta_get_ap_info(&ap) == ESP_OK;
    if (associated) std::memcpy(connected, ap.ssid, watcher::kSerialSsidMax);
    const int result = associated ? ur_network_commit_connected(connected)
                                  : ur_network_fail(UR_NETWORK_ERROR_NETWORK);
    if (result == UR_NETWORK_COMMITTED) {
        ESP_LOGI(kTag, "committed");
        Restart();
    } else if (result == UR_NETWORK_ROLLBACK) {
        ESP_LOGW(kTag, "candidate network rejected; rolling back to previous networks");
        Restart();
    } else if (result == UR_NETWORK_FAULT) {
        ESP_LOGE(kTag, "storage fault while committing; networking stopped");
        StopWorker();
    }
}

// WorkerTask 独占 Wi-Fi：等待候选、处理连接事件并按事务时限收尾，不依赖 MQTT 重连循环。
void WorkerTask(void*) {
    const esp_err_t started = StartTemporaryStation();
    if (started != ESP_OK) {
        ESP_LOGE(kTag, "temporary station unavailable: %s", esp_err_to_name(started));
        StopWorker();
        if (ur_network_fail(UR_NETWORK_ERROR_NETWORK) == UR_NETWORK_ROLLBACK) Restart();
        vTaskDelete(nullptr);
        return;
    }
    ESP_LOGI(kTag, "exclusive mode: waiting for credentials");
    watcher::SerialFrame frame;
    for (;;) {
        bool delivered = false;
        {
            std::lock_guard<std::mutex> lock(s_mailbox_mutex);
            // 已发起连接后到达的候选只取出并抹除，不再改写驱动配置。
            delivered = s_mailbox_ready;
            if (delivered) {
                frame = s_mailbox;
                s_mailbox.Clear();
                s_mailbox_ready = false;
            }
        }
        if (delivered) {
            if (!s_connect_requested) ApplyCandidate(frame);
            frame.Clear();
        }
        uint32_t events = 0;
        xTaskNotifyWait(0, 0xFFFFFFFFu, &events, pdMS_TO_TICKS(kWorkerSliceMs));
        if (events & kNotifyGotIp) CommitAssociated();
        if ((events & kNotifyDisconnected) && s_connect_requested) esp_wifi_connect();
        const int result = ur_network_tick();
        if (result == UR_NETWORK_ROLLBACK) {
            ESP_LOGW(kTag, "change window ended without a saved network; rolling back");
            Restart();
        }
        if (result == UR_NETWORK_FAULT) {
            ESP_LOGE(kTag, "storage fault; networking stopped until restart");
            StopWorker();
            vTaskDelete(nullptr);
            return;
        }
    }
}

}  // namespace

extern "C" {

// ur_serial_provision_start 安装串口驱动并启动读取任务；任何失败都只关闭本功能。
bool ur_serial_provision_start(void) {
    if (s_started) return true;
#ifdef UR_SERIAL_VIA_USB_JTAG
    usb_serial_jtag_driver_config_t config = {};
    config.rx_buffer_size = kSerialRxBuffer;
    config.tx_buffer_size = kSerialTxBuffer;
    const esp_err_t error = usb_serial_jtag_driver_install(&config);
#else
    // 控制台已在启动时配置 UART0（115200、接收使能），这里不安装 driver；
    // RX 由读取任务轮询硬件 FIFO 获取，避免与 console 抢占同一外设。
    const esp_err_t error = ESP_OK;
#endif
    if (error != ESP_OK) {
        ESP_LOGW(kTag, "serial driver unavailable: %s", esp_err_to_name(error));
        return false;
    }
    if (xTaskCreate(ReaderTask, "ur_serial_read", 8192, nullptr, 3, nullptr) != pdPASS) {
        ESP_LOGE(kTag, "serial listener task unavailable");
#ifdef UR_SERIAL_VIA_USB_JTAG
        usb_serial_jtag_driver_uninstall();
#endif
        return false;
    }
    s_started = true;
    ESP_LOGI(kTag, "serial network change listener ready");
    return true;
}

// ur_serial_network_start 在独占换网启动时接管临时 STA；读取任务未就绪时无法接收候选。
bool ur_serial_network_start(void) {
    if (!s_started || s_worker != nullptr) return false;
    s_exclusive = true;
    if (xTaskCreate(WorkerTask, "ur_serial_net", 8192, nullptr, 3, &s_worker) != pdPASS) {
        s_exclusive = false;
        return false;
    }
    return true;
}

}  // extern "C"

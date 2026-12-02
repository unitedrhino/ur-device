// 文件说明：诊断构建中的 Watcher 通话上行啸叫抑制和有界音频拼帧。
#pragma once

#if CONFIG_UR_HOWL_SUPPRESS_EXP

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <vector>

#include <esp_heap_caps.h>
#include <esp_log.h>

#include "esp_ae_howl.h"
#include "esp_ae_types.h"

// WatcherCallHowlSuppressor 把上行PCM拼成库帧，并提供固定一个库帧的启动延迟。
class WatcherCallHowlSuppressor {
public:
    WatcherCallHowlSuppressor() = default;
    ~WatcherCallHowlSuppressor() { Release(); }
    WatcherCallHowlSuppressor(const WatcherCallHowlSuppressor&) = delete;
    WatcherCallHowlSuppressor& operator=(const WatcherCallHowlSuppressor&) = delete;

    // Reset 清除上一通话状态；下一次处理时重新申请资源。
    void Reset() {
        Release();
        failed_ = false;
    }

    // Active 表示抑制器已成功初始化且尚未失败。
    bool Active() const { return handle_ != nullptr && !failed_; }

    // Process 保持每次输入输出长度一致；启动时输出一个库帧的静音，其余样本按序处理。
    void Process(std::vector<std::int16_t>& pcm) {
        if (pcm.empty() || failed_ || !EnsureReady()) {
            return;
        }
        const std::size_t count = pcm.size();
        if (count > frame_samples_ * 2 || input_size_ + count > capacity_) {
            ESP_LOGE(kTag, "howl input exceeds buffer");
            FailClosed();
            return;
        }
        std::copy_n(pcm.data(), count, input_ + input_size_);
        input_size_ += count;
        while (input_size_ >= frame_samples_) {
            if (output_size_ + frame_samples_ > capacity_) {
                ESP_LOGE(kTag, "howl output exceeds buffer");
                FailClosed();
                return;
            }
            const auto result = esp_ae_howl_process(handle_, input_, input_);
            if (result != ESP_AE_ERR_OK) {
                ESP_LOGE(kTag, "howl process failed: %d", static_cast<int>(result));
                FailClosed();
                return;
            }
            std::copy_n(input_, frame_samples_, output_ + output_size_);
            output_size_ += frame_samples_;
            input_size_ -= frame_samples_;
            if (input_size_ != 0) {
                std::memmove(input_, input_ + frame_samples_, input_size_ * sizeof(*input_));
            }
        }
        if (output_size_ < count) {
            ESP_LOGE(kTag, "howl output underrun");
            FailClosed();
            return;
        }
        std::copy_n(output_, count, pcm.data());
        output_size_ -= count;
        if (output_size_ != 0) {
            std::memmove(output_, output_ + count, output_size_ * sizeof(*output_));
        }
    }

private:
    static constexpr const char* kTag = "call_howl";
    static constexpr std::size_t kMaxFrameSamples = 4096;

    // EnsureReady 查询库帧长并一次性申请有界缓冲；失败时保持原音直通。
    bool EnsureReady() {
        if (handle_ != nullptr) {
            return true;
        }
        esp_ae_howl_cfg_t cfg = {};
        cfg.sample_rate = 16000;
        cfg.channel = 1;
        cfg.bits_per_sample = 16;
        // 阈值沿用组件示例，仅供真机对照，尚未证明适合当前设备。
#if CONFIG_UR_HOWL_PAPR12_EXP
        cfg.papr_th = 12.0f;  // 数字基准筛选的诊断对照，仍需验证真实反馈。
#elif CONFIG_UR_HOWL_PAPR10_EXP
        cfg.papr_th = 10.0f;  // 更强检测阈值，仍需验证真实反馈和语音。
#else
        cfg.papr_th = 8.0f;
#endif
        cfg.phpr_th = 45.0f;
        cfg.pnpr_th = 45.0f;
        cfg.imsd_th = 5.0f;
        cfg.enable_imsd = false;
        const auto open_result = esp_ae_howl_open(&cfg, &handle_);
        if (open_result != ESP_AE_ERR_OK || handle_ == nullptr) {
            ESP_LOGE(kTag, "howl open failed: %d", static_cast<int>(open_result));
            return FailClosed();
        }
        uint32_t frame_bytes = 0;
        const auto size_result = esp_ae_howl_get_frame_size(handle_, &frame_bytes);
        if (size_result != ESP_AE_ERR_OK || frame_bytes == 0 ||
            frame_bytes % sizeof(std::int16_t) != 0 ||
            frame_bytes / sizeof(std::int16_t) > kMaxFrameSamples) {
            ESP_LOGE(kTag, "howl frame size invalid: %u", static_cast<unsigned>(frame_bytes));
            return FailClosed();
        }
        frame_samples_ = frame_bytes / sizeof(std::int16_t);
        capacity_ = frame_samples_ * 3;
        input_ = static_cast<std::int16_t*>(
            heap_caps_malloc(capacity_ * sizeof(*input_), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        output_ = static_cast<std::int16_t*>(
            heap_caps_malloc(capacity_ * sizeof(*output_), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (input_ == nullptr || output_ == nullptr) {
            ESP_LOGE(kTag, "howl buffers allocation failed");
            return FailClosed();
        }
        // 预置一个完整库帧，使非整数倍输入在稳态不会因拼帧不足而产生间断。
        std::fill_n(output_, frame_samples_, 0);
        output_size_ = frame_samples_;
        ESP_LOGI(kTag, "howl enabled frames=%u startup_delay_ms=%u",
                 static_cast<unsigned>(frame_samples_),
                 static_cast<unsigned>(frame_samples_ * 1000 / 16000));
        return true;
    }

    // FailClosed 标记实验失败并释放资源；后续音频原样直通。
    bool FailClosed() {
        Release();
        failed_ = true;
        return false;
    }

    // Release 释放库句柄及PSRAM缓存，避免通话间残留状态。
    void Release() {
        if (handle_ != nullptr) {
            esp_ae_howl_close(handle_);
            handle_ = nullptr;
        }
        std::free(input_);
        std::free(output_);
        input_ = output_ = nullptr;
        input_size_ = output_size_ = frame_samples_ = capacity_ = 0;
    }

    esp_ae_howl_handle_t handle_ = nullptr;
    std::int16_t* input_ = nullptr;
    std::int16_t* output_ = nullptr;
    std::size_t input_size_ = 0, output_size_ = 0;
    std::size_t frame_samples_ = 0, capacity_ = 0;
    bool failed_ = false;
};

#else

// 未启用实验时保持音频原样。
class WatcherCallHowlSuppressor {
public:
    void Reset() {}
    bool Active() const { return false; }
    void Process(std::vector<std::int16_t>&) {}
};

#endif

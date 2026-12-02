// Watcher 消啸数字基准：串口输入PCM，独立处理后输出，不访问声卡或通话。
#pragma once

#if CONFIG_UR_HOWL_BENCH_EXP
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <esp_ae_howl.h>
#include <mbedtls/base64.h>

// WatcherHowlBench 保持单次实验的库状态和固定长度缓冲，串口命令串行调用。
class WatcherHowlBench {
public:
    ~WatcherHowlBench() { Close(); }

    // Command 接受 begin 阈值、data Base64 和 end；返回零表示成功。
    int Command(int argc, char** argv) {
        if (argc < 2) return Fail("usage");
        if (std::strcmp(argv[1], "begin") == 0) {
            if (argc != 5) return Fail("thresholds");
            float values[3];
            for (int i = 0; i < 3; ++i) {
                char* end = nullptr;
                values[i] = std::strtof(argv[i + 2], &end);
                if (end == argv[i + 2] || *end != '\0' || !std::isfinite(values[i]))
                    return Fail("thresholds");
            }
            if (values[0] < -10 || values[0] > 20 || values[1] < 0 || values[1] > 100 ||
                values[2] < 0 || values[2] > 100) return Fail("thresholds");
            Close();
            esp_ae_howl_cfg_t cfg = {};
            cfg.sample_rate = 16000;
            cfg.channel = 1;
            cfg.bits_per_sample = 16;
            cfg.papr_th = values[0];
            cfg.phpr_th = values[1];
            cfg.pnpr_th = values[2];
            cfg.imsd_th = 5;
            cfg.enable_imsd = false;
            uint32_t size = 0;
            if (esp_ae_howl_open(&cfg, &handle_) != ESP_AE_ERR_OK || !handle_ ||
                esp_ae_howl_get_frame_size(handle_, &size) != ESP_AE_ERR_OK ||
                size != frame_.size()) {
                Close();
                return Fail("open");
            }
            std::printf("[HOWL_BENCH] BEGIN frame_bytes=%u\n", static_cast<unsigned>(size));
            return 0;
        }
        if (!handle_) return Fail("not_started");
        if (std::strcmp(argv[1], "data") == 0) {
            if (argc != 3 || std::strlen(argv[2]) > 200) return Fail("data");
            std::array<unsigned char, 150> decoded{};
            size_t length = 0;
            if (mbedtls_base64_decode(decoded.data(), decoded.size(), &length,
                                      reinterpret_cast<const unsigned char*>(argv[2]),
                                      std::strlen(argv[2])) != 0 || !length || length % 2)
                return Fail("base64");
            for (size_t offset = 0; offset < length;) {
                const size_t count = std::min(length - offset, frame_.size() - used_);
                std::memcpy(frame_.data() + used_, decoded.data() + offset, count);
                offset += count;
                used_ += count;
                total_ += count;
                if (used_ == frame_.size() && !Emit()) {
                    Close();
                    return Fail("process");
                }
            }
            std::printf("[HOWL_BENCH] ACK bytes=%u\n", static_cast<unsigned>(total_));
            return 0;
        }
        if (std::strcmp(argv[1], "end") == 0 && argc == 2) {
            const size_t bytes = total_;
            if (used_) {
                std::memset(frame_.data() + used_, 0, frame_.size() - used_);
                if (!Emit()) {
                    Close();
                    return Fail("process");
                }
            }
            Close();
            std::printf("[HOWL_BENCH] END bytes=%u\n", static_cast<unsigned>(bytes));
            return 0;
        }
        return Fail("usage");
    }

private:
    // Emit 处理一个固定库帧，输出Base64供主机校验并恢复原始样本长度。
    bool Emit() {
        if (esp_ae_howl_process(handle_, frame_.data(), frame_.data()) != ESP_AE_ERR_OK)
            return false;
        std::array<unsigned char, 1370> encoded{};
        size_t length = 0;
        if (mbedtls_base64_encode(encoded.data(), encoded.size(), &length,
                                  frame_.data(), frame_.size()) != 0) return false;
        std::printf("[HOWL_BENCH] FRAME %.*s\n", static_cast<int>(length),
                    reinterpret_cast<const char*>(encoded.data()));
        used_ = 0;
        return true;
    }
    // Close 清除本次库状态与输入计数，不触碰设备音频路径。
    void Close() {
        if (handle_) esp_ae_howl_close(handle_);
        handle_ = nullptr;
        used_ = total_ = 0;
    }
    // Fail 输出固定错误标签，不输出输入内容。
    static int Fail(const char* reason) {
        std::printf("[HOWL_BENCH] FAIL %s\n", reason);
        return 1;
    }
    esp_ae_howl_handle_t handle_ = nullptr;  // 本次基准独占的库句柄。
    alignas(4) std::array<unsigned char, 1024> frame_{};  // 16kHz单声道512样本。
    size_t used_ = 0;   // 尚未处理的输入字节数。
    size_t total_ = 0;  // 本次输入字节总数。
};
#endif

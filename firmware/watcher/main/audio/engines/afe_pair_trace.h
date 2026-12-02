// 文件说明：诊断构建中保存有限数量的AFE真实输入与处理输出，并保留同一设备时钟下的块时序。
#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>

#include <esp_heap_caps.h>
#include <esp_timer.h>

namespace afe_pair_trace {

inline constexpr size_t kFrameCapacity = 96000;                   // 每路最多6秒的16kHz帧。
inline constexpr size_t kInputMaxBytes = kFrameCapacity * 2 * 2;  // 输入为16位双声道M/R。
inline constexpr size_t kOutputMaxBytes = kFrameCapacity * 2;     // AFE输出为16位单声道。
inline constexpr size_t kTimingBlockCapacity = 2048;              // 每路最多记录2048个块时间窗。

// State 描述串口控制与两个AFE任务共享的采集生命周期。
enum class State : uint8_t {
    kIdle,
    kRecording,
    kStopping,
    kComplete,
};

// BlockTiming 记录一次数据复制在设备单调时钟上的开始、结束和实际帧数。
struct BlockTiming {
    int64_t start_us;
    int64_t end_us;
    uint32_t frames;
};

// StreamCapture 保存一路有限样本及其独立块时序。
struct StreamCapture {
    int16_t* samples = nullptr;      // PSRAM PCM缓存，通话采集路径不分配。
    BlockTiming* timings = nullptr;  // PSRAM块时间窗缓存，不在实时路径扩容。
    std::atomic<size_t> frames{0};   // 已采集的帧数；输入按M/R采样对计数。
    std::atomic<size_t> blocks{0};   // 已保存的完整或末尾截断块数。
    int64_t first_us = 0;            // 首块复制开始时间。
    int64_t last_us = 0;             // 末块复制结束时间。
    int64_t max_gap_us = 0;          // 同一路相邻块时间窗之间的最大间隙。
};

inline std::mutex capture_mutex;                // 串行化输入/输出复制及录制状态变更。
inline std::atomic<State> state{State::kIdle};  // 发布当前采集阶段。
inline std::atomic<uint64_t> generation{0};     // 拒绝等待锁期间已过期的旧帧。
inline StreamCapture input;                     // 真实送入AFE的交错麦克风/硬件参考输入。
inline StreamCapture output;                    // AFE fetch后、应用分帧前的单声道处理输出。
#if CONFIG_UR_HOWL_SUPPRESS_EXP
inline StreamCapture howl;  // 同块交错保存抑制前后样本。
#endif

// Start 为两路样本和时序分别分配固定上限缓冲，再发布新采集代次。
inline bool Start() {
    std::lock_guard<std::mutex> lock(capture_mutex);
    const State current = state.load(std::memory_order_relaxed);
    if (current == State::kRecording || current == State::kStopping) {
        return false;
    }

    if (input.samples == nullptr) {
        input.samples = static_cast<int16_t*>(
            heap_caps_malloc(kInputMaxBytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    }
    if (output.samples == nullptr) {
        output.samples = static_cast<int16_t*>(
            heap_caps_malloc(kOutputMaxBytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    }
    if (input.timings == nullptr) {
        input.timings = static_cast<BlockTiming*>(heap_caps_malloc(
            kTimingBlockCapacity * sizeof(BlockTiming), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    }
    if (output.timings == nullptr) {
        output.timings = static_cast<BlockTiming*>(heap_caps_malloc(
            kTimingBlockCapacity * sizeof(BlockTiming), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    }
    if (input.samples == nullptr || output.samples == nullptr || input.timings == nullptr ||
        output.timings == nullptr) {
        return false;
    }
#if CONFIG_UR_HOWL_SUPPRESS_EXP
    if (howl.samples == nullptr)
        howl.samples = static_cast<int16_t*>(
            heap_caps_malloc(kInputMaxBytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (howl.timings == nullptr)
        howl.timings = static_cast<BlockTiming*>(heap_caps_malloc(
            kTimingBlockCapacity * sizeof(BlockTiming), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (howl.samples == nullptr || howl.timings == nullptr)
        return false;
    howl.frames.store(0, std::memory_order_relaxed);
    howl.blocks.store(0, std::memory_order_relaxed);
    howl.first_us = howl.last_us = howl.max_gap_us = 0;
#endif

    generation.fetch_add(1, std::memory_order_relaxed);
    input.frames.store(0, std::memory_order_relaxed);
    input.blocks.store(0, std::memory_order_relaxed);
    input.first_us = input.last_us = input.max_gap_us = 0;
    output.frames.store(0, std::memory_order_relaxed);
    output.blocks.store(0, std::memory_order_relaxed);
    output.first_us = output.last_us = output.max_gap_us = 0;
    state.store(State::kRecording, std::memory_order_release);
    return true;
}

// Stop 排在当前块复制之后发布完成态，之后不会再有采样写入。
inline bool Stop() {
    std::lock_guard<std::mutex> lock(capture_mutex);
    const State current = state.load(std::memory_order_relaxed);
    if (current == State::kComplete) {
        return true;
    }
    if (current != State::kRecording) {
        return false;
    }
    state.store(State::kStopping, std::memory_order_relaxed);
    state.store(State::kComplete, std::memory_order_release);
    return true;
}

// CopyFrames 在共享锁内写入一个块；完成态发布发生在数据和时间记录写齐之后。
inline void CopyFrames(StreamCapture& stream, const int16_t* samples, size_t frames,
                       size_t channels, uint64_t copy_generation) {
    if (samples == nullptr || frames == 0 || channels == 0) {
        return;
    }

    std::lock_guard<std::mutex> lock(capture_mutex);
    if (generation.load(std::memory_order_relaxed) != copy_generation ||
        state.load(std::memory_order_relaxed) != State::kRecording || stream.samples == nullptr ||
        stream.timings == nullptr) {
        return;
    }

    const size_t used_frames = stream.frames.load(std::memory_order_relaxed);
    const size_t block_index = stream.blocks.load(std::memory_order_relaxed);
    if (used_frames >= kFrameCapacity || block_index >= kTimingBlockCapacity) {
        state.store(State::kComplete, std::memory_order_release);
        return;
    }
    const size_t copied_frames = std::min(kFrameCapacity - used_frames, frames);
    if (copied_frames == 0) {
        state.store(State::kComplete, std::memory_order_release);
        return;
    }

    const int64_t start_us = esp_timer_get_time();
    std::copy_n(samples, copied_frames * channels, stream.samples + used_frames * channels);
    const int64_t end_us = esp_timer_get_time();
    stream.timings[block_index].start_us = start_us;
    stream.timings[block_index].end_us = end_us;
    stream.timings[block_index].frames = static_cast<uint32_t>(copied_frames);
    if (block_index == 0) {
        stream.first_us = start_us;
    } else {
        stream.max_gap_us = std::max(stream.max_gap_us, start_us - stream.last_us);
    }
    stream.last_us = end_us;
    stream.frames.store(used_frames + copied_frames, std::memory_order_relaxed);
    stream.blocks.store(block_index + 1, std::memory_order_relaxed);

    if (used_frames + copied_frames == kFrameCapacity || block_index + 1 == kTimingBlockCapacity) {
        state.store(State::kComplete, std::memory_order_release);
    }
}

// CopyInput 复制即将送入AFE的M/R交错帧，并以样本对数表示时序长度。
inline void CopyInput(const int16_t* interleaved, size_t interleaved_samples) {
    const uint64_t copy_generation = generation.load(std::memory_order_acquire);
    if (interleaved == nullptr || (interleaved_samples & 1U) != 0 ||
        state.load(std::memory_order_acquire) != State::kRecording) {
        return;
    }
    CopyFrames(input, interleaved, interleaved_samples / 2, 2, copy_generation);
}

// CopyOutput 保存AFE fetch得到的单声道处理输出，不改动送给应用的样本。
inline void CopyOutput(const int16_t* processed, size_t output_samples) {
    const uint64_t copy_generation = generation.load(std::memory_order_acquire);
    if (processed == nullptr || output_samples == 0 ||
        state.load(std::memory_order_acquire) != State::kRecording) {
        return;
    }
    CopyFrames(output, processed, output_samples, 1, copy_generation);
}

#if CONFIG_UR_HOWL_SUPPRESS_EXP
// CopyHowlPair 保存同一编码块的抑制前后样本；generation拒绝跨采集的迟到块。
inline void CopyHowlPair(const int16_t* before, const int16_t* after, size_t frames,
                         uint64_t copy_generation) {
    constexpr size_t kMaxFrames = 320;  // 人际通话16kHz、20ms编码块。
    if (!before || !after || frames == 0 || frames > kMaxFrames ||
        state.load(std::memory_order_acquire) != State::kRecording)
        return;
    std::array<int16_t, kMaxFrames * 2> interleaved;
    for (size_t i = 0; i < frames; ++i) {
        interleaved[2 * i] = before[i];
        interleaved[2 * i + 1] = after[i];
    }
    CopyFrames(howl, interleaved.data(), frames, 2, copy_generation);
}
#endif

// GetState 读取已发布的采集状态；完成态保证各路数据与块时间窗都已固定。
inline State GetState() { return state.load(std::memory_order_acquire); }

// StateName 将内部采集状态映射为串口诊断文字。
inline const char* StateName(State value) {
    switch (value) {
        case State::kIdle:
            return "IDLE";
        case State::kRecording:
            return "RECORDING";
        case State::kStopping:
            return "STOPPING";
        case State::kComplete:
            return "COMPLETE";
    }
    return "UNKNOWN";
}

}  // namespace afe_pair_trace

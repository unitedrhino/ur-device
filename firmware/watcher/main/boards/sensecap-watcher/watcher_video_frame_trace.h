// 文件说明：Watcher UDP视频诊断标记、帧阶段记录与有界会话账本。
#pragma once

#include <esp_heap_caps.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <new>
#include <vector>

namespace watcher::video_trace {

constexpr std::size_t kMaxJpegBytes = 48 * 1024;  // UDP AV允许的单帧JPEG上限。
constexpr std::size_t kTagBytes = 36;             // 固定APP15标记总长度，含标记和段长。
constexpr std::size_t kRecordCapacity = 512;      // 单次布防可保留的帧行数。

enum class TagStatus : uint8_t {
    kAbsent,       // JPEG没有本诊断标记。
    kValid,        // 标记字段及校验有效。
    kMalformed,    // 找到本诊断标记但字段损坏。
    kInvalidJpeg,  // JPEG边界缺失或顺序错误。
    kTooLarge,     // JPEG超过UDP单帧预算。
    kPresent,      // 输入已带标记或待插入标记无效。
};
enum class Counter : uint8_t {
    kTagSkipped,               // 因JPEG边界或标记空间不足而未关联的发送帧。
    kVideoGateSkipped,         // 本机门控跳过的视频UDP包数。
    kVideoDmaSkipped,          // 因显示DMA内存等待而跳过的视频UDP包数。
    kVideoIntervalSkipped,     // 因接收节拍限制而跳过的视频UDP包数；可与DMA原因重叠。
    kVideoAcceptedFragments,   // 通过UDP解密及分片校验的视频包数。
    kVideoCompletedFrames,     // UDP重组完成的视频帧数。
    kVideoRejectedPackets,     // 解密或分片校验失败的视频包数。
    kDecodeQueueOverwrites,    // 解码最新帧槽覆盖次数。
    kMalformedMarkers,         // 接收后发现损坏的诊断标记数。
    kUnmarkedFrames,           // 未携带诊断标记的完整接收帧数。
    kRemoteSessionMismatches,  // 与本通话首个远端会话号不匹配的帧数。
    kDecodeFailures,           // JPEG解码失败帧数。
    kDecodeExpired,            // 在最新帧槽中失鲜而跳过的帧数。
    kUiOverwrites,             // UI待显示槽覆盖或淘汰次数。
    kUiRejected,               // UI拒绝或未显示的帧数。
    kDisplayOverwrites,        // 尚未完成LCD关联时被新帧取代的次数。
    kRecordOverwrites,         // 有界账本覆盖最旧记录的次数。
    kDrawRemoteEvaluated,      // 远端帧图像绘制任务被评估的次数，不等于帧数。
    kDrawRemoteSelected,       // 远端帧满足直接绘制条件的任务次数。
    kDrawRemoteDirect,         // 远端帧实际进入直接拷贝的任务次数。
    kDrawRemoteFallback,       // 已选中的远端帧退回软件绘制的任务次数。
    kCount,                    // 聚合计数数组长度。
};

// FrameTag 标识一张源相机帧；camera_take_us 是发送设备本机单调时间，不是曝光时间。
struct FrameTag {
    uint64_t session_id = 0;      // 布防通话随机号，用于跨设备关联及隔离迟到帧。
    uint64_t camera_take_us = 0;  // TakeStreamJPEG复制完成后的本机时刻，不代表相机曝光。
    uint32_t frame_id = 0;        // 相机流发布序号。
    bool valid = false;           // 标记字段经格式和校验检查后才置为真。
};

// FrameRecord 汇总同一帧的发送、接收、解码、UI及LCD DMA阶段，不含图像或身份数据。
struct FrameRecord {
    uint64_t session_id = 0;               // 来源设备的随机通话号。
    uint64_t camera_take_us = 0;           // 来源设备取帧时间；接收行与本机时间不同域。
    uint64_t send_started_us = 0;          // 本机开始封装和发送分片时刻。
    uint64_t send_finished_us = 0;         // 最后一片成功或首片失败的结束时刻。
    uint64_t receive_complete_us = 0;      // UDP完整JPEG重组时刻。
    uint64_t queue_submit_us = 0;          // 完整JPEG进入解码最新值槽的时刻。
    uint64_t queue_overwritten_us = 0;     // 解码队列中的JPEG被新帧覆盖时刻。
    uint64_t decode_started_us = 0;        // 实际开始JPEG解码的时刻。
    uint64_t decode_finished_us = 0;       // JPEG解码完成或失败的时刻。
    uint64_t ui_callback_us = 0;           // RGB565帧进入Watcher UI回调的时刻。
    uint64_t ui_pending_us = 0;            // UI待显示槽接管帧的时刻。
    uint64_t ui_committed_us = 0;          // LVGL图像源设置完成的时刻。
    uint64_t lcd_render_started_us = 0;    // LVGL渲染开始时刻。
    uint64_t refresh_ready_us = 0;         // LVGL刷新事件结束，不代表DMA或屏幕可见。
    uint64_t flush_callback_total_us = 0;  // 本次刷新内各条带提交回调的累计墙钟时间。
    uint64_t flush_wait_total_us = 0;      // 本次刷新内各次等待传输的累计墙钟时间。
    uint64_t draw_direct_total_us = 0;     // 本次刷新内远端图像直接绘制的累计墙钟时间。
    uint64_t lcd_flush_started_us = 0;     // 最后一次面板刷新开始时刻。
    uint64_t lcd_dma_complete_us = 0;      // 最后一块LCD DMA完成回调被消费的时刻。
    uint32_t frame_id = 0;                 // 来源相机帧序号。
    uint32_t image_bytes = 0;              // JPEG字节数，包含标记时为线上长度。
    uint32_t fragments = 0;                // UDP封装的分片数。
    uint32_t fragments_sent = 0;           // 本机send返回成功的分片数。
    uint16_t events = 0;                   // 已记录阶段位图。
    uint8_t direction = 0;                 // 0为本机发送，1为本机接收。
    uint8_t tagged = 0;                    // 本行源JPEG是否含有效诊断标记。
    uint8_t send_result = 0;               // 0未记录，1全发成功，2封装失败，3分片失败，4停止。
    uint8_t decode_result = 0;             // 0未记录，1过期，2失败，3成功。
    uint8_t ui_result = 0;                 // 0未记录，1拒绝，2覆盖，3提交LVGL，4未显示。
};

// TraceStatus 是控制台可安全导出的会话摘要，不包含网络参数或媒体内容。
struct TraceStatus {
    uint64_t local_session_id = 0;                               // 本机发送标记使用的会话号。
    uint64_t remote_session_id = 0;                              // 本通话接受的首个远端会话号。
    uint32_t records = 0;                                        // 当前环形账本中保留的帧行数。
    uint32_t counters[static_cast<uint8_t>(Counter::kCount)]{};  // 门控、覆盖和失败聚合数。
    bool armed = false;                                          // 是否显式布防并接受记录。
    bool in_call = false;                                        // 当前通话是否仍接受媒体阶段。
};

namespace detail {

constexpr uint16_t kEventSend = 1 << 0;             // 发送阶段已记录。
constexpr uint16_t kEventReceive = 1 << 1;          // 完整接收阶段已记录。
constexpr uint16_t kEventQueued = 1 << 2;           // 解码队列入槽阶段已记录。
constexpr uint16_t kEventDecodeStart = 1 << 3;      // 解码开始阶段已记录。
constexpr uint16_t kEventDecodeDone = 1 << 4;       // 解码结果阶段已记录。
constexpr uint16_t kEventUiCallback = 1 << 5;       // UI回调入口已记录。
constexpr uint16_t kEventUiPending = 1 << 6;        // UI待显示槽已接管。
constexpr uint16_t kEventUiDone = 1 << 7;           // UI处理结果已记录。
constexpr uint16_t kEventLcdRender = 1 << 8;        // LVGL渲染开始已记录。
constexpr uint16_t kEventLcdDma = 1 << 9;           // 最后一块LCD DMA完成已记录。
constexpr uint16_t kEventQueueOverwrite = 1 << 10;  // 解码最新值槽覆盖已记录。
constexpr uint16_t kEventRefreshReady = 1 << 11;    // LVGL刷新事件已结束。

// Crc32 用于发现APP15诊断字段被截断或破坏，不用于认证或加密。
inline uint32_t Crc32(const uint8_t* data, std::size_t size) {
    uint32_t crc = 0xffffffffU;
    for (std::size_t i = 0; i < size; ++i) {
        crc ^= data[i];
        for (unsigned bit = 0; bit < 8; ++bit)
            crc = (crc >> 1) ^ (0xedb88320U & (0U - (crc & 1U)));
    }
    return ~crc;
}

// PutLe 按JPEG标记内固定的小端字段宽度写入数值。
inline void PutLe(uint8_t* out, uint64_t value, unsigned bytes) {
    for (unsigned i = 0; i < bytes; ++i)
        out[i] = static_cast<uint8_t>(value >> (8 * i));
}

// GetLe 从已完成长度检查的标记字段读取固定宽度小端数值。
inline uint64_t GetLe(const uint8_t* in, unsigned bytes) {
    uint64_t value = 0;
    for (unsigned i = 0; i < bytes; ++i)
        value |= static_cast<uint64_t>(in[i]) << (8 * i);
    return value;
}

// HasJpegEnvelope 确认SOI、EOI都在有界缓冲内，压缩正文仍由正式解码器校验。
inline bool HasJpegEnvelope(const std::vector<uint8_t>& jpeg) {
    if (jpeg.size() < 4 || jpeg[0] != 0xff || jpeg[1] != 0xd8)
        return false;
    for (std::size_t i = 2; i + 1 < jpeg.size(); ++i) {
        if (jpeg[i] == 0xff && jpeg[i + 1] == 0xd9)
            return true;
    }
    return false;
}

// HasOwnedMarker 只匹配本诊断格式的APP15应用标识，保留其他应用的APP15段。
inline bool HasOwnedMarker(const std::vector<uint8_t>& jpeg) {
    return jpeg.size() >= 10 && jpeg[0] == 0xff && jpeg[1] == 0xd8 && jpeg[2] == 0xff &&
           jpeg[3] == 0xef && jpeg[6] == 'U' && jpeg[7] == 'R' && jpeg[8] == 'V' && jpeg[9] == 'T';
}

// SameKey 核对来源会话与相机帧号，防止重用环形槽时跨帧串写阶段。
inline bool SameKey(const FrameRecord& row, const FrameTag& tag, uint8_t direction) {
    return row.session_id == tag.session_id && row.frame_id == tag.frame_id &&
           row.direction == direction;
}

}  // namespace detail

// AttachFrameTag 在SOI后插入36字节标准APP15段，超过UDP单帧上限时保持原JPEG不变。
inline TagStatus AttachFrameTag(std::vector<uint8_t>& jpeg, const FrameTag& tag,
                                std::size_t max_bytes = kMaxJpegBytes) {
    if (!detail::HasJpegEnvelope(jpeg))
        return TagStatus::kInvalidJpeg;
    if (!tag.valid || tag.session_id == 0 || detail::HasOwnedMarker(jpeg))
        return TagStatus::kPresent;
    if (jpeg.size() > max_bytes || kTagBytes > max_bytes - jpeg.size())
        return TagStatus::kTooLarge;

    uint8_t marker[kTagBytes] = {0xff, 0xef, 0x00, 0x22, 'U', 'R', 'V', 'T', 1, 32, 0, 0};
    detail::PutLe(marker + 12, tag.session_id, 8);
    detail::PutLe(marker + 20, tag.frame_id, 4);
    detail::PutLe(marker + 24, tag.camera_take_us, 8);
    detail::PutLe(marker + 32, detail::Crc32(marker + 4, 28), 4);
    jpeg.insert(jpeg.begin() + 2, marker, marker + kTagBytes);
    return TagStatus::kValid;
}

// ExtractFrameTag 移除本格式APP15段后再交解码器，损坏字段不污染JPEG解码输入。
inline TagStatus ExtractFrameTag(std::vector<uint8_t>& jpeg, FrameTag& tag) {
    tag = {};
    if (jpeg.size() > kMaxJpegBytes)
        return TagStatus::kTooLarge;
    if (!detail::HasJpegEnvelope(jpeg))
        return TagStatus::kInvalidJpeg;
    if (!detail::HasOwnedMarker(jpeg))
        return TagStatus::kAbsent;
    if (jpeg.size() < 2 + kTagBytes)
        return TagStatus::kMalformed;

    const auto* marker = jpeg.data() + 2;
    const bool length_ok = marker[2] == 0x00 && marker[3] == 0x22;
    const bool header_ok = marker[8] == 1 && marker[9] == 32 && marker[10] == 0 && marker[11] == 0;
    FrameTag parsed{detail::GetLe(marker + 12, 8), detail::GetLe(marker + 24, 8),
                    static_cast<uint32_t>(detail::GetLe(marker + 20, 4)), false};
    const bool crc_ok = detail::GetLe(marker + 32, 4) == detail::Crc32(marker + 4, 28);
    jpeg.erase(jpeg.begin() + 2, jpeg.begin() + 2 + kTagBytes);
    if (!length_ok || !header_ok || !crc_ok || parsed.session_id == 0)
        return TagStatus::kMalformed;
    parsed.valid = true;
    tag = parsed;
    return TagStatus::kValid;
}

class Ledger {
public:
    // Instance 返回进程内唯一账本；记录区只在显式布防时从PSRAM分配。
    static Ledger& Instance() {
        static Ledger ledger;
        return ledger;
    }

    // Arm 创建有界PSRAM记录区并开始一次手工采集；session_id为本机随机标识。
    bool Arm(uint64_t session_id) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (armed_.load(std::memory_order_acquire))
            return false;
        if (records_ == nullptr) {
            records_ = static_cast<FrameRecord*>(heap_caps_calloc(
                kRecordCapacity, sizeof(FrameRecord), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
            if (records_ == nullptr)
                return false;
            for (std::size_t i = 0; i < kRecordCapacity; ++i)
                ::new (static_cast<void*>(records_ + i)) FrameRecord{};
        }
        // 先关闭写入口，让在途计数或阶段写入退出，再按锁内最终值复位统计。
        in_call_.store(false, std::memory_order_release);
        ClearLocked();
        local_session_id_ = session_id ? session_id : 1;
        remote_session_id_ = 0;
        armed_.store(true, std::memory_order_release);
        in_call_.store(true, std::memory_order_release);
        return true;
    }

    // BeginCall 用新随机会话号隔离前一通的迟到帧；须先EndCall或Stop再开始新通话。
    void BeginCall(uint64_t session_id) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!armed_.load(std::memory_order_acquire))
            return;
        // 先关闭写入口，让在途阶段/计数写入退出，再按锁内最终值清空统计。
        in_call_.store(false, std::memory_order_release);
        ClearLocked();
        local_session_id_ = session_id ? session_id : 1;
        remote_session_id_ = 0;
        call_seen_ = true;
        in_call_.store(true, std::memory_order_release);
    }

    // EndCall 停止接收新帧阶段，但保留通话记录供串口导出。
    void EndCall() {
        std::lock_guard<std::mutex> lock(mutex_);
        call_seen_ = true;
        in_call_.store(false, std::memory_order_release);
    }

    // Stop 关闭记录入口并冻结当前账本，供控制台安全导出。
    bool Stop() {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!armed_.load(std::memory_order_acquire))
            return false;
        // 先关闭写入口再撤销布防；仍在锁外检查入口的写入会在拿锁后看到撤销结果。
        in_call_.store(false, std::memory_order_release);
        armed_.store(false, std::memory_order_release);
        display_pending_ = false;
        display_render_started_ = false;
        display_tag_ = {};
        return true;
    }

    // MakeOutbound 为本机相机帧生成可跨设备关联的诊断标识。
    bool MakeOutbound(uint32_t frame_id, uint64_t camera_take_us, FrameTag& tag) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!armed_.load(std::memory_order_acquire) || !in_call_.load(std::memory_order_acquire))
            return false;
        tag = {local_session_id_, camera_take_us, frame_id, true};
        return true;
    }

    // RecordSend 保存本机相机帧的加密分片生成、逐片send结果与单调时钟。
    void RecordSend(const FrameTag& tag, bool tagged, uint32_t image_bytes, uint32_t fragments,
                    uint32_t fragments_sent, uint8_t result, uint64_t started_us,
                    uint64_t finished_us) {
        if (!tag.valid)
            return;
        std::lock_guard<std::mutex> lock(mutex_);
        if (!armed_.load(std::memory_order_acquire) || !in_call_.load(std::memory_order_acquire))
            return;
        if (tag.session_id != local_session_id_)
            return;
        auto* row = FindLocked(tag, 0, true);
        if (row == nullptr)
            return;
        row->camera_take_us = tag.camera_take_us;
        row->image_bytes = image_bytes;
        row->fragments = fragments;
        row->fragments_sent = fragments_sent;
        row->send_result = result;
        row->send_started_us = started_us;
        row->send_finished_us = finished_us;
        row->tagged = tagged;
        row->events |= detail::kEventSend;
    }

    // RecordReceive 只接纳本通话首个远端会话号，隔离前一通迟到的完整JPEG。
    bool RecordReceive(const FrameTag& tag, uint32_t image_bytes, uint64_t completed_us) {
        if (!tag.valid)
            return false;
        std::lock_guard<std::mutex> lock(mutex_);
        // 会话号绑定必须在锁内完成：迟到帧与停录并发时不能越过通话或布防边界。
        if (!armed_.load(std::memory_order_acquire) || !in_call_.load(std::memory_order_acquire))
            return false;
        if (remote_session_id_ == 0)
            remote_session_id_ = tag.session_id;
        if (tag.session_id != remote_session_id_) {
            Count(Counter::kRemoteSessionMismatches);
            return false;
        }
        auto* row = FindLocked(tag, 1, true);
        if (row == nullptr)
            return false;
        row->camera_take_us = tag.camera_take_us;
        row->image_bytes = image_bytes;
        row->receive_complete_us = completed_us;
        row->tagged = 1;
        row->events |= detail::kEventReceive;
        return true;
    }

    // RecordQueueSubmit 标记完整JPEG进入单帧最新值解码槽的时刻。
    void RecordQueueSubmit(const FrameTag& tag, uint64_t at_us) {
        UpdateRx(tag, [&](FrameRecord& row) {
            row.queue_submit_us = at_us;
            row.events |= detail::kEventQueued;
        });
    }

    // RecordQueueOverwrite 标记尚未解码的完整JPEG被更新帧覆盖。
    void RecordQueueOverwrite(const FrameTag& tag, uint64_t at_us) {
        UpdateRx(tag, [&](FrameRecord& row) {
            row.queue_overwritten_us = at_us;
            row.events |= detail::kEventQueueOverwrite;
        });
    }

    // RecordDecodeStart 保存实际开始解码的本机单调时间。
    void RecordDecodeStart(const FrameTag& tag, uint64_t at_us) {
        UpdateRx(tag, [&](FrameRecord& row) {
            row.decode_started_us = at_us;
            row.events |= detail::kEventDecodeStart;
        });
    }

    // RecordDecodeFinish 保存解码结束时间及结果码：1过期、2失败、3成功。
    void RecordDecodeFinish(const FrameTag& tag, uint8_t result, uint64_t at_us) {
        UpdateRx(tag, [&](FrameRecord& row) {
            row.decode_finished_us = at_us;
            row.decode_result = result;
            row.events |= detail::kEventDecodeDone;
        });
        if (result == 1)
            Count(Counter::kDecodeExpired);
        else if (result == 2)
            Count(Counter::kDecodeFailures);
    }

    // RecordUiCallback 记录解码RGB帧进入板级UI回调的本机时间。
    void RecordUiCallback(const FrameTag& tag, uint64_t at_us) {
        UpdateRx(tag, [&](FrameRecord& row) {
            row.ui_callback_us = at_us;
            row.events |= detail::kEventUiCallback;
        });
    }

    // RecordUiPending 标记LVGL主任务待显示槽已经接管该帧。
    void RecordUiPending(const FrameTag& tag, uint64_t at_us) {
        UpdateRx(tag, [&](FrameRecord& row) {
            row.ui_pending_us = at_us;
            row.events |= detail::kEventUiPending;
        });
    }

    // RecordUiFinish 保存UI结果码：1拒绝、2被新帧覆盖、3提交LVGL源、4未显示。
    void RecordUiFinish(const FrameTag& tag, uint8_t result, uint64_t at_us) {
        UpdateRx(tag, [&](FrameRecord& row) {
            row.ui_committed_us = at_us;
            row.ui_result = result;
            row.events |= detail::kEventUiDone;
        });
        if (result == 1 || result == 4)
            Count(Counter::kUiRejected);
        else if (result == 2)
            Count(Counter::kUiOverwrites);
    }

    // SetDisplayFrame 将UI已提交的帧留给后续LVGL刷新与LCD DMA阶段关联。
    void SetDisplayFrame(const FrameTag& tag, uint64_t committed_us) {
        if (!tag.valid)
            return;
        std::lock_guard<std::mutex> lock(mutex_);
        if (!armed_.load(std::memory_order_acquire) || !in_call_.load(std::memory_order_acquire))
            return;
        if (display_pending_)
            Count(Counter::kDisplayOverwrites);
        display_tag_ = tag;
        display_pending_ = true;
        display_render_started_ = false;
        auto* row = FindLocked(tag, 1, false);
        if (row != nullptr) {
            row->ui_committed_us = committed_us;
            row->ui_result = 3;
            row->events |= detail::kEventUiDone;
        }
    }

    // RecordLcdRenderStart 记录LVGL渲染开始，不把该事件解释为像素已可见。
    void RecordLcdRenderStart(uint64_t at_us) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!armed_.load(std::memory_order_acquire) || !in_call_.load(std::memory_order_acquire) ||
            !display_pending_)
            return;
        display_render_started_ = true;
        flush_callback_started_us_ = flush_wait_started_us_ = 0;
        flush_callback_total_us_ = flush_wait_total_us_ = draw_direct_total_us_ = 0;
        auto* row = FindLocked(display_tag_, 1, false);
        if (row != nullptr) {
            row->lcd_render_started_us = at_us;
            row->events |= detail::kEventLcdRender;
        }
    }

    // RecordFlushTiming 累计条带提交回调和等待的墙钟时间，包含可能的任务抢占。
    void RecordFlushTiming(bool waiting, bool start, uint64_t at_us) {
        if (!armed_.load(std::memory_order_acquire) || !in_call_.load(std::memory_order_acquire))
            return;
        std::lock_guard<std::mutex> lock(mutex_);
        if (!armed_.load(std::memory_order_acquire) || !in_call_.load(std::memory_order_acquire) ||
            !display_pending_ || !display_render_started_)
            return;
        auto& started = waiting ? flush_wait_started_us_ : flush_callback_started_us_;
        auto& total = waiting ? flush_wait_total_us_ : flush_callback_total_us_;
        if (start)
            started = at_us;
        else if (started && at_us >= started) {
            total += at_us - started;
            started = 0;
        }
    }

    // RecordDirectDrawTime 累计远端图像直接绘制墙钟时间，包含任务抢占。
    void RecordDirectDrawTime(uint64_t started_us, uint64_t ended_us) {
        if (ended_us < started_us || !armed_.load(std::memory_order_acquire) ||
            !in_call_.load(std::memory_order_acquire))
            return;
        std::lock_guard<std::mutex> lock(mutex_);
        if (armed_.load(std::memory_order_acquire) && in_call_.load(std::memory_order_acquire) &&
            display_pending_ && display_render_started_)
            draw_direct_total_us_ += ended_us - started_us;
    }

    // RecordRefreshReady 记录LVGL刷新事件结束，不代表最后一次DMA完成或屏幕可见。
    void RecordRefreshReady(uint64_t at_us) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!armed_.load(std::memory_order_acquire) || !in_call_.load(std::memory_order_acquire) ||
            !display_pending_ || !display_render_started_)
            return;
        auto* row = FindLocked(display_tag_, 1, false);
        if (row != nullptr) {
            row->refresh_ready_us = at_us;
            row->flush_callback_total_us = flush_callback_total_us_;
            row->flush_wait_total_us = flush_wait_total_us_;
            row->draw_direct_total_us = draw_direct_total_us_;
            row->events |= detail::kEventRefreshReady;
        }
        display_pending_ = false;
        display_render_started_ = false;
        display_tag_ = {};
    }

    // RecordLcdDmaComplete 保存最后一块传输回调完成时间，不代表玻璃发光或人眼可见。
    void RecordLcdDmaComplete(uint64_t started_us, uint64_t completed_us) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (armed_.load(std::memory_order_acquire) && in_call_.load(std::memory_order_acquire) &&
            display_pending_ && display_render_started_) {
            auto* row = FindLocked(display_tag_, 1, false);
            if (row != nullptr) {
                row->lcd_flush_started_us = started_us;
                row->lcd_dma_complete_us = completed_us;
                row->events |= detail::kEventLcdDma;
            }
        }
        display_pending_ = false;
        display_render_started_ = false;
        display_tag_ = {};
    }

    // Count 汇总逐包门控、分片和覆盖数据，不在实时路径写串口。
    // 聚合计数允许与阶段写入并发；快照在锁内读取，停录后迟到的单次递增仍可能计入，
    // 但布防/新通话复位前先关闭写入口，保证新会话统计不会混入上一通残留。
    void Count(Counter counter) {
        if (armed_.load(std::memory_order_acquire) && in_call_.load(std::memory_order_acquire))
            counters_[static_cast<uint8_t>(counter)].fetch_add(1, std::memory_order_relaxed);
    }

    // GetStatus 返回当前本机/远端会话号、环形容量及聚合计数。
    TraceStatus GetStatus() {
        std::lock_guard<std::mutex> lock(mutex_);
        TraceStatus status;
        status.local_session_id = local_session_id_;
        status.remote_session_id = remote_session_id_;
        status.records = static_cast<uint32_t>(record_count_);
        status.armed = armed_.load(std::memory_order_acquire);
        status.in_call = in_call_.load(std::memory_order_acquire);
        for (uint8_t i = 0; i < static_cast<uint8_t>(Counter::kCount); ++i)
            status.counters[i] = counters_[i].load(std::memory_order_relaxed);
        return status;
    }

    // CopyRecord 按最旧到最新顺序复制一行，控制台停录后可逐行导出。
    bool CopyRecord(std::size_t index, FrameRecord& row) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (records_ == nullptr || index >= record_count_)
            return false;
        const std::size_t oldest =
            (record_write_ + kRecordCapacity - record_count_) % kRecordCapacity;
        row = records_[(oldest + index) % kRecordCapacity];
        return true;
    }

    // CurrentUiFrame 返回当前解码回调栈绑定的帧号，供板级UI携带至异步主任务。
    static FrameTag CurrentUiFrame() { return ui_frame_context_; }

    // UiFrameScope 在同步UI回调期间暴露帧标识，析构时清除线程局部关联。
    class UiFrameScope {
    public:
        // UiFrameScope 临时绑定当前解码帧，不能跨线程保存该上下文。
        explicit UiFrameScope(const FrameTag& tag) : previous_(ui_frame_context_) {
            ui_frame_context_ = tag;
        }
        // 析构恢复外层帧，避免嵌套回调泄漏标识。
        ~UiFrameScope() { ui_frame_context_ = previous_; }

    private:
        FrameTag previous_;
    };

private:
    // ClearLocked 清空有界环形区与聚合统计，仅在持有mutex_时调用。
    void ClearLocked() {
        if (records_ != nullptr) {
            for (std::size_t i = 0; i < kRecordCapacity; ++i)
                records_[i] = FrameRecord{};
        }
        record_write_ = 0;
        record_count_ = 0;
        display_tag_ = {};
        display_pending_ = false;
        display_render_started_ = false;
        call_seen_ = false;
        for (auto& counter : counters_)
            counter.store(0, std::memory_order_relaxed);
    }

    // FindLocked 查找或分配方向与帧号均匹配的账本行，满时覆盖最旧行。
    FrameRecord* FindLocked(const FrameTag& tag, uint8_t direction, bool create) {
        if (!tag.valid || records_ == nullptr)
            return nullptr;
        const std::size_t oldest =
            (record_write_ + kRecordCapacity - record_count_) % kRecordCapacity;
        for (std::size_t i = 0; i < record_count_; ++i) {
            auto& row = records_[(oldest + i) % kRecordCapacity];
            if (detail::SameKey(row, tag, direction))
                return &row;
        }
        if (!create)
            return nullptr;
        auto& row = records_[record_write_];
        row = FrameRecord{};
        row.session_id = tag.session_id;
        row.frame_id = tag.frame_id;
        row.camera_take_us = tag.camera_take_us;
        row.direction = direction;
        if (record_count_ == kRecordCapacity)
            Count(Counter::kRecordOverwrites);
        else
            ++record_count_;
        record_write_ = (record_write_ + 1) % kRecordCapacity;
        return &row;
    }

    // UpdateRx 按远端帧键更新解码/UI字段，环形槽被覆盖后迟到事件自然失效。
    template <typename Update>
    void UpdateRx(const FrameTag& tag, Update update) {
        if (!tag.valid)
            return;
        std::lock_guard<std::mutex> lock(mutex_);
        if (!armed_.load(std::memory_order_acquire) || !in_call_.load(std::memory_order_acquire))
            return;
        auto* row = FindLocked(tag, 1, false);
        if (row != nullptr)
            update(*row);
    }

    std::mutex mutex_;                // 串行化多任务帧阶段写入及控制台快照。
    FrameRecord* records_ = nullptr;  // 布防时从PSRAM分配的固定行数数组。
    std::size_t record_write_ = 0;    // 下一行环形写入位置。
    std::size_t record_count_ = 0;    // 当前有效记录行数。
    uint64_t local_session_id_ = 0;   // 本机发送方向随机会话号。
    uint64_t remote_session_id_ = 0;  // 当前通话接受的远端发送方向会话号。
    std::array<std::atomic<uint32_t>, static_cast<uint8_t>(Counter::kCount)>
        counters_{};                                          // 原子聚合计数。
    std::atomic<bool> armed_{false};                          // 控制台是否布防写入。
    std::atomic<bool> in_call_{false};                        // 当前是否接收该通话的阶段事件。
    FrameTag display_tag_;                                    // 等待LVGL渲染及LCD DMA回执的远端帧。
    bool display_pending_ = false;                            // 是否有帧等待显示传输阶段。
    bool display_render_started_ = false;                     // 当前帧是否已进入LVGL渲染。
    uint64_t flush_callback_started_us_ = 0;                  // 当前条带提交回调开始时间。
    uint64_t flush_wait_started_us_ = 0;                      // 当前等待传输开始时间。
    uint64_t flush_callback_total_us_ = 0;                    // 当前刷新累计提交回调时间。
    uint64_t flush_wait_total_us_ = 0;                        // 当前刷新累计等待时间。
    uint64_t draw_direct_total_us_ = 0;                       // 当前刷新直接绘制累计时间。
    bool call_seen_ = false;                                  // 防止一次布防被后续通话重置覆盖。
    inline static thread_local FrameTag ui_frame_context_{};  // 解码回调到UI入口的同步关联键。
};

}  // namespace watcher::video_trace

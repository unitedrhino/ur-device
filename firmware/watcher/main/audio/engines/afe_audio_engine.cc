// 文件说明：麦克风AFE处理及播放数字参考入队；拆分参考缓冲与DSP输入锁。
#include "afe_audio_engine.h"

#include <cassert>
#include <cstring>
#include <sstream>
#include <vector>

#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <esp_vadn_models.h>

#include "audio_service.h"
#include "wake_words/custom_wake_word.h"
#if CONFIG_UR_AFE_PAIR_TRACE
#include "afe_pair_trace.h"
#endif

#define TAG "AfeAudioEngine"

#if CONFIG_USE_AUDIO_PROCESSOR
static constexpr bool kUseAfeForVoiceProcessing = true;
#else
static constexpr bool kUseAfeForVoiceProcessing = false;
#endif

AfeAudioEngine::AfeAudioEngine() { event_group_ = xEventGroupCreate(); }

AfeAudioEngine::~AfeAudioEngine() {
    custom_wake_word_.reset();
    if (afe_data_ != nullptr) {
        afe_iface_->destroy(afe_data_);
    }
    if (processing_task_stack_ != nullptr) {
        heap_caps_free(processing_task_stack_);
    }
    if (processing_task_buffer_ != nullptr) {
        heap_caps_free(processing_task_buffer_);
    }
    if (wake_word_encode_task_stack_ != nullptr) {
        heap_caps_free(wake_word_encode_task_stack_);
    }
    if (wake_word_encode_task_buffer_ != nullptr) {
        heap_caps_free(wake_word_encode_task_buffer_);
    }
    if (owns_models_ && models_ != nullptr) {
        esp_srmodel_deinit(models_);
    }
    if (event_group_ != nullptr) {
        vEventGroupDelete(event_group_);
    }
}

// Initialize 绑定编解码器、输出帧时长和可选模型，返回AFE及其任务是否成功建立。
bool AfeAudioEngine::Initialize(AudioCodec* codec, int frame_duration_ms,
                                srmodel_list_t* models_list) {
    if (afe_data_ != nullptr || (codec_ != nullptr && !kUseAfeForVoiceProcessing &&
                                 wake_detector_ == WakeDetector::kNone)) {
        return true;
    }
    if (codec == nullptr) {
        ESP_LOGE(TAG, "Codec is null");
        return false;
    }

    codec_ = codec;
    frame_samples_ = frame_duration_ms * 16000 / 1000;
    output_buffer_.reserve(frame_samples_);

    if (models_list == nullptr) {
        models_ = esp_srmodel_init("model");
        owns_models_ = models_ != nullptr;
    } else {
        models_ = models_list;
    }

    char* wakenet_model_name = nullptr;
    char* multinet_model_name = nullptr;
    if (models_ != nullptr && models_->num > 0) {
        wakenet_model_name = esp_srmodel_filter(models_, ESP_WN_PREFIX, nullptr);
        multinet_model_name = esp_srmodel_filter(models_, ESP_MN_PREFIX, nullptr);
        for (int i = 0; i < models_->num; ++i) {
            ESP_LOGI(TAG, "Model %d: %s", i, models_->model_name[i]);
        }
    }

#if CONFIG_UR_SPARKBOT_VOICE_MODEL_TEST
    // 试验资源同时包含两个模型；缺任一模型都不能静默改变原唤醒行为。
    if (wakenet_model_name == nullptr || multinet_model_name == nullptr) {
        ESP_LOGE(TAG, "SparkBot voice model test requires WakeNet and MultiNet");
        return false;
    }
    const bool use_multinet_for_wake = false;
#else
    const bool use_multinet_for_wake = multinet_model_name != nullptr;
#endif
    if (use_multinet_for_wake) {
        wake_detector_ = WakeDetector::kMultiNet;
        custom_wake_word_ = std::make_unique<CustomWakeWord>();
        custom_wake_word_->OnWakeWordDetected([this](const std::string& wake_word) {
            last_detected_wake_word_ = wake_word;
            xEventGroupClearBits(event_group_, kWakeWordEnabled);
            UpdateActiveState();
            if (wake_word_detected_callback_) {
                wake_word_detected_callback_(wake_word);
            }
        });
        if (!custom_wake_word_->Initialize(codec_, models_)) {
            ESP_LOGE(TAG, "Failed to initialize MultiNet wake-word detector");
            custom_wake_word_.reset();
            wake_detector_ = WakeDetector::kNone;
            return false;
        }
    } else if (wakenet_model_name != nullptr) {
        wake_detector_ = WakeDetector::kWakeNet;
        for (int i = 0; i < models_->num; ++i) {
            char* name = models_->model_name[i];
            if (name == nullptr || strncmp(name, ESP_WN_PREFIX, strlen(ESP_WN_PREFIX)) != 0) {
                continue;
            }
            auto words = esp_srmodel_get_wake_words(models_, name);
            if (words == nullptr) {
                continue;
            }
            std::stringstream stream(words);
            std::string word;
            while (std::getline(stream, word, ';')) {
                if (!word.empty()) {
                    wake_words_.push_back(word);
                }
            }
        }
#if CONFIG_SEND_WAKE_WORD_DATA
        if (!wake_word_audio_cache_.Initialize(16000 * 2)) {
            ESP_LOGW(TAG, "Wake-word audio upload disabled: PSRAM cache allocation failed");
        }
#endif
    }

    const bool needs_afe = kUseAfeForVoiceProcessing || wake_detector_ != WakeDetector::kNone;
    if (!needs_afe) {
        ESP_LOGI(TAG, "Initialized as raw engine because AFE features are disabled");
        return true;
    }

    const bool hardware_reference = codec_->input_reference();
    int ref_num = hardware_reference ? 1 : 0;
#if CONFIG_UR_SOFTWARE_AEC
    /* 软件回采：板级仍为单麦克风采集；参考由播放数字 PCM 在 Feed 时合成。 */
    software_reference_channels_ = hardware_reference ? 0 : 1;
    ref_num += software_reference_channels_;
#endif
    const int mic_channels = codec_->input_channels() - (hardware_reference ? 1 : 0);
    std::string input_format;
    for (int i = 0; i < mic_channels; ++i) {
        input_format.push_back('M');
    }
    for (int i = 0; i < ref_num; ++i) {
        input_format.push_back('R');
    }

    char* vad_model_name =
        models_ == nullptr ? nullptr : esp_srmodel_filter(models_, ESP_VADN_PREFIX, nullptr);
    afe_config_t* afe_config =
        afe_config_init(input_format.c_str(), models_, AFE_TYPE_FD, AFE_MODE_LOW_COST);
    if (afe_config == nullptr) {
        ESP_LOGE(TAG, "Failed to create AFE configuration");
        return false;
    }

    afe_config->aec_init = codec_->input_reference()
#if CONFIG_UR_SOFTWARE_AEC
                           || software_reference_channels_ > 0
#endif
        ;
    afe_config->aec_mode = AEC_MODE_FD_LOW_COST;
#if CONFIG_BOARD_TYPE_SEEED_STUDIO_SENSECAP_WATCHER && CONFIG_UR_HUMAN_CALL_UDP_AV
#if CONFIG_UR_WATCHER_AEC_VOIP_EXP
    // 真机对照：双机对放时线性AEC消不净的残余回声会互相回授啸叫，改用面向语音
    // 通信的低开销模式并开启非线性抑制；单核占用随之升高，需同测相机出帧。
    afe_config->aec_mode = AEC_MODE_VOIP_LOW_COST;
    afe_config->aec_nlp_level = AEC_NLP_LEVEL_AGGR;
    ESP_LOGI(TAG, "Watcher AEC profile mode=%d nlp=%d", static_cast<int>(afe_config->aec_mode),
             static_cast<int>(afe_config->aec_nlp_level));
#else
    // 同步硬件参考使用线性AEC，保留弱声双讲，避免非线性抑制截断近端语音。
    afe_config->aec_mode = AEC_MODE_SR_HIGH_PERF;
    afe_config->aec_nlp_level = AEC_NLP_LEVEL_NORMAL;
    ESP_LOGI(TAG, "Watcher AEC profile mode=%d nlp=off", static_cast<int>(afe_config->aec_mode));
#endif
#else
    afe_config->aec_nlp_level = AEC_NLP_LEVEL_VERYAGGR;
#endif
#if CONFIG_UR_AI_E2E_TEST && CONFIG_BOARD_TYPE_ESP_SPARKBOT
    // 测试包记录库默认滤波器长度，避免在不了解默认值时盲目改变回声消除。
    ESP_LOGI(TAG, "AEC profile mode=%d filter_length=%d", static_cast<int>(afe_config->aec_mode),
             afe_config->aec_filter_length);
#endif
    afe_config->ns_init = false;
    afe_config->vad_init = kUseAfeForVoiceProcessing;
    afe_config->vad_mode = VAD_MODE_0;
    afe_config->vad_min_noise_ms = 100;
    if (vad_model_name != nullptr) {
        afe_config->vad_model_name = vad_model_name;
    }
    afe_config->wakenet_init = wake_detector_ == WakeDetector::kWakeNet;
    afe_config->wakenet_model_name = nullptr;
    afe_config->wakenet_model_name_2 = nullptr;
    if (wake_detector_ == WakeDetector::kWakeNet && models_ != nullptr) {
        std::vector<char*> wakenet_models;
        for (int i = 0; i < models_->num; ++i) {
            char* name = models_->model_name[i];
            if (name != nullptr && strncmp(name, ESP_WN_PREFIX, strlen(ESP_WN_PREFIX)) == 0) {
                wakenet_models.push_back(name);
            }
        }
        if (!wakenet_models.empty()) {
            afe_config->wakenet_model_name = wakenet_models[0];
        }
        if (wakenet_models.size() > 1) {
            afe_config->wakenet_model_name_2 = wakenet_models[1];
        }
    }
    afe_config->agc_init = false;
    afe_config->memory_alloc_mode = AFE_MEMORY_ALLOC_MORE_PSRAM;

    ESP_LOGI(TAG, "Before AFE create: free=%u min=%u largest=%u",
             heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL),
             heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
    afe_iface_ = esp_afe_handle_from_config(afe_config);
    if (afe_iface_ != nullptr) {
        afe_data_ = afe_iface_->create_from_config(afe_config);
    }
    afe_config_free(afe_config);

    if (afe_iface_ == nullptr || afe_data_ == nullptr) {
        ESP_LOGE(TAG, "Failed to create FD AFE instance");
        afe_iface_ = nullptr;
        afe_data_ = nullptr;
        return false;
    }

    if (wake_detector_ == WakeDetector::kWakeNet) {
        afe_iface_->disable_wakenet(afe_data_);
    }
    if (codec_->input_reference()
#if CONFIG_UR_SOFTWARE_AEC
        || software_reference_channels_ > 0
#endif
    ) {
        afe_iface_->disable_aec(afe_data_);
    }
    afe_iface_->print_pipeline(afe_data_);

    if (processing_task_stack_ == nullptr) {
        processing_task_stack_ = static_cast<StackType_t*>(
            heap_caps_malloc(kProcessingTaskStackSize, MALLOC_CAP_SPIRAM));
    }
    if (processing_task_buffer_ == nullptr) {
        processing_task_buffer_ =
            static_cast<StaticTask_t*>(heap_caps_malloc(sizeof(StaticTask_t), MALLOC_CAP_INTERNAL));
    }
    if (processing_task_stack_ == nullptr || processing_task_buffer_ == nullptr) {
        ESP_LOGE(TAG, "Failed to allocate AFE processing task memory");
        afe_iface_->destroy(afe_data_);
        afe_data_ = nullptr;
        afe_iface_ = nullptr;
        return false;
    }

    processing_task_ = xTaskCreateStatic(
        [](void* arg) {
            auto* engine = static_cast<AfeAudioEngine*>(arg);
            engine->ProcessingTask();
            vTaskDelete(nullptr);
        },
        // 独立取帧及时归还音频缓冲，避免依赖信令或图像轮询才能推进。
        "audio_afe", kProcessingTaskStackSize, this, 4, processing_task_stack_,
        processing_task_buffer_);
    if (processing_task_ == nullptr) {
        ESP_LOGE(TAG, "Failed to create AFE processing task, internal free=%u largest=%u",
                 heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                 heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
        afe_iface_->destroy(afe_data_);
        afe_data_ = nullptr;
        afe_iface_ = nullptr;
        return false;
    }

    const char* detector = wake_detector_ == WakeDetector::kWakeNet
                               ? "WakeNet"
                               : (wake_detector_ == WakeDetector::kMultiNet ? "MultiNet" : "none");
    ESP_LOGI(TAG, "Initialized FD AFE, detector: %s, NS: off, feed: %d, fetch: %d", detector,
             afe_iface_->get_feed_chunksize(afe_data_), afe_iface_->get_fetch_chunksize(afe_data_));
    ESP_LOGI(TAG, "After AFE create: free=%u min=%u largest=%u",
             heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL),
             heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
    return true;
}

// Feed 接收麦克风PCM并按AFE块提交；参考短锁仅用于交错组帧，不覆盖可能阻塞的DSP调用。
void AfeAudioEngine::Feed(std::vector<int16_t>&& data) {
    EventBits_t bits = xEventGroupGetBits(event_group_);
    if ((bits & kVoiceProcessingEnabled) && !kUseAfeForVoiceProcessing) {
        OutputRawAudio(data);
    }
    if (afe_data_ == nullptr || (bits & kAfeActive) == 0) {
        return;
    }

    std::lock_guard<std::mutex> lock(input_buffer_mutex_);
    if ((xEventGroupGetBits(event_group_) & kAfeActive) == 0) {
        return;
    }
#if CONFIG_UR_SOFTWARE_AEC
    if (UsesReferenceChannel()) {
        /* 软件回采：参考不足时补静音，保证麦克风流不因播放侧抖动停摆。 */
#if CONFIG_UR_AI_E2E_TEST && CONFIG_BOARD_TYPE_ESP_SPARKBOT
        // 仅测试包区分参考组帧与 AFE 库处理，计时包含调度等待。
        static uint64_t reference_mix_us = 0, afe_feed_us = 0;
        static unsigned afe_feed_blocks = 0;
        int64_t reference_mix_at = esp_timer_get_time();
#endif
        const size_t chunk_per_channel = afe_iface_->get_feed_chunksize(afe_data_);
        mic_staging_.insert(mic_staging_.end(), data.begin(), data.end());
        while (mic_staging_.size() >= chunk_per_channel) {
            // AFE同步消费完整块；复用交错空间，避免每10ms输入都申请并清零临时堆内存。
            reference_interleaved_.resize(chunk_per_channel * 2);
            {
                std::lock_guard<std::mutex> reference_lock(reference_buffer_mutex_);
                for (size_t i = 0; i < chunk_per_channel; ++i) {
                    reference_interleaved_[i * 2] = mic_staging_[i];
                    if (reference_ring_.size() >= kReferenceRingLowWater) {
                        reference_interleaved_[i * 2 + 1] = reference_ring_.front();
                        reference_ring_.pop_front();
                    } else {
                        reference_interleaved_[i * 2 + 1] = 0;
                    }
                }
            }
            mic_staging_.erase(mic_staging_.begin(), mic_staging_.begin() + chunk_per_channel);
#if CONFIG_UR_AI_E2E_TEST && CONFIG_BOARD_TYPE_ESP_SPARKBOT
            const int64_t afe_feed_at = esp_timer_get_time();
#endif
            afe_iface_->feed(afe_data_, reference_interleaved_.data());
#if CONFIG_UR_AI_E2E_TEST && CONFIG_BOARD_TYPE_ESP_SPARKBOT
            const int64_t afe_feed_end = esp_timer_get_time();
            reference_mix_us += afe_feed_at - reference_mix_at;
            afe_feed_us += afe_feed_end - afe_feed_at;
            if (++afe_feed_blocks == 156) {
                ESP_LOGI(TAG, "AEC feed blocks=%u mix_us=%llu dsp_us=%llu", afe_feed_blocks,
                         static_cast<unsigned long long>(reference_mix_us),
                         static_cast<unsigned long long>(afe_feed_us));
                reference_mix_us = afe_feed_us = 0;
                afe_feed_blocks = 0;
            }
            reference_mix_at = esp_timer_get_time();
#endif
        }
        if (mic_staging_.size() > chunk_per_channel * 8) {
            mic_staging_.erase(mic_staging_.begin(), mic_staging_.end() - chunk_per_channel * 8);
        }
        return;
    }
#endif
    input_buffer_.insert(input_buffer_.end(), data.begin(), data.end());
    size_t chunk_size = afe_iface_->get_feed_chunksize(afe_data_) * codec_->input_channels();
    while (input_buffer_.size() >= chunk_size) {
#if CONFIG_UR_AFE_PAIR_TRACE
        // 仅记录即将原样送入AFE的板级同步双通道帧，不接触软件参考回采缓冲。
        if ((bits & kVoiceProcessingEnabled) && codec_->input_reference() &&
            codec_->input_channels() == 2) {
            afe_pair_trace::CopyInput(input_buffer_.data(), chunk_size);
        }
#endif
        afe_iface_->feed(afe_data_, input_buffer_.data());
        input_buffer_.erase(input_buffer_.begin(), input_buffer_.begin() + chunk_size);
    }
}

// FeedReference 接收实际播放的16k参考PCM；不等待持有输入锁的AFE喂音，避免扬声器欠载。
void AfeAudioEngine::FeedReference(std::vector<int16_t>&& data) {
#if CONFIG_UR_SOFTWARE_AEC
    if (!UsesReferenceChannel()) {
        return;
    }
    std::lock_guard<std::mutex> lock(reference_buffer_mutex_);
    reference_ring_.insert(reference_ring_.end(), data.begin(), data.end());
    while (reference_ring_.size() > kReferenceRingCapacity) {
        reference_ring_.pop_front();
    }
#else
    (void)data;
#endif
}

// EnableLowLatencyOutput 只发布聚帧选择；旧段尾样本由唯一输出任务清除，避免跨线程改向量。
void AfeAudioEngine::EnableLowLatencyOutput(bool enable) {
    if (low_latency_output_.exchange(enable) != enable)
        output_reset_pending_.store(true);
}

void AfeAudioEngine::EnableWakeWordDetection(bool enable) {
    if (!HasWakeWord()) {
        return;
    }

    // WakeNet enable/disable on the AFE instance is applied by ProcessingTask
    // (see ApplyAfeControls), driven by the kWakeWordEnabled bit.
    if (enable) {
        if (wake_detector_ == WakeDetector::kMultiNet) {
            custom_wake_word_->Start();
        }
        xEventGroupSetBits(event_group_, kWakeWordEnabled);
    } else {
        xEventGroupClearBits(event_group_, kWakeWordEnabled);
        if (wake_detector_ == WakeDetector::kMultiNet) {
            custom_wake_word_->Stop();
        }
    }
    UpdateActiveState();
}

void AfeAudioEngine::EnableVoiceProcessing(bool enable) {
    if (enable) {
#if CONFIG_UR_AI
        /* 唤醒检测可能一直保持 AFE active，切入收音时仍需丢弃上一轮尾音。
         * 仅标记代际和延迟 reset，由 fetch 所属任务实际清缓冲，避免并发重置。 */
        if (!IsVoiceProcessingEnabled() && afe_data_ != nullptr) {
            control_generation_.fetch_add(1);
            reset_pending_ = true;
            output_reset_pending_ = true;
        }
#endif
        xEventGroupSetBits(event_group_, kVoiceProcessingEnabled);
    } else {
        xEventGroupClearBits(event_group_, kVoiceProcessingEnabled);
        is_speaking_ = false;
    }
    UpdateActiveState();
}

void AfeAudioEngine::EnableDeviceAec(bool enable) {
    device_aec_enabled_.store(enable);
    const bool has_reference = codec_ != nullptr && codec_->input_reference();
#if CONFIG_UR_SOFTWARE_AEC
    if (enable && UsesReferenceChannel()) {
        /* 软件回采不依赖板级参考通道；参考缺失表现为回声残留，由回灌实测评估。 */
        UpdateAecState();
        return;
    }
#endif
    if (enable && !has_reference) {
        ESP_LOGW(TAG, "Device AEC requires a playback reference channel");
    }
    UpdateAecState();
}

bool AfeAudioEngine::HasWakeWord() const { return wake_detector_ != WakeDetector::kNone; }

bool AfeAudioEngine::IsWakeWordDetectionEnabled() const {
    return event_group_ != nullptr && (xEventGroupGetBits(event_group_) & kWakeWordEnabled) != 0;
}

bool AfeAudioEngine::IsVoiceProcessingEnabled() const {
    return event_group_ != nullptr &&
           (xEventGroupGetBits(event_group_) & kVoiceProcessingEnabled) != 0;
}

size_t AfeAudioEngine::GetFeedSize() const {
    return afe_data_ == nullptr ? frame_samples_ : afe_iface_->get_feed_chunksize(afe_data_);
}

void AfeAudioEngine::OnWakeWordDetected(
    std::function<void(const std::string& wake_word)> callback) {
    wake_word_detected_callback_ = std::move(callback);
}

void AfeAudioEngine::OnOutput(std::function<void(std::vector<int16_t>&& data)> callback) {
    output_callback_ = std::move(callback);
}

void AfeAudioEngine::OnVadStateChange(std::function<void(bool speaking)> callback) {
    vad_state_change_callback_ = std::move(callback);
}

#if CONFIG_UR_SPARKBOT_VOICE_MODEL_TEST
void AfeAudioEngine::SetCallVoiceFrameHook(
    std::function<void(const int16_t*, std::size_t, std::uint32_t)> hook) {
    call_voice_frame_hook_ = std::move(hook);
}

void AfeAudioEngine::SetCallVoiceCapture(bool enabled, std::uint32_t generation) {
    call_voice_enabled_.store(false);
    const auto epoch = control_generation_.fetch_add(1) + 1;
    if (enabled) {
        call_voice_epoch_.store(epoch);
        call_voice_generation_.store(generation);
        reset_pending_.store(true);
        call_voice_enabled_.store(true);
    }
}

void AfeAudioEngine::ForwardCallVoiceFrame(const int16_t* samples, std::size_t count,
                                            std::uint32_t epoch) {
    if (!samples || count == 0 || !call_voice_enabled_.load()) return;
    const auto generation = call_voice_generation_.load();
    if (call_voice_epoch_.load() != epoch || call_voice_reset_epoch_.load() != epoch ||
        !call_voice_enabled_.load()) return;
    if (call_voice_frame_hook_) call_voice_frame_hook_(samples, count, generation);
}
#endif

void AfeAudioEngine::UpdateActiveState() {
    EventBits_t bits = xEventGroupGetBits(event_group_);
    const bool afe_active =
        afe_data_ != nullptr && ((bits & kWakeWordEnabled) ||
                                 (kUseAfeForVoiceProcessing && (bits & kVoiceProcessingEnabled)));
    if (afe_active) {
        xEventGroupSetBits(event_group_, kAfeActive);
    } else {
        xEventGroupClearBits(event_group_, kAfeActive);
        control_generation_.fetch_add(1);
        std::lock_guard<std::mutex> lock(input_buffer_mutex_);
        input_buffer_.clear();
        if (afe_data_ != nullptr) {
            // Don't call reset_buffer() here: this runs in the main task while
            // ProcessingTask may be inside fetch_with_delay() on the same AFE
            // instance, and a concurrent reset corrupts the ring buffer state.
            // Defer the reset to ProcessingTask, which owns the fetch side.
            reset_pending_ = true;
        }
    }
    if ((bits & kVoiceProcessingEnabled) == 0) {
        // output_buffer_ is owned by the task that produces output frames,
        // so let that task clear it instead of racing with it here.
        output_reset_pending_ = true;
    }
    afe_control_dirty_ = true;
}

void AfeAudioEngine::UpdateAecState() {
    if (afe_data_ == nullptr || codec_ == nullptr) {
        return;
    }
#if CONFIG_UR_SOFTWARE_AEC
    if (UsesReferenceChannel()) {
        afe_control_dirty_ = true;
        return;
    }
#endif
    if (!codec_->input_reference()) {
        return;
    }
    afe_control_dirty_ = true;
}

void AfeAudioEngine::ApplyAfeControls() {
    EventBits_t bits = xEventGroupGetBits(event_group_);
    if (wake_detector_ == WakeDetector::kWakeNet) {
        if (bits & kWakeWordEnabled) {
            afe_iface_->enable_wakenet(afe_data_);
        } else {
            afe_iface_->disable_wakenet(afe_data_);
        }
    }
#if CONFIG_UR_SOFTWARE_AEC
    if (UsesReferenceChannel()) {
        const bool enable_aec = (bits & kWakeWordEnabled) ||
                                (device_aec_enabled_.load() && (bits & kVoiceProcessingEnabled));
        if (enable_aec) {
            afe_iface_->enable_aec(afe_data_);
        } else {
            afe_iface_->disable_aec(afe_data_);
        }
        return;
    }
#endif
    if (codec_->input_reference()) {
        const bool enable_aec = (bits & kWakeWordEnabled) ||
                                (device_aec_enabled_.load() && (bits & kVoiceProcessingEnabled));
#if CONFIG_UR_AFE_PAIR_TRACE
        const int aec_result = enable_aec ? afe_iface_->enable_aec(afe_data_)
                                          : afe_iface_->disable_aec(afe_data_);
        ESP_LOGI(TAG, "AEC applied enable=%d result=%d voice=%d wake=%d", enable_aec, aec_result,
                 !!(bits & kVoiceProcessingEnabled), !!(bits & kWakeWordEnabled));
#else
        if (enable_aec) {
            afe_iface_->enable_aec(afe_data_);
        } else {
            afe_iface_->disable_aec(afe_data_);
        }
#endif
    }
}

void AfeAudioEngine::ApplyPendingReset() {
    if (!reset_pending_.exchange(false)) {
        return;
    }
#if CONFIG_UR_SPARKBOT_VOICE_MODEL_TEST
    // 仅将本次实际清理覆盖的代次标为可用，避免启动和 reset 并发时接受旧缓冲。
    const auto reset_epoch = control_generation_.load();
#endif
    // Discard audio recorded before (re)activation. Holding input_buffer_mutex_
    // serializes the reset against Feed(); fetch/reset both run in this task.
    std::lock_guard<std::mutex> lock(input_buffer_mutex_);
    input_buffer_.clear();
    afe_iface_->reset_buffer(afe_data_);
    is_speaking_ = false;
#if CONFIG_UR_SPARKBOT_VOICE_MODEL_TEST
    call_voice_reset_epoch_.store(reset_epoch);
#endif
}

void AfeAudioEngine::ProcessingTask() {
    while (true) {
        xEventGroupWaitBits(event_group_, kAfeActive, pdFALSE, pdTRUE, portMAX_DELAY);
        ApplyPendingReset();
        if ((xEventGroupGetBits(event_group_) & kAfeActive) == 0) {
            continue;
        }
        if (afe_control_dirty_.exchange(false)) {
            // WakeNet/AEC toggles are not safe against a concurrent fetch,
            // so they are applied here, in the task that owns the fetch side.
            ApplyAfeControls();
        }
        const uint32_t generation = control_generation_.load();
        auto* result = afe_iface_->fetch_with_delay(afe_data_, portMAX_DELAY);
        if (generation != control_generation_.load() ||
            (xEventGroupGetBits(event_group_) & kAfeActive) == 0) {
            // A disable/re-enable may make an old blocked fetch return after the
            // AFE is active again. Reset immediately and never process that frame.
            ApplyPendingReset();
            continue;
        }
        if (result == nullptr || result->ret_value == ESP_FAIL) {
            if (result != nullptr) {
                ESP_LOGW(TAG, "AFE fetch failed: %d", result->ret_value);
            }
            continue;
        }

        EventBits_t bits = xEventGroupGetBits(event_group_);
#if CONFIG_UR_SPARKBOT_VOICE_MODEL_TEST
        // 只借用本次 fetch 的数据；代次在 fetch 前采集，不能把旧音频归到新来电。
        ForwardCallVoiceFrame(result->data, result->data_size / sizeof(int16_t), generation);
#endif
        if (bits & kWakeWordEnabled) {
            HandleWakeWordResult(result);
        }
        if (kUseAfeForVoiceProcessing && (bits & kVoiceProcessingEnabled)) {
            HandleVoiceResult(result);
        }
    }
}

void AfeAudioEngine::HandleWakeWordResult(const afe_fetch_result_t* result) {
    if (wake_detector_ == WakeDetector::kMultiNet) {
        custom_wake_word_->FeedMono(result->data, result->data_size / sizeof(int16_t));
        return;
    }

#if CONFIG_SEND_WAKE_WORD_DATA
    wake_word_audio_cache_.Store(result->data, result->data_size / sizeof(int16_t));
#endif
    if (result->wakeup_state != WAKENET_DETECTED) {
        return;
    }

    int model_index = result->wakenet_model_index - 1;
    if (model_index < 0 || model_index >= static_cast<int>(wake_words_.size())) {
        ESP_LOGE(TAG, "Invalid WakeNet model index: %d", result->wakenet_model_index);
        return;
    }

    last_detected_wake_word_ = wake_words_[model_index];
    xEventGroupClearBits(event_group_, kWakeWordEnabled);
    // UpdateActiveState marks the AFE controls dirty; the next loop iteration
    // of ProcessingTask disables WakeNet via ApplyAfeControls.
    UpdateActiveState();
    if (wake_word_detected_callback_) {
        wake_word_detected_callback_(last_detected_wake_word_);
    }
}

void AfeAudioEngine::HandleVoiceResult(const afe_fetch_result_t* result) {
#if CONFIG_UR_AFE_PAIR_TRACE
    // 保存AFE处理后的原生fetch块；时间只标记取帧/复制窗口，不宣称与输入样本同刻对齐。
    afe_pair_trace::CopyOutput(result->data, result->data_size / sizeof(int16_t));
#endif
    if (output_reset_pending_.exchange(false)) {
        output_buffer_.clear();
    }
    if (vad_state_change_callback_) {
        if (result->vad_state == VAD_SPEECH && !is_speaking_) {
            is_speaking_ = true;
            vad_state_change_callback_(true);
        } else if (result->vad_state == VAD_SILENCE && is_speaking_) {
            is_speaking_ = false;
            vad_state_change_callback_(false);
        }
    }
    if (!output_callback_) {
        return;
    }

    size_t samples = result->data_size / sizeof(int16_t);
    if (samples == 0)
        return;
    // 信令PCM桥本来就能拼接任意块；直接交付原生AFE结果，避免额外聚帧和重复拆分。
    if (low_latency_output_.load()) {
        output_callback_(std::vector<int16_t>(result->data, result->data + samples));
        return;
    }
    output_buffer_.insert(output_buffer_.end(), result->data, result->data + samples);
    while (output_buffer_.size() >= static_cast<size_t>(frame_samples_)) {
        if (output_buffer_.size() == static_cast<size_t>(frame_samples_)) {
            output_callback_(std::move(output_buffer_));
            output_buffer_.clear();
            output_buffer_.reserve(frame_samples_);
        } else {
            output_callback_(std::vector<int16_t>(output_buffer_.begin(),
                                                  output_buffer_.begin() + frame_samples_));
            output_buffer_.erase(output_buffer_.begin(), output_buffer_.begin() + frame_samples_);
        }
    }
}

void AfeAudioEngine::OutputRawAudio(const std::vector<int16_t>& data) {
    if (!output_callback_ || codec_ == nullptr) {
        return;
    }
    if (output_reset_pending_.exchange(false)) {
        output_buffer_.clear();
    }
    const size_t channels = codec_->input_channels();
    if (channels <= 1) {
        output_buffer_.insert(output_buffer_.end(), data.begin(), data.end());
    } else {
        for (size_t i = 0; i < data.size(); i += channels) {
            output_buffer_.push_back(data[i]);
        }
    }
    if (low_latency_output_.load()) {
        if (!output_buffer_.empty())
            output_callback_(std::move(output_buffer_));
        output_buffer_.clear();
        return;
    }
    while (output_buffer_.size() >= static_cast<size_t>(frame_samples_)) {
        output_callback_(
            std::vector<int16_t>(output_buffer_.begin(), output_buffer_.begin() + frame_samples_));
        output_buffer_.erase(output_buffer_.begin(), output_buffer_.begin() + frame_samples_);
    }
}

void AfeAudioEngine::EncodeWakeWordData() {
    if (wake_detector_ == WakeDetector::kMultiNet) {
        custom_wake_word_->EncodeWakeWordData();
        return;
    }
    if (wake_detector_ != WakeDetector::kWakeNet) {
        return;
    }

    const size_t stack_size = 4096 * 6;
    wake_word_opus_.clear();
    if (wake_word_encode_task_stack_ == nullptr) {
        wake_word_encode_task_stack_ =
            static_cast<StackType_t*>(heap_caps_malloc(stack_size, MALLOC_CAP_SPIRAM));
        assert(wake_word_encode_task_stack_ != nullptr);
    }
    if (wake_word_encode_task_buffer_ == nullptr) {
        wake_word_encode_task_buffer_ =
            static_cast<StaticTask_t*>(heap_caps_malloc(sizeof(StaticTask_t), MALLOC_CAP_INTERNAL));
        assert(wake_word_encode_task_buffer_ != nullptr);
    }

    wake_word_encode_task_ = xTaskCreateStatic(
        [](void* arg) {
            auto* engine = static_cast<AfeAudioEngine*>(arg);
            auto start_time = esp_timer_get_time();
            esp_opus_enc_config_t opus_enc_cfg = AS_OPUS_ENC_CONFIG();
            void* encoder_handle = nullptr;
            auto ret =
                esp_opus_enc_open(&opus_enc_cfg, sizeof(esp_opus_enc_config_t), &encoder_handle);
            if (encoder_handle == nullptr) {
                ESP_LOGE(TAG, "Failed to create wake-word encoder: %d", ret);
                engine->wake_word_audio_cache_.Clear();
                {
                    std::lock_guard<std::mutex> lock(engine->wake_word_mutex_);
                    engine->wake_word_opus_.emplace_back();
                    engine->wake_word_cv_.notify_all();
                }
                vTaskDelete(nullptr);
                return;
            }

            int frame_size = 0;
            int outbuf_size = 0;
            esp_opus_enc_get_frame_size(encoder_handle, &frame_size, &outbuf_size);
            frame_size /= sizeof(int16_t);
            int packets = 0;
            std::vector<int16_t> input(frame_size);
            esp_audio_enc_in_frame_t in = {};
            esp_audio_enc_out_frame_t out = {};

            const size_t cached_samples = engine->wake_word_audio_cache_.Size();
            for (size_t offset = 0; offset + static_cast<size_t>(frame_size) <= cached_samples;
                 offset += frame_size) {
                if (engine->wake_word_audio_cache_.Read(offset, input.data(), frame_size) !=
                    static_cast<size_t>(frame_size)) {
                    break;
                }
                std::vector<uint8_t> opus_buf(outbuf_size);
                in.buffer = reinterpret_cast<uint8_t*>(input.data());
                in.len = frame_size * sizeof(int16_t);
                out.buffer = opus_buf.data();
                out.len = outbuf_size;
                out.encoded_bytes = 0;
                ret = esp_opus_enc_process(encoder_handle, &in, &out);
                if (ret == ESP_AUDIO_ERR_OK) {
                    std::lock_guard<std::mutex> lock(engine->wake_word_mutex_);
                    engine->wake_word_opus_.emplace_back(opus_buf.data(),
                                                         opus_buf.data() + out.encoded_bytes);
                    engine->wake_word_cv_.notify_all();
                    ++packets;
                } else {
                    ESP_LOGE(TAG, "Failed to encode wake-word audio: %d", ret);
                }
            }

            engine->wake_word_audio_cache_.Clear();
            esp_opus_enc_close(encoder_handle);
            ESP_LOGI(TAG, "Encoded wake word into %d packets in %ld ms", packets,
                     static_cast<long>((esp_timer_get_time() - start_time) / 1000));
            {
                std::lock_guard<std::mutex> lock(engine->wake_word_mutex_);
                engine->wake_word_opus_.emplace_back();
                engine->wake_word_cv_.notify_all();
            }
            vTaskDelete(nullptr);
        },
        "encode_wake_word", stack_size, this, 2, wake_word_encode_task_stack_,
        wake_word_encode_task_buffer_);
}

bool AfeAudioEngine::GetWakeWordOpus(std::vector<uint8_t>& opus) {
    if (wake_detector_ == WakeDetector::kMultiNet) {
        return custom_wake_word_->GetWakeWordOpus(opus);
    }
    if (wake_detector_ != WakeDetector::kWakeNet) {
        return false;
    }
    std::unique_lock<std::mutex> lock(wake_word_mutex_);
    wake_word_cv_.wait(lock, [this]() { return !wake_word_opus_.empty(); });
    opus.swap(wake_word_opus_.front());
    wake_word_opus_.pop_front();
    return !opus.empty();
}

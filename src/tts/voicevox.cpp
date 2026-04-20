#include "tts/voicevox.hpp"
#include "audio/pipeline.hpp"

#include <spdlog/spdlog.h>
#include <stdexcept>
#include <filesystem>
#include <mutex>
#include <optional>
#include <unordered_set>

#ifdef ENABLE_VOICEVOX
#include "voicevox_core.h"
#include <dpp/nlohmann/json.hpp>

namespace tts_bot {

struct VoicevoxEngine::Impl {
    const VoicevoxOnnxruntime* onnxruntime = nullptr;
    OpenJtalkRc* open_jtalk = nullptr;
    VoicevoxSynthesizer* synthesizer = nullptr;

    mutable std::mutex styles_mutex;
    mutable std::optional<std::unordered_set<uint32_t>> loaded_styles;

    ~Impl() {
        if (synthesizer) voicevox_synthesizer_delete(synthesizer);
        if (open_jtalk) voicevox_open_jtalk_rc_delete(open_jtalk);
    }
};

static void check(VoicevoxResultCode rc, const char* context) {
    if (rc != VOICEVOX_RESULT_OK) {
        throw std::runtime_error(
            std::string(context) + ": " +
            voicevox_error_result_to_message(rc));
    }
}

VoicevoxEngine::VoicevoxEngine(const std::string& open_jtalk_dict_dir,
                               const std::string& model_path,
                               uint16_t cpu_num_threads)
    : impl_(std::make_unique<Impl>()) {

    // ONNX Runtime ロード
    auto ort_opts = voicevox_make_default_load_onnxruntime_options();
    check(voicevox_onnxruntime_load_once(ort_opts, &impl_->onnxruntime),
          "voicevox_onnxruntime_load_once");
    spdlog::info("VOICEVOX: ONNX Runtime loaded");

    // OpenJTalk 初期化
    check(voicevox_open_jtalk_rc_new(open_jtalk_dict_dir.c_str(), &impl_->open_jtalk),
          "voicevox_open_jtalk_rc_new");
    spdlog::info("VOICEVOX: OpenJTalk initialized ({})", open_jtalk_dict_dir);

    // Synthesizer 作成
    auto init_opts = voicevox_make_default_initialize_options();
    init_opts.acceleration_mode = VOICEVOX_ACCELERATION_MODE_AUTO;
    if (cpu_num_threads > 0) init_opts.cpu_num_threads = cpu_num_threads;

    check(voicevox_synthesizer_new(impl_->onnxruntime, impl_->open_jtalk,
                                   init_opts, &impl_->synthesizer),
          "voicevox_synthesizer_new");

    // 音声モデル読み込み
    VoicevoxVoiceModelFile* model = nullptr;
    check(voicevox_voice_model_file_open(model_path.c_str(), &model),
          "voicevox_voice_model_file_open");

    auto rc = voicevox_synthesizer_load_voice_model(impl_->synthesizer, model);
    voicevox_voice_model_file_delete(model);
    check(rc, "voicevox_synthesizer_load_voice_model");

    spdlog::info("VOICEVOX: Model loaded ({})", model_path);
}

VoicevoxEngine::~VoicevoxEngine() = default;

std::vector<uint8_t> VoicevoxEngine::tts(const std::string& text, uint32_t style_id) {
    auto opts = voicevox_make_default_tts_options();
    uintptr_t wav_length = 0;
    uint8_t* wav = nullptr;

    check(voicevox_synthesizer_tts(impl_->synthesizer, text.c_str(),
                                   style_id, opts, &wav_length, &wav),
          "voicevox_synthesizer_tts");

    std::vector<uint8_t> result(wav, wav + wav_length);
    voicevox_wav_free(wav);
    return result;
}

std::vector<VoicevoxEngine::SpeakerInfo> VoicevoxEngine::get_speakers() const {
    std::vector<SpeakerInfo> result;
    char* json = voicevox_synthesizer_create_metas_json(impl_->synthesizer);
    if (!json) return result;
    std::string metas(json);
    voicevox_json_free(json);

    try {
        auto root = nlohmann::json::parse(metas);
        for (const auto& speaker : root) {
            auto speaker_name = speaker.value("name", std::string{});
            auto styles_it = speaker.find("styles");
            if (styles_it == speaker.end() || !styles_it->is_array()) continue;
            for (const auto& style : *styles_it) {
                // 追加キャラの frame_decode/sing 等の style は TTS には使えないので除外
                auto type = style.value("type", std::string("talk"));
                if (type != "talk") continue;
                result.push_back({
                    speaker_name,
                    style.value("name", std::string{}),
                    style.value("id", uint32_t{0}),
                });
            }
        }
    } catch (const std::exception& e) {
        spdlog::error("Failed to parse metas JSON: {}", e.what());
    }
    return result;
}

void VoicevoxEngine::load_models_from_dir(const std::string& dir) {
    for (auto& entry : std::filesystem::directory_iterator(dir)) {
        if (entry.path().extension() != ".vvm") continue;
        VoicevoxVoiceModelFile* model = nullptr;
        auto rc = voicevox_voice_model_file_open(entry.path().c_str(), &model);
        if (rc != VOICEVOX_RESULT_OK) {
            spdlog::warn("Failed to open model: {}", entry.path().string());
            continue;
        }
        rc = voicevox_synthesizer_load_voice_model(impl_->synthesizer, model);
        voicevox_voice_model_file_delete(model);
        if (rc == VOICEVOX_RESULT_OK) {
            spdlog::info("VOICEVOX: Loaded {}", entry.path().filename().string());
        }
    }
    std::lock_guard lock(impl_->styles_mutex);
    impl_->loaded_styles.reset();
}

bool VoicevoxEngine::has_style(uint32_t style_id) const {
    std::lock_guard lock(impl_->styles_mutex);
    if (!impl_->loaded_styles) {
        std::unordered_set<uint32_t> ids;
        for (const auto& sp : get_speakers()) ids.insert(sp.style_id);
        impl_->loaded_styles = std::move(ids);
    }
    return impl_->loaded_styles->contains(style_id);
}

static std::string modify_audio_query_json(const std::string& json,
                                            float speed, float pitch) {
    std::string result = json;
    auto replace_field = [&](const char* key, float val) {
        auto pos = result.find(key);
        if (pos == std::string::npos) return;
        pos += std::strlen(key);
        auto end = result.find_first_of(",}", pos);
        if (end == std::string::npos) return;
        result.replace(pos, end - pos, std::format("{:.4f}", val));
    };
    replace_field("\"speedScale\":", speed);
    replace_field("\"pitchScale\":", pitch);
    return result;
}

std::vector<int16_t> VoicevoxEngine::synthesize(const std::string& text,
                                                 uint32_t speaker_id,
                                                 const SynthParams& params) {
    bool needs_params = (params.speed_scale != 1.0f || params.pitch_scale != 0.0f);

    std::vector<uint8_t> wav_data;

    if (needs_params) {
        // audio_query → パラメータ書き換え → synthesis
        char* query_json = nullptr;
        check(voicevox_synthesizer_create_audio_query(
                  impl_->synthesizer, text.c_str(), speaker_id, &query_json),
              "voicevox_synthesizer_create_audio_query");

        std::string json(query_json);
        voicevox_json_free(query_json);

        json = modify_audio_query_json(json, params.speed_scale, params.pitch_scale);

        auto opts = voicevox_make_default_synthesis_options();
        uintptr_t wav_length = 0;
        uint8_t* wav = nullptr;
        check(voicevox_synthesizer_synthesis(impl_->synthesizer, json.c_str(),
                                             speaker_id, opts, &wav_length, &wav),
              "voicevox_synthesizer_synthesis");

        wav_data.assign(wav, wav + wav_length);
        voicevox_wav_free(wav);
    } else {
        wav_data = tts(text, speaker_id);
    }

    auto pcm = extract_pcm_from_wav(wav_data.data(), wav_data.size());
    return resample_to_48k_stereo(pcm);
}

} // namespace tts_bot

#else // !ENABLE_VOICEVOX

namespace tts_bot {

struct VoicevoxEngine::Impl {};

VoicevoxEngine::VoicevoxEngine(const std::string&, const std::string&, uint16_t) {
    throw std::runtime_error(
        "VOICEVOX Core is not available. "
        "Rebuild with -DENABLE_VOICEVOX=ON and install VOICEVOX Core.");
}

VoicevoxEngine::~VoicevoxEngine() = default;

std::vector<uint8_t> VoicevoxEngine::tts(const std::string&, uint32_t) {
    throw std::runtime_error("VOICEVOX not available");
}

void VoicevoxEngine::load_models_from_dir(const std::string&) {}
std::vector<VoicevoxEngine::SpeakerInfo> VoicevoxEngine::get_speakers() const { return {}; }
bool VoicevoxEngine::has_style(uint32_t) const { return false; }

std::vector<int16_t> VoicevoxEngine::synthesize(const std::string&, uint32_t, const SynthParams&) {
    throw std::runtime_error("VOICEVOX not available");
}

} // namespace tts_bot

#endif

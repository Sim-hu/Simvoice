#pragma once

#include "tts/interface.hpp"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace tts_bot {

class VoicevoxEngine : public ITtsSynthesizer {
public:
    VoicevoxEngine(const std::string& open_jtalk_dict_dir,
                   const std::string& model_path,
                   uint16_t cpu_num_threads = 0);
    ~VoicevoxEngine();

    VoicevoxEngine(const VoicevoxEngine&) = delete;
    VoicevoxEngine& operator=(const VoicevoxEngine&) = delete;

    std::vector<uint8_t> tts(const std::string& text, uint32_t style_id);
    void load_models_from_dir(const std::string& dir);

    struct SpeakerInfo {
        std::string name;
        std::string style_name;
        uint32_t style_id;
    };
    std::vector<SpeakerInfo> get_speakers() const;
    bool has_style(uint32_t style_id) const;
    std::vector<int16_t> synthesize(const std::string& text,
                                    uint32_t speaker_id,
                                    const SynthParams& params) override;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace tts_bot

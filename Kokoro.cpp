#include "Kokoro.h"
#include "Tokenizer.h"
#include <fstream>
#include <sstream>
#include <regex>
#include <limits>
#include <stdexcept>
#include <cstring>

Kokoro::Kokoro(const std::string& model_path, const std::string& voices_path, const std::string& vocab_path) 
    : env_(ORT_LOGGING_LEVEL_WARNING, "Kokoro")
{
    // Initialize session options
    Ort::SessionOptions session_options;
    session_options.SetIntraOpNumThreads(1);
    session_options.SetGraphOptimizationLevel(GraphOptimizationLevel::ORT_ENABLE_ALL);

    // Load model
#ifdef _WIN32
    std::wstring wmodel_path(model_path.begin(), model_path.end());
    session_ = Ort::Session(env_, wmodel_path.c_str(), session_options);
#else
    session_ = Ort::Session(env_, model_path.c_str(), session_options);
#endif

    // Resolve the model schema once. Speed type is independent of the token name.
    Ort::AllocatorWithDefaultOptions allocator;
    output_name_ = session_.GetOutputNameAllocated(0, allocator).get();
    for (size_t i = 0; i < session_.GetInputCount(); ++i) {
        const std::string name = session_.GetInputNameAllocated(i, allocator).get();
        if (name == "input_ids") token_input_ = "input_ids";
        if (name == "speed") {
            integer_speed_ = session_.GetInputTypeInfo(i).GetTensorTypeAndShapeInfo().GetElementType()
                             == ONNX_TENSOR_ELEMENT_DATA_TYPE_INT32;
        }
    }

    // Load voices
    load_voices(voices_path);

    // Load vocab
    std::map<std::string, int> vocab;
    std::ifstream in(vocab_path);
    if (in.is_open()) {
        std::string line;
        while (std::getline(in, line)) {
            // Expected format: token<TAB>id
            size_t tab = line.find('\t');
            if (tab != std::string::npos) {
                std::string token = line.substr(0, tab);
                std::string id_str = line.substr(tab + 1);
                // Unescape token if needed (\n, \r, \t)
                size_t pos = 0;
                while((pos = token.find("\\n", pos)) != std::string::npos) { token.replace(pos, 2, "\n"); pos += 1; }
                pos = 0;
                while((pos = token.find("\\r", pos)) != std::string::npos) { token.replace(pos, 2, "\r"); pos += 1; }
                pos = 0;
                while((pos = token.find("\\t", pos)) != std::string::npos) { token.replace(pos, 2, "\t"); pos += 1; }
                
                try {
                    vocab[token] = std::stoi(id_str);
                } catch (...) {}
            }
        }
        std::cout << "Loaded " << vocab.size() << " tokens from " << vocab_path << std::endl;
    } else {
        std::cerr << "Warning: Failed to open vocab file: " << vocab_path << ". Tokenizer will produce empty output." << std::endl;
    }

    // Initialize Tokenizer
    tokenizer_ = std::make_unique<Tokenizer>(TokenizerConfig{}, vocab);
}

Kokoro::~Kokoro() {
    // Resources cleaned up by wrappers
}

void Kokoro::load_voices(const std::string& voices_path) {
    std::ifstream in(voices_path, std::ios::binary);
    if (!in.is_open()) {
        std::cerr << "Failed to open voices file: " << voices_path << std::endl;
        return;
    }

    char magic[4];
    in.read(magic, 4);
    if (std::strncmp(magic, "VOIC", 4) != 0) {
        std::cerr << "Invalid voices file format (Magic header mismatch). Expected 'VOIC'." << std::endl;
        std::cerr << "Please run scripts/export_voices.py to convert voices.npy to voices.bin" << std::endl;
        return;
    }

    uint32_t version;
    in.read(reinterpret_cast<char*>(&version), 4);
    if (version != 1) {
        std::cerr << "Unsupported voices file version: " << version << std::endl;
        return;
    }

    uint32_t num_voices;
    in.read(reinterpret_cast<char*>(&num_voices), 4);

    for (uint32_t i = 0; i < num_voices; ++i) {
        uint32_t name_len;
        in.read(reinterpret_cast<char*>(&name_len), 4);
        
        std::string name(name_len, '\0');
        in.read(&name[0], name_len);
        
        uint32_t dim;
        in.read(reinterpret_cast<char*>(&dim), 4);
        
        std::vector<float> style(dim);
        in.read(reinterpret_cast<char*>(style.data()), dim * sizeof(float));
        
        voices_[name] = std::move(style);
    }
    
    std::cout << "Loaded " << voices_.size() << " voices from " << voices_path << std::endl;
}

std::vector<float> Kokoro::get_voice_style(const std::string& name) {
    return lookup_voice(name);
}

const std::vector<float>& Kokoro::lookup_voice(const std::string& name) const {
    auto it = voices_.find(name);
    if (it != voices_.end()) return it->second;
    std::cerr << "Voice " << name << " not found. Using default." << std::endl;
    if (!voices_.empty()) return voices_.begin()->second;
    static const std::vector<float> silence(256, 0.0f);
    return silence;
}

std::vector<std::string> Kokoro::get_voice_names() const {
    std::vector<std::string> names;
    names.reserve(voices_.size());
    for (const auto& kv : voices_) {
        names.push_back(kv.first);
    }
    return names;
}

bool Kokoro::has_voice(const std::string& name) const {
    return voices_.find(name) != voices_.end();
}

std::vector<std::string> Kokoro::_split_phonemes(const std::string& phonemes) {
    std::vector<std::string> batches;
    static const std::regex re("([.,!?;])");
    std::sregex_token_iterator it(phonemes.begin(), phonemes.end(), re, {-1, 0}); // -1 for non-match, 0 for match
    std::sregex_token_iterator end;

    std::string current_batch;
    
    for (; it != end; ++it) {
        std::string part = *it;
        // Removing leading/trailing whitespace
        static const std::regex whitespace("^\\s+|\\s+$");
        part = std::regex_replace(part, whitespace, "");
        
        if (part.empty()) continue;

        if (current_batch.length() + part.length() + 1 >= MAX_PHONEME_LENGTH) {
            batches.push_back(current_batch);
            current_batch = part;
        } else {
             if (std::string(".,!?;").find(part) != std::string::npos) {
                current_batch += part;
             } else {
                if (!current_batch.empty()) current_batch += " ";
                current_batch += part;
             }
        }
    }
    if (!current_batch.empty()) {
        batches.push_back(current_batch);
    }
    return batches;
}

std::pair<std::vector<float>, int> Kokoro::_create_audio(
    const std::string& phonemes,
    const std::vector<float>& voice,
    float speed
) {
    std::string truncated_phonemes = phonemes;
    if (phonemes.length() > MAX_PHONEME_LENGTH) {
        truncated_phonemes = phonemes.substr(0, MAX_PHONEME_LENGTH);
    }

    std::vector<int> tokens_raw = tokenizer_->tokenize(truncated_phonemes);
    
    // Zero padding at both ends.
    std::vector<int64_t> tokens(tokens_raw.size() + 2, 0);
    std::copy(tokens_raw.begin(), tokens_raw.end(), tokens.begin() + 1);
    const int64_t input_shape[] = {1, static_cast<int64_t>(tokens.size())};

    // Prepare voice style
    // Voice loaded from npy is a stack of styles indexed by token length (MAX_PHONEME_LENGTH x STYLE_DIM)    
    const int STYLE_DIM = 256;
    std::vector<float> selected_style;
    if (voice.size() > STYLE_DIM) {
         size_t index = tokens_raw.size();
         if (index * STYLE_DIM + STYLE_DIM <= voice.size()) {
             auto start = voice.begin() + index * STYLE_DIM;
             selected_style.assign(start, start + STYLE_DIM);
         } else {
             // Fallback or error
             std::cerr << "Warning: Style index out of bounds. Using first style." << std::endl;
             selected_style.assign(voice.begin(), voice.begin() + STYLE_DIM);
         }
    } else {
        selected_style = voice;
    }

    const int64_t style_shape[] = {1, static_cast<int64_t>(selected_style.size())};
    const int64_t speed_shape[] = {1};
    const char* inputs[] = {token_input_, "style", "speed"};
    const char* outputs[] = {output_name_.c_str()};
    auto memory = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);
    if (!std::isfinite(speed) || speed <= 0 ||
        (integer_speed_ && static_cast<double>(speed) > std::numeric_limits<int32_t>::max())) {
        throw std::invalid_argument("Invalid speech speed");
    }
    int32_t speed_int = integer_speed_ ? std::max<int32_t>(1, static_cast<int32_t>(speed)) : 0;
    Ort::Value tensors[] = {
        Ort::Value::CreateTensor<int64_t>(memory, tokens.data(), tokens.size(), input_shape, 2),
        Ort::Value::CreateTensor<float>(memory, selected_style.data(), selected_style.size(), style_shape, 2),
        integer_speed_ ? Ort::Value::CreateTensor<int32_t>(memory, &speed_int, 1, speed_shape, 1)
                       : Ort::Value::CreateTensor<float>(memory, &speed, 1, speed_shape, 1)
    };
    auto output_tensors = session_.Run(Ort::RunOptions{nullptr}, inputs, tensors, 3, outputs, 1);

    float* floatarr = output_tensors[0].GetTensorMutableData<float>();
    size_t output_len = output_tensors[0].GetTensorTypeAndShapeInfo().GetElementCount();
    
    std::vector<float> audio(floatarr, floatarr + output_len);
    return {std::move(audio), SAMPLE_RATE};
}

std::pair<std::vector<float>, int> Kokoro::create(
    const std::string& text,
    const std::vector<float>& voice_style,
    float speed,
    bool is_phonemes,
    bool trim
) {
    std::string phonemes = text;
    if (!is_phonemes) {
        phonemes = tokenizer_->phonemize(text);
    }
    
    auto batched_phonemes = _split_phonemes(phonemes);
    std::vector<float> full_audio;
    
    // Trimming was a no-op. Avoid copying the waveform for a single subtitle.
    (void)trim;
    if (batched_phonemes.size() == 1) {
        return _create_audio(batched_phonemes.front(), voice_style, speed);
    }
    for (const auto& batch : batched_phonemes) {
        auto audio_part = _create_audio(batch, voice_style, speed).first;
        full_audio.insert(full_audio.end(), audio_part.begin(), audio_part.end());
    }
    
    return {std::move(full_audio), SAMPLE_RATE};
}

std::pair<std::vector<float>, int> Kokoro::create(
    const std::string& text,
    const std::string& voice_name,
    float speed,
    bool is_phonemes,
    bool trim
) {
    return create(text, lookup_voice(voice_name), speed, is_phonemes, trim);
}

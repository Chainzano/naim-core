#include <whisper.h>

#include <httplib.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cerrno>
#include <condition_variable>
#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <mutex>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include <unistd.h>
#include <sys/wait.h>

namespace {

struct Config {
  std::string host = "0.0.0.0";
  int port = 8080;
  std::string model_path;
  std::string tmp_dir = "/tmp/naim-voice-module";
  std::string wake_phrase = "Hey Naim";
  std::string ffmpeg_bin = "ffmpeg";
  std::string language = "auto";
  std::string plane_name;
  std::string instance_name;
  std::string node_name;
  std::string runtime_status_path;
  int threads = std::max(1u, std::thread::hardware_concurrency());
  int max_body_bytes = 16 * 1024 * 1024;
  int beam_size = 5;
  int best_of = 5;
  int max_len = 0;
  bool split_on_word = true;
  bool no_context = true;
  bool suppress_blank = true;
  bool translate = false;
  float temperature = 0.0f;
  float entropy_threshold = 2.4f;
  float log_prob_threshold = -1.0f;
  float no_speech_threshold = 0.35f;
  float min_rms = 0.0002f;
  std::string initial_prompt;
};

struct AudioPcm {
  std::vector<float> samples;
  int sample_rate = 16000;
};

struct TranscriptionOptions {
  int beam_size = 5;
  int best_of = 5;
  int max_len = 0;
  bool split_on_word = true;
  bool no_context = true;
  bool suppress_blank = true;
  float temperature = 0.0f;
  float entropy_threshold = 2.4f;
  float log_prob_threshold = -1.0f;
  float no_speech_threshold = 0.35f;
  std::string initial_prompt;
};

struct TranscriptionSegment {
  std::string text;
  int start_ms = 0;
  int end_ms = 0;
  float confidence = 0.0f;
};

struct TranscriptionResult {
  std::string text;
  float confidence = 0.0f;
  std::vector<TranscriptionSegment> segments;
};

struct LanguageDetectionResult {
  std::string language;
  float confidence = 0.0f;
};

std::atomic<uint64_t> g_request_seq{0};
std::mutex g_whisper_mutex;

std::string getenv_string(const char *name, const std::string &fallback = "") {
  const char *value = std::getenv(name);
  if (!value || !*value) {
    return fallback;
  }
  return value;
}

std::string lowercase_copy(const std::string &value);
std::string trim_copy(std::string value);

int getenv_int(const char *name, int fallback) {
  const std::string value = getenv_string(name);
  if (value.empty()) {
    return fallback;
  }
  try {
    return std::stoi(value);
  } catch (...) {
    return fallback;
  }
}

float getenv_float(const char *name, float fallback) {
  const std::string value = getenv_string(name);
  if (value.empty()) {
    return fallback;
  }
  try {
    return std::stof(value);
  } catch (...) {
    return fallback;
  }
}

bool getenv_bool(const char *name, bool fallback) {
  std::string value = getenv_string(name);
  std::transform(value.begin(), value.end(), value.begin(), [](unsigned char c) {
    return static_cast<char>(std::tolower(c));
  });
  if (value == "1" || value == "true" || value == "yes" || value == "on") {
    return true;
  }
  if (value == "0" || value == "false" || value == "no" || value == "off") {
    return false;
  }
  return fallback;
}

Config load_config() {
  Config config;
  config.host = getenv_string("HOST", config.host);
  config.port = getenv_int("PORT", getenv_int("NAIM_VOICE_MODULE_PORT", config.port));
  config.model_path = getenv_string("WHISPER_MODEL_PATH");
  config.tmp_dir = getenv_string("VOICE_ASR_TMP_DIR", getenv_string("NAIM_VOICE_MODULE_TMP_DIR", config.tmp_dir));
  config.wake_phrase = getenv_string("VOICE_LISTENER_WAKE_PHRASE", getenv_string("NAIM_VOICE_LISTENER_WAKE_PHRASE", config.wake_phrase));
  config.ffmpeg_bin = getenv_string("VOICE_ASR_FFMPEG_BIN", config.ffmpeg_bin);
  config.language = getenv_string("VOICE_ASR_LANGUAGE", config.language);
  config.plane_name = getenv_string("NAIM_PLANE_NAME");
  config.instance_name = getenv_string("NAIM_INSTANCE_NAME");
  config.node_name = getenv_string("NAIM_NODE_NAME");
  config.runtime_status_path = getenv_string("NAIM_VOICE_MODULE_RUNTIME_STATUS_PATH");
  config.threads = getenv_int("VOICE_ASR_THREADS", config.threads);
  config.max_body_bytes = getenv_int("VOICE_BODY_LIMIT_BYTES", config.max_body_bytes);
  config.translate = getenv_bool("VOICE_ASR_TRANSLATE", config.translate);
  config.beam_size = std::max(1, getenv_int("VOICE_ASR_BEAM_SIZE", config.beam_size));
  config.best_of = std::max(1, getenv_int("VOICE_ASR_BEST_OF", config.best_of));
  config.max_len = std::max(0, getenv_int("VOICE_ASR_MAX_LEN", config.max_len));
  config.split_on_word = getenv_bool("VOICE_ASR_SPLIT_ON_WORD", config.split_on_word);
  config.no_context = getenv_bool("VOICE_ASR_NO_CONTEXT", config.no_context);
  config.suppress_blank = getenv_bool("VOICE_ASR_SUPPRESS_BLANK", config.suppress_blank);
  config.temperature = getenv_float("VOICE_ASR_TEMPERATURE", config.temperature);
  config.entropy_threshold = getenv_float("VOICE_ASR_ENTROPY_THRESHOLD", config.entropy_threshold);
  config.log_prob_threshold = getenv_float("VOICE_ASR_LOG_PROB_THRESHOLD", config.log_prob_threshold);
  config.no_speech_threshold = getenv_float("VOICE_ASR_NO_SPEECH_THRESHOLD", config.no_speech_threshold);
  config.min_rms = getenv_float("VOICE_ASR_MIN_RMS", config.min_rms);
  config.initial_prompt = getenv_string("VOICE_ASR_INITIAL_PROMPT", config.initial_prompt);
  return config;
}

std::string json_escape(const std::string &input) {
  std::ostringstream out;
  for (char c : input) {
    switch (c) {
      case '\\': out << "\\\\"; break;
      case '"': out << "\\\""; break;
      case '\b': out << "\\b"; break;
      case '\f': out << "\\f"; break;
      case '\n': out << "\\n"; break;
      case '\r': out << "\\r"; break;
      case '\t': out << "\\t"; break;
      default:
        if (static_cast<unsigned char>(c) < 0x20) {
          out << "\\u" << std::hex << std::setw(4) << std::setfill('0') << static_cast<int>(c);
        } else {
          out << c;
        }
    }
  }
  return out.str();
}

std::string make_json_error(const std::string &message) {
  return "{\"error\":\"" + json_escape(message) + "\"}";
}

void write_runtime_status(const Config &config, const std::string &phase, bool ready) {
  if (config.runtime_status_path.empty()) {
    return;
  }
  const std::filesystem::path status_path(config.runtime_status_path);
  if (status_path.has_parent_path()) {
    std::filesystem::create_directories(status_path.parent_path());
  }
  std::ofstream out(status_path, std::ios::binary | std::ios::trunc);
  if (!out) {
    std::cerr << "failed to write voice-module runtime status: "
              << status_path.string() << "\n";
    return;
  }
  const int pid = static_cast<int>(getpid());
  out << "{\n"
      << "  \"plane_name\": \"" << json_escape(config.plane_name) << "\",\n"
      << "  \"instance_name\": \"" << json_escape(config.instance_name) << "\",\n"
      << "  \"instance_role\": \"voice-module\",\n"
      << "  \"node_name\": \"" << json_escape(config.node_name) << "\",\n"
      << "  \"runtime_backend\": \"whisper.cpp\",\n"
      << "  \"runtime_phase\": \"" << json_escape(phase) << "\",\n"
      << "  \"model_path\": \"" << json_escape(config.model_path) << "\",\n"
      << "  \"runtime_pid\": " << pid << ",\n"
      << "  \"engine_pid\": " << pid << ",\n"
      << "  \"ready\": " << (ready ? "true" : "false") << ",\n"
      << "  \"launch_ready\": " << (ready ? "true" : "false") << ",\n"
      << "  \"inference_ready\": " << (ready ? "true" : "false") << ",\n"
      << "  \"active_model_ready\": " << (ready ? "true" : "false") << "\n"
      << "}\n";
}

std::string request_id() {
  const auto now = std::chrono::duration_cast<std::chrono::milliseconds>(
    std::chrono::system_clock::now().time_since_epoch()
  ).count();
  return "asr_" + std::to_string(now) + "_" + std::to_string(++g_request_seq);
}

std::optional<std::string> content_type_boundary(const std::string &content_type) {
  const std::string marker = "boundary=";
  const auto index = content_type.find(marker);
  if (index == std::string::npos) {
    return std::nullopt;
  }
  std::string boundary = content_type.substr(index + marker.size());
  if (!boundary.empty() && boundary.front() == '"') {
    const auto end = boundary.find('"', 1);
    if (end != std::string::npos) {
      boundary = boundary.substr(1, end - 1);
    }
  } else {
    const auto end = boundary.find(';');
    if (end != std::string::npos) {
      boundary = boundary.substr(0, end);
    }
  }
  return boundary.empty() ? std::nullopt : std::optional<std::string>(boundary);
}

std::string extract_multipart_audio(const std::string &body, const std::string &content_type) {
  const auto boundary_opt = content_type_boundary(content_type);
  if (!boundary_opt) {
    return body;
  }

  const std::string delimiter = "--" + *boundary_opt;
  size_t cursor = 0;
  while (true) {
    const auto begin = body.find(delimiter, cursor);
    if (begin == std::string::npos) {
      break;
    }
    const auto part_begin = begin + delimiter.size();
    if (body.compare(part_begin, 2, "--") == 0) {
      break;
    }
    const auto header_begin = body.compare(part_begin, 2, "\r\n") == 0 ? part_begin + 2 : part_begin;
    const auto header_end = body.find("\r\n\r\n", header_begin);
    if (header_end == std::string::npos) {
      break;
    }
    const std::string headers = body.substr(header_begin, header_end - header_begin);
    const auto data_begin = header_end + 4;
    auto next = body.find(delimiter, data_begin);
    if (next == std::string::npos) {
      next = body.size();
    }
    auto data_end = next;
    if (data_end >= 2 && body.compare(data_end - 2, 2, "\r\n") == 0) {
      data_end -= 2;
    }
    const bool is_audio_field =
      headers.find("name=\"file\"") != std::string::npos ||
      headers.find("name=\"audio\"") != std::string::npos;
    if (is_audio_field) {
      return body.substr(data_begin, data_end - data_begin);
    }
    cursor = next;
  }

  throw std::runtime_error("multipart payload does not contain file or audio field");
}

std::string extract_request_audio(const httplib::Request &req) {
  for (const auto *field_name : {"file", "audio"}) {
    if (req.form.has_file(field_name)) {
      return req.form.get_file(field_name).content;
    }
  }

  const std::string content_type = req.get_header_value("Content-Type");
  return extract_multipart_audio(req.body, content_type);
}

std::string normalize_language_hint(std::string value) {
  value = lowercase_copy(trim_copy(value));
  if (value == "russian" || value == "русский") {
    return "ru";
  }
  if (value == "english") {
    return "en";
  }
  if (value == "auto") {
    return {};
  }
  if (value.size() >= 2 && value.size() <= 8 &&
      std::all_of(value.begin(), value.end(), [](unsigned char ch) {
        return std::isalnum(ch) || ch == '-' || ch == '_';
      })) {
    return value;
  }
  return {};
}

std::string request_language_hint(const httplib::Request &req) {
  for (const auto *name : {"language", "preferred_language", "preferredLanguage"}) {
    if (req.has_param(name)) {
      const auto normalized = normalize_language_hint(req.get_param_value(name));
      if (!normalized.empty()) {
        return normalized;
      }
    }
    if (req.form.has_field(name)) {
      const auto normalized = normalize_language_hint(req.form.get_field(name));
      if (!normalized.empty()) {
        return normalized;
      }
    }
  }
  for (const auto *name : {"x-naim-voice-language", "x-maglev-voice-language"}) {
    const auto normalized = normalize_language_hint(req.get_header_value(name));
    if (!normalized.empty()) {
      return normalized;
    }
  }
  return {};
}

std::optional<std::string> request_field(const httplib::Request &req, std::initializer_list<const char *> names) {
  for (const auto *name : names) {
    if (req.has_param(name)) {
      const auto value = trim_copy(req.get_param_value(name));
      if (!value.empty()) {
        return value;
      }
    }
    if (req.form.has_field(name)) {
      const auto value = trim_copy(req.form.get_field(name));
      if (!value.empty()) {
        return value;
      }
    }
  }
  return std::nullopt;
}

int parse_request_int(const httplib::Request &req, std::initializer_list<const char *> names, int fallback, int min_value, int max_value) {
  const auto value = request_field(req, names);
  if (!value.has_value()) {
    return fallback;
  }
  try {
    return std::clamp(std::stoi(*value), min_value, max_value);
  } catch (...) {
    return fallback;
  }
}

float parse_request_float(const httplib::Request &req, std::initializer_list<const char *> names, float fallback, float min_value, float max_value) {
  const auto value = request_field(req, names);
  if (!value.has_value()) {
    return fallback;
  }
  try {
    return std::clamp(std::stof(*value), min_value, max_value);
  } catch (...) {
    return fallback;
  }
}

bool parse_request_bool(const httplib::Request &req, std::initializer_list<const char *> names, bool fallback) {
  const auto value = request_field(req, names);
  if (!value.has_value()) {
    return fallback;
  }
  const auto lowered = lowercase_copy(trim_copy(*value));
  if (lowered == "1" || lowered == "true" || lowered == "yes" || lowered == "on") {
    return true;
  }
  if (lowered == "0" || lowered == "false" || lowered == "no" || lowered == "off") {
    return false;
  }
  return fallback;
}

TranscriptionOptions request_transcription_options(const httplib::Request &req, const Config &config) {
  TranscriptionOptions options;
  options.beam_size = parse_request_int(req, {"beam_size", "beamSize"}, config.beam_size, 1, 16);
  options.best_of = parse_request_int(req, {"best_of", "bestOf"}, config.best_of, 1, 16);
  options.max_len = parse_request_int(req, {"max_len", "maxLen"}, config.max_len, 0, 256);
  options.split_on_word = parse_request_bool(req, {"split_on_word", "splitOnWord"}, config.split_on_word);
  options.no_context = parse_request_bool(
    req,
    {"no_context", "noContext", "condition_on_previous_text", "conditionOnPreviousText"},
    config.no_context);
  if (const auto condition = request_field(req, {"condition_on_previous_text", "conditionOnPreviousText"}); condition.has_value()) {
    options.no_context = !parse_request_bool(req, {"condition_on_previous_text", "conditionOnPreviousText"}, !config.no_context);
  }
  options.suppress_blank = parse_request_bool(req, {"suppress_blank", "suppressBlank"}, config.suppress_blank);
  options.temperature = parse_request_float(req, {"temperature"}, config.temperature, 0.0f, 1.0f);
  options.entropy_threshold = parse_request_float(req, {"entropy_threshold", "entropyThreshold"}, config.entropy_threshold, 0.0f, 10.0f);
  options.log_prob_threshold = parse_request_float(req, {"log_prob_threshold", "logProbThreshold"}, config.log_prob_threshold, -10.0f, 0.0f);
  options.no_speech_threshold = parse_request_float(req, {"no_speech_threshold", "noSpeechThreshold"}, config.no_speech_threshold, 0.0f, 1.0f);
  options.initial_prompt = config.initial_prompt;
  if (const auto prompt = request_field(req, {"initial_prompt", "initialPrompt", "asr_prompt", "asrPrompt"}); prompt.has_value()) {
    options.initial_prompt = *prompt;
  }
  if (const auto hints = request_field(req, {"speech_hints", "speechHints"}); hints.has_value()) {
    options.initial_prompt = trim_copy(options.initial_prompt.empty() ? *hints : options.initial_prompt + ". " + *hints);
  }
  return options;
}

std::filesystem::path write_temp_file(const Config &config, const std::string &prefix, const std::string &data) {
  std::filesystem::create_directories(config.tmp_dir);
  const auto path = std::filesystem::path(config.tmp_dir) / (prefix + "-" + request_id());
  std::ofstream out(path, std::ios::binary);
  if (!out) {
    throw std::runtime_error("failed to create temporary file");
  }
  out.write(data.data(), static_cast<std::streamsize>(data.size()));
  return path;
}

class TempFile {
 public:
  explicit TempFile(std::filesystem::path path) : path_(std::move(path)) {}
  ~TempFile() {
    if (!path_.empty()) {
      std::error_code ec;
      std::filesystem::remove(path_, ec);
    }
  }
  const std::filesystem::path &path() const { return path_; }

 private:
  std::filesystem::path path_;
};

AudioPcm read_wav_pcm16_mono_16k(const std::filesystem::path &path) {
  std::ifstream in(path, std::ios::binary);
  if (!in) {
    throw std::runtime_error("failed to open converted wav");
  }
  std::string bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  if (bytes.size() < 44 || bytes.compare(0, 4, "RIFF") != 0 || bytes.compare(8, 4, "WAVE") != 0) {
    throw std::runtime_error("converted audio is not a WAV file");
  }

  size_t offset = 12;
  uint16_t audio_format = 0;
  uint16_t channels = 0;
  uint32_t sample_rate = 0;
  uint16_t bits_per_sample = 0;
  size_t data_offset = 0;
  uint32_t data_size = 0;

  while (offset + 8 <= bytes.size()) {
    const std::string chunk_id = bytes.substr(offset, 4);
    const uint32_t chunk_size =
      static_cast<unsigned char>(bytes[offset + 4]) |
      (static_cast<unsigned char>(bytes[offset + 5]) << 8) |
      (static_cast<unsigned char>(bytes[offset + 6]) << 16) |
      (static_cast<unsigned char>(bytes[offset + 7]) << 24);
    offset += 8;
    if (offset + chunk_size > bytes.size()) {
      break;
    }
    if (chunk_id == "fmt " && chunk_size >= 16) {
      audio_format = static_cast<unsigned char>(bytes[offset]) |
        (static_cast<unsigned char>(bytes[offset + 1]) << 8);
      channels = static_cast<unsigned char>(bytes[offset + 2]) |
        (static_cast<unsigned char>(bytes[offset + 3]) << 8);
      sample_rate = static_cast<unsigned char>(bytes[offset + 4]) |
        (static_cast<unsigned char>(bytes[offset + 5]) << 8) |
        (static_cast<unsigned char>(bytes[offset + 6]) << 16) |
        (static_cast<unsigned char>(bytes[offset + 7]) << 24);
      bits_per_sample = static_cast<unsigned char>(bytes[offset + 14]) |
        (static_cast<unsigned char>(bytes[offset + 15]) << 8);
    } else if (chunk_id == "data") {
      data_offset = offset;
      data_size = chunk_size;
    }
    offset += chunk_size + (chunk_size % 2);
  }

  if (audio_format != 1 || channels != 1 || sample_rate != 16000 || bits_per_sample != 16 || data_offset == 0) {
    throw std::runtime_error("converted WAV must be mono 16 kHz PCM16");
  }

  AudioPcm audio;
  audio.samples.reserve(data_size / 2);
  for (size_t i = data_offset; i + 1 < data_offset + data_size; i += 2) {
    const int16_t sample = static_cast<int16_t>(
      static_cast<unsigned char>(bytes[i]) |
      (static_cast<unsigned char>(bytes[i + 1]) << 8)
    );
    audio.samples.push_back(static_cast<float>(sample) / 32768.0f);
  }
  return audio;
}

AudioPcm decode_audio_to_pcm(const Config &config, const std::string &audio_bytes) {
  auto input_path = write_temp_file(config, "input", audio_bytes);
  TempFile input_file(input_path);
  auto output_path = std::filesystem::path(config.tmp_dir) / ("pcm-" + request_id() + ".wav");
  TempFile output_file(output_path);

  const pid_t pid = fork();
  if (pid < 0) {
    throw std::runtime_error("failed to fork ffmpeg audio conversion");
  }
  if (pid == 0) {
    execlp(
      config.ffmpeg_bin.c_str(),
      config.ffmpeg_bin.c_str(),
      "-hide_banner",
      "-loglevel",
      "error",
      "-y",
      "-i",
      input_file.path().c_str(),
      "-ar",
      "16000",
      "-ac",
      "1",
      "-c:a",
      "pcm_s16le",
      output_file.path().c_str(),
      static_cast<char *>(nullptr));
    _exit(127);
  }
  int status = 0;
  while (waitpid(pid, &status, 0) < 0) {
    if (errno != EINTR) {
      throw std::runtime_error("failed to wait for ffmpeg audio conversion");
    }
  }
  if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
    throw std::runtime_error("ffmpeg audio conversion failed");
  }
  return read_wav_pcm16_mono_16k(output_file.path());
}

AudioPcm decode_pcm_s16le_mono_16k(const std::string &audio_bytes) {
  if (audio_bytes.empty()) {
    throw std::runtime_error("empty PCM payload");
  }
  if ((audio_bytes.size() % 2) != 0) {
    throw std::runtime_error("PCM S16LE payload ends with a partial sample");
  }
  AudioPcm audio;
  audio.samples.reserve(audio_bytes.size() / 2);
  for (std::size_t offset = 0; offset < audio_bytes.size(); offset += 2) {
    const auto low = static_cast<std::uint16_t>(
      static_cast<unsigned char>(audio_bytes[offset]));
    const auto high = static_cast<std::uint16_t>(
      static_cast<unsigned char>(audio_bytes[offset + 1])) << 8;
    const auto sample = static_cast<std::int16_t>(low | high);
    audio.samples.push_back(static_cast<float>(sample) / 32768.0f);
  }
  return audio;
}

bool request_contains_pcm_s16le(const httplib::Request &req) {
  const auto content_type = lowercase_copy(req.get_header_value("Content-Type"));
  return content_type.find("audio/pcm") != std::string::npos ||
    content_type.find("audio/x-pcm") != std::string::npos ||
    content_type.find("pcm_s16le") != std::string::npos ||
    content_type.find("pcm-s16le") != std::string::npos;
}

void validate_pcm_request_format(const httplib::Request &req) {
  const auto sample_rate = parse_request_int(
    req, {"sample_rate", "sampleRate"},
    parse_request_int(req, {"rate"}, 16000, 1, 384000), 1, 384000);
  const auto channels = parse_request_int(req, {"channels"}, 1, 1, 32);
  const auto encoding = lowercase_copy(trim_copy(
    req.get_header_value("X-Maglev-Pcm-Encoding")));
  if (sample_rate != 16000 || channels != 1) {
    throw std::runtime_error("voice PCM input must be mono 16 kHz");
  }
  if (!encoding.empty() && encoding != "pcm_s16le" && encoding != "pcm-s16le" &&
      encoding != "s16le") {
    throw std::runtime_error("voice PCM input must use signed 16-bit little-endian samples");
  }
}

float pcm_rms(const AudioPcm &audio) {
  if (audio.samples.empty()) {
    return 0.0f;
  }
  double sum = 0.0;
  for (const auto sample : audio.samples) {
    sum += static_cast<double>(sample) * static_cast<double>(sample);
  }
  return static_cast<float>(std::sqrt(sum / static_cast<double>(audio.samples.size())));
}

LanguageDetectionResult detect_spoken_language(
  whisper_context *ctx,
  const Config &config,
  const AudioPcm &audio
) {
  LanguageDetectionResult result;
  std::lock_guard<std::mutex> lock(g_whisper_mutex);
  if (whisper_pcm_to_mel(
        ctx,
        audio.samples.data(),
        static_cast<int>(audio.samples.size()),
        config.threads) != 0) {
    return result;
  }
  std::vector<float> probabilities(static_cast<std::size_t>(whisper_lang_max_id() + 1), 0.0f);
  const int language_id = whisper_lang_auto_detect(ctx, 0, config.threads, probabilities.data());
  if (language_id < 0 || static_cast<std::size_t>(language_id) >= probabilities.size()) {
    return result;
  }
  const char *language = whisper_lang_str(language_id);
  if (!language || !*language) {
    return result;
  }
  result.language = language;
  result.confidence = probabilities[static_cast<std::size_t>(language_id)];
  return result;
}

TranscriptionResult transcribe(
  whisper_context *ctx,
  const Config &config,
  const AudioPcm &audio,
  const std::string &language_hint,
  const TranscriptionOptions &options
) {
  whisper_full_params params = whisper_full_default_params(
    options.beam_size > 1 ? WHISPER_SAMPLING_BEAM_SEARCH : WHISPER_SAMPLING_GREEDY);
  params.n_threads = config.threads;
  params.translate = config.translate;
  params.print_progress = false;
  params.print_realtime = false;
  params.print_timestamps = false;
  params.print_special = false;
  params.no_context = options.no_context;
  params.single_segment = false;
  params.temperature = options.temperature;
  params.entropy_thold = options.entropy_threshold;
  params.logprob_thold = options.log_prob_threshold;
  params.no_speech_thold = options.no_speech_threshold;
  params.suppress_blank = options.suppress_blank;
  params.greedy.best_of = options.best_of;
  params.beam_search.beam_size = options.beam_size;
  if (options.max_len > 0) {
    params.max_len = options.max_len;
    params.split_on_word = options.split_on_word;
  }
  if (!options.initial_prompt.empty()) {
    params.initial_prompt = options.initial_prompt.c_str();
  }
  const auto effective_language = language_hint.empty() ? config.language : language_hint;
  if (effective_language != "auto") {
    params.language = effective_language.c_str();
  }

  std::lock_guard<std::mutex> lock(g_whisper_mutex);
  const int rc = whisper_full(ctx, params, audio.samples.data(), static_cast<int>(audio.samples.size()));
  if (rc != 0) {
    throw std::runtime_error("whisper inference failed");
  }

  TranscriptionResult result;
  double weighted_confidence = 0.0;
  std::size_t confidence_weight = 0;
  const int segment_count = whisper_full_n_segments(ctx);
  for (int i = 0; i < segment_count; ++i) {
    const char *segment = whisper_full_get_segment_text(ctx, i);
    if (segment) {
      const auto cleaned_segment = trim_copy(segment);
      if (!cleaned_segment.empty()) {
        if (!result.text.empty()) {
          result.text += " ";
        }
        result.text += cleaned_segment;
        double probability_sum = 0.0;
        std::size_t probability_weight = 0;
        const int token_count = whisper_full_n_tokens(ctx, i);
        for (int token_index = 0; token_index < token_count; ++token_index) {
          if (whisper_full_get_token_id(ctx, i, token_index) >= whisper_token_eot(ctx)) {
            continue;
          }
          const float probability = whisper_full_get_token_p(ctx, i, token_index);
          if (std::isfinite(probability)) {
            const char *token_text = whisper_full_get_token_text(ctx, i, token_index);
            const std::size_t token_weight = token_text
                ? std::max<std::size_t>(1, std::strlen(token_text))
                : 1;
            probability_sum += std::clamp(static_cast<double>(probability), 0.0, 1.0) * token_weight;
            probability_weight += token_weight;
          }
        }
        const float confidence = probability_weight > 0
            ? static_cast<float>(probability_sum / probability_weight)
            : 0.0f;
        result.segments.push_back(TranscriptionSegment{
            cleaned_segment,
            static_cast<int>(whisper_full_get_segment_t0(ctx, i) * 10),
            static_cast<int>(whisper_full_get_segment_t1(ctx, i) * 10),
            confidence,
        });
        weighted_confidence += static_cast<double>(confidence) * cleaned_segment.size();
        confidence_weight += cleaned_segment.size();
      }
    }
  }
  while (!result.text.empty() && std::isspace(static_cast<unsigned char>(result.text.front()))) {
    result.text.erase(result.text.begin());
  }
  while (!result.text.empty() && std::isspace(static_cast<unsigned char>(result.text.back()))) {
    result.text.pop_back();
  }
  result.confidence = confidence_weight > 0
      ? static_cast<float>(weighted_confidence / confidence_weight)
      : 0.0f;
  return result;
}

std::string lowercase_copy(const std::string &value) {
  std::string out = value;
  std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) {
    return static_cast<char>(std::tolower(c));
  });
  return out;
}

std::string trim_copy(std::string value) {
  while (!value.empty() && std::isspace(static_cast<unsigned char>(value.front()))) {
    value.erase(value.begin());
  }
  while (!value.empty() && std::isspace(static_cast<unsigned char>(value.back()))) {
    value.pop_back();
  }
  return value;
}

std::string strip_configured_wake_phrase(
  const std::string &transcript,
  const std::string &wake_phrase,
  bool *detected
) {
  if (detected) {
    *detected = false;
  }
  const std::string trimmed = trim_copy(transcript);
  const std::string lowered = lowercase_copy(trimmed);
  const std::string lowered_wake = lowercase_copy(trim_copy(wake_phrase));
  if (lowered_wake.empty() || lowered.rfind(lowered_wake, 0) != 0) {
    return trimmed;
  }
  std::string rest = trimmed.substr(lowered_wake.size());
  while (!rest.empty() && (std::isspace(static_cast<unsigned char>(rest.front())) ||
                           rest.front() == ',' || rest.front() == '.' ||
                           rest.front() == ':' || rest.front() == ';' ||
                           rest.front() == '-')) {
    rest.erase(rest.begin());
  }
  if (detected) {
    *detected = true;
  }
  return trim_copy(rest);
}

std::string make_transcription_json(
  const std::string &id,
  const std::string &transcript,
  const TranscriptionResult &result,
  const std::string &language,
  int duration_ms,
  size_t input_bytes,
  bool wake_phrase_detected,
  const std::string &wake_phrase
) {
  std::ostringstream out;
  out << "{"
      << "\"transcript\":\"" << json_escape(transcript) << "\","
      << "\"text\":\"" << json_escape(transcript) << "\","
      << "\"language\":\"" << json_escape(language) << "\","
      << "\"asr_confidence\":" << std::fixed << std::setprecision(6)
      << std::clamp(result.confidence, 0.0f, 1.0f) << ","
      << "\"segments\":[";
  for (std::size_t index = 0; index < result.segments.size(); ++index) {
    if (index > 0) {
      out << ',';
    }
    const auto &segment = result.segments[index];
    out << "{\"text\":\"" << json_escape(segment.text) << "\","
        << "\"start_ms\":" << segment.start_ms << ','
        << "\"end_ms\":" << segment.end_ms << ','
        << "\"confidence\":" << std::fixed << std::setprecision(6)
        << std::clamp(segment.confidence, 0.0f, 1.0f) << '}';
  }
  out << "],"
      << "\"wake_phrase_detected\":" << (wake_phrase_detected ? "true" : "false") << ","
      << "\"wake_phrase\":\"" << json_escape(wake_phrase) << "\","
      << "\"request_id\":\"" << json_escape(id) << "\","
      << "\"duration_ms\":" << duration_ms << ","
      << "\"input_bytes\":" << input_bytes
      << "}";
  return out.str();
}

}  // namespace

int main() {
  const Config config = load_config();
  if (config.model_path.empty()) {
    std::cerr << "WHISPER_MODEL_PATH is required\n";
    write_runtime_status(config, "failed", false);
    return 2;
  }

  whisper_context_params cparams = whisper_context_default_params();
  whisper_context *ctx = whisper_init_from_file_with_params(config.model_path.c_str(), cparams);
  if (!ctx) {
    std::cerr << "failed to load whisper model: " << config.model_path << "\n";
    write_runtime_status(config, "failed", false);
    return 2;
  }
  write_runtime_status(config, "running", true);

  httplib::Server server;
  server.set_payload_max_length(static_cast<size_t>(config.max_body_bytes));

  server.Get("/health", [&](const httplib::Request &, httplib::Response &res) {
    res.set_content(
      "{\"status\":\"ok\",\"engine\":\"whisper.cpp\",\"api_owner\":\"naim\",\"model_path\":\"" +
        json_escape(config.model_path) + "\"}",
      "application/json"
    );
  });

  const auto transcribe_handler = [&](const httplib::Request &req, httplib::Response &res) {
    const auto started = std::chrono::steady_clock::now();
    const std::string id = request_id();
    try {
      std::string audio_bytes = extract_request_audio(req);
      if (audio_bytes.empty()) {
        res.status = 400;
        res.set_content(make_json_error("empty audio payload"), "application/json");
        return;
      }

      const auto input_bytes = audio_bytes.size();
      const auto language_hint = request_language_hint(req);
      const auto options = request_transcription_options(req, config);
      AudioPcm audio;
      if (request_contains_pcm_s16le(req)) {
        validate_pcm_request_format(req);
        audio = decode_pcm_s16le_mono_16k(audio_bytes);
      } else {
        audio = decode_audio_to_pcm(config, audio_bytes);
      }
      std::fill(audio_bytes.begin(), audio_bytes.end(), '\0');
      const float rms = pcm_rms(audio);
      const bool silence_gate = rms < config.min_rms;
      LanguageDetectionResult detected_language;
      std::string effective_language = language_hint.empty() ? config.language : language_hint;
      if (!silence_gate && effective_language == "auto") {
        detected_language = detect_spoken_language(ctx, config, audio);
        if (!detected_language.language.empty()) {
          effective_language = detected_language.language;
        }
      }
      const TranscriptionResult transcription = silence_gate
        ? TranscriptionResult{}
        : transcribe(ctx, config, audio, effective_language, options);
      bool wake_phrase_detected = false;
      const std::string transcript =
        strip_configured_wake_phrase(transcription.text, config.wake_phrase, &wake_phrase_detected);
      std::fill(audio.samples.begin(), audio.samples.end(), 0.0f);
      const auto finished = std::chrono::steady_clock::now();
      const int duration_ms = static_cast<int>(
        std::chrono::duration_cast<std::chrono::milliseconds>(finished - started).count()
      );
      std::cout << "{\"event\":\"voice_listener.transcribe.ok\",\"request_id\":\"" << id
                << "\",\"duration_ms\":" << duration_ms
                << ",\"language\":\"" << json_escape(effective_language) << "\""
                << ",\"language_detection_confidence\":" << detected_language.confidence
                << ",\"beam_size\":" << options.beam_size
                << ",\"temperature\":" << options.temperature
                << ",\"rms\":" << rms
                << ",\"silence_gate\":" << (silence_gate ? "true" : "false")
                << ",\"initial_prompt\":" << (options.initial_prompt.empty() ? "false" : "true")
                << "}\n";
      res.set_content(
        make_transcription_json(
          id,
          transcript,
          transcription,
          effective_language,
          duration_ms,
          input_bytes,
          wake_phrase_detected,
          config.wake_phrase),
        "application/json"
      );
    } catch (const std::exception &error) {
      const auto finished = std::chrono::steady_clock::now();
      const int duration_ms = static_cast<int>(
        std::chrono::duration_cast<std::chrono::milliseconds>(finished - started).count()
      );
      std::cerr << "{\"event\":\"voice_listener.error\",\"request_id\":\"" << id
                << "\",\"duration_ms\":" << duration_ms
                << ",\"error\":\"" << json_escape(error.what()) << "\"}\n";
      res.status = 500;
      res.set_content(make_json_error(error.what()), "application/json");
    }
  };

  server.Post("/v1/transcribe", transcribe_handler);
  server.Post("/v1/transcribe/pcm", transcribe_handler);
  server.Post("/api/asr/transcribe", transcribe_handler);

  std::cout << "NAIM voice-module runtime listening on "
            << config.host << ":" << config.port << "\n";
  std::cout << "whisper.cpp model: " << config.model_path << "\n";
  const bool ok = server.listen(config.host, config.port);
  whisper_free(ctx);
  return ok ? 0 : 1;
}

#include "vibe_motion/config.hpp"
#include "vibe_motion/hooks.hpp"
#include "vibe_motion/media.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <cmath>
#include <fstream>
#include <iomanip>
#include <limits>
#include <set>
#include <sstream>
#include <string_view>
#include <system_error>

namespace vibe_motion {
namespace {

std::string trim(std::string value) {
    const auto not_space = [](unsigned char ch) { return !std::isspace(ch); };
    value.erase(value.begin(), std::find_if(value.begin(), value.end(), not_space));
    value.erase(std::find_if(value.rbegin(), value.rend(), not_space).base(), value.end());
    return value;
}

std::string lower(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(),
                   [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
    return value;
}

std::string unquote(std::string value) {
    value = trim(std::move(value));
    if (value.size() >= 2 && ((value.front() == '"' && value.back() == '"') ||
                              (value.front() == '\'' && value.back() == '\''))) {
        return value.substr(1, value.size() - 2);
    }
    return value;
}

struct LineOption {
    std::string key;
    std::string value;
};

LineOption split_option(const std::string& raw) {
    const std::string line = trim(raw);
    if (line.empty() || line.front() == '#' || line.front() == ';') {
        return {};
    }
    const auto split = line.find_first_of(" \t=");
    if (split == std::string::npos) {
        return {lower(line), {}};
    }
    std::string value = trim(line.substr(split));
    if (!value.empty() && value.front() == '=') {
        value = trim(value.substr(1));
    }
    return {lower(line.substr(0, split)), value};
}

std::string where(const std::filesystem::path& path, std::size_t line) {
    return path.string() + ':' + std::to_string(line);
}

int integer(const std::string& value, const std::string& location, const std::string& key) {
    const std::string clean = trim(value);
    int result = 0;
    const auto parsed = std::from_chars(clean.data(), clean.data() + clean.size(), result);
    if (clean.empty() || parsed.ec != std::errc{} || parsed.ptr != clean.data() + clean.size()) {
        throw ConfigError(location + ": invalid integer for " + key + ": " + value);
    }
    return result;
}

bool boolean(const std::string& value, const std::string& location, const std::string& key) {
    const std::string clean = lower(trim(value));
    if (clean == "on" || clean == "yes" || clean == "true" || clean == "1") {
        return true;
    }
    if (clean == "off" || clean == "no" || clean == "false" || clean == "0") {
        return false;
    }
    throw ConfigError(location + ": invalid boolean for " + key + ": " + value);
}

std::string bool_text(bool value) {
    return value ? "on" : "off";
}

bool sensitive_key(const std::string& key) {
    const std::string name = lower(key);
    return name.find("password") != std::string::npos || name.find("passwd") != std::string::npos ||
           name.find("userpass") != std::string::npos ||
           name.find("authentication") != std::string::npos ||
           name.find("secret") != std::string::npos || name.find("token") != std::string::npos;
}

std::string redact_url(std::string url) {
    const auto scheme = url.find("://");
    if (scheme != std::string::npos) {
        const auto authority = scheme + 3;
        const auto end = url.find_first_of("/?#", authority);
        const auto at = url.find('@', authority);
        if (at != std::string::npos && (end == std::string::npos || at < end)) {
            url.replace(authority, at - authority, "REDACTED");
        }
    }
    std::string lowered = lower(url);
    for (const std::string key : {"user=", "username=", "password=", "pass=", "token="}) {
        std::size_t position = 0;
        while ((position = lowered.find(key, position)) != std::string::npos) {
            if (position == 0 || (url[position - 1] != '?' && url[position - 1] != '&')) {
                position += key.size();
                continue;
            }
            const auto value_begin = position + key.size();
            const auto value_end = url.find('&', value_begin);
            const auto count =
                (value_end == std::string::npos ? url.size() : value_end) - value_begin;
            url.replace(value_begin, count, "REDACTED");
            lowered = lower(url);
            position = value_begin + 8;
        }
    }
    return url;
}

enum class ApplyResult { applied, unknown };

ApplyResult apply_camera(CameraConfig& c, const std::string& original_key, const std::string& value,
                         const std::string& location, std::vector<std::string>& warnings) {
    std::string key = original_key;
    if (key == "device_id")
        key = "camera_id";
    if (key == "device_name")
        key = "camera_name";
    if (key == "lightswitch")
        key = "lightswitch_percent";
    constexpr std::array<std::string_view, 16> removed_camera_options{
        "netcam_url",       "netcam_userpass", "netcam_params", "netcam_use_tcp",
        "rtsp_uses_tcp",    "baichuan_host",   "baichuan_port", "baichuan_userpass",
        "baichuan_channel", "baichuan_stream", "onvif_url",     "onvif_userpass",
        "onvif_profile",    "onvif_auth",      "onvif_events",  "onvif_log_events",
    };
    if (std::find(removed_camera_options.begin(), removed_camera_options.end(), original_key) !=
        removed_camera_options.end()) {
        throw ConfigError(location + ": removed camera option '" + original_key +
                          "'; migrate to camera_url/camera_userpass/media_*/events");
    }
    if (original_key == "onvif_tls_verify" || original_key == "onvif_motion_topics") {
        throw ConfigError(location + ": removed camera option '" + original_key +
                          "'; migrate to camera_tls_verify/events_topics");
    }

    // The distributed Motion configuration keeps device_id/device_name as
    // active-but-empty defaults. An empty id means "not set" and is valid in
    // the main file as long as every included camera supplies one.
    if (key == "camera_id")
        c.camera_id = trim(value).empty() ? 0 : integer(value, location, key);
    else if (key == "camera_name")
        c.camera_name = value;
    else if (key == "camera_url")
        c.camera_url = value;
    else if (key == "camera_userpass")
        c.camera_userpass = value;
    else if (key == "camera_auth")
        c.camera_auth = lower(trim(value));
    else if (key == "camera_tls_verify")
        c.camera_tls_verify = boolean(value, location, key);
    else if (key == "media_transport")
        c.media_transport = lower(trim(value));
    else if (key == "media_probe_timeout")
        c.media_probe_timeout = integer(value, location, key);
    else if (key == "media_port")
        c.media_port = integer(value, location, key);
    else if (key == "media_channel")
        c.media_channel = integer(value, location, key);
    else if (key == "media_stream")
        c.media_stream = lower(trim(value));
    else if (key == "media_profile")
        c.media_profile = value;
    else if (key == "media_options")
        c.media_options = value;
    else if (key == "media_use_tcp")
        c.media_use_tcp = boolean(value, location, key);
    else if (key == "events")
        c.events = boolean(value, location, key);
    else if (key == "events_log")
        c.events_log = boolean(value, location, key);
    else if (key == "events_topics")
        c.events_topics = value;
    else if (key == "onvif_state_timeout")
        c.onvif_state_timeout = integer(value, location, key);
    else if (key == "onvif_state_ttl")
        c.onvif_state_ttl = integer(value, location, key);
    else if (key == "motion_detection")
        c.motion_detection = boolean(value, location, key);
    else if (key == "decode_frames")
        c.decode_frames = lower(trim(value));
    else if (key == "width") {
        if (lower(trim(value)) == "auto") {
            c.width = CameraConfig{}.width;
            c.width_configured = false;
        } else {
            c.width = integer(value, location, key);
            c.width_configured = true;
        }
    } else if (key == "height") {
        if (lower(trim(value)) == "auto") {
            c.height = CameraConfig{}.height;
            c.height_configured = false;
        } else {
            c.height = integer(value, location, key);
            c.height_configured = true;
        }
    } else if (key == "framerate")
        c.framerate = integer(value, location, key);
    else if (key == "text_scale")
        c.text_scale = integer(value, location, key);
    else if (key == "text_changes")
        c.text_changes = boolean(value, location, key);
    else if (key == "text_left")
        c.text_left = value;
    else if (key == "text_right")
        c.text_right = value;
    else if (key == "emulate_motion")
        c.emulate_motion = boolean(value, location, key);
    else if (key == "threshold")
        c.threshold = integer(value, location, key);
    else if (key == "threshold_tune")
        c.threshold_tune = boolean(value, location, key);
    else if (key == "noise_level")
        c.noise_level = integer(value, location, key);
    else if (key == "noise_tune")
        c.noise_tune = boolean(value, location, key);
    else if (key == "despeckle_filter")
        c.despeckle_filter = value;
    else if (key == "lightswitch_percent")
        c.lightswitch_percent = integer(value, location, key);
    else if (key == "minimum_motion_frames")
        c.minimum_motion_frames = integer(value, location, key);
    else if (key == "event_gap")
        c.event_gap = integer(value, location, key);
    else if (key == "pre_capture")
        c.pre_capture = integer(value, location, key);
    else if (key == "post_capture")
        c.post_capture = integer(value, location, key);
    else if (key == "mask_file")
        c.mask_file = value;
    else if (key == "picture_output") {
        c.picture_output_mode = lower(trim(value));
        if (c.picture_output_mode == "on" || c.picture_output_mode == "yes" ||
            c.picture_output_mode == "true" || c.picture_output_mode == "1" ||
            c.picture_output_mode == "best" || c.picture_output_mode == "first" ||
            c.picture_output_mode == "center")
            c.picture_output = true;
        else if (c.picture_output_mode == "off" || c.picture_output_mode == "no" ||
                 c.picture_output_mode == "false" || c.picture_output_mode == "0")
            c.picture_output = false;
        else
            throw ConfigError(location + ": invalid picture_output mode: " + value);
    } else if (key == "picture_filename")
        c.picture_filename = value;
    else if (key == "movie_output")
        c.movie_output = boolean(value, location, key);
    else if (key == "movie_passthrough")
        c.movie_passthrough = boolean(value, location, key);
    else if (key == "movie_all_frames")
        c.movie_all_frames = boolean(value, location, key);
    else if (key == "movie_duplicate_frames")
        c.movie_duplicate_frames = boolean(value, location, key);
    else if (key == "movie_preroll")
        c.movie_preroll = integer(value, location, key);
    else if (key == "movie_max_time")
        c.movie_max_time = integer(value, location, key);
    else if (key == "movie_quality")
        c.movie_quality = integer(value, location, key);
    else if (key == "movie_codec")
        c.movie_codec = lower(trim(value));
    else if (key == "movie_encoder")
        c.movie_encoder = trim(value);
    else if (key == "movie_bitrate")
        c.movie_bitrate = integer(value, location, key);
    else if (key == "movie_keyframe_interval")
        c.movie_keyframe_interval = integer(value, location, key);
    else if (key == "movie_container")
        c.movie_container = value;
    else if (key == "movie_filename")
        c.movie_filename = value;
    else if (key == "snapshot_interval")
        c.snapshot_interval = integer(value, location, key);
    else if (key == "snapshot_filename")
        c.snapshot_filename = value;
    else if (key == "timelapse_interval")
        c.timelapse_interval = integer(value, location, key);
    else if (key == "timelapse_mode")
        c.timelapse_mode = value;
    else if (key == "timelapse_filename")
        c.timelapse_filename = value;
    else if (key == "timelapse_fps")
        c.timelapse_fps = integer(value, location, key);
    else if (key == "timelapse_container")
        c.timelapse_container = value;
    else if (key == "timelapse_codec")
        c.timelapse_codec = lower(trim(value));
    else if (key == "timelapse_encoder")
        c.timelapse_encoder = trim(value);
    else if (key == "timelapse_quality")
        c.timelapse_quality = integer(value, location, key);
    else if (key == "timelapse_bitrate")
        c.timelapse_bitrate = integer(value, location, key);
    else if (key == "timelapse_keyframe_interval")
        c.timelapse_keyframe_interval = integer(value, location, key);
    else if (key == "timelapse_preset")
        c.timelapse_preset = lower(trim(value));
    else if (key == "timelapse_threads")
        c.timelapse_threads = integer(value, location, key);
    else if (key == "timelapse_b_frames")
        c.timelapse_b_frames = integer(value, location, key);
    else if (key == "timelapse_pixel_format")
        c.timelapse_pixel_format = lower(trim(value));
    else if (key == "timelapse_x265_params")
        c.timelapse_x265_params = trim(value);
    else if (key == "locate_motion_mode")
        c.locate_motion_mode = lower(trim(value));
    else if (key == "locate_motion_style")
        c.locate_motion_style = lower(trim(value));
    else if (key == "event_processing")
        c.event_processing = boolean(value, location, key);
    else if (key == "event_video_options")
        c.event_video_options = unquote(value);
    else if (key == "event_compression")
        c.event_compression = boolean(value, location, key);
    else if (key == "event_snapshot_width")
        c.event_snapshot_width = integer(value, location, key);
    else if (key == "event_thumbnail_width")
        c.event_thumbnail_width = integer(value, location, key);
    else if (key == "event_telegram")
        c.event_telegram = boolean(value, location, key);
    else if (key == "telegram_token_file")
        c.telegram_token_file = unquote(value);
    else if (key == "telegram_api_url")
        c.telegram_api_url = unquote(value);
    else if (key == "telegram_chat_id")
        c.telegram_chat_id = unquote(value);
    else if (key == "event_timezone")
        c.event_timezone = unquote(value);
    else if (key == "event_link_prefix")
        c.event_link_prefix = unquote(value);
    else if (key == "event_retention_days")
        c.event_retention_days = integer(value, location, key);
    else if (key == "on_event_start")
        c.on_event_start = value;
    else if (key == "on_event_end")
        c.on_event_end = value;
    else if (key == "on_picture_save")
        c.on_picture_save = value;
    else if (key == "on_movie_start")
        c.on_movie_start = value;
    else if (key == "on_movie_end")
        c.on_movie_end = value;
    else if (key == "stream_port") {
        c.stream_port = integer(value, location, key);
        warnings.push_back(
            location +
            ": stream_port is accepted for compatibility but uses the global HTTP listener");
    } else if (key == "stream_maxrate") {
        c.stream_maxrate = integer(value, location, key);
    } else if (key == "stream_codec" || key == "webstream_codec") {
        c.stream_codec = lower(trim(value));
    } else if (key == "stream_encoder" || key == "webstream_encoder") {
        c.stream_encoder = trim(value);
    } else if (key == "stream_quality" || key == "webstream_quality") {
        c.stream_quality = integer(value, location, key);
    } else if (key == "stream_bitrate" || key == "webstream_bitrate") {
        c.stream_bitrate = integer(value, location, key);
    } else if (key == "stream_keyframe_interval" || key == "webstream_keyframe_interval") {
        c.stream_keyframe_interval = integer(value, location, key);
    } else
        return ApplyResult::unknown;
    return ApplyResult::applied;
}

ApplyResult apply_global(GlobalConfig& g, const std::string& key, const std::string& value,
                         const std::string& location) {
    if (key == "daemon")
        g.daemon = boolean(value, location, key);
    else if (key == "setup_mode")
        g.setup_mode = boolean(value, location, key);
    else if (key == "log_file")
        g.log_file = value;
    else if (key == "log_level")
        g.log_level = integer(value, location, key);
    else if (key == "log_type")
        g.log_type = value;
    else if (key == "watchdog_tmo")
        g.watchdog_tmo = integer(value, location, key);
    else if (key == "watchdog_kill")
        g.watchdog_kill = integer(value, location, key);
    else if (key == "event_db_options_file")
        g.event_db_options_file = unquote(value);
    else if (key == "event_database")
        g.event_database = unquote(value);
    else if (key == "event_spool_dir")
        g.event_spool_dir = unquote(value);
    else if (key == "telegram_updates_per_minute")
        g.telegram_updates_per_minute = integer(value, location, key);
    else if (key == "event_worker_camera_ids") {
        g.event_worker_camera_ids.clear();
        std::istringstream input(unquote(value));
        for (std::string id; std::getline(input, id, ',');) {
            const auto number = integer(id, location, key);
            if (number <= 0)
                throw ConfigError(location + ": invalid event_worker_camera_ids");
            g.event_worker_camera_ids.push_back(number);
        }
    } else if (key == "target_dir")
        g.target_dir = unquote(value);
    else if (key == "webcontrol_port")
        g.webcontrol_port = integer(value, location, key);
    else if (key == "webcontrol_localhost")
        g.webcontrol_localhost = boolean(value, location, key);
    else if (key == "webcontrol_parms")
        g.webcontrol_parms = integer(value, location, key);
    else if (key == "webcontrol_authentication")
        g.webcontrol_authentication = value;
    else if (key == "stream_preview_scale")
        g.stream_preview_scale = integer(value, location, key);
    else if (key == "stream_preview_method")
        g.stream_preview_method = value;
    else
        return ApplyResult::unknown;
    return ApplyResult::applied;
}

class Parser {
  public:
    explicit Parser(ParseOptions options) : options_(options) {}

    Config parse_file(const std::filesystem::path& path) {
        const auto absolute = std::filesystem::absolute(path).lexically_normal();
        std::ifstream input(absolute);
        if (!input)
            throw ConfigError("cannot open configuration file: " + absolute.string());
        parse_main(input, absolute);
        config_.validate();
        return config_;
    }

    Config parse_string(const std::string& text, const std::filesystem::path& virtual_path) {
        std::istringstream input(text);
        parse_main(input, virtual_path);
        config_.validate();
        return config_;
    }

  private:
    void unknown(OptionMap& map, const LineOption& option, const std::string& location) {
        map[option.key] = option.value;
        if (options_.reject_unknown) {
            throw ConfigError(location + ": unsupported option: " + option.key);
        }
        if (options_.warn_unknown) {
            config_.warnings.push_back(location + ": unsupported option preserved: " + option.key);
        }
    }

    void parse_main(std::istream& input, const std::filesystem::path& path) {
        std::string raw;
        std::size_t line_number = 0;
        while (std::getline(input, raw)) {
            ++line_number;
            const LineOption option = split_option(raw);
            if (option.key.empty())
                continue;
            const std::string location = where(path, line_number);
            if (option.key == "camera") {
                if (trim(option.value).empty())
                    throw ConfigError(location + ": camera requires a file path");
                std::filesystem::path include = unquote(option.value);
                if (include.is_relative())
                    include = path.parent_path() / include;
                include = std::filesystem::absolute(include).lexically_normal();
                CameraConfig camera = config_.global.camera_defaults;
                camera.source_path = include;
                parse_camera_file(camera, include, location);
                config_.cameras.push_back(std::move(camera));
                continue;
            }
            if (apply_global(config_.global, option.key, option.value, location) ==
                ApplyResult::applied) {
                continue;
            }
            if (apply_camera(config_.global.camera_defaults, option.key, option.value, location,
                             config_.warnings) == ApplyResult::applied) {
                continue;
            }
            unknown(config_.global.unknown_options, option, location);
            config_.global.camera_defaults.unknown_options[option.key] = option.value;
        }
    }

    void parse_camera_file(CameraConfig& camera, const std::filesystem::path& path,
                           const std::string& include_location) {
        const std::string key = path.string();
        if (!include_stack_.insert(key).second) {
            throw ConfigError(include_location + ": recursive camera include: " + key);
        }
        std::ifstream input(path);
        if (!input) {
            include_stack_.erase(key);
            throw ConfigError(include_location + ": cannot open camera file: " + key);
        }
        std::string raw;
        std::size_t line_number = 0;
        while (std::getline(input, raw)) {
            ++line_number;
            const LineOption option = split_option(raw);
            if (option.key.empty())
                continue;
            const std::string location = where(path, line_number);
            if (option.key == "camera") {
                include_stack_.erase(key);
                throw ConfigError(location + ": nested camera directives are not supported");
            }
            if (apply_camera(camera, option.key, option.value, location, config_.warnings) ==
                ApplyResult::unknown) {
                unknown(camera.unknown_options, option, location);
            }
        }
        include_stack_.erase(key);
    }

    ParseOptions options_;
    Config config_;
    std::set<std::string> include_stack_;
};

void check_range(bool valid, const CameraConfig& c, const std::string& text) {
    if (!valid) {
        const std::string camera =
            c.camera_name.empty() ? std::to_string(c.camera_id) : c.camera_name;
        throw ConfigError("camera " + camera + ": " + text);
    }
}

void dump_unknown(std::ostringstream& out, const OptionMap& values, bool redact) {
    for (const auto& item : values) {
        out << item.first << ' '
            << ((redact && sensitive_key(item.first)) ? "REDACTED" : item.second) << '\n';
    }
}

void dump_camera(std::ostringstream& out, const CameraConfig& c, bool redact) {
    const std::string normalized_url = lower(trim(c.camera_url));
    const bool management_url =
        normalized_url.rfind("http://", 0) == 0 || normalized_url.rfind("https://", 0) == 0;
    const bool discovered_dimensions = c.media_transport == "onvif" ||
                                       c.media_transport == "baichuan" ||
                                       (c.media_transport == "auto" && management_url);
    out << "camera_id " << c.camera_id << '\n'
        << "camera_name " << c.camera_name << '\n'
        << "camera_url " << (redact ? redact_url(c.camera_url) : c.camera_url) << '\n'
        << "camera_userpass "
        << (redact && !c.camera_userpass.empty() ? "REDACTED" : c.camera_userpass) << '\n'
        << "camera_auth " << c.camera_auth << '\n'
        << "camera_tls_verify " << bool_text(c.camera_tls_verify) << '\n'
        << "media_transport " << c.media_transport << '\n'
        << "media_probe_timeout " << c.media_probe_timeout << '\n'
        << "media_port " << c.media_port << '\n'
        << "media_channel " << c.media_channel << '\n'
        << "media_stream " << c.media_stream << '\n'
        << "media_profile " << c.media_profile << '\n'
        << "media_options " << c.media_options << '\n'
        << "media_use_tcp " << bool_text(c.media_use_tcp) << '\n'
        << "events " << bool_text(c.events) << '\n'
        << "events_log " << bool_text(c.events_log) << '\n'
        << "events_topics " << c.events_topics << '\n'
        << "onvif_state_timeout " << c.onvif_state_timeout << '\n'
        << "onvif_state_ttl " << c.onvif_state_ttl << '\n'
        << "motion_detection " << bool_text(c.motion_detection) << '\n'
        << "decode_frames " << c.decode_frames << '\n'
        << "width "
        << (discovered_dimensions && !c.width_configured ? "auto" : std::to_string(c.width)) << '\n'
        << "height "
        << (discovered_dimensions && !c.height_configured ? "auto" : std::to_string(c.height))
        << '\n'
        << "framerate " << c.framerate << '\n'
        << "text_scale " << c.text_scale << '\n'
        << "text_changes " << bool_text(c.text_changes) << '\n'
        << "text_left " << c.text_left << '\n'
        << "text_right " << c.text_right << '\n'
        << "emulate_motion " << bool_text(c.emulate_motion) << '\n'
        << "threshold " << c.threshold << '\n'
        << "threshold_tune " << bool_text(c.threshold_tune) << '\n'
        << "noise_level " << c.noise_level << '\n'
        << "noise_tune " << bool_text(c.noise_tune) << '\n'
        << "despeckle_filter " << c.despeckle_filter << '\n'
        << "lightswitch_percent " << c.lightswitch_percent << '\n'
        << "minimum_motion_frames " << c.minimum_motion_frames << '\n'
        << "event_gap " << c.event_gap << '\n'
        << "pre_capture " << c.pre_capture << '\n'
        << "post_capture " << c.post_capture << '\n'
        << "mask_file " << c.mask_file << '\n'
        << "picture_output " << c.picture_output_mode << '\n'
        << "picture_filename " << c.picture_filename << '\n'
        << "movie_output " << bool_text(c.movie_output) << '\n'
        << "movie_passthrough " << bool_text(c.movie_passthrough) << '\n'
        << "movie_all_frames " << bool_text(c.movie_all_frames) << '\n'
        << "movie_duplicate_frames " << bool_text(c.movie_duplicate_frames) << '\n'
        << "movie_preroll " << c.movie_preroll << '\n'
        << "movie_max_time " << c.movie_max_time << '\n'
        << "movie_quality " << c.movie_quality << '\n'
        << "movie_codec " << c.movie_codec << '\n'
        << "movie_encoder " << c.movie_encoder << '\n'
        << "movie_bitrate " << c.movie_bitrate << '\n'
        << "movie_keyframe_interval " << c.movie_keyframe_interval << '\n'
        << "movie_container " << c.movie_container << '\n'
        << "movie_filename " << c.movie_filename << '\n'
        << "snapshot_interval " << c.snapshot_interval << '\n'
        << "snapshot_filename " << c.snapshot_filename << '\n'
        << "timelapse_interval " << c.timelapse_interval << '\n'
        << "timelapse_mode " << c.timelapse_mode << '\n'
        << "timelapse_filename " << c.timelapse_filename << '\n'
        << "timelapse_fps " << c.timelapse_fps << '\n'
        << "timelapse_container " << c.timelapse_container << '\n'
        << "timelapse_codec " << c.timelapse_codec << '\n'
        << "timelapse_encoder " << c.timelapse_encoder << '\n'
        << "timelapse_quality " << c.timelapse_quality << '\n'
        << "timelapse_bitrate " << c.timelapse_bitrate << '\n'
        << "timelapse_keyframe_interval " << c.timelapse_keyframe_interval << '\n'
        << "timelapse_preset " << c.timelapse_preset << '\n'
        << "timelapse_threads " << c.timelapse_threads << '\n'
        << "timelapse_b_frames " << c.timelapse_b_frames << '\n'
        << "timelapse_pixel_format " << c.timelapse_pixel_format << '\n'
        << "timelapse_x265_params " << c.timelapse_x265_params << '\n'
        << "locate_motion_mode " << c.locate_motion_mode << '\n'
        << "locate_motion_style " << c.locate_motion_style << '\n'
        << "event_processing " << bool_text(c.event_processing) << '\n'
        << "event_video_options " << c.event_video_options << '\n'
        << "event_compression " << bool_text(c.event_compression) << '\n'
        << "event_snapshot_width " << c.event_snapshot_width << '\n'
        << "event_thumbnail_width " << c.event_thumbnail_width << '\n'
        << "event_telegram " << bool_text(c.event_telegram) << '\n'
        << "telegram_token_file " << c.telegram_token_file << '\n'
        << "telegram_api_url " << c.telegram_api_url << '\n'
        << "telegram_chat_id " << c.telegram_chat_id << '\n'
        << "event_timezone " << c.event_timezone << '\n'
        << "event_link_prefix " << c.event_link_prefix << '\n'
        << "event_retention_days " << c.event_retention_days << '\n'
        << "on_event_start " << c.on_event_start << '\n'
        << "on_event_end " << c.on_event_end << '\n'
        << "on_picture_save " << c.on_picture_save << '\n'
        << "on_movie_start " << c.on_movie_start << '\n'
        << "on_movie_end " << c.on_movie_end << '\n'
        << "stream_port " << c.stream_port << '\n'
        << "stream_maxrate " << c.stream_maxrate << '\n'
        << "stream_codec " << c.stream_codec << '\n'
        << "stream_encoder " << c.stream_encoder << '\n'
        << "stream_quality " << c.stream_quality << '\n'
        << "stream_bitrate " << c.stream_bitrate << '\n'
        << "stream_keyframe_interval " << c.stream_keyframe_interval << '\n';
    dump_unknown(out, c.unknown_options, redact);
}

std::string padded_event(std::uint64_t value) {
    std::ostringstream out;
    out << std::setw(2) << std::setfill('0') << value;
    return out.str();
}

std::string fps_text(double value) {
    std::ostringstream out;
    out << std::fixed << std::setprecision(3) << value;
    std::string result = out.str();
    while (result.size() > 1 && result.back() == '0')
        result.pop_back();
    if (!result.empty() && result.back() == '.')
        result.pop_back();
    return result;
}

void append_strftime_literal(std::string& output, const std::string& value) {
    for (const char ch : value) {
        // Custom values are data, not another layer of strftime syntax.
        if (ch == '%')
            output.push_back('%');
        output.push_back(ch);
    }
}

} // namespace

std::string timelapse_file_extension(std::string container) {
    container = lower(trim(std::move(container)));
    if (container == "mkv") {
        return ".mkv";
    }
    if (container == "mpeg4") {
        return ".avi";
    }
    if (container == "mp4") {
        return ".mp4";
    }
    throw ConfigError("timelapse_container must be mkv, mp4, or mpeg4");
}

ConfigParser::ConfigParser(ParseOptions options) : options_(options) {}

Config ConfigParser::parse_file(const std::filesystem::path& path) const {
    return Parser(options_).parse_file(path);
}

Config ConfigParser::parse_string(const std::string& text,
                                  const std::filesystem::path& virtual_path) const {
    return Parser(options_).parse_string(text, virtual_path);
}

Config load_config(const std::filesystem::path& path, ParseOptions options) {
    return ConfigParser(options).parse_file(path);
}

void Config::validate() const {
    if (global.log_level < 0 || global.log_level > 9)
        throw ConfigError("log_level must be between 0 and 9");
    if (global.webcontrol_port < 0 || global.webcontrol_port > 65535)
        throw ConfigError("invalid webcontrol_port");
    if (global.stream_preview_scale < 1 || global.stream_preview_scale > 100) {
        throw ConfigError("stream_preview_scale must be between 1 and 100");
    }
    if (!global.webcontrol_authentication.empty()) {
        throw ConfigError("webcontrol_authentication is not supported by this build");
    }
    if (global.webcontrol_parms != 0) {
        throw ConfigError("only read-only webcontrol_parms 0 is supported");
    }
    if (global.telegram_updates_per_minute < 0)
        throw ConfigError("telegram_updates_per_minute must be non-negative");
    auto validate_processing = [&](const CameraConfig& c) {
        check_range(
            !global.event_database.empty() &&
                std::filesystem::path(global.event_db_options_file).is_absolute(),
            c, "event_processing requires event_database and an absolute event_db_options_file");
        check_range(global.event_spool_dir.empty() || global.event_spool_dir.is_absolute(), c,
                    "event_spool_dir must be absolute");
        check_range(c.event_retention_days >= -1, c,
                    "event_retention_days must be -1, zero, or positive");
        check_range(c.event_snapshot_width > 0 && c.event_thumbnail_width > 0, c,
                    "event image widths must be positive");
        check_range(c.telegram_token_file.empty() ||
                        std::filesystem::path(c.telegram_token_file).is_absolute(),
                    c, "telegram_token_file must be absolute");
        check_range((c.telegram_api_url.starts_with("https://") ||
                     c.telegram_api_url.starts_with("http://")) &&
                        c.telegram_api_url.find_first_of("?#@") == std::string::npos,
                    c, "invalid telegram_api_url");
        if (!c.event_video_options.empty()) {
            try {
                (void)parse_hook_command(c.event_video_options);
            } catch (const std::invalid_argument&) {
                throw ConfigError("invalid quoting in event_video_options");
            }
        }
    };
    if (!global.event_worker_camera_ids.empty())
        validate_processing(global.camera_defaults);
    std::set<int> ids;
    std::set<std::string> names;
    for (const CameraConfig& c : cameras) {
        if (c.event_processing)
            validate_processing(c);
        check_range(c.camera_id > 0, c, "camera_id must be positive");
        check_range(!trim(c.camera_name).empty(), c, "camera_name is required");
        check_range(ids.insert(c.camera_id).second, c, "duplicate camera_id");
        check_range(names.insert(c.camera_name).second, c, "duplicate camera_name");
        const std::string url = lower(trim(c.camera_url));
        const bool valid_media_url = url.rfind("rtsp://", 0) == 0 || url.rfind("rtmp://", 0) == 0 ||
                                     url.rfind("http://", 0) == 0 || url.rfind("https://", 0) == 0;
        const bool management_url = url.rfind("http://", 0) == 0 || url.rfind("https://", 0) == 0;
        check_range(valid_media_url, c, "camera_url must use rtsp, rtmp, http, or https");
        check_range(c.media_transport == "auto" || c.media_transport == "direct" ||
                        c.media_transport == "onvif" || c.media_transport == "baichuan",
                    c, "media_transport must be auto, direct, onvif, or baichuan");
        check_range(c.media_transport != "onvif" || management_url, c,
                    "onvif media transport requires an HTTP(S) camera_url");
        check_range(c.media_probe_timeout >= 1 && c.media_probe_timeout <= 60, c,
                    "media_probe_timeout must be between 1 and 60 seconds");
        check_range(c.media_port > 0 && c.media_port <= 65535, c,
                    "media_port must be between 1 and 65535");
        check_range(c.media_channel >= 0 && c.media_channel <= 255, c,
                    "media_channel must be between 0 and 255");
        check_range(c.media_stream == "main" || c.media_stream == "sub" ||
                        c.media_stream == "extern" || c.media_stream == "external",
                    c, "media_stream must be main, sub, extern, or external");
        check_range(c.media_transport != "baichuan" || !trim(c.camera_userpass).empty(), c,
                    "baichuan media transport requires camera_userpass");
        check_range(!c.events || management_url, c, "events requires an HTTP(S) ONVIF camera_url");
        check_range(!c.events_log || c.events, c, "events_log requires events");
        check_range(!c.events || !trim(c.events_topics).empty(), c,
                    "events_topics cannot be empty when events are enabled");
        check_range(c.onvif_state_timeout > 0 && c.onvif_state_timeout <= 86400, c,
                    "onvif_state_timeout must be between 1 and 86400");
        check_range(c.onvif_state_ttl >= 0 && c.onvif_state_ttl <= 86400, c,
                    "onvif_state_ttl must be between 0 and 86400");
        check_range(c.camera_auth == "auto" || c.camera_auth == "digest" || c.camera_auth == "wsse",
                    c, "camera_auth must be auto, digest, or wsse");
        check_range(c.decode_frames == "all" || c.decode_frames == "keyframes" ||
                        c.decode_frames == "auto",
                    c, "decode_frames must be all, keyframes, or auto");
        check_range(c.width > 0 && c.height > 0, c, "width and height must be positive");
        check_range(c.framerate > 0 && c.framerate <= 240, c,
                    "framerate must be between 1 and 240");
        check_range(c.text_scale > 0, c, "text_scale must be positive");
        check_range(!c.emulate_motion, c, "emulate_motion is not implemented");
        check_range(c.threshold >= 0, c, "threshold cannot be negative");
        check_range(c.noise_level >= 0 && c.noise_level <= 255, c,
                    "noise_level must be between 0 and 255");
        check_range(c.lightswitch_percent >= 0 && c.lightswitch_percent <= 100, c,
                    "lightswitch_percent must be between 0 and 100");
        check_range(c.minimum_motion_frames > 0, c, "minimum_motion_frames must be positive");
        check_range(c.event_gap >= 0 && c.pre_capture >= 0 && c.post_capture >= 0, c,
                    "capture and event intervals cannot be negative");
        check_range(c.movie_quality >= 0 && c.movie_quality <= 100, c,
                    "movie_quality must be between 0 and 100");
        check_range(c.movie_codec == "copy" || c.movie_codec == "passthrough" ||
                        c.movie_codec == "h264" || c.movie_codec == "hevc" ||
                        c.movie_codec == "h265",
                    c, "movie_codec must be copy, passthrough, h264, hevc, or h265");
        check_range(c.movie_bitrate >= 0 && c.movie_bitrate <= 1000000000, c,
                    "movie_bitrate must be between 0 and 1000000000");
        check_range(c.movie_keyframe_interval > 0 && c.movie_keyframe_interval <= 86400, c,
                    "movie_keyframe_interval must be between 1 and 86400");
        check_range(c.movie_preroll >= 0 && c.movie_preroll <= 60, c,
                    "movie_preroll must be between 0 and 60 seconds");
        check_range(!c.picture_output || c.picture_output_mode == "best", c,
                    "only picture_output off/best is implemented");
        check_range(!c.movie_output ||
                        (c.movie_codec != "copy" && c.movie_codec != "passthrough") ||
                        c.movie_passthrough,
                    c, "movie_codec copy/passthrough requires movie_passthrough on");
        check_range(!c.movie_output || c.movie_codec == "copy" || c.movie_codec == "passthrough" ||
                        video_encoder_available(c.movie_codec, c.movie_encoder),
                    c, "requested movie encoder is unavailable or has the wrong codec");
        check_range(c.movie_container == "mp4" || c.movie_container == "mkv", c,
                    "movie_container must be mp4 or mkv");
        check_range(c.movie_max_time >= 0 && c.snapshot_interval >= 0 && c.timelapse_interval >= 0,
                    c, "output intervals cannot be negative");
        check_range(c.timelapse_fps > 0 && c.timelapse_fps <= 240, c,
                    "timelapse_fps must be between 1 and 240");
        check_range(c.timelapse_quality >= 0 && c.timelapse_quality <= 100, c,
                    "timelapse_quality must be between 0 and 100");
        check_range(c.timelapse_bitrate >= 0 && c.timelapse_bitrate <= 1000000000, c,
                    "timelapse_bitrate must be between 0 and 1000000000");
        check_range(c.timelapse_keyframe_interval > 0 && c.timelapse_keyframe_interval <= 86400, c,
                    "timelapse_keyframe_interval must be between 1 and 86400");
        static const std::set<std::string> encoder_presets{
            "",       "ultrafast", "superfast", "veryfast", "faster",  "fast",
            "medium", "slow",      "slower",    "veryslow", "placebo",
        };
        check_range(encoder_presets.contains(lower(trim(c.timelapse_preset))), c,
                    "timelapse_preset is not a supported x264/x265 preset");
        check_range(c.timelapse_threads >= 0 && c.timelapse_threads <= 64, c,
                    "timelapse_threads must be between 0 and 64");
        check_range(c.timelapse_b_frames >= 0 && c.timelapse_b_frames <= 16, c,
                    "timelapse_b_frames must be between 0 and 16");
        check_range(c.timelapse_pixel_format == "yuv420p" ||
                        c.timelapse_pixel_format == "yuv420p10le",
                    c, "timelapse_pixel_format must be yuv420p or yuv420p10le");
        const std::string timelapse_mode = lower(trim(c.timelapse_mode));
        check_range(c.timelapse_interval == 0 || timelapse_mode == "hourly" ||
                        timelapse_mode == "daily",
                    c, "timelapse_mode must be hourly or daily");
        const std::string timelapse_container = lower(trim(c.timelapse_container));
        check_range(c.timelapse_interval == 0 || timelapse_container == "mkv" ||
                        timelapse_container == "mpeg4" || timelapse_container == "mp4",
                    c, "timelapse_container must be mkv, mp4, or mpeg4");
        const std::string timelapse_codec = normalize_video_codec(trim(c.timelapse_codec));
        check_range(
            timelapse_codec == "mpeg4" || timelapse_codec == "h264" || timelapse_codec == "hevc", c,
            "timelapse_codec must be mpeg4, h264, x264, libx264, hevc, h265, x265, or libx265");
        check_range(c.timelapse_preset.empty() || timelapse_codec == "h264" ||
                        timelapse_codec == "hevc",
                    c, "timelapse_preset requires H.264 or HEVC");
        check_range(timelapse_codec == "mpeg4" || timelapse_container != "mpeg4", c,
                    "H.264/HEVC timelapse requires the mkv or mp4 container");
        const std::string requested_timelapse_encoder = lower(trim(c.timelapse_encoder));
        check_range(c.timelapse_interval == 0 || requested_timelapse_encoder != "libx265" ||
                        c.timelapse_threads <= 16,
                    c, "libx265 timelapse_threads cannot exceed 16");
        std::string selected_encoder;
        check_range(c.timelapse_interval == 0 ||
                        video_encoder_available(c.timelapse_codec, c.timelapse_encoder,
                                                &selected_encoder, c.timelapse_pixel_format),
                    c, "requested timelapse encoder is unavailable or has the wrong codec");
        check_range(c.timelapse_interval == 0 || selected_encoder != "libx265" ||
                        c.timelapse_threads <= 16,
                    c, "libx265 timelapse_threads cannot exceed 16");
        check_range(c.timelapse_interval == 0 || c.timelapse_preset.empty() ||
                        selected_encoder == "libx264" || selected_encoder == "libx265",
                    c, "timelapse_preset requires libx264 or libx265");
        check_range(c.timelapse_interval == 0 || c.timelapse_pixel_format == "yuv420p" ||
                        selected_encoder == "libx265",
                    c, "timelapse_pixel_format yuv420p10le requires libx265");
        check_range(c.timelapse_interval == 0 || c.timelapse_x265_params.empty() ||
                        selected_encoder == "libx265",
                    c, "timelapse_x265_params requires libx265");
        check_range(c.stream_port >= 0 && c.stream_port <= 65535, c, "invalid stream_port");
        check_range(c.stream_maxrate > 0, c, "stream_maxrate must be positive");
        check_range(c.stream_codec == "mjpeg" || c.stream_codec == "copy" ||
                        c.stream_codec == "h264" || c.stream_codec == "hevc" ||
                        c.stream_codec == "h265",
                    c, "stream_codec must be mjpeg, copy, h264, hevc, or h265");
        check_range(c.stream_quality >= 0 && c.stream_quality <= 100, c,
                    "stream_quality must be between 0 and 100");
        check_range(c.stream_bitrate >= 0 && c.stream_bitrate <= 1000000000, c,
                    "stream_bitrate must be between 0 and 1000000000");
        check_range(c.stream_keyframe_interval > 0 && c.stream_keyframe_interval <= 86400, c,
                    "stream_keyframe_interval must be between 1 and 86400");
        check_range(c.stream_codec == "mjpeg" || c.stream_codec == "copy" ||
                        video_encoder_available(c.stream_codec, c.stream_encoder),
                    c, "requested stream encoder is unavailable or has the wrong codec");
    }
}

std::string Config::dump_effective(bool redact) const {
    std::ostringstream out;
    out << "daemon " << bool_text(global.daemon) << '\n'
        << "setup_mode " << bool_text(global.setup_mode) << '\n'
        << "log_file " << global.log_file << '\n'
        << "log_level " << global.log_level << '\n'
        << "log_type " << global.log_type << '\n'
        << "watchdog_tmo " << global.watchdog_tmo << '\n'
        << "watchdog_kill " << global.watchdog_kill << '\n'
        << "event_db_options_file " << global.event_db_options_file << '\n'
        << "event_database " << global.event_database << '\n'
        << "event_spool_dir " << global.event_spool_dir.string() << '\n'
        << "telegram_updates_per_minute " << global.telegram_updates_per_minute << '\n'
        << "event_worker_camera_ids ";
    for (std::size_t i = 0; i < global.event_worker_camera_ids.size(); ++i)
        out << (i ? "," : "") << global.event_worker_camera_ids[i];
    out << '\n'
        << "target_dir " << global.target_dir.string() << '\n'
        << "webcontrol_port " << global.webcontrol_port << '\n'
        << "webcontrol_localhost " << bool_text(global.webcontrol_localhost) << '\n'
        << "webcontrol_parms " << global.webcontrol_parms << '\n'
        << "webcontrol_authentication "
        << (redact && !global.webcontrol_authentication.empty() ? "REDACTED"
                                                                : global.webcontrol_authentication)
        << '\n'
        << "stream_preview_scale " << global.stream_preview_scale << '\n'
        << "stream_preview_method " << global.stream_preview_method << '\n';
    dump_unknown(out, global.unknown_options, redact);
    for (std::size_t i = 0; i < cameras.size(); ++i) {
        out << "\n# effective camera " << (i + 1) << " from " << cameras[i].source_path.string()
            << '\n';
        dump_camera(out, cameras[i], redact);
    }
    return out.str();
}

std::string expand_template(const std::string& pattern, const ExpansionContext& c,
                            std::chrono::system_clock::time_point when) {
    std::string expanded;
    expanded.reserve(pattern.size() + 32);
    for (std::size_t i = 0; i < pattern.size();) {
        if (pattern[i] != '%' || i + 1 >= pattern.size()) {
            expanded.push_back(pattern[i++]);
            continue;
        }
        if (pattern[i + 1] == '{') {
            const auto close = pattern.find('}', i + 2);
            if (close != std::string::npos) {
                const std::string name = lower(pattern.substr(i + 2, close - i - 2));
                if (name == "host")
                    append_strftime_literal(expanded, c.host);
                else if (name == "fps")
                    expanded += fps_text(c.fps);
                else if (name == "movienbr" || name == "eventid")
                    expanded += std::to_string(c.event_number);
                else {
                    expanded.append(pattern, i, close - i + 1);
                }
                i = close + 1;
                continue;
            }
        }
        const char token = pattern[i + 1];
        bool handled = true;
        switch (token) {
        case 't':
            expanded += std::to_string(c.camera_id);
            break;
        case 'v':
            expanded += padded_event(c.event_number);
            break;
        case 'o':
            expanded += std::to_string(c.threshold);
            break;
        case 'D':
            expanded += std::to_string(c.changed_pixels);
            break;
        case 'N':
            expanded += std::to_string(c.noise_level);
            break;
        case 'f':
            append_strftime_literal(expanded, c.filename);
            break;
        case 'n':
            append_strftime_literal(expanded, c.file_type);
            break;
        case 'q':
            expanded += std::to_string(c.frame_number);
            break;
        case 'w':
            expanded += std::to_string(c.width);
            break;
        case 'h':
            expanded += std::to_string(c.height);
            break;
        case '$':
            append_strftime_literal(expanded, c.camera_name);
            break;
        default:
            handled = false;
            break;
        }
        if (handled)
            i += 2;
        else
            expanded.push_back(pattern[i++]);
    }

    const std::time_t raw_time = std::chrono::system_clock::to_time_t(when);
    std::tm local{};
#ifdef _WIN32
    localtime_s(&local, &raw_time);
#else
    localtime_r(&raw_time, &local);
#endif
    std::vector<char> buffer(std::max<std::size_t>(256, expanded.size() * 2 + 1));
    while (buffer.size() <= std::size_t{1024} * 1024) {
        const std::size_t size =
            std::strftime(buffer.data(), buffer.size(), expanded.c_str(), &local);
        if (size != 0)
            return std::string(buffer.data(), size);
        if (expanded.empty())
            return {};
        buffer.resize(buffer.size() * 2);
    }
    throw ConfigError("expanded template is too large");
}

std::filesystem::path expand_path(const std::string& pattern,
                                  const std::filesystem::path& target_dir,
                                  const ExpansionContext& context,
                                  std::chrono::system_clock::time_point when) {
    std::filesystem::path path = expand_template(pattern, context, when);
    if (path.is_relative())
        path = target_dir / path;
    return path.lexically_normal();
}

} // namespace vibe_motion

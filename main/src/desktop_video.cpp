#include "desktop_video.h"

#include <algorithm>
#include <cmath>
#include <dirent.h>
#include <fstream>
#include <sstream>
#include <cctype>

namespace streamplayer {
namespace {
std::string read_compatible_list(const std::string &path)
{
    std::ifstream file(path, std::ios::binary);
    if (!file) return {};
    std::string raw((std::istreambuf_iterator<char>(file)),
                    std::istreambuf_iterator<char>());
    for (char &c : raw) {
        if (c == '\0') c = ',';
        else c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return raw;
}

bool is_external_spi_compatible(const std::string &compat)
{
    if (compat.empty()) return false;
    if (compat.find("st7789v") != std::string::npos) return false;
    return compat.find("prokuon") != std::string::npos ||
           compat.find("ili9341") != std::string::npos ||
           compat.find("yx240qv29") != std::string::npos;
}
}  // namespace

std::pair<int, int> desktop_output_size(const std::string &graphics_directory)
{
    DIR *dir = opendir(graphics_directory.c_str());
    if (!dir) return {};
    std::pair<int, int> size{};
    int matches = 0;
    std::pair<int, int> spi_size{};
    int spi_matches = 0;
    while (dirent *entry = readdir(dir)) {
        const std::string path = graphics_directory + "/" + entry->d_name;
        std::ifstream name(path + "/name");
        std::string driver;
        std::getline(name, driver);
        auto read_size = [&]() -> std::pair<int, int> {
            std::ifstream dimensions(path + "/virtual_size");
            int width = 0, height = 0;
            char comma = 0;
            if (dimensions >> width >> comma >> height && comma == ',' &&
                width >= 2 && height >= 2 && width <= 16384 && height <= 16384) {
                return {width, height};
            }
            return {};
        };
        if (driver == "vc4drmfb") {
            auto s = read_size();
            if (s.first > 0) {
                size = s;
                ++matches;
            }
            continue;
        }
        // External SPI DRM display (e.g. Prokuon 2.8" ILI9341), never internal ST7789V.
        if (is_external_spi_compatible(read_compatible_list(path + "/device/of_node/compatible"))) {
            auto s = read_size();
            if (s.first > 0) {
                spi_size = s;
                ++spi_matches;
            }
        }
    }
    closedir(dir);
    if (matches == 1) return size;
    if (matches == 0 && spi_matches == 1) return spi_size;
    return {};
}

VideoProfile video_profile(bool small, int output_width, int output_height,
                           int source_width, int source_height)
{
    if (small) return {320, 170, 500000, 128000, 24};
    const int width = (output_width >= 2 ? std::min(output_width, kHdmiMaxWidth) : kHdmiMaxWidth) & ~1;
    const int height = (output_height >= 2 ? std::min(output_height, kHdmiMaxHeight) : kHdmiMaxHeight) & ~1;
    // Estimate the actual transcoded frame dimensions inside (width, height) without
    // upscaling beyond the source stream so aspect-ratio mismatches (e.g. 2.39:1 or
    // 9:16 on 320x240) and low-res SD videos on large HDMI screens get an accurate
    // area-proportional bitrate (~0.5 bpp @ 24 fps, clamped to 300 kbps..8 Mbps).
    int effective_width = width;
    int effective_height = height;
    if (source_width >= 2 && source_height >= 2 &&
        source_width <= 16384 && source_height <= 16384) {
        const double scale = std::min({
            1.0,
            static_cast<double>(width) / static_cast<double>(source_width),
            static_cast<double>(height) / static_cast<double>(source_height)
        });
        effective_width = std::clamp(
            static_cast<int>(std::llround(static_cast<double>(source_width) * scale)) & ~1,
            2, width);
        effective_height = std::clamp(
            static_cast<int>(std::llround(static_cast<double>(source_height) * scale)) & ~1,
            2, height);
    }
    const long long area = static_cast<long long>(effective_width) *
                           static_cast<long long>(effective_height);
    const long long adaptive = area * 12LL;
    const int bitrate = static_cast<int>(std::clamp(
        adaptive,
        static_cast<long long>(kMinAdaptiveVideoBitrate),
        static_cast<long long>(kHdmiMaxVideoBitrate)));
    return {width, height, bitrate, 128000, 24};
}

namespace {
std::string option_key(std::string key)
{
    for (char &c : key) c = std::tolower(static_cast<unsigned char>(c));
    return key;
}
std::string set_option(std::string url, const std::string &key, const std::string &value)
{
    const size_t fragment_at = url.find('#');
    const std::string fragment = fragment_at == std::string::npos ? "" : url.substr(fragment_at);
    if (fragment_at != std::string::npos) url.resize(fragment_at);
    const size_t query = url.find('?');
    std::vector<std::string> parts;
    if (query != std::string::npos) {
        std::istringstream stream(url.substr(query + 1));
        std::string part;
        while (std::getline(stream, part, '&')) {
            if (!part.empty() && option_key(part.substr(0, part.find('='))) != option_key(key))
                parts.push_back(part);
        }
        url.resize(query);
    }
    if (!value.empty()) parts.push_back(key + "=" + value);  // Numeric/codec values only.
    for (size_t i = 0; i < parts.size(); ++i) url += (i ? "&" : "?") + parts[i];
    return url + fragment;
}
}

std::string constrain_transcode_url(const std::string &url, const VideoProfile &profile)
{
    if (url.empty()) return url;
    VideoProfile bounded = video_profile(false, profile.width, profile.height);
    bounded.video_bitrate = std::max(1, std::min(profile.video_bitrate, bounded.video_bitrate));
    bounded.audio_bitrate = std::max(1, std::min(profile.audio_bitrate, 128000));
    bounded.max_framerate = std::max(1, std::min(profile.max_framerate, 24));
    // An Emby-returned URL may pin a larger Width/Height or contain a different
    // casing of the options. Remove duplicates before applying device limits.
    std::string result = set_option(set_option(url, "Width", ""), "Height", "");
    for (const auto &option : std::vector<std::pair<std::string, std::string>>{
            {"VideoCodec", "h264"}, {"AudioCodec", "aac"},
            {"VideoBitrate", std::to_string(bounded.video_bitrate)},
            {"AudioBitrate", std::to_string(bounded.audio_bitrate)},
            {"MaxStreamingBitrate", std::to_string(bounded.video_bitrate + bounded.audio_bitrate)},
            {"MaxWidth", std::to_string(bounded.width)}, {"MaxHeight", std::to_string(bounded.height)},
            {"MaxFramerate", std::to_string(bounded.max_framerate)},
            {"MaxAudioChannels", "2"}, {"TranscodingMaxAudioChannels", "2"},
            {"allowVideoStreamCopy", "false"}, {"allowAudioStreamCopy", "false"}})
        result = set_option(result, option.first, option.second);
    return result;
}

std::string connected_hdmi_output(const std::string &drm_directory)
{
    DIR *dir = opendir(drm_directory.c_str());
    if (!dir) return {};
    std::vector<std::string> hdmi_outputs;
    std::vector<std::string> spi_outputs;
    while (dirent *entry = readdir(dir)) {
        const std::string name = entry->d_name;
        const size_t hdmi_marker = name.find("-HDMI-");
        if (hdmi_marker != std::string::npos) {
            std::ifstream file(drm_directory + "/" + name + "/status");
            std::string status;
            if (file >> status && status == "connected")
                hdmi_outputs.push_back(name.substr(hdmi_marker + 1));
            continue;
        }
        const size_t spi_marker = name.find("-SPI-");
        if (spi_marker != std::string::npos) {
            const std::string base = drm_directory + "/" + name;
            std::ifstream file(base + "/status");
            std::string status;
            if (!(file >> status) || status != "connected") continue;
            std::string compat = read_compatible_list(base + "/device/device/of_node/compatible");
            if (compat.empty()) compat = read_compatible_list(base + "/device/of_node/compatible");
            if (is_external_spi_compatible(compat))
                spi_outputs.push_back(name.substr(spi_marker + 1));
        }
    }
    closedir(dir);
    if (!hdmi_outputs.empty()) {
        std::sort(hdmi_outputs.begin(), hdmi_outputs.end());
        return hdmi_outputs.front();
    }
    if (!spi_outputs.empty()) {
        std::sort(spi_outputs.begin(), spi_outputs.end());
        return spi_outputs.front();
    }
    return {};
}

bool use_small_video_output(bool force_small, bool hdmi_connected,
                            bool desktop_available)
{
    return force_small || !hdmi_connected || !desktop_available;
}

std::vector<std::string> desktop_video_options(const std::string &output,
                                               bool paused)
{
    if (output.empty()) return {};
    if (output.rfind("SPI-", 0) == 0) {
        // External SPI DRM display (e.g. Prokuon 2.8" ILI9341 320x240 @ 30Hz on labwc):
        // wlshm renders directly to labwc's pixman SPI output at 1:1 fullscreen without
        // VC4 DMA-BUF mismatch or monitor-name lookup failures.
        return {
            "--no-config",
            "--geometry=100%x100%", "--border=no",
            "--vo=wlshm",
            "--vd-lavc-threads=2",
            "--sws-scaler=lanczos", "--sws-fast=no",
            "--demuxer-max-bytes=8MiB", "--demuxer-max-back-bytes=2MiB",
            "--demuxer-readahead-secs=4", "--speed=1",
            "--input-default-bindings=no", "--input-vo-keyboard=no", "--osc=no",
            "--cursor-autohide=always", paused ? "--pause=yes" : "--pause=no"
        };
    }
    return {
        "--no-config", "--fs-screen-name=" + output,
        // Map the first window at the output size, before the compositor's
        // fullscreen configure. A video-sized initial window can leave its
        // centered offset attached to the larger DMA-BUF surface on labwc.
        "--geometry=100%x100%", "--border=no",
        "--vo=dmabuf-wayland,wlshm", "--hwdec=v4l2m2m", "--vd-lavc-threads=2",
        "--vd-lavc-o=pixel_format=bgr0,num_capture_buffers=4,num_output_buffers=2",
        "--hwdec-extra-frames=0",
        "--sws-scaler=fast-bilinear", "--sws-fast=yes", "--sws-allow-zimg=no",
        "--demuxer-max-bytes=8MiB", "--demuxer-max-back-bytes=2MiB",
        "--demuxer-readahead-secs=4", "--speed=1",
        "--input-default-bindings=no", "--input-vo-keyboard=no", "--osc=no",
        "--cursor-autohide=always", paused ? "--pause=yes" : "--pause=no"
    };
}
}
